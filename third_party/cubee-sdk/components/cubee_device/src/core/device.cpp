// SPDX-License-Identifier: Apache-2.0
// 基于 deskpetv1 4d4ee5e 的 MessageAssembler / CommandInbox，加入发送失败回收、
// 回执确认与异步完成。所有产品函数均在实例锁外调用。
#include "internal.hpp"
#include <cstdio>
#include <cstring>
#include <inttypes.h>
#include <new>

using namespace cubee;

cubee_status_t cubee_device_create(const cubee_config_t *cfg, cubee_device_t **out)
{
    if (!out) return CUBEE_INVALID;
    *out = nullptr;
    if (!cfg || !cfg->enqueue || !cfg->clock_ms || !valid_text(cfg->device_id, 128) ||
        std::strpbrk(cfg->device_id, " /+#")) return CUBEE_INVALID;
    auto *d = new (std::nothrow) cubee_device_t;
    if (!d) return CUBEE_NO_MEMORY;
    d->config = *cfg;
    d->config.device_id = nullptr;
    // 已限制设备标识为 128 字节，固定后缀最长为 /cmd/ack。
    std::snprintf(d->cmd, sizeof d->cmd, "cubee/%s/cmd", cfg->device_id);
    std::snprintf(d->resp, sizeof d->resp, "cubee/%s/resp", cfg->device_id);
    std::snprintf(d->ack, sizeof d->ack, "cubee/%s/cmd/ack", cfg->device_id);
    d->link.signals.enabled = true;
    *out = d;
    return CUBEE_OK;
}

// 销毁要求调用方已停掉输入和工作线程。不能静默丢弃未完成的动作或终态。
cubee_status_t cubee_device_destroy(cubee_device_t *d)
{
    if (!d) return CUBEE_INVALID;
    for (const auto &r : d->records) {
        if (r.publishing || (r.state != State::Empty &&
            (r.state != State::Finished || !r.receipt[1].confirmed))) return CUBEE_FULL;
    }
    delete d;
    return CUBEE_OK;
}

// 路由仅在启动前配置，按精确类型匹配，避免普通命令和专项命令重复接单。
static const Route *lookup(const cubee_device_t &d, const char *type)
{
    for (size_t i = 0; i < d.route_count; ++i)
        if (!std::strcmp(d.routes[i].type, type)) return &d.routes[i];
    return nullptr;
}

cubee_status_t cubee_device_register_command(cubee_device_t *d, const cubee_route_t *route)
{
    if (!d || !route || !valid_text(route->type, 64)) return CUBEE_INVALID;
    const bool ordinary = route->validate && route->execute && !route->handoff;
    const bool delegated = !route->validate && !route->execute && route->handoff;
    if (!ordinary && !delegated) return CUBEE_INVALID;
    Guard lock(d->mutex);
    if (d->session || lookup(*d, route->type)) return CUBEE_INVALID;
    if (d->route_count == CUBEE_ROUTES) return CUBEE_FULL;
    auto &slot = d->routes[d->route_count++];
    std::strcpy(slot.type, route->type);
    slot.fn = *route;
    slot.fn.type = slot.type;
    return CUBEE_OK;
}

// 只接受本机精确 Topic，不把前缀相同的路径当成命令。
static bool matches(const cubee_fragment_t &f, const char *topic)
{
    return f.topic && f.topic_len == static_cast<int>(std::strlen(topic)) &&
           !std::memcmp(topic, f.topic, f.topic_len);
}

// 在锁内追加并移交完整缓冲。先验证有符号长度，再做差值界限检查。
// 续片丢失或插入新首片时放弃旧半包，任何失败都不能污染下一条消息。
static cubee_status_t append(cubee_device_t &d, const cubee_fragment_t &f, Message &m,
                             bool &command)
{
    auto &rx = d.rx;
    if (f.offset == 0) rx = {};
    if (f.total < 1 || f.total > CUBEE_MESSAGE_BYTES || !f.data || f.data_len <= 0 ||
        f.offset < 0 || f.offset > f.total || f.data_len > f.total - f.offset ||
        f.topic_len < 0 || f.topic_len > 256) return CUBEE_INVALID;
    if (!f.offset) {
        rx.command = matches(f, d.cmd);
        if (!rx.command && !matches(f, d.resp)) return CUBEE_INVALID;
        rx.total = f.total;
        rx.bytes.reset(new (std::nothrow) char[f.total + 1]);
        if (!rx.bytes) return CUBEE_NO_MEMORY;
    }
    if (!rx.bytes || rx.total != f.total || rx.offset != f.offset ||
        (f.topic_len && !matches(f, rx.command ? d.cmd : d.resp))) return CUBEE_INVALID;
    std::memcpy(rx.bytes.get() + rx.offset, f.data, f.data_len);
    rx.offset += f.data_len;
    if (rx.offset < rx.total) return CUBEE_INCOMPLETE;
    rx.bytes[rx.total] = 0;
    m.size = rx.total;
    m.bytes = std::move(rx.bytes);
    command = rx.command;
    return CUBEE_OK;
}

