// SPDX-License-Identifier: Apache-2.0
#include "cubee_provisioning.h"
#include "form.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

extern const char page[] asm("_binary_cubee_setup_html_start");
static httpd_handle_t server;
// 由串行 HTTP 任务独占，工作任务只通过原子 state 返回结果。
static char owner[CUBEE_TRIAL_ID_SIZE];
static cubee_provisioning_config_t cfg;
static atomic_int state = CUBEE_WIFI_CLOSING;
static esp_netif_t *ap, *sta;
static EventGroupHandle_t events;
static esp_event_handler_instance_t stopped, got_ip;
enum { STOPPED = 1, GOT_IP = 2 };

// 仅监听连接到热点本地地址的套接字，避免 APSTA 把配网表单暴露给家庭网络。
static esp_err_t only_ap(httpd_handle_t handle, int fd)
{
    (void)handle;
    struct sockaddr_storage addr = {0};
    socklen_t len = sizeof(addr);
    esp_netif_ip_info_t ip;
    if (getsockname(fd, (struct sockaddr *)&addr, &len) || esp_netif_get_ip_info(ap, &ip) != ESP_OK ||
        !ip.ip.addr) return ESP_FAIL;
    uint32_t local = 0;
    if (addr.ss_family == AF_INET) local = ((struct sockaddr_in *)&addr)->sin_addr.s_addr;
#if CONFIG_LWIP_IPV6
    if (addr.ss_family == AF_INET6) {
        const struct in6_addr *v6 = &((struct sockaddr_in6 *)&addr)->sin6_addr;
        if (IN6_IS_ADDR_V4MAPPED(v6)) memcpy(&local, v6->s6_addr + 12, sizeof(local));
    }
#endif
    return local == ip.ip.addr ? ESP_OK : ESP_FAIL;
}

// 事件只通知试连任务，不在事件循环等待 Wi-Fi、HTTP 或写入凭据。
static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_STOP) xEventGroupSetBits(events, STOPPED);
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP &&
        ((ip_event_got_ip_t *)data)->esp_netif == sta && ((ip_event_got_ip_t *)data)->ip_info.ip.addr)
        xEventGroupSetBits(events, GOT_IP);
}

// 为每轮试连建立 STA 停止边界，旧 DHCP 回调不能被当成新网络的成功结果。
static bool reset_station(void)
{
    xEventGroupClearBits(events, STOPPED);
    if (esp_wifi_set_mode(WIFI_MODE_AP) != ESP_OK) return false;
    bool done = (xEventGroupWaitBits(events, STOPPED, pdTRUE, pdFALSE, pdMS_TO_TICKS(1500)) & STOPPED) != 0;
    return esp_wifi_set_mode(WIFI_MODE_APSTA) == ESP_OK && done;
}

// 只修改 RAM 内的候选配置，必须关联目标网络且获得 IP。试连结束先恢复旧配置。
static bool try_station(const cubee_credentials_t *c)
{
    wifi_config_t previous = {0}, candidate = {0};
    if (esp_wifi_get_config(WIFI_IF_STA, &previous) != ESP_OK || !reset_station()) return false;
    memcpy(candidate.sta.ssid, c->ssid, strlen(c->ssid));
    memcpy(candidate.sta.password, c->pass, strlen(c->pass));
    candidate.sta.threshold.authmode = *c->pass ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    xEventGroupClearBits(events, GOT_IP);
    wifi_ap_record_t connected;
    bool success = esp_wifi_set_config(WIFI_IF_STA, &candidate) == ESP_OK &&
        esp_wifi_connect() == ESP_OK &&
        (xEventGroupWaitBits(events, GOT_IP, pdTRUE, pdFALSE, pdMS_TO_TICKS(15000)) & GOT_IP) &&
        esp_wifi_sta_get_ap_info(&connected) == ESP_OK &&
        !strncmp((const char *)connected.ssid, c->ssid, sizeof(connected.ssid)) &&
        ((connected.authmode == WIFI_AUTH_OPEN) == !*c->pass);
    bool stopped_ok = reset_station();
    return esp_wifi_set_config(WIFI_IF_STA, &previous) == ESP_OK && stopped_ok && success;
}

// 每次仅一个试连任务。终态为最后一个共享写操作，之后产品可以停止本服务。
static void trial(void *arg)
{
    cubee_credentials_t *c = arg;
    bool ok = cfg.trial ? cfg.trial(cfg.ctx, c->ssid, c->pass, 15000) : try_station(c);
    int result = CUBEE_WIFI_FAILED;
    if (ok) result = cfg.save(cfg.ctx, c->ssid, c->pass) ? CUBEE_WIFI_SAVED : CUBEE_WIFI_SAVE_FAILED;
    memset(c, 0, sizeof(*c));
    free(c);
    state = result;
    vTaskDelete(NULL);
}

