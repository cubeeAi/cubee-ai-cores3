"""编译真实队列与 AVRender 入口，验证背压隔离、包所有权和有期限的生命周期。"""

import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def function(source, name):
    """从生产 C 文件取完整函数，测试替身只覆盖 OS、时钟和解码器。"""
    match = re.search(r"^(?:static )?(?:int|void|uint32_t) " + name + r"\([^;]*?\)\s*\{", source, re.M)
    if not match:
        raise AssertionError(name)
    depth, end = 1, match.end()
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end] + "\n"


SAL = r'''
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
#include <unistd.h>
typedef void *media_lib_mutex_handle_t, *media_lib_event_grp_handle_t, *media_lib_thread_handle_t;
#define MEDIA_LIB_MAX_LOCK_TIME UINT32_MAX
typedef struct { pthread_mutex_t lock; pthread_cond_t cv; uint32_t bits; } host_event;
static inline struct timespec after_ms(uint32_t ms) {
    struct timespec t; clock_gettime(CLOCK_REALTIME,&t);
    t.tv_sec+=ms/1000; t.tv_nsec+=(long)(ms%1000)*1000000;
    if(t.tv_nsec>=1000000000) { ++t.tv_sec; t.tv_nsec-=1000000000; } return t;
}
static inline int media_lib_mutex_create(void **out) {
    pthread_mutex_t *m=malloc(sizeof(*m)); pthread_mutexattr_t a;
    pthread_mutexattr_init(&a); pthread_mutexattr_settype(&a,PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(m,&a); pthread_mutexattr_destroy(&a); *out=m; return 0;
}
static inline int media_lib_mutex_lock(void *m,uint32_t ms) {
    if(!ms) return pthread_mutex_trylock(m);
    if(ms==UINT32_MAX) return pthread_mutex_lock(m);
    struct timespec t=after_ms(ms); return pthread_mutex_timedlock(m,&t);
}
static inline int media_lib_mutex_unlock(void *m) { return pthread_mutex_unlock(m); }
static inline void media_lib_mutex_destroy(void *m) { pthread_mutex_destroy(m); free(m); }
static inline int media_lib_event_group_create(void **out) {
    host_event *e=calloc(1,sizeof(*e)); pthread_mutex_init(&e->lock,NULL);
    pthread_cond_init(&e->cv,NULL); *out=e; return 0;
}
static inline uint32_t media_lib_event_group_set_bits(void *p,uint32_t bits) {
    host_event *e=p; pthread_mutex_lock(&e->lock); e->bits|=bits;
    pthread_cond_broadcast(&e->cv); uint32_t r=e->bits; pthread_mutex_unlock(&e->lock); return r;
}
static inline uint32_t media_lib_event_group_clr_bits(void *p,uint32_t bits) {
    host_event *e=p; pthread_mutex_lock(&e->lock); uint32_t r=e->bits; e->bits&=~bits;
    pthread_mutex_unlock(&e->lock); return r;
}
static inline uint32_t media_lib_event_group_wait_bits(void *p,uint32_t bits,uint32_t ms) {
    host_event *e=p; pthread_mutex_lock(&e->lock); struct timespec t=after_ms(ms);
    while((e->bits&bits)!=bits && ms) {
        int r=ms==UINT32_MAX ? pthread_cond_wait(&e->cv,&e->lock) : pthread_cond_timedwait(&e->cv,&e->lock,&t);
        if(r==ETIMEDOUT) break;
    }
    uint32_t r=e->bits; pthread_mutex_unlock(&e->lock); return r;
}
static inline void media_lib_event_group_destroy(void *p) {
    host_event *e=p; pthread_mutex_destroy(&e->lock); pthread_cond_destroy(&e->cv); free(e);
}
static inline void media_lib_thread_sleep(int ms) { usleep(ms*1000); }
static inline void media_lib_thread_destroy(void *p) { (void)p; }
#define media_lib_malloc malloc
#define media_lib_calloc calloc
#define media_lib_free free
'''

