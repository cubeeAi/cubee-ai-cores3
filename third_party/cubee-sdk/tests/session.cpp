// SPDX-License-Identifier: Apache-2.0
#include "cubee_session.h"
#include "mqtt_client.h"
#include <atomic>
#include <thread>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// 保留已回收客户端的测试地址，用旧事件验证代次隔离，不访问真实网络。
static test_client clients[12];
static test_client *active;
static int created, destroyed, subscribed, next_mid = 10, occupied;
static uint64_t now, utc, confirmed, last_generation;
static unsigned executed, changed, wakes;
static std::string received;
static bool immediate, fail_start, fail_stop, full;
static std::atomic_bool pause_send, paused;
static std::vector<std::string> messages;
static cubee_session_t *session;
static cubee_device_t *device;

int64_t esp_timer_get_time() { return now * 1000; }
uint32_t esp_random() { return 0; }
test_client *esp_mqtt_client_init(const esp_mqtt_client_config_t *cfg)
{
    assert(!active && created < 12);
    assert(!strcmp(cfg->broker.address.hostname, "broker.invalid") && cfg->broker.address.port == 8883);
    assert(cfg->broker.address.transport == MQTT_TRANSPORT_OVER_SSL);
    assert(cfg->broker.verification.crt_bundle_attach && !cfg->broker.verification.skip_cert_common_name_check);
    assert(!strcmp(cfg->credentials.client_id, "unit") && !strcmp(cfg->credentials.username, "unit"));
    assert(!strcmp(cfg->credentials.authentication.password, "fixture"));
    assert(cfg->network.disable_auto_reconnect && cfg->session.keepalive == 60 && cfg->outbox.limit == 16384);
    subscribed = 0;
    return active = &clients[created++];
}
int esp_mqtt_client_register_event(test_client *c, int id, event_fn fn, void *arg)
{
    assert(c == active && id == MQTT_EVENT_ANY);
    *c = {fn, arg};
    return ESP_OK;
}
int esp_mqtt_client_start(test_client *c) { assert(c == active); return fail_start ? ESP_FAIL : ESP_OK; }
int esp_mqtt_client_stop(test_client *c) { assert(c == active); return fail_stop ? ESP_FAIL : ESP_OK; }
int esp_mqtt_client_destroy(test_client *c)
{
    assert(c == active);
    active = nullptr;
    ++destroyed;
    return ESP_OK;
}
int esp_mqtt_client_subscribe_single(test_client *c, const char *topic, int qos)
{
    assert(c == active && qos == 1 && subscribed < 2);
    assert(!strcmp(topic, subscribed ? "cubee/unit/resp" : "cubee/unit/cmd"));
    return ++subscribed;
}
int esp_mqtt_client_get_outbox_size(test_client *c) { assert(c == active); return occupied; }

static void event(int type, int mid = 0, const char *data = nullptr, int len = 0,
                  const char *topic = nullptr, int offset = 0, int total = 0, test_client *old = nullptr)
{
    test_client *c = old ? old : active;
    esp_mqtt_event_t e{c, mid, data, topic, len, topic ? int(strlen(topic)) : 0, offset, total};
    c->event(c->arg, nullptr, type, &e);
}

// 日志必须走无发件箱的直接发送，其他可靠消息仍由原路径处理。
int esp_mqtt_client_publish(test_client *c, const char *topic, const char *, int len, int qos, int retain)
{
    assert(c == active && !strcmp(topic, "cubee/unit/log") && len == 2 && !qos && !retain && !occupied);
    return 0;
}

// 允许同步注入极快的 PUBACK，验证 SDK 不会在持锁期间调用底层并漏掉票据。
int esp_mqtt_client_enqueue(test_client *c, const char *topic, const char *body, int length,
                            int qos, int retain, bool store)
{
    assert(c == active && !retain && store && length > 0);
    if (full) return -2;
    // 暂停主动上行，验证控制接单不等待该线程，断开也不会提前释放其句柄。
    if (pause_send && !strcmp(topic, "cubee/unit/event")) {
        paused = true;
        while (pause_send) std::this_thread::yield();
    }
    assert(!strncmp(topic, "cubee/unit/", 11));
    messages.emplace_back(std::string(topic) + ":" + std::string(body, length));
    if (!qos) return 0;
    int mid = ++next_mid;
    if (immediate) event(MQTT_EVENT_PUBLISHED, mid);
    return mid;
}

