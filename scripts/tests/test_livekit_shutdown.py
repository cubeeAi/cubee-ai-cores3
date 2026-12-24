"""编译生产 engine 销毁路径，检查回调生产者的生命周期屏障。"""
import subprocess
import tempfile
import unittest
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]


class LivekitShutdownTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp=tempfile.TemporaryDirectory()
        path=Path(cls.temp.name)
        source=(ROOT/'third_party/livekit/core/engine.c').read_text()
        cleanup=source[source.index('static void cleanup_previous_connection('):source.index('// MARK: - State: Disconnected')]
        destroy=source[source.index('engine_err_t engine_destroy('):source.index('engine_err_t engine_connect(')]
        (path/'driver.cc').write_text(r"""
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
using engine_handle_t=void*;
using peer_handle_t=void*;
using engine_err_t=int;
constexpr int ENGINE_ERR_INVALID_ARG=-1,ENGINE_ERR_NONE=0,pdTRUE=1;
constexpr int ENGINE_TASK_JOIN_TIMEOUT_MS=30000;
struct engine_event_t { int type; };
constexpr int _EV_STOP=1;
struct engine_t {
    bool is_running=true;
    void* task_handle=nullptr;
    void* task_done_sem=nullptr;
    void* timer=nullptr;
    void* media_stream_done=nullptr;
    void* signal_handle=nullptr;
    peer_handle_t pub_peer_handle=nullptr,sub_peer_handle=nullptr;
    void* event_queue=nullptr;
    char* server_url=nullptr;
    char* token=nullptr;
    struct { int x; } session;
};
static engine_t* current;
static int active_peers,disconnected,queue_deletes,freed;
static bool timeout_mode;
int pdMS_TO_TICKS(int n) { return n; }
bool event_enqueue(engine_t*,const engine_event_t* event,bool front) {
    assert(event->type==_EV_STOP && front); return true;
}
void media_stream_end(engine_t*) {}
void signal_close(void*) {}
void signal_destroy(void*) {}
void peer_disconnect(peer_handle_t) { --active_peers; ++disconnected; }
void peer_destroy(peer_handle_t) {}
void _disconnect_and_destroy_peer(peer_handle_t* peer) {
    if(!peer || !*peer) return;
    peer_disconnect(*peer);peer_destroy(*peer);*peer=nullptr;
}
void destroy_peer_connections(engine_t* eng) {
    _disconnect_and_destroy_peer(&eng->pub_peer_handle);
    _disconnect_and_destroy_peer(&eng->sub_peer_handle);
}
void flush_event_queue(engine_t*) {}
void vQueueDelete(void*) { assert(active_peers==0); ++queue_deletes; }
void vSemaphoreDelete(void*) {}
void xTimerDelete(void*,int) {}
constexpr int portMAX_DELAY=-1;
[[noreturn]] void esp_system_abort(const char*) { throw std::runtime_error("abort"); }
void tracked_free(void* ptr) {
    assert(active_peers==0);++freed;std::free(ptr);
}
void safe_free(char*& ptr) { std::free(ptr);ptr=nullptr; }
#define SAFE_FREE(ptr) safe_free(ptr)
"""+cleanup+r"""
int xSemaphoreTake(void*,int wait) {
    assert(wait==ENGINE_TASK_JOIN_TIMEOUT_MS);
    if(timeout_mode) return 0;
    cleanup_previous_connection(current);
    return pdTRUE;
}
#define free tracked_free
"""+destroy+r"""
#undef free
int main(int argc,char** argv) {
    assert(argc==2);
    const std::string mode=argv[1];
    auto* eng=static_cast<engine_t*>(std::calloc(1,sizeof(engine_t)));
    current=eng;
    eng->pub_peer_handle=reinterpret_cast<void*>(1);
    eng->sub_peer_handle=reinterpret_cast<void*>(2);
    eng->event_queue=reinterpret_cast<void*>(3);
    eng->signal_handle=reinterpret_cast<void*>(4);
    active_peers=2;
    if(mode!="partial") {
        eng->task_handle=reinterpret_cast<void*>(5);
        eng->task_done_sem=reinterpret_cast<void*>(6);
    }
    if(mode=="timeout") {
        timeout_mode=true;
        try { engine_destroy(eng); assert(false); }
        catch(const std::runtime_error&) {}
        assert(freed==0 && queue_deletes==0 && active_peers==2);
        std::free(eng);
    } else {
        assert(engine_destroy(eng)==ENGINE_ERR_NONE);
        assert(disconnected==2 && queue_deletes==1 && freed==1);
    }
    std::cout << "ok";
}
""",encoding='utf-8')
        cls.binary=path/'shutdown'
        # 保留生产 C 的 compound literal；GNU C++ 用于异常替身检查不可返回的 abort。
        result=subprocess.run(['g++','-std=gnu++17','-fpermissive','-Wall','-Wextra',
                               str(path/'driver.cc'),'-o',str(cls.binary)],capture_output=True,text=True)
        if result.returncode: raise AssertionError(result.stderr)

    @classmethod
    def tearDownClass(cls): cls.temp.cleanup()

    def test_callback_producers_stop_before_free(self):
        for mode in ('normal','partial','timeout'):
            with self.subTest(mode=mode):
                result=subprocess.run([str(self.binary),mode],capture_output=True,text=True,timeout=3)
                self.assertEqual(result.returncode,0,result.stderr)
                self.assertEqual(result.stdout,'ok')

if __name__=='__main__': unittest.main()
