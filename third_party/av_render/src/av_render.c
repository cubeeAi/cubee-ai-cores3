/**
 * ESPRESSIF MIT License
 *
 * Copyright (c) 2025 <ESPRESSIF SYSTEMS (SHANGHAI) CO., LTD>
 *
 * Permission is hereby granted for use on all ESPRESSIF SYSTEMS products, in which case,
 * it is free of charge, to any person obtaining a copy of this software and associated
 * documentation files (the "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the Software is furnished
 * to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all copies or
 * substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
 * FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
 * COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 */

#include "av_render.h"
#include <inttypes.h>
#include <limits.h>
#include <string.h>
#include "audio_decoder.h"
#include "audio_render.h"
#include "audio_resample.h"
#include "data_queue.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "media_lib_os.h"
#include "msg_q.h"

#define TAG "AV_RENDER"

#define ADEC_CLOSED_BITS     (1 << 0)
#define A_RENDER_CLOSED_BITS (1 << 2)

#define FLUSH_SHIFT_BITS (4)

#define _SET_BITS(group, bit) media_lib_event_group_set_bits((media_lib_event_grp_handle_t)group, bit)
// Need manual clear bits
#define _WAIT_BITS(group, bit)                                                                          \
    media_lib_event_group_wait_bits((media_lib_event_grp_handle_t)group, bit, MEDIA_LIB_MAX_LOCK_TIME); \
    media_lib_event_group_clr_bits(group, bit)

#define AUDIO_ERR_FRAME_TOLERANCE (10)

typedef enum {
    AV_RENDER_MSG_NONE,
    AV_RENDER_MSG_PAUSE,
    AV_RENDER_MSG_RESUME,
    AV_RENDER_MSG_FLUSH,
    AV_RENDER_MSG_DATA,
    AV_RENDER_MSG_CLOSE,
} av_render_msg_type_t;

typedef struct {
    av_render_msg_type_t type;
    uint32_t             data;
} av_render_msg_t;

/** 压缩队列私有项；不改媒体 PTS，单调时刻只用于本机驻留判断。 */
typedef struct {
    av_render_audio_data_t data;
    int64_t enqueue_us;
    uint32_t generation;
} queued_audio_t;

typedef struct _render_thread_res_t {
    media_lib_thread_handle_t thread;
    msg_q_handle_t            msg_q;
    data_queue_t             *data_q;
    bool                      use_pool;
    const char               *name;
    uint8_t                   wait_bits;
    uint8_t                   flushing;
    uint8_t                   posting_control;
    struct _av_render        *render;
    bool                      paused;
    int (*render_body)(struct _render_thread_res_t *res, bool drop);
} av_render_thread_res_t;

typedef struct {
    av_render_thread_res_t thread_res;
    adec_handle_t          adec;
    int                    audio_err_cnt;
} av_render_adec_res_t;

struct _av_render;

typedef struct {
    av_render_thread_res_t       thread_res;
    bool                         audio_packet_reached;
    bool                         audio_rendered;
    av_render_audio_frame_info_t audio_frame_info;
    av_render_audio_frame_info_t out_frame_info;
    audio_resample_handle_t      resample_handle;
    bool                         need_resample;
    uint32_t                     audio_send_pts;
    bool                         decode_in_sync;
    bool                         audio_is_pcm;
    bool                         a_render_in_sync;
} av_render_audio_res_t;

typedef struct _av_render {
    av_render_cfg_t cfg;

    av_render_adec_res_t        *adec_res;
    av_render_audio_res_t       *a_render_res;
    av_render_audio_frame_info_t aud_fix_info;

    media_lib_event_grp_handle_t event_group;
    media_lib_mutex_handle_t     api_lock;
    uint32_t                     audio_threshold;
    av_render_event_cb           event_cb;
    void                        *event_ctx;
    av_render_pool_data_free     pool_free;
    void                        *pool;
    uint32_t audio_accepting;
    uint32_t audio_generation;
    bool audio_flush_failed;
    bool audio_flushed;
    av_render_audio_stats_t audio_stats;
    av_render_audio_info_t audio_stream_info;
    uint32_t audio_pause_until_ms;
    uint32_t audio_decoder_exited;
} av_render_t;

#define BREAK_ON_FAIL(ret) if (ret != 0) {   \
    break;                                   \
}
#define RETURN_ON_FAIL(ret) if (ret != 0) {   \
    return ret;                               \
}

#define RETURN_ON_NULL(ptr, ret) if (ptr == NULL) {   \
    return ret;                                       \
}

static void render_thread(void *arg);

static uint32_t get_cur_time()
{
    return esp_timer_get_time() / 1000;
}

/** 固定大小原子统计不获取媒体锁；32 位计数由诊断任务按模差读取。 */
static void audio_stat_inc(uint32_t* value) { __atomic_fetch_add(value, 1, __ATOMIC_RELAXED); }

