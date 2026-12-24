// SPDX-License-Identifier: Apache-2.0
#include "cubee_session.h"
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include "esp_crt_bundle.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "mqtt_client.h"

namespace {
// 普通命令每个缓存槽最多有接单和终态两个票据。主动上报不能挤占这些槽位。
constexpr size_t core_slots = CUBEE_RECORDS * 2;
constexpr size_t slots = core_slots + 8;
constexpr int outbox_limit = 16 * 1024;
using Guard = std::lock_guard<std::mutex>;

struct Binding {
    uint64_t ticket;
    int mid;
    bool core;
};
}

// 每次连接创建独立 ESP-MQTT 客户端。网络任务负责创建和销毁，销毁旧任务后才
// 复用事件上下文。锁只保护客户端借用和传输票据，调用 ESP-MQTT 和产品代码前释放。
struct cubee_session {
    cubee_session_config_t config{};
    cubee_device_t *device = nullptr;
    std::mutex lock;
    esp_mqtt_client_handle_t client = nullptr;
    uint64_t generation = 0;
    bool rejected = false; // CoreS3：永久拒绝交给产品处理，避免反复鉴权。
    bool closing = false;
    bool started = false;
    bool upstream = false;
    unsigned users = 0;
    Binding bindings[slots]{};
    int early[slots]{};
    char cmd[160]{}, resp[160]{};
};