static cubee_status_t service()
{
    cubee_action_t action;
    auto result = cubee_session_service(session, false, &action);
    assert(action == CUBEE_IDLE);
    return result;
}

// 双订阅未齐也能先接单，执行必须等待 ready。测试把 Topic 只放在首片。
static void command(const char *id)
{
    std::string body = "{\"schemaVersion\":1,\"ts\":1,\"reqId\":\"" + std::string(id) +
                       "\",\"type\":\"test\",\"payload\":{}}";
    event(MQTT_EVENT_DATA, 0, body.data(), 9, "cubee/unit/cmd", 0, body.size());
    event(MQTT_EVENT_DATA, 0, body.data() + 9, body.size() - 9, nullptr, 9, body.size());
}

static void connected()
{
    event(MQTT_EVENT_CONNECTED);
    event(MQTT_EVENT_SUBSCRIBED, 2, "\1", 1);
    assert(!cubee_session_ready(session));
    event(MQTT_EVENT_SUBSCRIBED, 1, "\1", 1);
    assert(cubee_session_ready(session));
}

// 断开后必须先退出原客户端，按核心退避重连，不允许两个驱动并行。
static void reconnect()
{
    assert(!cubee_session_ready(session));
    assert(service() == CUBEE_OK && !active);
    now += 31000;
    assert(service() == CUBEE_OK && active);
    connected();
}