DRIVER = r'''
#include <assert.h>
#include <limits.h>
#include <stdatomic.h>
#include "media_lib_os.h"
#include "data_queue.h"
#include "msg_q.h"
#include "av_render.h"
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define FLUSH_SHIFT_BITS 4
#define ADEC_CLOSED_BITS 1
#define RETURN_ON_FAIL(ret) if(ret) return ret
#define _SET_BITS(g,b) media_lib_event_group_set_bits(g,b)
typedef void *adec_handle_t, *vdec_handle_t, *color_convert_table_t, *audio_resample_handle_t;
static int64_t offset_us;
static atomic_int decoded;
static int64_t esp_timer_get_time(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t);
    return t.tv_sec*1000000LL+t.tv_nsec/1000+offset_us;
}
'''

SCENARIOS = r'''
typedef struct { void *mutex; atomic_int ready,release; } held_lock;
static void *hold(void *arg) {
    held_lock *h=arg; media_lib_mutex_lock(h->mutex,UINT32_MAX); atomic_store(&h->ready,1);
    while(!atomic_load(&h->release)) usleep(100);
    media_lib_mutex_unlock(h->mutex); return NULL;
}
static pthread_t lock_elsewhere(held_lock *h,void *mutex) {
    memset(h,0,sizeof(*h)); h->mutex=mutex; pthread_t t; pthread_create(&t,NULL,hold,h);
    while(!atomic_load(&h->ready)) usleep(100); return t;
}
static void release_lock(held_lock *h,pthread_t t) { atomic_store(&h->release,1); pthread_join(t,NULL); }
static void consume(data_queue_t *q,const void *expected,int length) {
    void *p; int n; assert(data_queue_read_lock(q,&p,&n)==0 && n==length);
    assert(memcmp(p,expected,n)==0); data_queue_read_unlock(q);
}
typedef struct { data_queue_t *q; atomic_int entered,done; } legacy_writer;
static void *legacy_send(void *arg) {
    legacy_writer *w=arg; atomic_store(&w->entered,1);
    void *p=data_queue_get_buffer(w->q,8); assert(p); memset(p,11,8);
    assert(data_queue_send_buffer(w->q,8)==0); atomic_store(&w->done,1); return NULL;
}
static void queue_boundaries(void) {
    data_queue_t *q=data_queue_init(64); char data[60]; memset(data,7,sizeof(data));
    assert(data_queue_try_send(NULL,data,1,NULL,0,NULL)==DATA_QUEUE_INVALID);
    assert(data_queue_try_send(q,NULL,1,NULL,0,NULL)==DATA_QUEUE_INVALID);
    assert(data_queue_try_send(q,data,-1,NULL,0,NULL)==DATA_QUEUE_INVALID);
    assert(data_queue_try_send(q,data,INT_MAX,data,1,NULL)==DATA_QUEUE_INVALID);
    assert(data_queue_try_send(q,data,61,NULL,0,NULL)==DATA_QUEUE_INVALID);
    assert(data_queue_try_send(q,NULL,0,NULL,0,NULL)==DATA_QUEUE_INVALID);
    for(int i=0;i<2;++i) {
        held_lock h; pthread_t t=lock_elsewhere(&h,i?q->lock:q->write_lock);
        int64_t start=esp_timer_get_time();
        assert(data_queue_try_send(q,data,1,NULL,0,NULL)==DATA_QUEUE_BUSY);
        assert(esp_timer_get_time()-start<50000); release_lock(&h,t);
        assert(data_queue_try_send(q,data,1,NULL,0,NULL)==0); consume(q,data,1);
    }
    assert(data_queue_try_send(q,data,60,NULL,0,NULL)==0);
    int wp=q->wp,rp=q->rp,fill=q->fill_end,used=q->filled;
    assert(data_queue_try_send(q,data,1,NULL,0,NULL)==DATA_QUEUE_FULL);
    assert(q->wp==wp && q->rp==rp && q->fill_end==fill && q->filled==used);
    consume(q,data,60);
    assert(data_queue_try_send(q,data,60,NULL,0,NULL)==0);
    assert(data_queue_consume_all(q)==0 && q->filled==0);
    // 成功复制后的借用源可以立即改写；头和负载仍是同一完整队列项。
    char original[7]={1,2,3,4,5,6,7};
    assert(data_queue_try_send(q,original,3,original+3,4,NULL)==0);
    memset(original,0,sizeof(original)); char expected[7]={1,2,3,4,5,6,7}; consume(q,expected,7);
    void *legacy=data_queue_get_buffer(q,8); assert(legacy); memset(legacy,9,8);
    assert(data_queue_send_buffer(q,8)==0); char old[8]; memset(old,9,8); consume(q,old,8);
    // 原阻塞生产者仍等待消费，新入口遇到其写锁则立即返回 busy。
    assert(data_queue_try_send(q,data,60,NULL,0,NULL)==0);
    legacy_writer w={.q=q}; pthread_t writer; pthread_create(&writer,NULL,legacy_send,&w);
    while(!atomic_load(&w.entered)) usleep(100);
    usleep(10000); assert(!atomic_load(&w.done));
    assert(data_queue_try_send(q,data,1,NULL,0,NULL)==DATA_QUEUE_BUSY);
    consume(q,data,60); pthread_join(writer,NULL); memset(old,11,8); consume(q,old,8);
    data_queue_wakeup(q); assert(data_queue_try_send(q,data,1,NULL,0,NULL)==DATA_QUEUE_CLOSED);
    data_queue_deinit(q);
}
static void wraparound(void) {
    data_queue_t *q=data_queue_init(128); unsigned seed=123;
    struct { int size; unsigned char bytes[60]; } items[6000]; int first=0,last=0;
    for(int step=0;step<5000;++step) {
        seed=seed*1103515245U+12345;
        if(first<last && (seed&3)==0) { consume(q,items[first].bytes,items[first].size); ++first; }
        else {
            int size=1+(seed>>8)%60; unsigned char bytes[60]; memset(bytes,step%251,size);
            int wp=q->wp,rp=q->rp,fill=q->fill_end,used=q->filled;
            int ret=data_queue_try_send(q,bytes,size/2,bytes+size/2,size-size/2,NULL);
            if(ret==0) { items[last].size=size; memcpy(items[last++].bytes,bytes,size); }
            else { assert(ret==DATA_QUEUE_FULL); assert(q->wp==wp && q->rp==rp && q->fill_end==fill && q->filled==used); }
        }
        assert(q->filled<=q->size && q->filled>=0);
    }
    while(first<last) { consume(q,items[first].bytes,items[first].size); ++first; }
    assert(q->filled==0); data_queue_deinit(q);
}
static void *worker(void *p) { render_thread(p); return NULL; }
static void setup(av_render_t *r,av_render_adec_res_t *a,av_render_audio_res_t *out,int capacity) {
    memset(r,0,sizeof(*r)); memset(a,0,sizeof(*a)); memset(out,0,sizeof(*out));
    r->cfg.nonblocking_audio=true; r->cfg.audio_stats_enabled=true; r->cfg.audio_max_residence_ms=200;
    r->audio_accepting=1; r->audio_generation=1; r->adec_res=a; r->a_render_res=out;
    media_lib_mutex_create(&r->api_lock); media_lib_event_group_create(&r->event_group);
    a->adec=(void*)1; a->thread_res.thread=(void*)1; a->thread_res.render=r;
    a->thread_res.wait_bits=1; a->thread_res.data_q=data_queue_init(capacity);
    a->thread_res.msg_q=msg_q_create(4,sizeof(av_render_msg_t)); a->thread_res.render_body=adec_body;
}
static void cleanup(av_render_t *r) {
    msg_q_destroy(r->adec_res->thread_res.msg_q); data_queue_deinit(r->adec_res->thread_res.data_q);
    media_lib_event_group_destroy(r->event_group); media_lib_mutex_destroy(r->api_lock);
}
static void receiver(void) {
    av_render_t r; av_render_adec_res_t a; av_render_audio_res_t out; setup(&r,&a,&out,256);
    uint8_t bytes[23]; memset(bytes,17,sizeof(bytes));
    av_render_audio_data_t data={.pts=9876,.data=bytes,.size=sizeof(bytes)};
    assert(av_render_try_add_audio_data(&r,&data)==0); memset(bytes,0,sizeof(bytes));
    queued_audio_t item; assert(read_for_adec(a.thread_res.data_q,&item,false)==0);
    assert(item.data.pts==9876 && item.data.size==sizeof(bytes) && item.generation==1);
    for(unsigned i=0;i<sizeof(bytes);++i) assert(item.data.data[i]==17);
    data_queue_read_unlock(a.thread_res.data_q);
    held_lock h; pthread_t t=lock_elsewhere(&h,r.api_lock);
    assert(av_render_try_add_audio_data(&r,&data)==AV_RENDER_AUDIO_BUSY); release_lock(&h,t);
    int accepted=0; while(av_render_try_add_audio_data(&r,&data)==0) ++accepted;
    assert(accepted>0 && r.audio_stats.full==1 && r.audio_stats.queue_high_water<=256);
    data_queue_consume_all(a.thread_res.data_q);
    assert(av_render_try_add_audio_data(&r,&data)==0); offset_us+=300000;
    int before=decoded; assert(adec_body(&a.thread_res,false)==0); assert(decoded==before && r.audio_stats.stale==1);
    offset_us=0;
    assert(av_render_try_add_audio_data(&r,&data)==0); av_render_close_audio_input(&r);
    assert(av_render_try_add_audio_data(&r,&data)==AV_RENDER_AUDIO_CLOSED);
    assert(adec_body(&a.thread_res,false)==0 && decoded==before && r.audio_stats.stale==2);
    pthread_t task; pthread_create(&task,NULL,worker,&a.thread_res);
    assert(av_render_flush_audio_timeout(&r,100)==0); assert(av_render_open_audio_input(&r)==0);
    // 消费者与第一帧可能同时取得队列锁。零等待接口只允许此时返回 BUSY。
    int result; int64_t deadline=esp_timer_get_time()+100000;
    while((result=av_render_try_add_audio_data(&r,&data))==AV_RENDER_AUDIO_BUSY &&
          esp_timer_get_time()<deadline) usleep(100);
    assert(result==0);
    av_render_close_audio_input(&r); av_render_msg_t close={.type=AV_RENDER_MSG_CLOSE};
    assert(send_audio_control_timeout(&a.thread_res,&close,esp_timer_get_time()+100000)==0);
    pthread_join(task,NULL); assert(a.thread_res.data_q->filled==0); cleanup(&r);
}
static void timeout_case(int mode) {
    av_render_t r; av_render_adec_res_t a; av_render_audio_res_t out; setup(&r,&a,&out,256);
    held_lock h; pthread_t held;
    if(mode==1) {
        av_render_msg_t m={.type=AV_RENDER_MSG_PAUSE};
        for(int i=0;i<4;++i) assert(msg_q_try_send(a.thread_res.msg_q,&m,sizeof(m))==0);
    }
    if(mode==2 || mode==3) held=lock_elsewhere(&h,mode==2?a.thread_res.data_q->lock:r.api_lock);
    int64_t started=esp_timer_get_time();
    assert(av_render_flush_audio_timeout(&r,30)==AV_RENDER_AUDIO_TIMEOUT);
    assert(esp_timer_get_time()-started<150000);
    if(mode==2 || mode==3) release_lock(&h,held);
    assert(!r.audio_accepting && r.audio_flush_failed && r.audio_stats.flush_timeout==1);
    assert(av_render_open_audio_input(&r)!=0);
    // 延迟确认也不能恢复已超时实例；保留对象直到真正收回消费者。
    pthread_t task; pthread_create(&task,NULL,worker,&a.thread_res);
    av_render_msg_t close={.type=AV_RENDER_MSG_CLOSE};
    assert(send_audio_control_timeout(&a.thread_res,&close,esp_timer_get_time()+100000)==0);
    pthread_join(task,NULL); assert(av_render_open_audio_input(&r)!=0); cleanup(&r);
}
static void fault_pause(int ms) {
    av_render_t r; av_render_adec_res_t a; av_render_audio_res_t out; setup(&r,&a,&out,8192);
    uint8_t payload[50]={1}; av_render_audio_data_t data={.data=payload,.size=sizeof(payload)};
    assert(av_render_debug_pause_audio(&r,ms)==0);
    int before=decoded;
    pthread_t task; pthread_create(&task,NULL,worker,&a.thread_res);
    assert(av_render_try_add_audio_data(&r,&data)==0);
    // 暂停真实消费者时仍可立即尝试满队列；每次函数不等待消费。
    int64_t start=esp_timer_get_time(); int ret;
    do { ret=av_render_try_add_audio_data(&r,&data); } while(ret==0 || ret==AV_RENDER_AUDIO_BUSY);
    assert(ret==AV_RENDER_AUDIO_FULL && esp_timer_get_time()-start<50000);
    assert(r.audio_stats.queue_high_water<=8192);
    if(ms==100) {
        int64_t deadline=esp_timer_get_time()+500000;
        while(decoded==before && esp_timer_get_time()<deadline) usleep(1000);
        assert(decoded>before);
    }
    start=esp_timer_get_time();
    assert(av_render_flush_audio_timeout(&r,100)==0);
    assert(esp_timer_get_time()-start<150000);
    av_render_msg_t close={.type=AV_RENDER_MSG_CLOSE};
    assert(send_audio_control_timeout(&a.thread_res,&close,esp_timer_get_time()+100000)==0);
    pthread_join(task,NULL); cleanup(&r);
}
int main(int argc,char **argv) {
    assert(argc==2);
    if(!strcmp(argv[1],"queue")) queue_boundaries();
    else if(!strcmp(argv[1],"wrap")) wraparound();
    else if(!strcmp(argv[1],"receive")) for(int i=0;i<32;++i) receiver();
    else if(!strcmp(argv[1],"pause")) { fault_pause(100); fault_pause(500); }
    else for(int i=0;i<4;++i) timeout_case(i);
    return 0;
}
'''