namespace {
// 固定回执文案不反射设备密钥或用户载荷，减少失败路径的动态分配。
struct Code { const char *name; const char *message; };
constexpr Code codes[] = {
    {"DONE", "command completed"}, {"BAD_PAYLOAD", "invalid payload"},
    {"BUSY", "device busy"}, {"UNSUPPORTED_TYPE", "unsupported command"},
    {"SAFETY_LIMIT", "safety limit"}, {"INTERNAL_ERROR", "command failed"},
    {"CANCELLED", "command cancelled"},
    {"ACCEPTED", "command queued"}
};

// reqId 已拒绝控制字符，只需转义双引号和反斜线。使用原始时间和序号重放。
bool emit(cubee_device_t &d, uint64_t session, const char *id,
          const Receipt &ack, cubee_result_t result, uint64_t ticket)
{
    char escaped[257];
    size_t n = 0;
    for (; *id; ++id) {
        if (*id == '"' || *id == '\\') escaped[n++] = '\\';
        escaped[n++] = *id;
    }
    escaped[n] = 0;
    const bool ok = result == CUBEE_DONE || result == CUBEE_DEFERRED;
    const auto &code = codes[result];
    char json[512];
    const int size = std::snprintf(json, sizeof json,
        "{\"schemaVersion\":1,\"reqId\":\"%s\",\"ok\":%s,\"code\":\"%s\","
        "\"message\":\"%s\",\"ts\":%" PRIu64 ",\"timestamp\":%" PRIu64 ",\"seq\":%" PRIu64 "}",
        escaped, ok ? "true" : "false", code.name, code.message,
        ack.timestamp / 1000, ack.timestamp, ack.seq);
    return size > 0 && size < static_cast<int>(sizeof json) &&
           d.config.enqueue(d.config.ctx, session, d.ack, json, size, ticket);
}

// 未接单的请求不进重放缓存。发送 BUSY 失败也不能以此为由执行动作。
cubee_status_t reject(cubee_device_t &d, uint64_t session, const char *id, cubee_result_t error)
{
    Receipt ack;
    ack.timestamp = d.config.clock_ms(d.config.ctx);
    {
        Guard lock(d.mutex);
        if (!d.live(session)) return CUBEE_STALE;
        ack.seq = ++d.sequence;
    }
    if (!emit(d, session, id, ack, error, 0)) return CUBEE_SEND_FAILED;
    return error == CUBEE_BUSY ? CUBEE_FULL : CUBEE_REJECTED;
}

// 只有尚未入队的回执分配新票据。重放已交接的回执不覆盖原传输凭证。
// publishing 在进入本函数前已置位，整个发送期间记录不会被淘汰。
cubee_status_t publish(cubee_device_t &d, Record &r, uint64_t session, bool final,
                       Record *previous = nullptr)
{
    Receipt snapshot;
    uint64_t ticket = 0;
    cubee_result_t result;
    {
        Guard lock(d.mutex);
        auto &ack = r.receipt[final];
        if (!ack.submitted) ticket = ack.ticket = ++d.next_ticket;
        snapshot = ack;
        result = final ? r.result : CUBEE_DEFERRED;
    }
    const bool sent = emit(d, session, r.id, snapshot, result, ticket);
    bool notify = false, committed = false;
    char id[129] = {};
    {
        Guard lock(d.mutex);
        auto &ack = r.receipt[final];
        r.publishing = false;
        // 发送过程中可能发生客户端销毁。旧 outbox 的成功返回不能解锁新动作。
        committed = sent && (!ticket || ack.ticket == ticket);
        if (committed) {
            ack.submitted = true;
            if (r.state == State::Reserved) {
                r.state = State::Queued;
                notify = d.link.signals.mqtt_ready;
            }
            if (final && result == CUBEE_DONE && !r.notified) {
                r.notified = true;
                std::strcpy(id, r.id);
            }
        } else if (previous) {
            // 接单失败不能缩短此前的去重窗口。旧槽仅含已确认的终态，无在途资源。
            r = std::move(*previous);
        }
        // 重放接单期间 complete 只能冻结终态。原接单已交接时，无论重放成败，
        // 都由释放发送权的一方唤醒 worker。终态入队失败仍等容量恢复，避免忙重试。
        if (!final && !previous && r.state == State::Finished && r.receipt[0].submitted &&
            !r.receipt[1].submitted && d.link.signals.mqtt_ready) notify = true;
    }
    // DONE 交接后才允许触发普通增量。产品回调可以查询当前连接，不持锁调用。
    if (*id && d.config.after_done) d.config.after_done(d.config.ctx, id);
    if (notify && d.config.wake) d.config.wake(d.config.ctx);
    return committed ? CUBEE_OK : CUBEE_SEND_FAILED;
}

// 受保护记录包含执行中的命令和未确认终态。只按接单顺序回收已确认记录。
Record *available(cubee_device_t &d)
{
    unsigned pending = 0;
    Record *slot = nullptr;
    for (auto &r : d.records) {
        if (r.state == State::Empty) slot = &r;
        else if (r.state != State::Finished) ++pending;
        else if (r.receipt[1].confirmed && !r.publishing && (!slot || r.handle < slot->handle))
            slot = &r;
    }
    return pending < CUBEE_PENDING ? slot : nullptr;
}

Record *find(cubee_device_t &d, const char *id)
{
    for (auto &r : d.records)
        if (r.state != State::Empty && !std::strcmp(r.id, id)) return &r;
    return nullptr;
}
} // namespace