// 页面只使用本站接口。浏览器跨站表单不能添加此请求头，服务不允许 CORS。
static bool intended(httpd_req_t *r)
{
    char flag[4], host[32], expected[20];
    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(ap, &ip) != ESP_OK ||
        httpd_req_get_hdr_value_str(r, "Host", host, sizeof(host)) != ESP_OK) return false;
    snprintf(expected, sizeof(expected), IPSTR, IP2STR(&ip.ip));
    if (strcmp(host, expected) != 0) {
        strcat(expected, ":80");
        if (strcmp(host, expected) != 0) return false;
    }
    return httpd_req_get_hdr_value_str(r, "X-Cubee-Provision", flag, sizeof(flag)) == ESP_OK &&
           !strcmp(flag, "1") && !httpd_req_get_url_query_len(r);
}

static esp_err_t root(httpd_req_t *r)
{
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    httpd_resp_set_hdr(r, "X-Frame-Options", "DENY");
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    return httpd_resp_sendstr(r, page);
}

// 查询只使用请求方持有的编号，禁止从响应得知其他手机的编号和凭据。
static bool read_trial(httpd_req_t *r, char id[CUBEE_TRIAL_ID_SIZE])
{
    return httpd_req_get_hdr_value_str(r, "X-Cubee-Trial", id, CUBEE_TRIAL_ID_SIZE) == ESP_OK &&
           cubee_trial_id_valid(id);
}

static esp_err_t status(httpd_req_t *r)
{
    static const char *const names[] = {"idle", "connecting", "failed", "save_failed", "saved", "closed"};
    char id[CUBEE_TRIAL_ID_SIZE];
    const char *viewer = read_trial(r, id) ? id : NULL;
    const char *result = cubee_trial_status(names[atomic_load(&state)], owner, viewer);
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    httpd_resp_set_type(r, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(r, result);
}

static esp_err_t busy(httpd_req_t *r)
{
    httpd_resp_set_status(r, "409 Conflict");
    return httpd_resp_sendstr(r, "配网已结束或正在试连");
}

// 只在独立 HTTP 任务里扫描，最多取信号最强的 24 条，同名同安全级别只保留首条。
static esp_err_t scan(httpd_req_t *r)
{
    if (!intended(r)) return httpd_resp_send_err(r, HTTPD_403_FORBIDDEN, "Forbidden");
    int current = state;
    if (current == CUBEE_WIFI_CONNECTING || current >= CUBEE_WIFI_SAVED) return busy(r);
    uint16_t count = 24;
    wifi_ap_record_t *records = calloc(count, sizeof(*records));
    cJSON *list = cJSON_CreateArray();
    wifi_scan_config_t opts = {.scan_time.active = {.min = 60, .max = 120}};
    bool ok = records && list && esp_wifi_scan_start(&opts, true) == ESP_OK;
    if (ok && esp_wifi_scan_get_ap_records(&count, records) != ESP_OK) {
        esp_wifi_clear_ap_list();
        ok = false;
    }
    for (unsigned i = 0; ok && i < count; i++) {
        const char *name = (const char *)records[i].ssid;
        if (!*name || !memchr(name, 0, sizeof(records[i].ssid))) continue;
        bool secured = records[i].authmode != WIFI_AUTH_OPEN;
        bool duplicate = false;
        for (unsigned j = 0; j < i; j++)
            if (!strncmp(name, (const char *)records[j].ssid, sizeof(records[i].ssid)) &&
                secured == (records[j].authmode != WIFI_AUTH_OPEN)) duplicate = true;
        if (duplicate) continue;
        int rssi = records[i].rssi;
        int level = rssi >= -50 ? 5 : rssi >= -60 ? 4 : rssi >= -70 ? 3 : rssi >= -80 ? 2 : 1;
        cJSON *row = cJSON_CreateObject();
        if (!row || !cJSON_AddItemToArray(list, row)) { cJSON_Delete(row); ok = false; break; }
        ok = cJSON_AddStringToObject(row, "ssid", name) && cJSON_AddBoolToObject(row, "secured", secured) &&
             cJSON_AddNumberToObject(row, "signalLevel", level);
    }
    free(records);
    char *text = ok ? cJSON_PrintUnformatted(list) : NULL;
    cJSON_Delete(list);
    if (!text) return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "Scan failed");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    httpd_resp_set_type(r, "application/json; charset=utf-8");
    esp_err_t err = httpd_resp_sendstr(r, text);
    cJSON_free(text);
    return err;
}