int main()
{
    cubee_session_config_t config{};
    config.device_id = "unit"; config.secret = "fixture"; config.host = "broker.invalid";
    config.clock_ms = [](void *) { return utc; };
    config.wake = [](void *) { ++wakes; };
    // 响应回调允许查询当前会话，完整复制语音响应后立即返回。
    config.on_response = [](void *, const cubee_message_t *m) {
        assert(cubee_session_ready(session) && received.empty());
        assert(!strcmp(m->type, "startVoiceSession") && !strcmp(m->req_id, "room"));
        received.assign(m->wire, m->size);
        return true;
    };
    config.published = [](void *, uint64_t gen, uint64_t ticket) {
        confirmed = ticket;
        last_generation = gen;
    };
    config.after_done = [](void *, const char *) {
        assert(messages.back().find("DONE") != std::string::npos);
        ++changed;
    };
    config.port = 1883;
    assert(cubee_session_create(&config, &session) == CUBEE_INVALID && !session);
    config.port = 8883;
    config.host = "mqtt://invalid";
    assert(cubee_session_create(&config, &session) == CUBEE_INVALID);
    config.host = "broker.invalid";
    assert(cubee_session_create(&config, &session) == CUBEE_OK);
    device = cubee_session_device(session);
    cubee_route_t route{};
    route.type = "test";
    route.validate = [](void *, const cubee_message_t *) { return CUBEE_DONE; };
    route.execute = [](void *, uint64_t, const cubee_message_t *) {
        assert(messages.back().find("ACCEPTED") != std::string::npos);
        ++executed;
        return CUBEE_DONE;
    };
    assert(cubee_device_register_command(device, &route) == CUBEE_OK);
    assert(cubee_device_wifi(device, CUBEE_WIFI_STARTED) == CUBEE_OK);
    assert(cubee_device_wifi(device, CUBEE_WIFI_ASSOCIATED) == CUBEE_OK);
    assert(cubee_device_wifi(device, CUBEE_WIFI_GOT_IP) == CUBEE_OK);
    assert(service() == CUBEE_OK && !active);
    utc = 1800000000000ULL;
    fail_start = true;
    assert(service() == CUBEE_SEND_FAILED && !active && destroyed == 1);
    fail_start = false;
    reconnect();
    test_client *old = active;
    const auto original = cubee_session_ready(session);
    event(MQTT_EVENT_DISCONNECTED);
    fail_stop = true;
    assert(service() == CUBEE_SEND_FAILED && active == old);
    fail_stop = false;
    assert(service() == CUBEE_OK && !active);
    now += 31000;
    assert(service() == CUBEE_OK && active);
    event(MQTT_EVENT_CONNECTED);
    event(MQTT_EVENT_SUBSCRIBED, 1, "\1", 1);
    event(MQTT_EVENT_SUBSCRIBED, 1, "\1", 1);
    event(MQTT_EVENT_SUBSCRIBED, 2, "\1", 1, nullptr, 0, 0, old);
    assert(!cubee_session_ready(session));
    // 模拟重连后收到分片的保留命令，即使后半片没有 retain 标记也不能触发动作。
    std::string old_control = R"({"schemaVersion":1,"reqId":"old","type":"test","ts":1})";
    esp_mqtt_event_t old_msg{active, 0, old_control.c_str(), "cubee/unit/cmd", 9, 14, 0,
                             int(old_control.size()), 1};
    active->event(active->arg, nullptr, MQTT_EVENT_DATA, &old_msg);
    event(MQTT_EVENT_DATA, 0, old_control.data() + 9, old_control.size() - 9, nullptr, 9, old_control.size());
    assert(messages.empty() && !cubee_device_pending(device));
    command("one");
    assert(messages.size() == 1 && messages[0].find("cubee/unit/cmd/ack:") == 0);
    assert(!executed && cubee_device_poll(device) == CUBEE_AGAIN);
    event(MQTT_EVENT_SUBSCRIBED, 2, "\1", 1);
    auto gen = cubee_session_ready(session);
    assert(gen > original && wakes && cubee_device_poll(device) == CUBEE_OK);
    assert(changed == 1 && executed == 1 && messages.size() == 2);
    // 语音建会响应可能超过一个 MQTT 接收缓冲区。首片、旧连接和保留消息都不能触发回调。
    std::string body = R"({"schemaVersion":1,"ts":1,"type":"startVoiceSession","reqId":"room","payload":{"token":")";
    body.append(1300, 'x');
    body += R"("}})";
    event(MQTT_EVENT_DATA, 0, body.data(), body.size(), "cubee/unit/resp", 0, body.size(), old);
    esp_mqtt_event_t retained{active, 0, body.data(), "cubee/unit/resp", int(body.size()), 15,
                              0, int(body.size()), 1};
    active->event(active->arg, nullptr, MQTT_EVENT_DATA, &retained);
    event(MQTT_EVENT_DATA, 0, body.data(), 1024, "cubee/unit/resp", 0, body.size());
    assert(received.empty());
    event(MQTT_EVENT_DATA, 0, body.data() + 1024, body.size() - 1024, nullptr, 1024, body.size());
    assert(received == body && messages.size() == 2);
    // 未确认的接单和终态按原顺序恢复，不重复动作或变化通知。
    event(MQTT_EVENT_DELETED, next_mid);
    reconnect();
    immediate = true;
    assert(cubee_device_poll(device) == CUBEE_OK && messages[2] == messages[0]);
    assert(cubee_device_poll(device) == CUBEE_OK && messages[3] == messages[1]);
    assert(executed == 1 && changed == 1 && !confirmed);
    assert(cubee_session_send(session, gen, CUBEE_CHANNEL_EVENT, "{}", 2, 1, 1) == CUBEE_STALE);
    gen = cubee_session_ready(session);
    assert(cubee_session_send(session, gen, CUBEE_CHANNEL_REQUEST, "{}", 2, 1, 1) == CUBEE_OK);
    assert(confirmed == 1 && last_generation == gen && messages.back() == "cubee/unit/req:{}");
    assert(cubee_session_send(session, gen, CUBEE_CHANNEL_EVENT, "{}", 2, 0, 0) == CUBEE_INVALID);
    assert(cubee_session_send(session, gen, CUBEE_CHANNEL_TELEMETRY, "{}", 2, 0, 0) == CUBEE_OK);
    assert(cubee_session_send(session, gen, CUBEE_CHANNEL_LOG, "{}", 2, 1, 0) == CUBEE_INVALID);
    assert(cubee_session_send(session, gen, CUBEE_CHANNEL_LOG, "{}", 2, 0, 0) == CUBEE_OK);
    occupied = 13000;
    assert(cubee_session_send(session, gen, CUBEE_CHANNEL_LOG, "{}", 2, 0, 0) == CUBEE_FULL);
    assert(cubee_session_send(session, gen, CUBEE_CHANNEL_EVENT, "{}", 2, 1, 2) == CUBEE_FULL);
    full = true;
    command("two");
    assert(cubee_device_poll(device) == CUBEE_AGAIN && executed == 1);
    full = false;
    command("two");
    assert(cubee_device_poll(device) == CUBEE_OK && executed == 2 && changed == 2);
    occupied = 0;
    immediate = false;
    for (int i = 1; i <= 8; ++i)
        assert(cubee_session_send(session, gen, CUBEE_CHANNEL_EVENT, "{}", 2, 1, i) == CUBEE_OK);
    assert(cubee_session_send(session, gen, CUBEE_CHANNEL_EVENT, "{}", 2, 1, 9) == CUBEE_FULL);
    assert(cubee_session_send(session, gen, CUBEE_CHANNEL_EVENT, "{}", 2, 1, 8) == CUBEE_INVALID);
    event(MQTT_EVENT_PUBLISHED, next_mid);
    assert(confirmed == 8);
    assert(cubee_session_send(session, gen, CUBEE_CHANNEL_EVENT, "{}", 2, 1, 9) == CUBEE_OK);
    event(MQTT_EVENT_DISCONNECTED);
    assert(service() == CUBEE_OK);
    now += 31000;
    assert(service() == CUBEE_OK && active);
    event(MQTT_EVENT_CONNECTED);
    event(MQTT_EVENT_SUBSCRIBED, 1, "\x80", 1);
    assert(service()==CUBEE_REJECTED && !active);
    assert(!cubee_session_ready(session));
    reconnect();
    gen = cubee_session_ready(session);
    pause_send = true;
    std::thread sender([gen] {
        assert(cubee_session_send(session, gen, CUBEE_CHANNEL_EVENT, "{}", 2, 1, 42) == CUBEE_STALE);
    });
    while (!paused) std::this_thread::yield();
    assert(cubee_session_send(session, gen, CUBEE_CHANNEL_EVENT, "{}", 2, 1, 43) == CUBEE_FULL);
    command("three");
    assert(cubee_device_poll(device) == CUBEE_OK && executed == 3);
    event(MQTT_EVENT_DISCONNECTED);
    assert(service() == CUBEE_AGAIN && active);
    pause_send = false;
    sender.join();
    reconnect();
    immediate = true;
    assert(cubee_device_poll(device) == CUBEE_OK && cubee_device_poll(device) == CUBEE_OK);
    assert(executed == 3 && changed == 3);
    // 还存在未获确认的终态时销毁必须返回 FULL；再次服务后只还原回执。
    immediate = false;
    command("four");
    assert(cubee_device_poll(device) == CUBEE_OK);
    assert(cubee_session_destroy(session) == CUBEE_FULL && !active);
    reconnect();
    immediate = true;
    assert(cubee_device_poll(device) == CUBEE_OK && cubee_device_poll(device) == CUBEE_OK);
    assert(executed == 4 && changed == 4);
    assert(!cubee_device_pending(device));
    // 服务暂不可用走退避，凭据拒绝交回业务层。
    Error err{MQTT_ERROR_TYPE_CONNECTION_REFUSED, MQTT_CONNECTION_REFUSE_SERVER_UNAVAILABLE};
    esp_mqtt_event_t rejected{};
    rejected.client = active;
    rejected.error_handle = &err;
    active->event(active->arg, nullptr, MQTT_EVENT_ERROR, &rejected);
    reconnect();
    rejected.client = active;
    err.connect_return_code = 5;
    active->event(active->arg, nullptr, MQTT_EVENT_ERROR, &rejected);
    assert(service() == CUBEE_REJECTED && !active);
    assert(cubee_session_destroy(session) == CUBEE_OK && created == destroyed);
    puts("PASS: session TLS, generation, fragments, fast ACK, reserved capacity and reconnect replay");
}
