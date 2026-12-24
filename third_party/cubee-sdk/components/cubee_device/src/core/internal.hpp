// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "cubee_device.h"
#include "network_recovery.h"
#include <atomic>
#include <memory>
#include <mutex>

namespace cubee {

// 每个在途任务仅保存原始字节和一棵已经校验的树。领取后转交 worker，
// 完成缓存只保留 reqId 和回执字段，避免把敏感扩展留到下一次重放。
struct Message {
    std::unique_ptr<char[]> bytes;
    size_t size = 0;
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root{nullptr, cJSON_Delete};
    cubee_message_t view{};
};

// 单连接只有一条分片流，长度合法后才分配恰好足够的缓冲区。
struct Assembly {
    std::unique_ptr<char[]> bytes;
    int total = 0;
    int offset = 0;
    bool command = false;
};

// 类型名字由实例复制，回调上下文由应用持有，注册结束后只读。
struct Route {
    char type[65]{};
    cubee_route_t fn{};
};

// 发送状态与业务状态分开。ticket 在调用 enqueue 前分配，
// 这样即使发送线程非常快，也能识别回调返回前到达的 PUBACK。
struct Receipt {
    uint64_t timestamp = 0;
    uint64_t seq = 0;
    uint64_t ticket = 0;
    bool submitted = false;
    bool confirmed = false;
};

enum class State { Empty, Reserved, Queued, Running, Finished };

// receipt[0] 对应 ACCEPTED，receipt[1] 对应最终结果。
// publishing 防止并发重放与完成操作互相越过，同时禁止淘汰发送中的缓存。
struct Record {
    char id[129]{};
    uint64_t handle = 0, intent = 0; // CoreS3 属性重投校验
    State state = State::Empty;
    Receipt receipt[2]{};
    bool publishing = false;
    bool notified = false;
    cubee_result_t result = CUBEE_INTERNAL_ERROR;
    const Route *route = nullptr;
    Message message;
};

bool valid_text(const char *value, size_t max_len);
cubee_status_t parse(Message &message, bool command);
using Guard = std::lock_guard<std::mutex>;
} // namespace cubee

// 每个实例独立持有协议、会话和恢复状态。锁外调用所有产品函数，
// 接收任务不会等待正在执行的硬件动作，业务线程也不持锁调用 MQTT。
struct cubee_device {
    std::mutex mutex;
    std::atomic_flag receiving = ATOMIC_FLAG_INIT;
    uint64_t disconnect_retry = 0;
    cubee_config_t config{};
    char cmd[160]{}, resp[160]{}, ack[160]{};
    cubee::Assembly rx;
    cubee::ConnectionState link;
    cubee::Recovery recovery;
    uint64_t session = 0;
    uint64_t sequence = 0;
    uint64_t next_ticket = 0;
    bool attached = false;
    size_t route_count = 0;
    cubee::Route routes[CUBEE_ROUTES];
    cubee::Record records[CUBEE_RECORDS];

    // 只允许当前代次、具备网络地址的客户端进入接收路径。
    bool live(uint64_t expected) const {
        return expected && expected == session && attached && link.signals.mqtt_connected;
    }
};