// 收包任务完成校验和预留，业务执行与终态始终留在工作线程。
// 重复请求先查记录，再进行新的业务校验，以免已完成动作因状态改变被判失败。
cubee_status_t cubee_device_receive(cubee_device_t *d, uint64_t session,
                                   const cubee_fragment_t *fragment)
{
    if (!d || !fragment) return CUBEE_INVALID;
    // 每个实例仅允许一个 MQTT 收包线程，避免并行交接破坏分片顺序和回退记录。
    if (d->receiving.test_and_set()) return CUBEE_AGAIN;
    struct ReleaseInput {
        std::atomic_flag &flag;
        ~ReleaseInput() { flag.clear(); }
    } release{d->receiving};
    Message m;
    bool command = false;
    {
        Guard lock(d->mutex);
        if (!d->live(session)) return CUBEE_STALE;
        const auto status = append(*d, *fragment, m, command);
        if (status != CUBEE_INCOMPLETE) d->rx = {};
        if (status != CUBEE_OK) return status;
    }
    const auto status = parse(m, command);
    if (status == CUBEE_INVALID) return status;
    const char *id = m.view.req_id;
    if (status != CUBEE_OK)
        return command ? reject(*d, session, id, CUBEE_BAD_PAYLOAD) : status;

    const Route *route = command ? lookup(*d, m.view.type) : nullptr;
    // CoreS3 适配：同一 reqId 不能借另一个属性值重放旧的成功结果。
    const uint64_t intent = route && route->fn.intent ? route->fn.intent(&m.view) : 0;
    Record *duplicate = nullptr;
    bool conflict = false;
    bool final = false;
    {
        Guard lock(d->mutex);
        if (!d->live(session)) return CUBEE_STALE;
        // 专项命令自行核对任务身份，不能误重放普通命令的同名回执。
        if (command && !(route && route->fn.handoff)) duplicate = find(*d, id);
        conflict = duplicate && (duplicate->route != route || duplicate->intent != intent);
        if (duplicate && !conflict) {
            // 预留时的 ACCEPTED 还没有进入 outbox，不能向并发请求谎报接单。
            if (duplicate->publishing) return CUBEE_AGAIN;
            duplicate->publishing = true;
            final = duplicate->state == State::Finished && duplicate->receipt[0].submitted;
        }
    }
    if (conflict) return reject(*d, session, id, CUBEE_BAD_PAYLOAD);
    if (duplicate) {
        const auto rc = publish(*d, *duplicate, session, final);
        return rc == CUBEE_OK ? CUBEE_REPLAY : rc;
    }
    if (!command) {
        return d->config.on_response && d->config.on_response(d->config.ctx, &m.view)
            ? CUBEE_OK : CUBEE_REJECTED;
    }
    if (!route) return reject(*d, session, id, CUBEE_UNSUPPORTED_TYPE);
    const auto &fn = route->fn;
    if (fn.handoff) return fn.handoff(fn.ctx, &m.view) ? CUBEE_OK : CUBEE_REJECTED;
    const auto validation = fn.validate(fn.ctx, &m.view);
    if (validation != CUBEE_DONE) {
        const auto error = unsigned(validation) < CUBEE_DEFERRED ? validation : CUBEE_INTERNAL_ERROR;
        return reject(*d, session, id, error);
    }

    const auto stamp = d->config.clock_ms(d->config.ctx);
    Record *slot;
    Record previous;
    {
        Guard lock(d->mutex);
        if (!d->live(session)) return CUBEE_STALE;
        slot = available(*d);
        if (slot) {
            previous = std::move(*slot);
            *slot = {};
            std::strcpy(slot->id, id);
            slot->state = State::Reserved;
            slot->publishing = true;
            slot->handle = ++d->sequence;
            slot->receipt[0] = {stamp, slot->handle};
            slot->route = route;
            slot->intent = intent;
            slot->message = std::move(m);
        }
    }
    return slot ? publish(*d, *slot, session, false, &previous) : reject(*d, session, id, CUBEE_BUSY);
}