// 正文限长、限时且只接收 POST。HTTP 任务串行处理请求，关闭窗口与提交用 CAS 仲裁。
static esp_err_t save(httpd_req_t *r)
{
    if (!intended(r)) return httpd_resp_send_err(r, HTTPD_403_FORBIDDEN, "Forbidden");
    char id[CUBEE_TRIAL_ID_SIZE];
    if (!read_trial(r, id)) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "Invalid trial id");
    char body[320];
    if (!r->content_len || r->content_len > sizeof(body))
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "Invalid length");
    size_t n = 0;
    int64_t deadline = esp_timer_get_time() + 2000000;
    while (n < r->content_len) {
        if (esp_timer_get_time() >= deadline) return ESP_FAIL;
        int count = httpd_req_recv(r, body + n, r->content_len - n);
        if (count <= 0) return ESP_FAIL;
        n += count;
    }
    cubee_credentials_t *c = calloc(1, sizeof(*c));
    if (!c) return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "Busy");
    if (!cubee_parse_credentials(body, n, c)) {
        free(c);
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "Invalid credentials");
    }
    int old = state;
    if (old == CUBEE_WIFI_CONNECTING || old >= CUBEE_WIFI_SAVED ||
        !atomic_compare_exchange_strong(&state, &old, CUBEE_WIFI_CONNECTING)) {
        free(c);
        return busy(r);
    }
    // 仅已成功取得试连窗口的请求可以改写所属标识，409 不得覆盖原请求。
    memcpy(owner, id, sizeof(owner));
    if (xTaskCreate(trial, "cubee_trial", 6144, c, 3, NULL) != pdPASS) {
        free(c);
        state = CUBEE_WIFI_FAILED;
        return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "Busy");
    }
    return status(r);
}

cubee_provisioning_state_t cubee_provisioning_state(void) { return atomic_load(&state); }

// 停服先禁止新提交，再等待 HTTP 任务退出，最后解绑事件和释放同步对象。
esp_err_t cubee_provisioning_stop(void)
{
    int current = state;
    if (current == CUBEE_WIFI_CONNECTING ||
        !atomic_compare_exchange_strong(&state, &current, CUBEE_WIFI_CLOSING)) return ESP_ERR_INVALID_STATE;
    if (server && httpd_stop(server) != ESP_OK) return ESP_FAIL;
    server = NULL;
    if (got_ip && esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, got_ip) != ESP_OK)
        return ESP_FAIL;
    got_ip = NULL;
    if (stopped && esp_event_handler_instance_unregister(WIFI_EVENT, WIFI_EVENT_STA_STOP, stopped) != ESP_OK)
        return ESP_FAIL;
    stopped = NULL;
    if (events) vEventGroupDelete(events);
    events = NULL;
    cfg = (cubee_provisioning_config_t){0};
    return ESP_OK;
}

// 不创建第二套驱动，不更改产品的省电策略或启动配网热点。仅接管已授权的配网窗口。
esp_err_t cubee_provisioning_start(const cubee_provisioning_config_t *config)
{
    if (!config || !config->save) return ESP_ERR_INVALID_ARG;
    if (server || events) return ESP_ERR_INVALID_STATE;
    wifi_mode_t mode;
    wifi_config_t wifi;
    ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!ap || !sta || esp_wifi_get_mode(&mode) != ESP_OK || mode != WIFI_MODE_APSTA ||
        esp_wifi_get_config(WIFI_IF_AP, &wifi) != ESP_OK ||
        (wifi.ap.authmode != WIFI_AUTH_WPA_WPA2_PSK && wifi.ap.authmode != WIFI_AUTH_WPA2_PSK &&
         wifi.ap.authmode != WIFI_AUTH_WPA3_PSK &&
         wifi.ap.authmode != WIFI_AUTH_WPA2_WPA3_PSK)) return ESP_ERR_INVALID_STATE;
    owner[0] = 0;
    cfg = *config;
    esp_err_t err;
    if (!cfg.trial) {
        // 默认试连沿用产品的 RAM 存储约定，禁止试连前把候选密码持久化。
        err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
        if (err != ESP_OK) return err;
        events = xEventGroupCreate();
        if (!events) return ESP_ERR_NO_MEM;
        err = esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_STA_STOP, wifi_event, NULL, &stopped);
        if (err != ESP_OK) goto fail;
        err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL, &got_ip);
        if (err != ESP_OK) goto fail;
    }
    httpd_config_t http = HTTPD_DEFAULT_CONFIG();
    http.open_fn = only_ap;
    http.stack_size = 6144;
    http.max_open_sockets = 4;
    http.recv_wait_timeout = 1;
    http.send_wait_timeout = 2;
    http.lru_purge_enable = true;
    err = httpd_start(&server, &http);
    if (err != ESP_OK) goto fail;
    const httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = root},
        {.uri = "/wifi/status", .method = HTTP_GET, .handler = status},
        {.uri = "/scan", .method = HTTP_GET, .handler = scan},
        {.uri = "/save", .method = HTTP_POST, .handler = save}
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        err = httpd_register_uri_handler(server, &routes[i]);
        if (err != ESP_OK) goto fail;
    }
    state = CUBEE_WIFI_IDLE;
    return ESP_OK;
fail:
    return cubee_provisioning_stop() == ESP_OK ? err : ESP_FAIL;
}