/** 多个生产/消费任务更新最大值，不引入跨核阻塞互斥锁。 */
static void audio_stat_max(uint32_t* value, uint32_t sample) {
    uint32_t old = __atomic_load_n(value, __ATOMIC_RELAXED);
    while (sample > old && !__atomic_compare_exchange_n(value, &old, sample, false,
                                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

static int put_to_adec(data_queue_t *q, av_render_audio_data_t *data, bool use_pool)
{
    queued_audio_t item = {.data = *data};
    int head_size = sizeof(item);
    int size = head_size + (use_pool ? 0 : data->size);
    uint8_t *b = (uint8_t *)data_queue_get_buffer(q, size);
    if (b == NULL) {
        ESP_LOGE(TAG, "Drop for no enough %d", size);
        return -1;
    }
    memcpy(b, &item, head_size);
    if (use_pool == false && data->size) {
        memcpy(b + head_size, data->data, data->size);
    }
    return data_queue_send_buffer(q, size);
}

static int put_to_a_render(data_queue_t *q, av_render_audio_frame_t *data)
{
    int head_size = sizeof(av_render_audio_frame_t);
    int size = head_size + data->size;
    uint8_t *b = (uint8_t *)data_queue_get_buffer(q, size);
    if (b == NULL) {
        return -1;
    }
    memcpy(b, data, head_size);
    if (data->size) {
        memcpy(b + head_size, data->data, data->size);
    }
    return data_queue_send_buffer(q, size);
}

static int read_for_adec(data_queue_t* q, queued_audio_t* item, bool use_pool) {
    uint8_t *b;
    int size;
    int ret = data_queue_read_lock(q, (void **)&b, &size);
    RETURN_ON_FAIL(ret);
    if (size < sizeof(*item)) {
        data_queue_read_unlock(q);
        return -1;
    }
    memcpy(item, b, sizeof(*item));
    if (use_pool) {
        return ret;
    }
    int head_size = sizeof(*item);
    if (item->data.size != size - head_size) {
        data_queue_read_unlock(q);
        ret = -1;
    } else {
        item->data.data = b + head_size;
    }
    return ret;
}

static int read_for_a_render(data_queue_t *q, av_render_audio_frame_t *data)
{
    uint8_t *b = NULL;
    int size;
    int ret = data_queue_read_lock(q, (void **)&b, &size);
    RETURN_ON_FAIL(ret);
    RETURN_ON_NULL(b, ESP_MEDIA_ERR_FAIL);
    av_render_audio_frame_t *r = (av_render_audio_frame_t *)b;
    int head_size = sizeof(av_render_audio_frame_t);
    if (r->size + head_size != size) {
        ret = -1;
    } else {
        *data = *r;
        data->data = b + head_size;
    }
    return ret;
}

static int decode_audio(av_render_adec_res_t *adec_res, av_render_audio_data_t *data)
{
    int ret = 0;
    if (data->size || data->eos) {
        ret = adec_decode(adec_res->adec, data);
        if (ret != 0) {
            av_render_t *render = adec_res->thread_res.render;
            adec_res->audio_err_cnt++;
            if (adec_res->audio_err_cnt == AUDIO_ERR_FRAME_TOLERANCE) {
                adec_res->audio_err_cnt++;
                if (render->event_cb) {
                    render->event_cb(AV_RENDER_EVENT_AUDIO_DECODE_ERR, render->event_ctx);
                }
            }
            ESP_LOGE(TAG, "Fail to decode audio data ret %d size:%" PRIu32, ret, data->size);
        } else {
            adec_res->audio_err_cnt = 0;
        }
    }
    return ret;
}

/** 消费完整压缩包；过期或旧代只归还空间，诊断暂停可由接收关闭取消。 */
static int adec_body(av_render_thread_res_t *res, bool drop)
{
    queued_audio_t item;
    av_render_adec_res_t *adec_res = (av_render_adec_res_t *)res;
    int ret = read_for_adec(res->data_q, &item, res->use_pool);
    RETURN_ON_FAIL(ret);
    av_render_audio_data_t data = item.data;
    // 仅显式诊断请求会走此等待；复用 Adec，不持有全局锁，关闭入口即可取消。
    if (res->render->cfg.nonblocking_audio) {
        uint32_t until = __atomic_load_n(&res->render->audio_pause_until_ms, __ATOMIC_ACQUIRE);
        while (until && (int32_t)(until - get_cur_time()) > 0 &&
               __atomic_load_n(&res->render->audio_accepting, __ATOMIC_ACQUIRE)) {
            media_lib_thread_sleep(10);
            until = __atomic_load_n(&res->render->audio_pause_until_ms, __ATOMIC_ACQUIRE);
        }
    }
    if (res->render->cfg.nonblocking_audio && data.size) {
        av_render_t* render = res->render;
        int64_t age = esp_timer_get_time() - item.enqueue_us;
        audio_stat_max(&render->audio_stats.residence_max_us,
                       age > UINT32_MAX ? UINT32_MAX : (uint32_t)age);
        if (!__atomic_load_n(&render->audio_accepting, __ATOMIC_ACQUIRE) ||
            item.generation != __atomic_load_n(&render->audio_generation, __ATOMIC_ACQUIRE) ||
            (render->cfg.audio_max_residence_ms &&
             age > (int64_t)render->cfg.audio_max_residence_ms * 1000)) {
            audio_stat_inc(&render->audio_stats.stale);
            drop = true;
        }
    }
    // EOS data may not contain size
    if (drop == false) {
        ret = decode_audio(adec_res, &data);
    }
    if (data.data && res->use_pool) {
        res->render->pool_free(data.data, res->render->pool);
    }
    data_queue_read_unlock(res->data_q);
    if (data.eos) {
        ESP_LOGI(TAG, "Decode finished");
        if (res->render->cfg.quit_when_eos == false) {
            res->paused = true;
        } else {
            return 1;
        }
    }
    return 0;
}

static int audio_drop_before_render(av_render_t *render, int size, bool *skip)
{
    if (render->cfg.allow_drop_data == false) {
        return 0;
    }
    av_render_audio_frame_info_t *info = &render->a_render_res->out_frame_info;
    // No need sync, return directly
    if (info->sample_rate) {
        int sample_size = info->channel * info->bits_per_sample >> 3;
        int latency = size / sample_size * 1000 / info->sample_rate;
        if (latency >= 200) {
            *skip = true;
        }
    }
    return 0;
}

static int _render_write_audio(av_render_thread_res_t *res, av_render_audio_frame_t *audio_frame)
{
    if (res->render->a_render_res->audio_rendered == false) {
        if (res->render->event_cb) {
            res->render->event_cb(AV_RENDER_EVENT_AUDIO_RENDERED, res->render->event_ctx);
        }
        if (res->render->cfg.pause_on_first_frame) {
            res->paused = true;
        }
        ESP_LOGI(TAG, "%s Auto pause audio first frame at %" PRIu32, res->name, audio_frame->pts);
        res->render->a_render_res->audio_rendered = true;
    }
    if (res->paused) {
        return 0;
    }
    // Update send pts
    res->render->a_render_res->audio_send_pts = audio_frame->pts;
    int ret = 0;
    if (res->flushing == false) {
        ret = audio_render_write(res->render->cfg.audio_render, audio_frame);
        if (ret != 0) {
            ESP_LOGE(TAG, "Fail to render audio ret %d", ret);
            return ret;
        }
    }
    if (audio_frame->eos) {
        if (res->render->event_cb) {
            res->render->event_cb(AV_RENDER_EVENT_AUDIO_EOS, res->render->event_ctx);
        }
    }
    return ret;
}

static int a_render_body(av_render_thread_res_t *res, bool drop)
{
    av_render_audio_frame_t data;
    int ret = read_for_a_render(res->data_q, &data);
    RETURN_ON_FAIL(ret);
    bool skip = false;
    if (data.size) {
        int q_num = 0, q_size = 0;
        data_queue_query(res->data_q, &q_num, &q_size);
        if (res->paused == false && res->render->audio_threshold) {
            if (res->render->a_render_res->audio_rendered == false) {
                if (q_size < res->render->audio_threshold) {
                    data_queue_peek_unlock(res->data_q);
                    // Wait for data reach threshold
                    media_lib_thread_sleep(10);
                    return 0;
                }
            } else if (q_num < 3) {
                res->render->a_render_res->audio_rendered = false;
                data_queue_peek_unlock(res->data_q);
                media_lib_thread_sleep(10);
                return 0;
            }
        }
        audio_drop_before_render(res->render, q_size, &skip);
    }
    if (drop == false && skip == false && (data.size || data.eos)) {
        ret = _render_write_audio(res, &data);
        if (ret != 0) {
            ESP_LOGE(TAG, "Fail to render audio");
        }
    }
    if (res->paused) {
        data_queue_peek_unlock(res->data_q);
    } else {
        data_queue_read_unlock(res->data_q);
    }
    return 0;
}

static int create_thread_res(av_render_thread_res_t *res, const char *name,
                             int (*body)(av_render_thread_res_t *res, bool drop),
                             int buffer_size, int wait_bits)
{
    do {
        if (res->msg_q == NULL) {
            res->msg_q = msg_q_create(4, sizeof(av_render_msg_t));
        }
        if (res->msg_q == NULL) {
            break;
        }
        res->name = name;
        if (res->data_q == NULL) {
            res->data_q = data_queue_init(buffer_size);
        }
        if (res->data_q == NULL) {
            break;
        }
        res->wait_bits = wait_bits;
        res->render_body = body;
        int ret = media_lib_thread_create_from_scheduler(&res->thread, name, render_thread, res);
        BREAK_ON_FAIL(ret);
        return 0;
    } while (0);
    return -1;
}

static void destroy_thread_res(av_render_thread_res_t *res)
{
    if (res->msg_q) {
        msg_q_destroy(res->msg_q);
        res->msg_q = NULL;
    }
    if (res->data_q) {
        data_queue_deinit(res->data_q);
        res->data_q = NULL;
    }
    // Thread will quit automatically
}

static int send_msg_to_thread(av_render_thread_res_t *res, int head_size, av_render_msg_t *msg)
{
    int ret = -1;
    if (res->msg_q) {
        ret = msg_q_send(res->msg_q, msg, sizeof(av_render_msg_t));
    }
    // Try to wakeup wait data_queue when fifo enough
    if (res->data_q) {
        int q_num = 0, q_size = 0;
        data_queue_query(res->data_q, &q_num, &q_size);
        if (q_num == 0) {
            uint8_t *b = (uint8_t *)data_queue_get_buffer(res->data_q, head_size);
            if (b) {
                memset(b, 0, head_size);
                data_queue_send_buffer(res->data_q, head_size);
            }
        }
    }
    return ret;
}

static const char *msg_to_str(av_render_msg_type_t msg)
{
    switch (msg) {
        case AV_RENDER_MSG_CLOSE:
            return "Close";
        case AV_RENDER_MSG_PAUSE:
            return "Pause";
        case AV_RENDER_MSG_RESUME:
            return "Resume";
        case AV_RENDER_MSG_FLUSH:
            return "Flush";
        default:
            return "";
    }
}

static void render_consume_all(av_render_thread_res_t *res)
{
    if (res->use_pool == false) {
        data_queue_consume_all(res->data_q);
    } else {
        while (data_queue_have_data(res->data_q)) {
            res->render_body(res, true);
        }
    }
}

/** 控制消息优先于下一次数据等待；退出确认是解码引用释放后的最终屏障。 */
static void render_thread(void *arg)
{
    av_render_thread_res_t *res = (av_render_thread_res_t *)arg;
    while (1) {
        av_render_msg_t msg = { 0 };
        msg_q_recv(res->msg_q, &msg, sizeof(av_render_msg_t), !res->paused);
        if (msg.type != AV_RENDER_MSG_NONE) {
            ESP_LOGI(TAG, "%s got msg:%s", res->name, msg_to_str(msg.type));
        }
        // 控制命令与唤醒帧分两次入队。确认前等发送端完成，避免清空后又留下唤醒帧。
        if (msg.type == AV_RENDER_MSG_CLOSE || msg.type == AV_RENDER_MSG_FLUSH) {
            while (__atomic_load_n(&res->posting_control, __ATOMIC_ACQUIRE))
                media_lib_thread_sleep(1);
        }
        if (msg.type == AV_RENDER_MSG_CLOSE) {
            break;
        }
        if (msg.type == AV_RENDER_MSG_FLUSH) {
            render_consume_all(res);
            res->flushing = false;
            _SET_BITS(res->render->event_group, res->wait_bits << FLUSH_SHIFT_BITS);
            // flush 会消费控制唤醒项；先检查后续控制，避免带着 CLOSE 再次等待音频。
            continue;
        }
        if (msg.type == AV_RENDER_MSG_PAUSE) {
            res->paused = true;
            continue;
        }
        if (msg.type == AV_RENDER_MSG_RESUME) {
            ESP_LOGI(TAG, "%s resumed", res->name);
            res->paused = false;
            continue;
        }
        if (res->paused) {
            continue;
        }
        if (res->render_body) {
            int ret = res->render_body(res, false);
            if (ret != 0) {
                ESP_LOGE(TAG, "Thread %s process fail %d", res->name, ret);
                break;
            }
        }
    }
    ESP_LOGI(TAG, "Thread %s exited", res->name);
    // Wakeup wait thread
    // Consume all data
    render_consume_all(res);
    if (res->wait_bits == ADEC_CLOSED_BITS) {
        __atomic_store_n(&res->render->audio_decoder_exited, 1, __ATOMIC_RELEASE);
    }
    _SET_BITS(res->render->event_group, res->wait_bits);
    media_lib_thread_destroy(NULL);
}

static bool audio_need_decode_in_sync(av_render_t *render, av_render_audio_info_t *audio_info)
{
    if (audio_info->codec == AV_RENDER_AUDIO_CODEC_PCM || render->cfg.audio_raw_fifo_size == 0) {
        return true;
    }
    return false;
}

static bool audio_need_render_in_sync(av_render_t *render)
{
    if (render->cfg.audio_render_fifo_size == 0) {
        return true;
    }
    return false;
}

static bool audio_need_resample(av_render_audio_res_t *a_render)
{
    if (0 != memcmp(&a_render->out_frame_info, &a_render->audio_frame_info, sizeof(av_render_audio_frame_info_t))) {
        return true;
    }
    return false;
}

int audio_render_frame_reached(av_render_audio_frame_t *frame, void *ctx)
{
    av_render_audio_res_t *a_render = (av_render_audio_res_t *)ctx;
    int ret = -1;
    if (a_render->audio_packet_reached) {
        // Write to audio render queue or write to audio render directly
        if (a_render->thread_res.thread) {
            ret = put_to_a_render(a_render->thread_res.data_q, frame);
        } else {
            ret = _render_write_audio(&a_render->thread_res, frame);
        }
    }
    return ret;
}

static int av_render_audio_frame_reached(av_render_audio_frame_t *frame, void *ctx)
{
    av_render_t *render = (av_render_t *)ctx;
    av_render_audio_res_t *a_render = render->a_render_res;
    if (a_render == NULL) {
        return 0;
    }
    av_render_adec_res_t *adec_res = render->adec_res;
    int ret = 0;
    // Open audio render when first packet reached
    if (a_render->audio_packet_reached == false) {
        if (a_render->audio_is_pcm == false) {
            ret = -1;
            // Try to correct frame information from codec
            if (adec_res && adec_res->adec) {
                ret = adec_get_frame_info(adec_res->adec, &a_render->audio_frame_info);
            }
            if (ret != 0) {
                ESP_LOGE(TAG, "Fail to get audio frame information");
                return ret;
            }
        }
        // Reopen audio render using new frame information
        audio_render_close(render->cfg.audio_render);
        ESP_LOGI(TAG, "Get need resample %d in:%d out:%d", a_render->need_resample,
                 (int)a_render->audio_frame_info.sample_rate, (int)a_render->out_frame_info.sample_rate);
        if (a_render->need_resample && audio_need_resample(a_render)) {
            ret = audio_render_open(render->cfg.audio_render, &a_render->out_frame_info);
            audio_resample_cfg_t resample_cfg = {
                .input_info = a_render->audio_frame_info,
                .output_info = a_render->out_frame_info,
                .resample_cb = audio_render_frame_reached,
                .ctx = a_render,
            };
            a_render->resample_handle = audio_resample_open(&resample_cfg);
            if (a_render->resample_handle == NULL) {
                ESP_LOGE(TAG, "Fail to create audio resample");
                ret = -1;
            }
        } else {
            if (a_render->resample_handle) {
                audio_resample_close(a_render->resample_handle);
                a_render->resample_handle = NULL;
            }
            ret = audio_render_open(render->cfg.audio_render, &a_render->audio_frame_info);
        }
        if (ret != 0) {
            ESP_LOGE(TAG, "Fail to create audio render");
            return ret;
        }
        a_render->audio_packet_reached = true;
        a_render->a_render_in_sync = true;
        a_render->thread_res.render = render;
        if (audio_need_render_in_sync(render) == false && a_render->thread_res.thread == NULL) {
            ret = create_thread_res(&a_render->thread_res, "ARender", a_render_body, render->cfg.audio_render_fifo_size,
                                    A_RENDER_CLOSED_BITS);
            if (ret != 0) {
                ESP_LOGE(TAG, "Fail to create audio render thread resource");
            } else {
                a_render->a_render_in_sync = true;
            }
        }
    }
    if (a_render->resample_handle) {
        // write to resample
        ret = audio_resample_write(a_render->resample_handle, frame);
    } else {
        ret = audio_render_frame_reached(frame, a_render);
    }
    return ret;
}

static void convert_to_audio_frame(av_render_audio_info_t *audio_info, av_render_audio_frame_info_t *frame_info)
{
    frame_info->bits_per_sample = audio_info->bits_per_sample;
    frame_info->channel = audio_info->channel;
    frame_info->sample_rate = audio_info->sample_rate;
}

av_render_handle_t av_render_open(av_render_cfg_t *cfg)
{
    if (cfg == NULL || cfg->audio_render == NULL) {
        ESP_LOGE(TAG, "Arg wrong %p %p\n", cfg, cfg ? cfg->audio_render : NULL);
        return NULL;
    }
    av_render_t *render = (av_render_t *)calloc(1, sizeof(av_render_t));
    if (render == NULL) {
        return NULL;
    }
    // Copy configuration
    render->cfg = *cfg;
    render->audio_accepting = 1;
    render->audio_generation = 1;
    render->audio_flushed = true;
    do {
        int ret = media_lib_mutex_create(&render->api_lock);
        BREAK_ON_FAIL(ret);
        ret = media_lib_event_group_create(&render->event_group);
        BREAK_ON_FAIL(ret);
        return render;
    } while (0);
    av_render_close(render);
    return NULL;
}

int av_render_config_audio_fifo(av_render_handle_t h, av_render_fifo_cfg_t *fifo_cfg)
{
    av_render_t *render = (av_render_t *)h;
    if (render == NULL || fifo_cfg == NULL) {
        return ESP_MEDIA_ERR_INVALID_ARG;
    }
    media_lib_mutex_lock(render->api_lock, MEDIA_LIB_MAX_LOCK_TIME);
    render->cfg.audio_raw_fifo_size = fifo_cfg->raw_fifo_size;
    render->cfg.audio_render_fifo_size = fifo_cfg->render_fifo_size;
    media_lib_mutex_unlock(render->api_lock);
    return ESP_MEDIA_ERR_OK;
}

static int set_audio_decoder_output(av_render_t* render, adec_cfg_t* cfg) {
    if (!render->cfg.opus_decode_to_fixed_output ||
        cfg->audio_info.codec != AV_RENDER_AUDIO_CODEC_OPUS) {
        return ESP_MEDIA_ERR_OK;
    }
    const av_render_audio_frame_info_t* output = &render->aud_fix_info;
    const uint32_t rate = output->sample_rate;
    if ((rate != 8000 && rate != 12000 && rate != 16000 && rate != 24000 && rate != 48000) ||
        (output->channel != 1 && output->channel != 2) || output->bits_per_sample != 16) {
        return ESP_MEDIA_ERR_NOT_SUPPORT;
    }
    cfg->audio_info.sample_rate = rate;
    cfg->audio_info.channel = output->channel;
    cfg->audio_info.bits_per_sample = output->bits_per_sample;
    ESP_LOGI(TAG, "OPUS_DECODE_OUTPUT rate=%lu channels=%u bits=%u", (unsigned long)rate,
             (unsigned)output->channel, (unsigned)output->bits_per_sample);
    return ESP_MEDIA_ERR_OK;
}

/** 初始化解码流；实时接收只支持异步压缩流，格式变化交由会话停止后重建。 */
int av_render_add_audio_stream(av_render_handle_t h, av_render_audio_info_t *audio_info)
{
    av_render_t *render = (av_render_t *)h;
    if (render == NULL || audio_info == NULL) {
        return ESP_MEDIA_ERR_INVALID_ARG;
    }
    media_lib_mutex_lock(render->api_lock, MEDIA_LIB_MAX_LOCK_TIME);
    int64_t init_started = esp_timer_get_time();
    int ret = 0;
    do {
        if (render->cfg.nonblocking_audio) {
            if (audio_info->codec == AV_RENDER_AUDIO_CODEC_PCM || render->pool_free ||
                render->cfg.audio_raw_fifo_size <= sizeof(queued_audio_t) + sizeof(int) ||
                render->cfg.audio_render_fifo_size) {
                ret = ESP_MEDIA_ERR_NOT_SUPPORT;
                break;
            }
            // 格式回调不能停止正在等 PCM 的解码器；无附加格式数据的重复通知可直接复用。
            if (render->adec_res) {
                av_render_audio_info_t* old = &render->audio_stream_info;
                if (render->adec_res->adec && render->adec_res->thread_res.thread &&
                    !__atomic_load_n(&render->audio_decoder_exited, __ATOMIC_ACQUIRE) &&
                    old->codec == audio_info->codec &&
                    old->sample_rate == audio_info->sample_rate &&
                    old->channel == audio_info->channel &&
                    old->bits_per_sample == audio_info->bits_per_sample && !old->spec_info_len &&
                    !audio_info->spec_info_len)
                    break;
                ret = ESP_MEDIA_ERR_WRONG_STATE;
                break;
            }
        }
        if (render->cfg.audio_render == NULL) {
            ESP_LOGE(TAG, "Audio render not set, stream is skipped");
            ret = ESP_MEDIA_ERR_NOT_SUPPORT;
            break;
        }
        // Create audio render resource
        if (render->a_render_res == NULL) {
            render->a_render_res = (av_render_audio_res_t *)media_lib_calloc(1, sizeof(av_render_audio_res_t));
            if (render->a_render_res == NULL) {
                ret = ESP_MEDIA_ERR_NO_MEM;
                break;
            }
        }
        if (render->aud_fix_info.sample_rate) {
            memcpy(&render->a_render_res->out_frame_info, &render->aud_fix_info, sizeof(av_render_audio_frame_info_t));
            render->a_render_res->need_resample = true;
        }
        av_render_audio_res_t *a_render = render->a_render_res;
        // Close old decoder
        if (render->adec_res) {
            av_render_adec_res_t *adec_res = render->adec_res;
            if (adec_res->thread_res.thread) {
                av_render_msg_t msg = {
                    .type = AV_RENDER_MSG_CLOSE,
                };
                ret = send_msg_to_thread(&adec_res->thread_res, sizeof(queued_audio_t), &msg);
                _WAIT_BITS(render->event_group, adec_res->thread_res.wait_bits);
                adec_res->thread_res.thread = NULL;
            }
            adec_close(adec_res->adec);
            adec_res->adec = NULL;
        }
        // Clear frame number
        a_render->audio_packet_reached = false;
        a_render->audio_rendered = false;
        // Create new decoder if needed
        a_render->audio_is_pcm = (audio_info->codec == AV_RENDER_AUDIO_CODEC_PCM);

        a_render->decode_in_sync = true;

        if (a_render->audio_is_pcm == false) {
            if (render->adec_res == NULL) {
                // Create audio decoder resource
                render->adec_res = (av_render_adec_res_t *)media_lib_calloc(1, sizeof(av_render_adec_res_t));
                if (render->adec_res == NULL) {
                    ret = ESP_MEDIA_ERR_NO_MEM;
                    break;
                }
            }
            av_render_adec_res_t *adec_res = render->adec_res;
            adec_cfg_t cfg = {
                .audio_info = *audio_info,
                .frame_cb = av_render_audio_frame_reached,
                .ctx = render,
            };
            ret = set_audio_decoder_output(render, &cfg);
            if (ret != ESP_MEDIA_ERR_OK) {
                break;
            }
            adec_res->adec = adec_open(&cfg);
            if (adec_res->adec == NULL) {
                ESP_LOGE(TAG, "Fail to create audio decoder");
                ret = ESP_MEDIA_ERR_FAIL;
                break;
            }
            adec_res->thread_res.render = render;
            adec_res->thread_res.use_pool = (render->pool_free != NULL);
            // Create thread for audio decoder
            if (audio_need_decode_in_sync(render, audio_info) == false) {
                __atomic_store_n(&render->audio_decoder_exited, 0, __ATOMIC_RELEASE);
                ret = create_thread_res(&adec_res->thread_res, "Adec", adec_body, render->cfg.audio_raw_fifo_size,
                                        ADEC_CLOSED_BITS);
                if (ret != 0) {
                    ESP_LOGE(TAG, "Fail to create thread for ADec");
                    ret = ESP_MEDIA_ERR_FAIL;
                    break;
                }
                // Clear decode in sync flag
                a_render->decode_in_sync = false;
            }
        } else {
            // Save to stream info
            convert_to_audio_frame(audio_info, &a_render->audio_frame_info);
            ESP_LOGI(TAG, "Save pcm frame information");
        }
    } while (0);
    if (ret == ESP_MEDIA_ERR_OK)
        render->audio_stream_info = *audio_info;
    audio_stat_max(&render->audio_stats.stream_init_max_us,
                   (uint32_t)(esp_timer_get_time() - init_started));
    media_lib_mutex_unlock(render->api_lock);
    if (ret != ESP_MEDIA_ERR_OK) {
        ESP_LOGE(TAG, "Fail to add audio stream %d", ret);
        if (render->cfg.nonblocking_audio) {
            av_render_close_audio_input(render);
            if (render->event_cb)
                render->event_cb(AV_RENDER_EVENT_AUDIO_DECODE_ERR, render->event_ctx);
        }
    }
    return ret;
}

int av_render_set_event_cb(av_render_handle_t h, av_render_event_cb cb, void *ctx)
{
    av_render_t *render = (av_render_t *)h;
    if (render == NULL || cb == NULL) {
        return ESP_MEDIA_ERR_INVALID_ARG;
    }
    media_lib_mutex_lock(render->api_lock, MEDIA_LIB_MAX_LOCK_TIME);
    int ret = ESP_MEDIA_ERR_WRONG_STATE;
    render->event_ctx = ctx;
    render->event_cb = cb;
    media_lib_mutex_unlock(render->api_lock);
    return ret;
}

int av_render_set_fixed_frame_info(av_render_handle_t h, av_render_audio_frame_info_t *frame_info)
{
    av_render_t *render = (av_render_t *)h;
    if (render == NULL || frame_info == NULL) {
        return ESP_MEDIA_ERR_INVALID_ARG;
    }
    media_lib_mutex_lock(render->api_lock, MEDIA_LIB_MAX_LOCK_TIME);
    int ret = ESP_MEDIA_ERR_WRONG_STATE;
    render->aud_fix_info = *frame_info;
    media_lib_mutex_unlock(render->api_lock);
    return ret;
}

int av_render_use_data_pool(av_render_handle_t h, av_render_pool_data_free free, void *pool)
{
    av_render_t *render = (av_render_t *)h;
    if (render == NULL || free == NULL) {
        return ESP_MEDIA_ERR_INVALID_ARG;
    }
    render->pool_free = free;
    render->pool = pool;
    return 0;
}

/** 只在每包入口返回前更新固定计数和直方图，不打印、不查询队列。 */
static int audio_receive_result(av_render_t* render, int result, int64_t started) {
    uint32_t* counter = NULL;
    switch (result) {
        case AV_RENDER_AUDIO_OK:
            counter = &render->audio_stats.accepted;
            break;
        case AV_RENDER_AUDIO_FULL:
            counter = &render->audio_stats.full;
            break;
        case AV_RENDER_AUDIO_BUSY:
            counter = &render->audio_stats.busy;
            break;
        case AV_RENDER_AUDIO_CLOSED:
            counter = &render->audio_stats.closed;
            break;
        case AV_RENDER_AUDIO_INVALID:
            counter = &render->audio_stats.invalid;
            break;
        case AV_RENDER_AUDIO_CONFIG:
            counter = &render->audio_stats.config;
            break;
        default:
            counter = &render->audio_stats.state;
            break;
    }
    audio_stat_inc(counter);
    if (render->cfg.audio_stats_enabled) {
        uint32_t us = (uint32_t)(esp_timer_get_time() - started);
        unsigned bucket = 0;
        while (bucket + 1 < AV_RENDER_AUDIO_HIST_BUCKETS && us > (16U << bucket))
            ++bucket;
        audio_stat_inc(&render->audio_stats.callback_hist[bucket]);
        audio_stat_max(&render->audio_stats.callback_max_us, us);
    }
    return result;
}

/** 建链时读取固定接收配置；兼容未启用实时入口的 SDK 调用者。 */
bool av_render_is_nonblocking_audio(av_render_handle_t h) {
    av_render_t* render = h;
    return render && render->cfg.nonblocking_audio;
}

/** api_lock 从检查解码状态一直保护到复制提交，流替换无法释放在途队列。 */
int av_render_try_add_audio_data(av_render_handle_t h, const av_render_audio_data_t* data) {
    av_render_t* render = h;
    if (!render)
        return AV_RENDER_AUDIO_INVALID;
    int64_t started = render->cfg.audio_stats_enabled ? esp_timer_get_time() : 0;
    int result;
    if (!data || !data->data || !data->size ||
        data->size > INT_MAX - sizeof(queued_audio_t) - sizeof(int)) {
        return audio_receive_result(render, AV_RENDER_AUDIO_INVALID, started);
    }
    if (!__atomic_load_n(&render->audio_accepting, __ATOMIC_ACQUIRE)) {
        return audio_receive_result(render, AV_RENDER_AUDIO_CLOSED, started);
    }
    if (media_lib_mutex_lock(render->api_lock, 0) != 0) {
        return audio_receive_result(render, AV_RENDER_AUDIO_BUSY, started);
    }
    if (!__atomic_load_n(&render->audio_accepting, __ATOMIC_ACQUIRE)) {
        result = AV_RENDER_AUDIO_CLOSED;
    } else if (!render->cfg.nonblocking_audio || render->pool_free ||
               render->cfg.audio_render_fifo_size) {
        result = AV_RENDER_AUDIO_CONFIG;
    } else if (!render->a_render_res || render->a_render_res->audio_is_pcm || !render->adec_res ||
               !render->adec_res->adec || !render->adec_res->thread_res.thread ||
               !render->adec_res->thread_res.data_q ||
               __atomic_load_n(&render->audio_decoder_exited, __ATOMIC_ACQUIRE)) {
        result = AV_RENDER_AUDIO_STATE;
    } else {
        queued_audio_t item = {
            .data = *data,
            .enqueue_us = esp_timer_get_time(),
            .generation = __atomic_load_n(&render->audio_generation, __ATOMIC_ACQUIRE),
        };
        // 队列只保存副本；绝不保留 SDK 的借用指针。
        item.data.data = NULL;
        int filled = 0;
        int queued = data_queue_try_send(render->adec_res->thread_res.data_q, &item, sizeof(item),
                                         data->data, (int)data->size, &filled);
        switch (queued) {
            case DATA_QUEUE_OK:
                result = AV_RENDER_AUDIO_OK;
                audio_stat_max(&render->audio_stats.queue_high_water, filled);
                __atomic_store_n(&render->audio_flushed, false, __ATOMIC_RELEASE);
                break;
            case DATA_QUEUE_FULL:
                result = AV_RENDER_AUDIO_FULL;
                break;
            case DATA_QUEUE_BUSY:
                result = AV_RENDER_AUDIO_BUSY;
                break;
            case DATA_QUEUE_CLOSED:
                result = AV_RENDER_AUDIO_CLOSED;
                break;
            default:
                result = AV_RENDER_AUDIO_INVALID;
                break;
        }
    }
    media_lib_mutex_unlock(render->api_lock);
    return audio_receive_result(render, result, started);
}

/** 先撤销入口再推进代次；随后的 flush 在同一 API 锁之后清除所有旧提交。 */
int av_render_close_audio_input(av_render_handle_t h) {
    av_render_t* render = h;
    if (!render)
        return AV_RENDER_AUDIO_INVALID;
    __atomic_store_n(&render->audio_accepting, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&render->audio_pause_until_ms, 0, __ATOMIC_RELEASE);
    __atomic_fetch_add(&render->audio_generation, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n(&render->audio_flushed, false, __ATOMIC_RELEASE);
    return AV_RENDER_AUDIO_OK;
}

/** 仅控制任务调用；PCM 与 sink 已恢复后才打开最后一道接收门。 */
int av_render_open_audio_input(av_render_handle_t h) {
    av_render_t* render = h;
    if (!render)
        return AV_RENDER_AUDIO_INVALID;
    if (media_lib_mutex_lock(render->api_lock, 0) != 0)
        return AV_RENDER_AUDIO_BUSY;
    int ret = AV_RENDER_AUDIO_STATE;
    if (!__atomic_load_n(&render->audio_flush_failed, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&render->audio_flushed, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&render->audio_accepting, 1, __ATOMIC_RELEASE);
        ret = AV_RENDER_AUDIO_OK;
    }
    media_lib_mutex_unlock(render->api_lock);
    return ret;
}

/** 快照只读取原子标量，控制任务持有 renderer 生命周期，不等待媒体队列。 */
int av_render_get_audio_stats(av_render_handle_t h, av_render_audio_stats_t* stats) {
    av_render_t* render = h;
    if (!render || !stats)
        return AV_RENDER_AUDIO_INVALID;
#define LOAD_STAT(name) stats->name = __atomic_load_n(&render->audio_stats.name, __ATOMIC_RELAXED)
    LOAD_STAT(accepted);
    LOAD_STAT(full);
    LOAD_STAT(busy);
    LOAD_STAT(closed);
    LOAD_STAT(stale);
    LOAD_STAT(invalid);
    LOAD_STAT(state);
    LOAD_STAT(config);
    LOAD_STAT(queue_high_water);
    LOAD_STAT(residence_max_us);
    LOAD_STAT(callback_max_us);
    LOAD_STAT(flush_ok);
    LOAD_STAT(flush_timeout);
    LOAD_STAT(stream_init_max_us);
#undef LOAD_STAT
    for (unsigned i = 0; i < AV_RENDER_AUDIO_HIST_BUCKETS; ++i) {
        stats->callback_hist[i] =
            __atomic_load_n(&render->audio_stats.callback_hist[i], __ATOMIC_RELAXED);
    }
    return AV_RENDER_AUDIO_OK;
}

/** 不暴露到产品控制协议；专用诊断入口显式调用，正常接收不自动触发。 */
int av_render_debug_pause_audio(av_render_handle_t h, uint32_t pause_ms) {
    av_render_t* render = h;
    if (!render || (pause_ms != 0 && pause_ms != 100 && pause_ms != 500))
        return AV_RENDER_AUDIO_INVALID;
    if (!render->cfg.nonblocking_audio || !render->cfg.audio_stats_enabled)
        return AV_RENDER_AUDIO_CONFIG;
    __atomic_store_n(&render->audio_pause_until_ms, pause_ms ? get_cur_time() + pause_ms : 0,
                     __ATOMIC_RELEASE);
    return AV_RENDER_AUDIO_OK;
}

int av_render_add_audio_data(av_render_handle_t h, av_render_audio_data_t *audio_data)
{
    av_render_t *render = (av_render_t *)h;
    if (render == NULL || audio_data == NULL) {
        return ESP_MEDIA_ERR_INVALID_ARG;
    }
    if (render->cfg.nonblocking_audio)
        return av_render_try_add_audio_data(h, audio_data);
    media_lib_mutex_lock(render->api_lock, MEDIA_LIB_MAX_LOCK_TIME);
    int ret = 0;
    do {
        av_render_audio_res_t *a_render = render->a_render_res;
        if (a_render == NULL) {
            ret = ESP_MEDIA_ERR_WRONG_STATE;
            break;
        }
        // If no need decode, notify raw data reached directly
        if (a_render->audio_is_pcm) {
            av_render_audio_frame_t audio_frame = {
                .pts = audio_data->pts,
                .data = audio_data->data,
                .size = audio_data->size,
                .eos = audio_data->eos,
            };
            ret = av_render_audio_frame_reached(&audio_frame, render);
            break;
        }
        if (render->adec_res->adec == NULL) {
            ret = ESP_MEDIA_ERR_WRONG_STATE;
            break;
        }
        av_render_adec_res_t *adec = render->adec_res;
        // If decode async send to decode queue
        if (adec->thread_res.thread) {
            media_lib_mutex_unlock(render->api_lock);
            ret = put_to_adec(adec->thread_res.data_q, audio_data, adec->thread_res.use_pool);
            if (ret != 0) {
                if (render->pool_free && audio_data->data) {
                    render->pool_free(audio_data->data, render->pool);
                }
            }
            return ret;
        } else {
            ret = decode_audio(adec, audio_data);
        }
    } while (0);
    if (render->pool_free && audio_data->data) {
        render->pool_free(audio_data->data, render->pool);
    }
    media_lib_mutex_unlock(render->api_lock);
    return ret;
}

int av_render_set_audio_threshold(av_render_handle_t h, uint32_t audio_threshold)
{
    av_render_t *render = (av_render_t *)h;
    if (render == NULL) {
        return -1;
    }
    media_lib_mutex_lock(render->api_lock, MEDIA_LIB_MAX_LOCK_TIME);
    if (render->cfg.audio_render_fifo_size == 0) {
        ESP_LOGW(TAG, "Not support set audio threshold without render fifo");
    } else {
        uint32_t top_limit = render->cfg.audio_render_fifo_size / 2;
        if (audio_threshold > top_limit) {
            render->audio_threshold = top_limit;
        } else {
            render->audio_threshold = audio_threshold;
        }
        ESP_LOGE(TAG, "Set audio threshold %d", (int)render->audio_threshold);
    }
    media_lib_mutex_unlock(render->api_lock);
    return 0;
}

bool av_render_audio_fifo_enough(av_render_handle_t h, av_render_audio_data_t *audio_data)
{
    av_render_t *render = (av_render_t *)h;
    if (render == NULL || audio_data == NULL) {
        return false;
    }
    media_lib_mutex_lock(render->api_lock, MEDIA_LIB_MAX_LOCK_TIME);
    av_render_audio_res_t *a_render = render->a_render_res;
    int need_size = sizeof(queued_audio_t) + audio_data->size;
    bool enough = false;
    do {
        if (a_render == NULL) {
            break;
        }
        if (render->adec_res && render->adec_res->thread_res.data_q) {
            if (render->adec_res->thread_res.use_pool) {
                need_size -= audio_data->size;
            }
            int avail = data_queue_get_available(render->adec_res->thread_res.data_q);
            enough = (need_size <= avail);
            break;
        }
        if (a_render->thread_res.data_q) {
            int avail = data_queue_get_available(a_render->thread_res.data_q);
            enough = (need_size <= avail);
            break;
        }
        // Data directly write to render
        enough = true;
    } while (0);
    media_lib_mutex_unlock(render->api_lock);
    return enough;
}

int av_render_get_audio_fifo_level(av_render_handle_t h, av_render_fifo_stat_t *fifo_stat)
{
    av_render_t *render = (av_render_t *)h;
    if (render == NULL) {
        return -1;
    }
    media_lib_mutex_lock(render->api_lock, MEDIA_LIB_MAX_LOCK_TIME);
    memset(fifo_stat, 0, sizeof(av_render_fifo_stat_t));
    av_render_audio_res_t *a_render = render->a_render_res;
    if (a_render) {
        if (render->adec_res && render->adec_res->thread_res.data_q) {
            data_queue_query(render->adec_res->thread_res.data_q, &fifo_stat->q_num, &fifo_stat->data_size);
        }
        if (a_render->thread_res.data_q) {
            data_queue_query(a_render->thread_res.data_q, &fifo_stat->render_q_num, &fifo_stat->render_data_size);
        }
    }
    media_lib_mutex_unlock(render->api_lock);
    return 0;
}

/** 剩余预算向上取整到毫秒，所有等待共享同一单调截止时刻。 */
static uint32_t audio_deadline_left(int64_t deadline) {
    int64_t left = deadline - esp_timer_get_time();
    return left > 0 ? (uint32_t)((left + 999) / 1000) : 0;
}

/** 只供控制任务调用；消息成功后补一项空数据唤醒等待收包的 Adec。 */
static int send_audio_control_timeout(av_render_thread_res_t* res, av_render_msg_t* msg,
                                      int64_t deadline) {
    // 唯一控制任务串行投递。队列满时先释放标记，允许消费已有的控制消息。
    int ret;
    for (;;) {
        __atomic_store_n(&res->posting_control, 1, __ATOMIC_RELEASE);
        ret = msg_q_try_send(res->msg_q, msg, sizeof(*msg));
        if (ret == 0) break;
        __atomic_store_n(&res->posting_control, 0, __ATOMIC_RELEASE);
        if (ret != 1) return AV_RENDER_AUDIO_STATE;
        if (!audio_deadline_left(deadline)) return AV_RENDER_AUDIO_TIMEOUT;
        media_lib_thread_sleep(1);
    }
    queued_audio_t wake = {0};
    do {
        ret = data_queue_try_send(res->data_q, &wake, sizeof(wake), NULL, 0, NULL);
        if (ret != DATA_QUEUE_BUSY || !audio_deadline_left(deadline)) break;
        media_lib_thread_sleep(1);
    } while (true);
    __atomic_store_n(&res->posting_control, 0, __ATOMIC_RELEASE);
    // 满队列已有数据可唤醒解码线程。
    if (ret == DATA_QUEUE_OK || ret == DATA_QUEUE_FULL) return AV_RENDER_AUDIO_OK;
    return ret == DATA_QUEUE_BUSY ? AV_RENDER_AUDIO_TIMEOUT : AV_RENDER_AUDIO_STATE;
}

/** PCM 停止先解除解码输出等待，再由 Adec 自己清空并确认，超时绝不重新接收。 */
int av_render_flush_audio_timeout(av_render_handle_t h, uint32_t timeout_ms) {
    av_render_t* render = h;
    if (!render || !timeout_ms || timeout_ms > INT_MAX)
        return AV_RENDER_AUDIO_INVALID;
    av_render_close_audio_input(render);
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    if (media_lib_mutex_lock(render->api_lock, timeout_ms) != 0) {
        __atomic_store_n(&render->audio_flush_failed, true, __ATOMIC_RELEASE);
        audio_stat_inc(&render->audio_stats.flush_timeout);
        return AV_RENDER_AUDIO_TIMEOUT;
    }
    int ret = AV_RENDER_AUDIO_OK;
    av_render_thread_res_t* res = render->adec_res ? &render->adec_res->thread_res : NULL;
    if (__atomic_load_n(&render->audio_flush_failed, __ATOMIC_ACQUIRE)) {
        ret = AV_RENDER_AUDIO_TIMEOUT;
    } else if (!render->cfg.nonblocking_audio || render->cfg.audio_render_fifo_size) {
        ret = AV_RENDER_AUDIO_CONFIG;
    } else if (res && res->thread) {
        uint32_t bits = res->wait_bits << FLUSH_SHIFT_BITS;
        media_lib_event_group_clr_bits(render->event_group, bits);
        av_render_msg_t msg = {.type = AV_RENDER_MSG_FLUSH};
        ret = send_audio_control_timeout(res, &msg, deadline);
        if (ret == AV_RENDER_AUDIO_OK) {
            uint32_t left = audio_deadline_left(deadline);
            uint32_t received =
                left ? media_lib_event_group_wait_bits(render->event_group, bits, left) : 0;
            if ((received & bits) != bits)
                ret = AV_RENDER_AUDIO_TIMEOUT;
            else
                media_lib_event_group_clr_bits(render->event_group, bits);
        }
    } else if (res) {
        // 非预期退出不能伪装为 flush 成功；退出确认后由停止路径统一销毁。
        ret = AV_RENDER_AUDIO_STATE;
    }
    if (ret == AV_RENDER_AUDIO_OK) {
        __atomic_store_n(&render->audio_flushed, true, __ATOMIC_RELEASE);
        if (render->a_render_res)
            render->a_render_res->audio_rendered = false;
        audio_stat_inc(&render->audio_stats.flush_ok);
    } else {
        __atomic_store_n(&render->audio_flush_failed, true, __ATOMIC_RELEASE);
        if (ret == AV_RENDER_AUDIO_TIMEOUT)
            audio_stat_inc(&render->audio_stats.flush_timeout);
    }
    media_lib_mutex_unlock(render->api_lock);
    return ret;
}

int av_render_reset(av_render_handle_t h)
{
    av_render_t *render = (av_render_t *)h;
    if (render == NULL) {
        return ESP_MEDIA_ERR_INVALID_ARG;
    }
    if (render->cfg.nonblocking_audio)
        av_render_close_audio_input(h);
    int64_t deadline = esp_timer_get_time() + 1000000;
    if (media_lib_mutex_lock(render->api_lock,
                             render->cfg.nonblocking_audio ? 1000 : MEDIA_LIB_MAX_LOCK_TIME) != 0) {
        return AV_RENDER_AUDIO_TIMEOUT;
    }
    // wait thread quit
    av_render_msg_t msg = {
        .type = AV_RENDER_MSG_CLOSE,
    };
    int recv_bits = 0;
    // Wait for all thread to quit, run 2 times to avoid render thread creating during closing
    for (int i = 0; i < 2; i++) {
        int wait_bits = 0;
        if (render->adec_res && render->adec_res->thread_res.thread) {
            if ((recv_bits & render->adec_res->thread_res.wait_bits) == 0) {
                wait_bits |= render->adec_res->thread_res.wait_bits;
                if (render->cfg.nonblocking_audio) {
                    int ret =
                        send_audio_control_timeout(&render->adec_res->thread_res, &msg, deadline);
                    if (ret != AV_RENDER_AUDIO_OK) {
                        media_lib_mutex_unlock(render->api_lock);
                        return ret;
                    }
                } else {
                    send_msg_to_thread(&render->adec_res->thread_res, sizeof(queued_audio_t), &msg);
                }
            }
        }
        if (render->a_render_res && render->a_render_res->thread_res.thread) {
            if ((recv_bits & render->a_render_res->thread_res.wait_bits) == 0) {
                wait_bits |= render->a_render_res->thread_res.wait_bits;
                send_msg_to_thread(&render->a_render_res->thread_res, sizeof(av_render_audio_frame_t), &msg);
            }
        }
        if (wait_bits == 0) {
            break;
        }
        uint32_t received = media_lib_event_group_wait_bits(render->event_group, wait_bits,
                                                            render->cfg.nonblocking_audio
                                                                ? audio_deadline_left(deadline)
                                                                : MEDIA_LIB_MAX_LOCK_TIME);
        if ((received & wait_bits) != wait_bits) {
            media_lib_mutex_unlock(render->api_lock);
            return AV_RENDER_AUDIO_TIMEOUT;
        }
        media_lib_event_group_clr_bits(render->event_group, wait_bits);
        recv_bits |= wait_bits;
    }
    ESP_LOGI(TAG, "Close done");
    // Close decoder
    if (render->adec_res) {
        if (render->adec_res->adec) {
            adec_close(render->adec_res->adec);
            render->adec_res->adec = NULL;
        }
        destroy_thread_res(&render->adec_res->thread_res);
        media_lib_free(render->adec_res);
        render->adec_res = NULL;
    }
    // close render resource
    if (render->a_render_res) {
        destroy_thread_res(&render->a_render_res->thread_res);
        if (render->a_render_res->resample_handle) {
            audio_resample_close(render->a_render_res->resample_handle);
            render->a_render_res->resample_handle = NULL;
        }
        media_lib_free(render->a_render_res);
        render->a_render_res = NULL;
    }
    // Close for render
    if (render->cfg.audio_render) {
        audio_render_close(render->cfg.audio_render);
    }
    media_lib_mutex_unlock(render->api_lock);
    return 0;
}

int av_render_close(av_render_handle_t h)
{
    av_render_t *render = (av_render_t *)h;
    if (render == NULL) {
        return ESP_MEDIA_ERR_INVALID_ARG;
    }
    int ret = av_render_reset(h);
    if (ret != 0)
        return ret;
    if (render->event_group) {
        media_lib_event_group_destroy(render->event_group);
    }
    if (render->api_lock) {
        media_lib_mutex_destroy(render->api_lock);
    }
    media_lib_free(render);
    return ESP_MEDIA_ERR_OK;
}
