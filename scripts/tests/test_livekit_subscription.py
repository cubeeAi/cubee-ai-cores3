"""编译生产订阅入口，回归纯上行与接收音频的信令调用边界。"""
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class LivekitSubscriptionTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        path = Path(cls.temp.name)
        source = (ROOT / "third_party/livekit/core/engine.c").read_text()
        start = source.index("static engine_err_t subscribe_tracks(")
        end = source.index("\n}\n", start) + 3
        production_function = source[start:end]
        driver = path / "subscription.c"
        driver.write_text(r"""
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef enum { ENGINE_ERR_NONE=0, ENGINE_ERR_INVALID_ARG=-1, ENGINE_ERR_MAX_SUB=-7 } engine_err_t;
enum { ESP_PEER_MEDIA_DIR_RECV_ONLY=2, LIVEKIT_PB_TRACK_TYPE_AUDIO=0 };
typedef struct { int type; char sid[32]; } livekit_pb_track_info_t;
typedef struct {
    struct { struct { int audio_dir; } media; } options;
    struct { char sub_audio_track_sid[32]; } session;
    void *signal_handle;
} engine_t;
static int sent;
static bool signal_send_update_subscription(void *handle, const char *sid, bool subscribe) {
    (void)handle; (void)sid;
    if (subscribe) ++sent;
    return true;
}
static size_t strlcpy(char *dest, const char *src, size_t size) {
    size_t length = strlen(src);
    if (size > 0) {
        size_t copied = length < size-1 ? length : size-1;
        memcpy(dest, src, copied); dest[copied] = '\0';
    }
    return length;
}
#define ESP_LOGI(...) ((void)0)
""" + production_function + r"""
int main(int argc, char **argv) {
    if (argc != 3) return 2;
    engine_t engine = {0};
    engine.options.media.audio_dir = atoi(argv[1]);
    livekit_pb_track_info_t tracks[] = {{1,"video"}, {0,"audio-first"}, {0,"audio-second"}};
    int count = atoi(argv[2]);
    engine_err_t first = subscribe_tracks(&engine, count ? tracks : NULL, count);
    engine_err_t second = subscribe_tracks(&engine, count ? tracks : NULL, count);
    printf("%d|%d|%d|%s", first, second, sent, engine.session.sub_audio_track_sid);
}
""")
        cls.program = path / "subscription"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", str(driver),
                        "-o", str(cls.program)], check=True, capture_output=True, text=True)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def run_case(self, direction, count=3):
        return subprocess.run([str(self.program), str(direction), str(count)],
                              check=True, capture_output=True, text=True).stdout.split("|")

    def test_publish_only_and_disabled_send_no_subscription(self):
        for direction in (0, 1):
            with self.subTest(direction=direction):
                self.assertEqual(self.run_case(direction), ["0", "0", "0", ""])

    def test_receiver_subscribes_first_audio_only_once(self):
        for direction in (2, 3):
            with self.subTest(direction=direction):
                self.assertEqual(self.run_case(direction), ["0", "-7", "1", "audio-first"])

    def test_disabled_receiver_does_not_require_track_list(self):
        self.assertEqual(self.run_case(1, 0), ["0", "0", "0", ""])

    def test_enabled_receiver_retains_invalid_track_rejection(self):
        self.assertEqual(self.run_case(2, 0), ["-1", "-1", "0", ""])

    def test_control_packet_dispatch(self):
        """接收端只转交带有效载荷的 UserPacket，保留发送人、主题和原始字节。"""
        source = (ROOT / "third_party/livekit/core/livekit.c").read_text()
        handlers = []
        for name in ("on_user_packet", "on_eng_data_packet"):
            start = source.index(f"static void {name}(")
            handlers.append(source[start:source.index("\n}\n", start) + 3])
        driver = Path(self.temp.name) / "packets.c"
        driver.write_text(r"""
#include <assert.h>
#include <string.h>
enum { LIVEKIT_PB_DATA_PACKET_USER_TAG = 2 };
typedef struct { unsigned char *bytes; size_t size; } payload_t;
typedef struct { char *topic; payload_t *payload; } livekit_pb_user_packet_t;
typedef struct {
    int which_value;
    char *participant_identity;
    union { livekit_pb_user_packet_t user; } value;
} livekit_pb_data_packet_t;
typedef struct { char *topic; payload_t payload; char *sender_identity; } livekit_data_received_t;
typedef struct {
    struct { void (*on_data_received)(livekit_data_received_t *, void *); void *ctx; } options;
} livekit_room_t;
""" + "".join(handlers) + r"""
static void receive(livekit_data_received_t *data, void *ctx) {
    assert(!strcmp(data->topic, "control") && !strcmp(data->sender_identity, "agent"));
    assert(data->payload.size == 3 && !memcmp(data->payload.bytes, "a\0b", 3));
    ++*(int *)ctx;
}
int main(void) {
    int received = 0;
    livekit_room_t room = { .options = { receive, &received } };
    payload_t bytes = { (unsigned char *)"a\0b", 3 };
    livekit_pb_data_packet_t packet = {
        .participant_identity = "agent", .value.user = { "control", &bytes }
    };
    on_eng_data_packet(&packet, &room);
    assert(received == 0);
    packet.which_value = LIVEKIT_PB_DATA_PACKET_USER_TAG;
    packet.value.user.payload = NULL;
    on_eng_data_packet(&packet, &room);
    assert(received == 0);
    packet.value.user.payload = &bytes;
    on_eng_data_packet(&packet, &room);
    assert(received == 1);
}
""")
        program = driver.with_suffix("")
        subprocess.run(["cc", "-std=c11", "-Wall", "-Werror", str(driver), "-o", str(program)],
                       check=True)
        subprocess.run([str(program)], check=True)