class DownlinkNonblockingTest(unittest.TestCase):
    """确定性故障注入只证明本机并发语义，不替代真实 RTC 与扬声器验收。"""

    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        path = Path(cls.temp.name)
        (path / 'media_lib_os.h').write_text(SAL)
        (path / 'media_lib_err.h').write_text('#pragma once\n#define ESP_MEDIA_ERR_INVALID_ARG -1\n')
        source = (ROOT / 'third_party/av_render/src/av_render.c').read_text()
        start = source.index('typedef enum {\n    AV_RENDER_MSG_NONE')
        end = source.index('typedef enum {\n    AV_RENDER_DUMP_ADEC_DATA')
        code = DRIVER + source[start:end]
        code += function(source, 'get_cur_time')
        for name in ('audio_stat_inc', 'audio_stat_max', 'put_to_adec', 'read_for_adec'):
            code += function(source, name)
        code += 'static int decode_audio(av_render_adec_res_t *a,av_render_audio_data_t *d) { (void)a; (void)d; ++decoded; return 0; }\n'
        for name in (
            'adec_body', 'render_consume_all', 'render_thread',
            'audio_receive_result', 'av_render_try_add_audio_data',
            'av_render_close_audio_input', 'av_render_open_audio_input', 'av_render_get_audio_stats',
            'av_render_debug_pause_audio',
            'audio_deadline_left', 'send_audio_control_timeout', 'av_render_flush_audio_timeout',
        ):
            if name == 'render_thread':
                code += 'static const char *msg_to_str(av_render_msg_type_t m) { (void)m; return ""; }\n'
            code += function(source, name)
        (path / 'driver.c').write_text(code + SCENARIOS)
        utils = ROOT / 'third_party/media_lib_utils'
        cls.binary = path / 'downlink'
        command = [
            'gcc', '-std=gnu11', '-pthread', '-Wall', '-Wextra', '-Wno-sign-compare',
            '-Wno-unused-function', '-Wno-unused-variable', '-g', '-fsanitize=address',
            '-I', str(path), '-I', str(utils / 'include'),
            '-I', str(ROOT / 'third_party/av_render/include'),
            str(path / 'driver.c'), str(utils / 'src/data_queue.c'), str(utils / 'src/msg_q.c'),
            '-o', str(cls.binary),
        ]
        compiled = subprocess.run(command, capture_output=True, text=True)
        if compiled.returncode:
            raise AssertionError(compiled.stderr)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def test_production_queue_and_receiver(self):
        for mode in ('queue', 'wrap', 'receive', 'timeout', 'pause'):
            with self.subTest(mode=mode):
                result = subprocess.run([str(self.binary), mode], capture_output=True, text=True, timeout=4)
                self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == '__main__':
    unittest.main()