namespace {
// 端点只接收主机名或 IPv4。调用方必须明确提供加密端口，不接受 URI 或内嵌身份。
bool valid_host(const char *host)
{
    if (!host || !*host || std::strlen(host) > 253) return false;
    for (const char *c = host; *c; ++c) {
        if (!((*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'z') ||
              (*c >= 'A' && *c <= 'Z') || *c == '-' || *c == '.')) return false;
    }
    return true;
}

// 不持有适配器锁通知票据拥有者。核心和产品允许使用数值相同的票据。
void confirm(cubee_session_t &s, uint64_t gen, const Binding &b)
{
    if (b.core) cubee_device_puback(s.device, b.ticket);
    else s.config.published(s.config.ctx, gen, b.ticket);
    s.config.wake(s.config.ctx);
}

void disconnected(cubee_session_t &s, uint64_t gen, bool rejected = false);

// 发送线程在调用 enqueue 前预留票据，返回后才知道 packet ID。ESP-MQTT 的事件
// 回调可能已持有内部锁，不能在另一线程持有本地锁跨过 enqueue。只临时接收本轮
// 未登记的快速确认，最后一个发送者返回时清空，避免串到将来复用的 ID。
void published(cubee_session_t &s, uint64_t gen, int mid)
{
    Binding done{};
    bool overflow = false;
    {
        Guard guard(s.lock);
        if (mid <= 0 || s.closing || s.generation != gen) return;
        for (auto &b : s.bindings) {
            if (b.mid == mid) {
                done = b;
                b = {};
                break;
            }
        }
        if (!done.ticket && s.users) {
            int *empty = nullptr;
            for (int &id : s.early) {
                if (id == mid) return;
                if (!id) empty = &id;
            }
            if (empty) *empty = mid;
            else overflow = true;
        }
    }
    // 无法可靠区分早到确认时回收发件箱，由核心补发，不能静默遗失票据。
    if (overflow) disconnected(s, gen);
    if (done.ticket) confirm(s, gen, done);
}

// 先校验代次和容量再借用客户端。关闭流程等最后一位借用者退出再回收。
// MQTT 回调内的 ACCEPTED 直接入队，绝不等待工作任务或 PUBACK。
cubee_status_t enqueue(cubee_session_t &s, uint64_t gen, const char *topic, const char *json,
                       size_t length, int qos, uint64_t ticket, bool core, bool diagnostic = false)
{
    esp_mqtt_client_handle_t client;
    Binding *slot = nullptr;
    {
        Guard guard(s.lock);
        if (!gen || s.generation != gen || !s.client || s.closing) return CUBEE_STALE;
        // 主动上报只能有一个发送者核对字节额度，避免并发穿透预留空间。
        // 传输回调仍可直接接单，绝不能等待产品上报线程释放资源。
        if (!core && s.upstream) return CUBEE_FULL;
        if (ticket) {
            for (size_t i = core ? 0 : core_slots; i < (core ? core_slots : slots); ++i) {
                auto &b = s.bindings[i];
                if (b.ticket == ticket) return CUBEE_INVALID;
                if (!b.ticket && !slot) slot = &b;
            }
            if (!slot) return CUBEE_FULL;
            *slot = {ticket, 0, core};
        }
        if (!core) s.upstream = true;
        client = s.client;
        ++s.users;
    }
    // 限制普通上行占用，为回执留出空间。ESP-MQTT 在自己的锁内负责复制数据。
    int mid = -2;
    const int occupied = core ? 0 : esp_mqtt_client_get_outbox_size(client);
    // 离线日志由 SDK 的专用分区保管，不能在 ESP-MQTT 发件箱再留一份跨连接副本。
    if (diagnostic) {
        if (occupied == 0) mid = esp_mqtt_client_publish(client, topic, json, int(length), 0, 0);
    } else if (core || (occupied >= 0 && occupied <= outbox_limit - 4096 - int(length) - 160))
        mid = esp_mqtt_client_enqueue(client, topic, json, int(length), qos, 0, true);
    const bool accepted = qos == 1 ? mid > 0 : mid == 0;
    bool stale;
    Binding done{};
    {
        Guard guard(s.lock);
        // ESP-MQTT 调用期间可能已掉线。此时不得把旧 outbox 的结果交给新会话。
        stale = s.closing;
        if (slot) {
            if (accepted && !stale) {
                slot->mid = mid;
                for (int &id : s.early) {
                    if (id == mid) { done = *slot; *slot = {}; id = 0; break; }
                }
            } else *slot = {};
        }
        if (!core) s.upstream = false;
        if (!--s.users) std::memset(s.early, 0, sizeof s.early);
    }
    if (done.ticket) confirm(s, gen, done);
    if (stale) return CUBEE_STALE;
    return accepted ? CUBEE_OK : (mid == -2 ? CUBEE_FULL : CUBEE_SEND_FAILED);
}

// 事件上下文仅在对应客户端存活期使用，断线时先关入口，销毁由网络任务完成。
void disconnected(cubee_session_t &s, uint64_t gen, bool rejected)
{
    {
        Guard guard(s.lock);
        if (s.generation != gen || s.closing) return;
        s.rejected = rejected;
        s.closing = true;
    }
    cubee_device_disconnected(s.device, gen);
    s.config.wake(s.config.ctx);
}

// 单条订阅对应一个授权字节。组包、拒绝、执行和重放沿用协议核心，不额外排队。
void event_handler(void *ctx, esp_event_base_t, int32_t id, void *data)
{
    auto &s = *static_cast<cubee_session_t *>(ctx);
    auto *e = static_cast<esp_mqtt_event_t *>(data);
    uint64_t gen;
    {
        Guard guard(s.lock);
        if (!e || !s.client || e->client != s.client || s.closing) return;
        gen = s.generation;
    }
    switch (id) {
    case MQTT_EVENT_CONNECTED: {
        int cmd = esp_mqtt_client_subscribe_single(e->client, s.cmd, 1);
        int resp = esp_mqtt_client_subscribe_single(e->client, s.resp, 1);
        if (cubee_device_connected(s.device, gen, cmd, resp) != CUBEE_OK) disconnected(s, gen);
        break;
    }
    case MQTT_EVENT_SUBSCRIBED: {
        int grant = e->data_len == 1 && e->data ? static_cast<unsigned char>(e->data[0]) : -1;
        if (grant != 1 || cubee_device_suback(s.device, gen, e->msg_id, grant) == CUBEE_REJECTED)
            disconnected(s, gen, true);
        break;
    }
    case MQTT_EVENT_ERROR:
        if (e->error_handle && e->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED)
            disconnected(s, gen, e->error_handle->connect_return_code != MQTT_CONNECTION_REFUSE_SERVER_UNAVAILABLE);
        break;
    case MQTT_EVENT_DATA: {
        // CoreS3：保留消息不能触发旧控制、升级或语音连接，清除尚未完成的半包。
        if (e->retain) {
            const cubee_fragment_t invalid{};
            cubee_device_receive(s.device, gen, &invalid);
            break;
        }
        const cubee_fragment_t frame{e->topic, e->topic_len, e->data, e->data_len,
                                     e->current_data_offset, e->total_data_len};
        cubee_device_receive(s.device, gen, &frame);
        break;
    }
    case MQTT_EVENT_PUBLISHED:
        published(s, gen, e->msg_id);
        break;
    case MQTT_EVENT_DELETED:
    case MQTT_EVENT_DISCONNECTED:
        // 过期消息不等于送达。回收旧发件箱后由核心按原顺序补未确认回执。
        disconnected(s, gen);
        break;
    default:
        break;
    }
}

// 不在事件任务调用 stop，不在仍有发送者时销毁。stop 失败保留对象供下一轮重试。
cubee_status_t retire(cubee_session_t &s)
{
    esp_mqtt_client_handle_t client;
    {
        Guard guard(s.lock);
        s.closing = true;
        if (s.users) return CUBEE_AGAIN;
        client = s.client;
    }
    if (!client) return CUBEE_OK;
    if (s.started && esp_mqtt_client_stop(client) != ESP_OK) return CUBEE_SEND_FAILED;
    s.started = false;
    if (esp_mqtt_client_destroy(client) != ESP_OK) return CUBEE_SEND_FAILED;
    {
        Guard guard(s.lock);
        s.client = nullptr;
        std::memset(s.bindings, 0, sizeof s.bindings);
    }
    cubee_device_disconnected(s.device, s.generation);
    cubee_device_outbox_lost(s.device);
    return CUBEE_OK;
}

// 不使用 URI 或明文传输。ESP-MQTT 自动重连关闭，重试与双订阅时限由核心负责。
cubee_status_t start(cubee_session_t &s, uint64_t gen)
{
    esp_mqtt_client_config_t mqtt{};
    mqtt.broker.address.hostname = s.config.host;
    mqtt.broker.address.port = s.config.port;
    mqtt.broker.address.transport = MQTT_TRANSPORT_OVER_SSL;
    mqtt.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
    mqtt.broker.verification.skip_cert_common_name_check = false;
    mqtt.credentials.client_id = s.config.device_id;
    mqtt.credentials.username = s.config.device_id;
    mqtt.credentials.authentication.password = s.config.secret;
    mqtt.network.disable_auto_reconnect = true;
    mqtt.session.keepalive = 60;
    mqtt.outbox.limit = outbox_limit;
    mqtt.task.stack_size = 8192;
    auto *client = esp_mqtt_client_init(&mqtt);
    if (!client) {
        cubee_device_disconnected(s.device, gen);
        return CUBEE_NO_MEMORY;
    }
    {
        Guard guard(s.lock);
        s.client = client;
        s.generation = gen;
        s.closing = false;
    }
    if (esp_mqtt_client_register_event(client, MQTT_EVENT_ANY, event_handler, &s) != ESP_OK ||
        esp_mqtt_client_start(client) != ESP_OK) {
        disconnected(s, gen);
        retire(s);
        return CUBEE_SEND_FAILED;
    }
    s.started = true;
    return CUBEE_OK;
}
} // namespace

