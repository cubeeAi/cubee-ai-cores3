#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

// 单一设备单调时钟上的软件播放事实，不代表扬声器声学出声或 DMA 排空。
struct PcmPlaybackMetric {
    uint32_t token = 0;
    int64_t marker_us = 0, first_pcm_us = 0, first_audible_pcm_us = 0;
    int64_t playback_pcm_us = 0, write_started_us = 0, write_completed_us = 0;
    int64_t ended_us = 0;
    uint32_t write_errors = 0;
    bool ambiguous = false, reported = false;
};

// 调用方持有现有音频队列锁；固定八条记录，不分配内存、不访问网络。
class PcmPlaybackMetrics {
public:
    void Reset(bool enabled) {
        enabled_ = enabled;
        records_ = {};
        active_ = next_ = 0;
        unassigned_audible_ = false;
    }

    bool enabled() const { return enabled_; }

    // 本地仍有旧音频或旧输出未结束时不猜测归属；旧队列保留入队时的 token。
    uint32_t Begin(int64_t received_us, bool quiet) {
        if (!enabled_)
            return 0;
        const auto* previous = Find(active_);
        const bool ambiguous =
            !quiet || (previous && !previous->ended_us) || (!previous && unassigned_audible_);
        const uint32_t next = next_ + 1;
        if (next == 0) {
            active_ = 0;
            return 0;
        }
        auto& slot = records_[(next - 1) % records_.size()];
        if (slot.token && !slot.reported) {
            active_ = 0;
            return 0;  // 保留尚未交付的事实，容量不足只丢新诊断。
        }
        slot = {};
        slot.token = next;
        slot.marker_us = received_us;
        slot.ambiguous = ambiguous;
        active_ = next_ = next;
        unassigned_audible_ = false;
        return next;
    }

    // 复用已有 RMS 判断，静音与舒适噪声不冒充首个有效播放片段。
    uint32_t Enqueued(int64_t ready_us, bool audible) {
        if (!enabled_)
            return 0;
        auto* record = Find(active_);
        if (record && record->reported)
            return 0;
        if (!record || record->ambiguous) {
            unassigned_audible_ |= audible;
            return 0;
        }
        if (ready_us < record->marker_us) {
            record->ambiguous |= audible;
            return 0;  // 控制线程登记前已到达的帧不能改属新输出。
        }
        if (!record->first_pcm_us)
            record->first_pcm_us = ready_us;
        if (audible && !record->first_audible_pcm_us)
            record->first_audible_pcm_us = ready_us;
        return record->token;
    }

    // 只有完整写入且为有效 PCM 才形成一次首播；失败后仍允许记录后续成功帧。
    void Written(uint32_t token, int64_t ready_us, int64_t started_us, int64_t completed_us,
                 bool audible, bool success) {
        auto* record = enabled_ ? Find(token) : nullptr;
        if (!record || record->reported)
            return;
        if (!success) {
            ++record->write_errors;
            return;
        }
        if (audible && !record->write_completed_us) {
            record->playback_pcm_us = ready_us;
            record->write_started_us = started_us;
            record->write_completed_us = completed_us;
        }
    }

    void End(uint32_t token, int64_t now_us) {
        if (auto* record = Find(token))
            record->ended_us = now_us;
    }

    // 后台最多读取一次；结束五秒后仍无首播仅表示未观测到，不补造成功或失败。
    bool Take(int64_t now_us, PcmPlaybackMetric& result) {
        if (!enabled_)
            return false;
        for (auto& record : records_) {
            if (!record.token || record.reported)
                continue;
            if (record.ambiguous || record.write_completed_us ||
                (record.ended_us && now_us - record.ended_us >= 5000000)) {
                result = record;
                record.reported = true;
                return true;
            }
        }
        return false;
    }

private:
    PcmPlaybackMetric* Find(uint32_t token) {
        if (!token)
            return nullptr;
        auto& record = records_[(token - 1) % records_.size()];
        return record.token == token ? &record : nullptr;
    }

    std::array<PcmPlaybackMetric, 8> records_{};
    uint32_t active_ = 0, next_ = 0;
    bool enabled_ = false, unassigned_audible_ = false;
};