// 异步完成只能消费一次正确句柄。断线时保留终态，恢复后继续提交。
// 即使重放占用了发送权也先冻结结果，下一次 poll 自动补发。
cubee_status_t cubee_device_complete(cubee_device_t *d, uint64_t handle, cubee_result_t result)
{
    if (!d || !handle || unsigned(result) >= CUBEE_DEFERRED) return CUBEE_INVALID;
    const auto stamp = d->config.clock_ms(d->config.ctx);
    Record *target = nullptr;
    uint64_t session;
    {
        Guard lock(d->mutex);
        for (auto &r : d->records)
            if (r.state == State::Running && r.handle == handle) target = &r;
        if (!target) return CUBEE_STALE;
        target->state = State::Finished;
        target->result = result;
        target->receipt[1] = {stamp, ++d->sequence};
        if (!d->link.signals.mqtt_ready || !target->receipt[0].submitted || target->publishing)
            return CUBEE_SEND_FAILED;
        target->publishing = true;
        session = d->session;
    }
    return publish(*d, *target, session, true);
}

// 除已由服务端确认的结果外，接单记录在升级重启前不可丢失。
bool cubee_device_pending(cubee_device_t *d)
{
    if (!d) return false;
    Guard lock(d->mutex);
    for (const auto &r : d->records)
        if (r.state != State::Empty && (r.state != State::Finished || !r.receipt[1].confirmed))
            return true;
    return false;
}

// 只有一个业务 worker 领取任务。优先偿还已执行动作的回执，
// 再按接单顺序执行新动作，单次调用不清空整个队列。
cubee_status_t cubee_device_poll(cubee_device_t *d)
{
    if (!d) return CUBEE_INVALID;
    Record *resend = nullptr, *next = nullptr;
    bool final = false;
    uint64_t session, handle = 0;
    const Route *route = nullptr;
    Message m;
    {
        Guard lock(d->mutex);
        if (!d->link.signals.mqtt_ready) return CUBEE_AGAIN;
        session = d->session;
        for (auto &r : d->records) {
            if (r.state == State::Empty) continue;
            if (r.state == State::Reserved || r.state == State::Queued) {
                if (!next || r.handle < next->handle) next = &r;
            }
            if (r.publishing || r.state == State::Reserved) continue;
            const bool needs_final = r.state == State::Finished && !r.receipt[1].submitted;
            if ((!r.receipt[0].submitted || needs_final) && (!resend || r.handle < resend->handle))
                resend = &r;
        }
        if (resend) {
            final = resend->receipt[0].submitted;
            resend->publishing = true;
        } else {
            if (!next || next->state != State::Queued || next->publishing) return CUBEE_AGAIN;
            next->state = State::Running;
            m = std::move(next->message);
            route = next->route;
            handle = next->handle;
        }
    }
    if (resend) return publish(*d, *resend, session, final);
    const auto result = route->fn.execute(route->fn.ctx, handle, &m.view);
    if (result == CUBEE_DEFERRED) return CUBEE_OK;
    return cubee_device_complete(d, handle,
        unsigned(result) < CUBEE_DEFERRED ? result : CUBEE_INTERNAL_ERROR);
}

// 仅接收当前票据。迟到的 PUBACK 不得释放已复用的缓存，也不能触发业务完成。
cubee_status_t cubee_device_puback(cubee_device_t *d, uint64_t ticket)
{
    if (!d || !ticket) return CUBEE_INVALID;
    Guard lock(d->mutex);
    for (auto &r : d->records) {
        for (auto &ack : r.receipt) {
            if (ack.ticket == ticket && !ack.confirmed) {
                ack.confirmed = true;
                return CUBEE_OK;
            }
        }
    }
    return CUBEE_STALE;
}

// 旧客户端已停止、发件箱确定丢失。仅使未确认的票据失效。
// 最终回执已获确认时，无论旧接单的 PUBACK 是否丢失，都不回退到接单。
void cubee_device_outbox_lost(cubee_device_t *d)
{
    if (!d) return;
    Guard lock(d->mutex);
    for (auto &r : d->records) {
        if (r.state == State::Empty || r.receipt[1].confirmed) continue;
        for (auto &ack : r.receipt) {
            if (!ack.confirmed) {
                ack.ticket = 0;
                ack.submitted = false;
            }
        }
    }
}