// 桥接产品原有的时钟和回调上下文。普通命令的票据不经过产品上行回调。
cubee_status_t cubee_session_create(const cubee_session_config_t *cfg, cubee_session_t **out)
{
    if (!out) return CUBEE_INVALID;
    *out = nullptr;
    if (!cfg || !cfg->clock_ms || !cfg->wake || !valid_host(cfg->host) ||
        !cfg->port || cfg->port == 1883 || !cfg->secret || !*cfg->secret ||
        std::strlen(cfg->secret) > 256 || !std::strncmp(cfg->secret, "REPLACE_WITH_", 13))
        return CUBEE_INVALID;
    auto *s = new (std::nothrow) cubee_session_t;
    if (!s) return CUBEE_NO_MEMORY;
    s->config = *cfg;
    cubee_config_t core{};
    core.ctx = s;
    core.device_id = cfg->device_id;
    core.enqueue = [](void *p, uint64_t gen, const char *topic, const char *json, size_t n, uint64_t t) {
        return enqueue(*static_cast<cubee_session_t *>(p), gen, topic, json, n, 1, t, true) == CUBEE_OK;
    };
    core.clock_ms = [](void *p) {
        auto &c = static_cast<cubee_session_t *>(p)->config;
        return c.clock_ms(c.ctx);
    };
    core.wake = [](void *p) {
        auto &c = static_cast<cubee_session_t *>(p)->config;
        c.wake(c.ctx);
    };
    if (cfg->after_done) core.after_done = [](void *p, const char *id) {
        auto &c = static_cast<cubee_session_t *>(p)->config;
        c.after_done(c.ctx, id);
    };
    if (cfg->on_response) core.on_response = [](void *p, const cubee_message_t *m) {
        auto &c = static_cast<cubee_session_t *>(p)->config;
        return c.on_response(c.ctx, m);
    };
    auto result = cubee_device_create(&core, &s->device);
    if (result != CUBEE_OK) { delete s; return result; }
    // 核心已校验设备标识上限 128 字节，不使用调用方提供的任意 Topic。
    std::snprintf(s->cmd, sizeof s->cmd, "cubee/%s/cmd", cfg->device_id);
    std::snprintf(s->resp, sizeof s->resp, "cubee/%s/resp", cfg->device_id);
    *out = s;
    return CUBEE_OK;
}

