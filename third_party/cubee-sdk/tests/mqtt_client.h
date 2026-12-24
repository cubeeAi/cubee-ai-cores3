#pragma once
#include "esp_err.h"
#include <stdint.h>

// 模拟 ESP-MQTT 生命周期和回调字段，不开网络连接或启动任务。
using esp_event_base_t = const char *;
using event_fn = void (*)(void *, esp_event_base_t, int32_t, void *);
struct test_client { event_fn event; void *arg; };
using esp_mqtt_client_handle_t = test_client *;
struct Error { int error_type, connect_return_code; };
enum {
    MQTT_EVENT_ERROR, MQTT_ERROR_TYPE_CONNECTION_REFUSED, MQTT_CONNECTION_REFUSE_SERVER_UNAVAILABLE,
    MQTT_EVENT_ANY, MQTT_EVENT_CONNECTED, MQTT_EVENT_DISCONNECTED, MQTT_EVENT_SUBSCRIBED,
    MQTT_EVENT_DATA, MQTT_EVENT_PUBLISHED, MQTT_EVENT_DELETED, MQTT_TRANSPORT_OVER_SSL
};
struct esp_mqtt_event_t {
    test_client *client;
    int msg_id;
    const char *data, *topic;
    int data_len, topic_len, current_data_offset, total_data_len;
    int retain = 0;
    Error *error_handle = nullptr;
};
struct esp_mqtt_client_config_t {
    struct {
        struct { const char *hostname; int port, transport; } address;
        struct { int (*crt_bundle_attach)(void *); bool skip_cert_common_name_check; } verification;
    } broker;
    struct {
        const char *client_id, *username;
        struct { const char *password; } authentication;
    } credentials;
    struct { bool disable_auto_reconnect; } network;
    struct { int keepalive; } session;
    struct { int limit; } outbox;
    struct { int stack_size; } task;
};
test_client *esp_mqtt_client_init(const esp_mqtt_client_config_t *);
int esp_mqtt_client_register_event(test_client *, int, event_fn, void *);
int esp_mqtt_client_start(test_client *);
int esp_mqtt_client_stop(test_client *);
int esp_mqtt_client_destroy(test_client *);
int esp_mqtt_client_subscribe_single(test_client *, const char *, int);
int esp_mqtt_client_enqueue(test_client *, const char *, const char *, int, int, int, bool);
int esp_mqtt_client_get_outbox_size(test_client *);
int esp_mqtt_client_publish(test_client *, const char *, const char *, int, int, int);
