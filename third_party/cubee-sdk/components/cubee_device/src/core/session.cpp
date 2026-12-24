// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"

using cubee::Guard;

// 仅更新快照；网络驱动操作由产品线程执行。丢失 IP 时丢弃半包，
// 但不能丢弃已接单动作，否则重新投递可能重复触发硬件。
cubee_status_t cubee_device_wifi(cubee_device_t *d, cubee_wifi_event_t event)
{
    if (!d) return CUBEE_INVALID;
    Guard lock(d->mutex);
    auto &link = d->link;
    auto &s = link.signals;
    switch (event) {
    case CUBEE_WIFI_STARTED:
        link.finish_wifi_recovery(true);
        break;
    case CUBEE_WIFI_ASSOCIATED:
        return link.associated() ? CUBEE_OK : CUBEE_STALE;
    case CUBEE_WIFI_GOT_IP:
        return link.got_ip() ? CUBEE_OK : CUBEE_STALE;
    case CUBEE_WIFI_STOPPED:
        link.finish_wifi_recovery(false);
        [[fallthrough]];
    case CUBEE_WIFI_DOWN:
        s.wifi_associated = false;
        ++s.wifi_failures;
        [[fallthrough]];
    case CUBEE_WIFI_LOST_IP:
        link.lost_ip();
        // 等待 CONNACK 的旧尝试同样要关闭，否则会一直占用客户端。
        link.disconnect_requested = d->attached;
        d->rx = {};
        break;
    default:
        return CUBEE_INVALID;
    }
    return CUBEE_OK;
}

// 首次连接不要求 mqtt_waiting，失败后只允许恢复线程领取重连。
uint64_t cubee_device_begin(cubee_device_t *d)
{
    if (!d) return 0;
    Guard lock(d->mutex);
    if (d->session || !d->link.signals.ip_ready) return 0;
    d->link.attach_mqtt();
    d->attached = true;
    return ++d->session;
}

// 两个订阅必须属于同一次连接，不接受失败或相同的 packet ID。
cubee_status_t cubee_device_connected(cubee_device_t *d, uint64_t session, int cmd, int resp)
{
    if (!d) return CUBEE_INVALID;
    Guard lock(d->mutex);
    auto &link = d->link;
    if (!d->attached || session != d->session || link.transport_connected ||
        !link.mqtt_connected()) return CUBEE_STALE;
    link.subscriptions_requested(cmd, resp);
    return link.signals.mqtt_subscriptions_failed ? CUBEE_REJECTED : CUBEE_OK;
}

// 第二个有效确认开启业务窗口。重复的 SUBACK 不能重复唤醒任务。
cubee_status_t cubee_device_suback(cubee_device_t *d, uint64_t session, int mid, int qos)
{
    if (!d) return CUBEE_INVALID;
    {
        Guard lock(d->mutex);
        if (!d->live(session)) return CUBEE_STALE;
        auto &link = d->link;
        if (!link.subscription_acknowledged(mid, qos))
            return link.signals.mqtt_subscriptions_failed ? CUBEE_REJECTED : CUBEE_AGAIN;
    }
    if (d->config.wake) d->config.wake(d->config.ctx);
    return CUBEE_OK;
}

// 给业务层查询当前订阅状态，不用单独的布尔变量推测连接状态。
bool cubee_device_ready(cubee_device_t *d)
{
    if (!d) return false;
    Guard lock(d->mutex);
    return d->link.signals.mqtt_ready;
}

// 掉线后同一代次只计一次失败。现有 outbox 的所有权仍然归 MQTT 客户端。
cubee_status_t cubee_device_disconnected(cubee_device_t *d, uint64_t session)
{
    if (!d) return CUBEE_INVALID;
    Guard lock(d->mutex);
    if (!d->attached || session != d->session) return CUBEE_STALE;
    d->attached = false;
    d->disconnect_retry = 0;
    d->rx = {};
    d->link.mqtt_disconnected();
    return CUBEE_OK;
}

// 领取动作时在同一锁内检查网络代次，适配器在锁外调用驱动。
// MQTT 故障只重建会话，不主动打断仍在推进的关联或 DHCP。
cubee_decision_t cubee_device_recover(cubee_device_t *d, uint64_t now, uint32_t random,
                                      bool inhibit_wifi_reset)
{
    if (!d) return {};
    Guard lock(d->mutex);
    auto &link = d->link;
    auto &s = link.signals;
    s.ota_busy = inhibit_wifi_reset;
    // 断开动作本身也可能同步失败，等待原事件或两秒后再尝试。
    if (link.disconnect_requested) {
        if (now < d->disconnect_retry) return {};
        d->disconnect_retry = now + 2000;
        return {CUBEE_DISCONNECT_MQTT, d->session};
    }
    using cubee::Action;
    const auto decision = d->recovery.poll(s, now, random);
    switch (decision.action) {
    case Action::ConnectWifi:
        return {CUBEE_CONNECT_WIFI, 0};
    case Action::ReconnectMqtt:
        if (d->attached || !link.begin_reconnect(link.wifi_generation)) return {};
        d->attached = true;
        return {CUBEE_RECONNECT_MQTT, ++d->session};
    case Action::DisconnectMqtt:
        link.disconnect_requested = true;
        d->disconnect_retry = now + 2000;
        return {CUBEE_DISCONNECT_MQTT, d->session};
    case Action::RestartWifi:
    case Action::RebuildWifi: {
        const bool rebuild = decision.action == Action::RebuildWifi;
        if (!link.begin_wifi_recovery(rebuild)) return {};
        return {rebuild ? CUBEE_REBUILD_WIFI : CUBEE_RESTART_WIFI, 0};
    }
    default:
        return {};
    }
}
