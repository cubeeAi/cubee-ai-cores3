// SPDX-License-Identifier: Apache-2.0
// 从 deskpetv1 4d4ee5e 提取，改用组件内部命名空间，保留恢复与代次校验。
#include "network_recovery.h"

#include <algorithm>

namespace cubee {
namespace {
uint64_t elapsed(uint64_t now, uint64_t since)
{
    return now >= since ? now - since : 0;
}
uint32_t increment(uint32_t value)
{
    return std::min(value, uint32_t{30}) + 1;
}
}

void ConnectionState::reset_mqtt_readiness()
{
    signals.mqtt_ready = false;
    signals.mqtt_subscriptions_failed = false;
    subscription_ids = {{-1, -1}};
    subscription_ack_mask = 0;
}

void ConnectionState::subscriptions_requested(int command_id, int response_id)
{
    reset_mqtt_readiness();
    if (!signals.mqtt_connected || !signals.ip_ready) return;
    subscription_ids = {{command_id, response_id}};
    signals.mqtt_subscriptions_failed = command_id <= 0 || response_id <= 0 || command_id == response_id;
}

bool ConnectionState::subscription_acknowledged(int message_id, int granted_qos)
{
    if (!signals.enabled || !signals.ip_ready || !signals.mqtt_connected ||
        mqtt_generation != wifi_generation || disconnect_requested || signals.mqtt_subscriptions_failed) return false;
    for (size_t index = 0; index < subscription_ids.size(); ++index) {
        if (subscription_ids[index] <= 0 || subscription_ids[index] != message_id) continue;
        if (granted_qos < 0 || granted_qos > 1) {
            signals.mqtt_subscriptions_failed = true;
            signals.mqtt_ready = false;
            return false;
        }
        subscription_ack_mask |= static_cast<uint8_t>(1U << index);
        const bool was_ready = signals.mqtt_ready;
        signals.mqtt_ready = subscription_ack_mask == 3;
        return signals.mqtt_ready && !was_ready;
    }
    return false; // 旧订阅确认不能开启新会话。
}

// 只撤销本次恢复拥有的状态；不能覆盖动作前已经到达的有效 IP 或暂停请求。
bool ConnectionState::begin_wifi_recovery(bool rebuild)
{
    if (!signals.enabled || signals.ip_ready) return false;
    wifi_recovering = true;
    ++wifi_generation;
    if (rebuild) ++signals.wifi_rebuild_attempts;
    else ++signals.wifi_restart_attempts;
    signals.wifi_started = false;
    signals.wifi_associated = false;
    signals.mqtt_connected = false;
    reset_mqtt_readiness();
    disconnect_requested = transport_connected;
    return true;
}

// 仅在 START 后的事件栅栏完成后恢复接收事件；失败保留门控供下轮修复。
void ConnectionState::finish_wifi_recovery(bool started)
{
    wifi_recovering = !started;
    signals.wifi_started = started;
}

// 只有当前、已启动的站点可以推进到 DHCP；重复事件不延长进展窗口。
bool ConnectionState::associated()
{
    if (!signals.enabled || !signals.wifi_started || wifi_recovering || signals.wifi_associated) return false;
    signals.wifi_associated = true;
    ++signals.wifi_associations;
    return true;
}

void ConnectionState::lost_ip()
{
    reset_mqtt_readiness();
    if (signals.ip_ready) ++wifi_generation;
    signals.ip_ready = false;
    signals.mqtt_connected = false;
    disconnect_requested = transport_connected;
}

// 只有本轮关联完成且恢复门控已经解除，GOT_IP 才能启用上层网络服务。
bool ConnectionState::got_ip()
{
    if (!signals.enabled || !signals.wifi_started || !signals.wifi_associated || wifi_recovering) return false;
    signals.ip_ready = true;
    return true;
}

void ConnectionState::attach_mqtt()
{
    reset_mqtt_readiness();
    signals.mqtt_enabled = true;
    mqtt_generation = wifi_generation;
}

bool ConnectionState::mqtt_connected()
{
    reset_mqtt_readiness();
    transport_connected = true;
    const bool accepted = signals.enabled && signals.ip_ready &&
        mqtt_generation == wifi_generation && !disconnect_requested;
    signals.mqtt_connected = accepted;
    signals.mqtt_waiting = false;
    // 拒绝过时代次时保留当前传输故障。
    if (accepted) {
        signals.transport_failed = false;
        ++signals.mqtt_connections;
    }
    disconnect_requested = disconnect_requested || !accepted;
    return accepted;
}

void ConnectionState::mqtt_disconnected()
{
    reset_mqtt_readiness();
    transport_connected = false;
    disconnect_requested = false;
    signals.mqtt_connected = false;
    signals.mqtt_waiting = true;
    ++signals.mqtt_failures;
}

// 在同一临界区内核对网络代次和 SDK 等待态，拒绝晚到的旧重连决策。
bool ConnectionState::begin_reconnect(uint32_t expected_wifi_generation)
{
    if (!signals.enabled || !signals.ip_ready || !signals.mqtt_enabled || !signals.mqtt_waiting ||
        transport_connected || disconnect_requested || wifi_generation != expected_wifi_generation) return false;
    reset_mqtt_readiness();
    signals.mqtt_waiting = false;
    mqtt_generation = wifi_generation;
    return true;
}

uint64_t Recovery::delay(uint32_t failures, uint32_t random)
{
    const uint32_t exponent = std::min(failures ? failures - 1 : 0, uint32_t{4});
    const uint32_t window = std::min(uint32_t{2000} << exponent, uint32_t{30000});
    return window / 2 + random % (window / 2 + 1);
}

bool Recovery::can_restart(uint64_t now) const
{
    if (restart_count_ && elapsed(now, restarts_[(restart_cursor_ + 2) % 3]) < 120000) {
        return false;
    }
    size_t recent = 0;
    for (size_t i = 0; i < restart_count_; ++i) {
        if (elapsed(now, restarts_[i]) < 600000) ++recent;
    }
    return recent < restarts_.size();
}

void Recovery::record_restart(uint64_t now)
{
    restarts_[restart_cursor_] = now;
    restart_cursor_ = (restart_cursor_ + 1) % restarts_.size();
    restart_count_ = std::min(restart_count_ + 1, restarts_.size());
}

void Recovery::failed(Action action, uint64_t now, uint32_t random)
{
    if (action == Action::ConnectWifi) {
        wifi_inflight_ = false;
        wifi_retries_ = increment(wifi_retries_);
        next_wifi_ = now + delay(wifi_retries_, random);
    } else if (action == Action::ReconnectMqtt) {
        mqtt_inflight_ = false;
        mqtt_retries_ = increment(mqtt_retries_);
        next_mqtt_ = now + delay(mqtt_retries_, random);
    } else if (action == Action::DisconnectMqtt) {
        session_disconnect_pending_ = false;
        next_session_disconnect_ = now + 2000;
    }
}

uint64_t Recovery::wifi_offline_ms(uint64_t now) const
{
    return active_ && !had_ip_ ? elapsed(now, wifi_since_) : 0;
}

uint64_t Recovery::mqtt_offline_ms(uint64_t now) const
{
    return mqtt_tracking_ && !mqtt_was_connected_ ? elapsed(now, mqtt_since_) : 0;
}

// 使用单调时间选择至多一个动作；策略不执行 I/O，次数预算跨暂停保留。
Decision Recovery::poll(const Signals &s, uint64_t now, uint32_t random)
{
    if (!s.enabled) {
        active_ = false;
        mqtt_tracking_ = false;
        session_active_ = false;
        stable_ = false;
        return {};
    }
    if (!active_) {
        active_ = true;
        had_ip_ = s.ip_ready;
        wifi_since_ = now;
        next_wifi_ = now;
        wifi_inflight_ = false;
        mqtt_inflight_ = false;
        mqtt_tracking_ = false;
        session_active_ = false;
        wifi_events_ = s.wifi_failures;
        mqtt_events_ = s.mqtt_failures;
        restart_baseline_ = s.wifi_restart_attempts;
        association_events_ = s.wifi_associations;
        association_since_ = now;
        wifi_retries_ = mqtt_retries_ = 0;
    }
    if (s.ip_ready != had_ip_) {
        had_ip_ = s.ip_ready;
        wifi_inflight_ = false;
        if (!had_ip_) {
            wifi_since_ = now;
            restart_baseline_ = s.wifi_restart_attempts;
        }
        next_wifi_ = now;
        next_mqtt_ = now;
        if (had_ip_ && mqtt_tracking_) mqtt_since_ = now;
        mqtt_inflight_ = false;
    }
    if (s.wifi_failures != wifi_events_) {
        wifi_events_ = s.wifi_failures;
        failed(Action::ConnectWifi, now, random);
    }
    if (s.mqtt_failures != mqtt_events_) {
        mqtt_events_ = s.mqtt_failures;
        failed(Action::ReconnectMqtt, now, random);
    }

    if (!s.mqtt_enabled) {
        mqtt_tracking_ = false;
    } else if (!mqtt_tracking_) {
        mqtt_tracking_ = true;
        mqtt_was_connected_ = s.mqtt_ready && s.ip_ready;
        mqtt_since_ = now;
        // 首次调用可能已经发生连接失败，不能覆盖刚算好的退避时间。
        if (s.mqtt_waiting && s.mqtt_failures && !mqtt_retries_)
            failed(Action::ReconnectMqtt, now, random);
        else if (!mqtt_retries_)
            next_mqtt_ = now;
    } else if ((s.mqtt_ready && s.ip_ready) != mqtt_was_connected_) {
        mqtt_was_connected_ = s.mqtt_ready && s.ip_ready;
        if (!mqtt_was_connected_) mqtt_since_ = now;
        mqtt_inflight_ = false;
    }

    const bool online = s.ip_ready && s.mqtt_enabled && s.mqtt_ready;
    if (!online) stable_ = false;
    else if (!stable_) { stable_ = true; stable_since_ = now; }
    else if (elapsed(now, stable_since_) >= 120000) {
        wifi_retries_ = mqtt_retries_ = 0;
    }

    if (s.wifi_associations != association_events_) {
        association_events_ = s.wifi_associations;
        association_since_ = now;
    }
    // 刚关联成功属于真实进展，给 DHCP 60 秒，不能用旧的无 IP 期限打断它。
    const bool dhcp_grace = s.wifi_associated && elapsed(now, association_since_) < 60000;
    const bool no_ip = !s.ip_ready && elapsed(now, wifi_since_) >= 60000;
    // 深度重建优先于同轮普通重启；失败动作也消耗预算，防止反复卸载驱动。
    if (no_ip && !dhcp_grace && !s.ota_busy &&
        elapsed(now, wifi_since_) >= 180000 && s.wifi_restart_attempts != restart_baseline_ &&
        (!rebuilt_ || elapsed(now, last_rebuild_) >= 600000) && can_restart(now)) {
        rebuilt_ = true;
        last_rebuild_ = now;
        record_restart(now);
        wifi_inflight_ = mqtt_inflight_ = false;
        next_wifi_ = now + 2000;
        return {Action::RebuildWifi, Cause::PersistentNoIp};
    }
    // MQTT 或 TLS 故障不能作为无线驱动故障的依据。
    // 已获取地址的站点只需恢复 MQTT 会话。
    if (no_ip && !dhcp_grace && !s.ota_busy && can_restart(now)) {
        record_restart(now); // 驱动调用失败仍消耗本次预算，防止忙循环。
        wifi_inflight_ = mqtt_inflight_ = false;
        next_wifi_ = now + 2000;
        return {Action::RestartWifi, Cause::NoIp};
    }

    if (!s.ip_ready) {
        if (wifi_inflight_ && elapsed(now, wifi_attempt_) >= 20000) {
            failed(Action::ConnectWifi, now, random);
        }
        if (s.wifi_started && !s.wifi_associated && !wifi_inflight_ && now >= next_wifi_) {
            wifi_inflight_ = true;
            wifi_attempt_ = now;
            return {Action::ConnectWifi, Cause::WifiRetry};
        }
        return {};
    }

    if (!s.mqtt_enabled || !s.mqtt_connected) {
        session_active_ = false;
        session_disconnect_pending_ = false;
    } else {
        if (!session_active_ || session_id_ != s.mqtt_connections) {
            session_active_ = true;
            session_disconnect_pending_ = false;
            session_id_ = s.mqtt_connections;
            session_since_ = next_session_disconnect_ = now;
        }
        if (s.mqtt_ready) session_disconnect_pending_ = false;
        else if ((s.mqtt_subscriptions_failed || elapsed(now, session_since_) >= 30000) &&
                 !session_disconnect_pending_ && now >= next_session_disconnect_) {
            session_disconnect_pending_ = true;
            return {Action::DisconnectMqtt, Cause::MqttSessionNotReady};
        }
    }

    if (mqtt_inflight_ && elapsed(now, mqtt_attempt_) >= 30000) {
        failed(Action::ReconnectMqtt, now, random);
    }
    if (s.mqtt_enabled && !s.mqtt_connected && s.mqtt_waiting &&
        !mqtt_inflight_ && now >= next_mqtt_) {
        mqtt_inflight_ = true;
        mqtt_attempt_ = now;
        return {Action::ReconnectMqtt, Cause::MqttRetry};
    }
    return {};
}

} // namespace cubee