cubee_device_t *cubee_session_device(cubee_session_t *s) { return s ? s->device : nullptr; }

// 连接和无线恢复沿用一套退避。回收未完成时不能领取下一个重连代次。
cubee_status_t cubee_session_service(cubee_session_t *s, bool inhibit, cubee_action_t *wifi)
{
    if (!s || !wifi) return CUBEE_INVALID;
    *wifi = CUBEE_IDLE;
    bool closing;
    {
        Guard guard(s->lock);
        closing = s->closing;
    }
    if (closing) {
        auto status = retire(*s);
        if (status != CUBEE_OK) return status;
        Guard guard(s->lock);
        if (s->rejected) {
            s->rejected = false;
            return CUBEE_REJECTED;
        }
    }
    // 已有客户端时无需每轮读取产品时钟，只有建立新连接必须先有可信 UTC。
    const bool trusted = !s->client && s->config.clock_ms(s->config.ctx) >= 1700000000000ULL;
    if (trusted) {
        const auto first = cubee_device_begin(s->device);
        if (first) return start(*s, first);
    }
    const auto d = cubee_device_recover(s->device, esp_timer_get_time() / 1000, esp_random(), inhibit);
    if (d.action == CUBEE_DISCONNECT_MQTT) return retire(*s);
    if (d.action == CUBEE_RECONNECT_MQTT) {
        if (!trusted || s->client) {
            cubee_device_disconnected(s->device, d.session);
            return CUBEE_AGAIN;
        }
        return start(*s, d.session);
    }
    *wifi = d.action;
    return CUBEE_OK;
}

// 与关闭入口互斥，业务发送还会再次核对代次。核心回调只在释放内部锁后执行。
uint64_t cubee_session_ready(cubee_session_t *s)
{
    if (!s) return 0;
    Guard guard(s->lock);
    return s->client && !s->closing && cubee_device_ready(s->device) ? s->generation : 0;
}

cubee_status_t cubee_session_send(cubee_session_t *s, uint64_t gen, cubee_channel_t channel,
                                 const char *json, size_t length, int qos, uint64_t ticket)
{
    static const char *const paths[] = {"req", "telemetry", "event", "cmd/ack", "log"};
    if (!s || !json || !length || length > CUBEE_MESSAGE_BYTES || std::memchr(json, 0, length) ||
        unsigned(channel) >= sizeof(paths) / sizeof(*paths) || (qos != 0 && qos != 1) ||
        (channel == CUBEE_CHANNEL_LOG ? (qos != 0 || length > 2048) :
         (qos == 0 && channel != CUBEE_CHANNEL_TELEMETRY)) ||
        (ticket && (!qos || !s->config.published))) return CUBEE_INVALID;
    if (!gen || gen != cubee_session_ready(s)) return CUBEE_STALE;
    char topic[160];
    std::snprintf(topic, sizeof topic, "cubee/%s/%s", s->config.device_id, paths[channel]);
    return enqueue(*s, gen, topic, json, length, qos, ticket, false, channel == CUBEE_CHANNEL_LOG);
}

// 销毁期间先停止输入。仍有异步任务或未确认回执时保留核心和当前回调上下文。
cubee_status_t cubee_session_destroy(cubee_session_t *s)
{
    if (!s) return CUBEE_INVALID;
    auto result = retire(*s);
    if (result != CUBEE_OK) return result;
    result = cubee_device_destroy(s->device);
    if (result == CUBEE_OK) delete s;
    return result;
}
