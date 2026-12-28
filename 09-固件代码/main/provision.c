/**
 * @file provision.c
 * @brief SoftAP 配网 + STA 连接实现（05-固件方案.md 第 10.1 节）
 *
 * 配网：APSTA 模式（AP 供手机连、STA 供扫描列表），SoftAP
 * EchoMonster-XXXX（MAC 后四位），192.168.4.1；esp_http_server
 * 提供配网页（扫描列表+密码/token 表单），保存存 NVS 后重启；
 * captive portal 简化实现：UDP 53 DNS 劫持任务把所有 A 查询
 * 应答为 192.168.4.1 + HTTP 404 重定向到配网页，手机连热点后
 * 一般会自动弹出。注：个别手机（尤其 iOS 私有中继/已保存网络）
 * 可能不弹，手动浏览器打开 http://192.168.4.1 即可。
 *
 * STA：读 NVS 凭据连接，断线退避重连 1/2/5/10/30s；
 * 配网模式下暂停 STA 重连，避免与扫描/AP 抢射频。
 */
#include "provision.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs.h"

static const char *TAG = "provision";
#define NVS_NS "echo"

#define WIFI_CONNECTED_BIT BIT0
static EventGroupHandle_t s_wifi_events;
static wifi_status_cb_t s_wifi_cb;
static volatile bool s_sta_connected;
static volatile bool s_provisioning;
static bool s_wifi_inited;
static int s_reconnect_attempt;
static esp_timer_handle_t s_reconnect_timer;

bool wifi_is_connected(void) { return s_sta_connected; }
void provision_register_wifi_cb(wifi_status_cb_t cb) { s_wifi_cb = cb; }

/* ================= NVS ================= */

static bool nvs_read_str(const char *key, char *buf, size_t cap)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = cap;
    esp_err_t err = nvs_get_str(h, key, buf, &len);
    nvs_close(h);
    return err == ESP_OK && buf[0] != '\0';
}

bool provision_has_credentials(void)
{
    char ssid[33];
    return nvs_read_str("wifi_ssid", ssid, sizeof(ssid));
}

static esp_err_t nvs_save_credentials(const char *ssid, const char *pass,
                                      const char *token, const char *server_url)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    nvs_set_str(h, "wifi_ssid", ssid);
    nvs_set_str(h, "wifi_pass", pass ? pass : "");
    if (token && token[0]) nvs_set_str(h, "device_token", token);
    if (server_url && server_url[0]) nvs_set_str(h, "server_url", server_url);
    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

void provision_factory_reset(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGW(TAG, "已清 NVS，1s 后重启进配网");
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

/* ================= WiFi 基础与 STA ================= */

static void reconnect_timer_cb(void *arg)
{
    (void)arg;
    if (!s_provisioning && !s_sta_connected) {
        ESP_LOGI(TAG, "STA 重连尝试 %d", s_reconnect_attempt);
        esp_wifi_connect();
    }
}

static void schedule_reconnect(void)
{
    static const int backoff_s[] = {1, 2, 5, 10, 30};
    int wait_s = backoff_s[s_reconnect_attempt < 4 ? s_reconnect_attempt : 4];
    if (s_reconnect_attempt < 4) s_reconnect_attempt++;
    esp_timer_stop(s_reconnect_timer);
    esp_timer_start_once(s_reconnect_timer, (uint64_t)wait_s * 1000000);
}

static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    (void)arg;
    if (base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        bool was = s_sta_connected;
        s_sta_connected = false;
        if (s_wifi_events) xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        if (was && s_wifi_cb) s_wifi_cb(false);
        if (!s_provisioning) {
            ESP_LOGW(TAG, "STA 断开，退避重连");
            schedule_reconnect();
        }
    } else if (base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = event_data;
        ESP_LOGI(TAG, "STA 已连接，IP=" IPSTR, IP2STR(&e->ip_info.ip));
        s_sta_connected = true;
        s_reconnect_attempt = 0;
        if (s_wifi_events) xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
        if (s_wifi_cb) s_wifi_cb(true);
    }
}

/** WiFi/网络栈只初始化一次，STA 与配网 AP 共用。 */
static esp_err_t wifi_init_once(void)
{
    if (s_wifi_inited) return ESP_OK;
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;

    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) return err;

    s_wifi_events = xEventGroupCreate();
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                               wifi_event_handler, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                               wifi_event_handler, NULL);

    const esp_timer_create_args_t targs = {
        .callback = reconnect_timer_cb, .name = "wifi_reconnect",
    };
    esp_timer_create(&targs, &s_reconnect_timer);
    s_wifi_inited = true;
    return ESP_OK;
}

esp_err_t wifi_connect_sta(int timeout_ms)
{
    char ssid[33], pass[65];
    if (!nvs_read_str("wifi_ssid", ssid, sizeof(ssid))) {
        return ESP_ERR_NOT_FOUND;
    }
    if (!nvs_read_str("wifi_pass", pass, sizeof(pass))) pass[0] = '\0';

    esp_err_t err = wifi_init_once();
    if (err != ESP_OK) return err;
    s_provisioning = false;

    wifi_config_t cfg = {0};
    strncpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid) - 1);
    strncpy((char *)cfg.sta.password, pass, sizeof(cfg.sta.password) - 1);
    cfg.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    /* 文档 2.3：关 STA 省电模式，常开负载防 IP5306 轻载休眠（见 power.h） */
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.pmf_cfg.required = false;

    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    err = esp_wifi_start();
    if (err != ESP_OK && err != ESP_ERR_WIFI_STATE) return err;
    esp_wifi_set_ps(WIFI_PS_NONE);   /* 不进 modem sleep：低延迟，且 WiFi 常开负载是防 IP5306 休眠的主力（代价是待机电流高） */
    esp_wifi_connect();
    ESP_LOGI(TAG, "连接 WiFi \"%s\" ...", ssid);

    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_events, WIFI_CONNECTED_BIT, pdFALSE, pdFALSE,
        pdMS_TO_TICKS(timeout_ms > 0 ? timeout_ms : 15000));
    return (bits & WIFI_CONNECTED_BIT) ? ESP_OK : ESP_ERR_TIMEOUT;
}

/* ================= DNS 劫持（captive portal 简化实现） ================= */

/**
 * 极简 DNS 应答：把任意 A 查询应答为 192.168.4.1。
 * 只处理标准查询（QDCOUNT=1），其余包丢弃；手机系统探测
 * captive portal 时会解析任意域名，劫持后 HTTP 请求落到本机，
 * 再由 404 重定向到配网页。
 */
static void dns_hijack_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "DNS socket 创建失败");
        vTaskDelete(NULL);
        return;
    }
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "DNS bind 53 失败");
        close(sock);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "DNS 劫持已启动（->192.168.4.1）");
    uint8_t buf[512];
    while (s_provisioning) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int n = recvfrom(sock, buf, sizeof(buf), 0,
                         (struct sockaddr *)&from, &from_len);
        if (n < 12) continue;
        /* 找 question 段末尾：跳过 QNAME 标签 + QTYPE/QCLASS 4 字节 */
        int i = 12;
        while (i < n && buf[i] != 0) i += buf[i] + 1;
        int q_end = i + 1 + 4;
        if (q_end > n || q_end + 16 > (int)sizeof(buf)) continue;
        /* 构造应答：复用请求头与 question，追加一条 A 记录 */
        buf[2] = 0x81; buf[3] = 0x80;        /* QR=1, RA=1, 无错误 */
        buf[6] = 0;    buf[7] = 1;           /* ANCOUNT=1 */
        buf[8] = 0;    buf[9] = 0;           /* NSCOUNT=0 */
        buf[10] = 0;   buf[11] = 0;          /* ARCOUNT=0 */
        uint8_t *ans = buf + q_end;
        ans[0] = 0xC0; ans[1] = 0x0C;        /* 名字指针指向 question */
        ans[2] = 0;    ans[3] = 1;           /* TYPE=A */
        ans[4] = 0;    ans[5] = 1;           /* CLASS=IN */
        ans[6] = 0;    ans[7] = 0; ans[8] = 0; ans[9] = 60;  /* TTL 60s */
        ans[10] = 0;   ans[11] = 4;          /* RDLEN=4 */
        ans[12] = 192; ans[13] = 168; ans[14] = 4; ans[15] = 1;
        sendto(sock, buf, q_end + 16, 0,
               (struct sockaddr *)&from, from_len);
    }
    close(sock);
    vTaskDelete(NULL);
}

/* ================= 配网页 ================= */

static void html_escape(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; in[i] && o + 6 < cap; i++) {
        const char *rep = NULL;
        switch (in[i]) {
        case '<': rep = "&lt;"; break;
        case '>': rep = "&gt;"; break;
        case '&': rep = "&amp;"; break;
        case '"': rep = "&quot;"; break;
        default: break;
        }
        if (rep) {
            size_t l = strlen(rep);
            memcpy(out + o, rep, l);
            o += l;
        } else {
            out[o++] = in[i];
        }
    }
    out[o] = '\0';
}

static esp_err_t root_get_handler(httpd_req_t *req)
{
    /* 扫描附近 WiFi（阻塞约 1~2s，配网场景可接受） */
    wifi_scan_config_t scan_cfg = { .show_hidden = false };
    uint16_t ap_num = 0;
    wifi_ap_record_t *aps = NULL;
    if (esp_wifi_scan_start(&scan_cfg, true) == ESP_OK) {
        esp_wifi_scan_get_ap_num(&ap_num);
        if (ap_num > 20) ap_num = 20;
        if (ap_num > 0) {
            aps = malloc(ap_num * sizeof(wifi_ap_record_t));
            if (aps) esp_wifi_scan_get_ap_records(&ap_num, aps);
        }
    }

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr_chunk(req,
        "<!DOCTYPE html><html><head><meta charset=utf-8>"
        "<meta name=viewport content='width=device-width,initial-scale=1'>"
        "<title>回声小怪兽配网</title><style>"
        "body{font-family:sans-serif;margin:24px;background:#fff8f0;color:#333}"
        "h1{font-size:22px}label{display:block;margin:14px 0 4px}"
        "input,select{width:100%;padding:10px;font-size:16px;box-sizing:border-box}"
        "button{width:100%;padding:14px;font-size:18px;margin-top:20px;"
        "background:#ff8c42;color:#fff;border:0;border-radius:10px}"
        "</style></head><body><h1>🐾 回声小怪兽配网</h1>"
        "<form method=POST action=/save>"
        "<label>选择 WiFi</label><select name=ssid>");
    for (int i = 0; i < ap_num && aps; i++) {
        if (aps[i].ssid[0] == '\0') continue;
        char esc[160], line[512];  /* esc 最长 159B×2 + 标签，256 会触发 -Werror=format-truncation（2026-12-27 真编译修复） */
        html_escape((const char *)aps[i].ssid, esc, sizeof(esc));
        snprintf(line, sizeof(line), "<option value=\"%s\">%s (%d dBm)</option>",
                 esc, esc, aps[i].rssi);
        httpd_resp_sendstr_chunk(req, line);
    }
    free(aps);
    httpd_resp_sendstr_chunk(req,
        "</select>"
        "<label>WiFi 密码</label>"
        "<input name=pass type=password placeholder='无密码留空'>"
        "<label>设备令牌 device_token</label>"
        "<input name=token placeholder='云端下发的令牌'>"
        "<label>云端地址 server_url（可选）</label>"
        "<input name=server_url placeholder='wss://example.com/v1/device'>"
        "<button type=submit>保存并重启</button></form>"
        "<p>保存后小怪兽会自动重启并连接 WiFi，听到/看到待机表情即成功。</p>"
        "</body></html>");
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

/** URL 解码（application/x-www-form-urlencoded）原地进行。 */
static void url_decode(char *s)
{
    char *r = s, *w = s;
    while (*r) {
        if (*r == '+') {
            *w++ = ' '; r++;
        } else if (*r == '%' && r[1] && r[2]) {
            char hex[3] = {r[1], r[2], 0};
            *w++ = (char)strtol(hex, NULL, 16);
            r += 3;
        } else {
            *w++ = *r++;
        }
    }
    *w = '\0';
}

/** 从表单体取字段值（解码后写入 out），找不到返回 false。 */
static bool form_get(char *body, const char *key, char *out, size_t cap)
{
    size_t klen = strlen(key);
    for (char *p = body; p && *p; p = strchr(p, '&')) {
        if (*p == '&') p++;
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *v = p + klen + 1;
            const char *end = strchr(v, '&');
            size_t len = end ? (size_t)(end - v) : strlen(v);
            if (len >= cap) len = cap - 1;
            memcpy(out, v, len);
            out[len] = '\0';
            url_decode(out);
            return true;
        }
    }
    out[0] = '\0';
    return false;
}

static void restart_timer_cb(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "配网保存完成，重启连接 STA");
    esp_restart();
}

static esp_err_t save_post_handler(httpd_req_t *req)
{
    char body[1024];
    int total = 0;
    while (total < (int)sizeof(body) - 1) {
        int n = httpd_req_recv(req, body + total, sizeof(body) - 1 - total);
        if (n <= 0) break;
        total += n;
        if (total >= req->content_len) break;
    }
    body[total] = '\0';

    char ssid[33], pass[65], token[192], server_url[256];
    form_get(body, "ssid", ssid, sizeof(ssid));
    form_get(body, "pass", pass, sizeof(pass));
    form_get(body, "token", token, sizeof(token));
    form_get(body, "server_url", server_url, sizeof(server_url));

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    if (ssid[0] == '\0') {
        httpd_resp_sendstr(req, "<h1>未选择 WiFi</h1><a href=/>返回重试</a>");
        return ESP_OK;
    }
    esp_err_t err = nvs_save_credentials(ssid, pass, token, server_url);
    if (err != ESP_OK) {
        httpd_resp_sendstr(req, "<h1>保存失败</h1><a href=/>返回重试</a>");
        return ESP_OK;
    }
    ESP_LOGI(TAG, "已保存 WiFi \"%s\" 与令牌，准备重启", ssid);
    httpd_resp_sendstr(req,
        "<h1>🐾 保存成功</h1><p>小怪兽正在重启并连接 WiFi，"
        "请稍等约 10 秒。</p>");
    /* 留 1.5s 让响应发完再重启 */
    static esp_timer_handle_t restart_timer;
    const esp_timer_create_args_t targs = {
        .callback = restart_timer_cb, .name = "prov_restart",
    };
    if (esp_timer_create(&targs, &restart_timer) == ESP_OK) {
        esp_timer_start_once(restart_timer, 1500000);
    } else {
        esp_restart();
    }
    return ESP_OK;
}

/** captive portal：未知路径一律重定向到配网页。 */
static esp_err_t not_found_handler(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

esp_err_t provision_start(void)
{
    if (s_provisioning) return ESP_OK;
    esp_err_t err = wifi_init_once();
    if (err != ESP_OK) return err;
    s_provisioning = true;      /* 暂停 STA 自动重连 */
    if (s_reconnect_timer) esp_timer_stop(s_reconnect_timer);

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    wifi_config_t ap_cfg = {0};
    snprintf((char *)ap_cfg.ap.ssid, sizeof(ap_cfg.ap.ssid),
             "EchoMonster-%02X%02X", mac[4], mac[5]);
    ap_cfg.ap.ssid_len = strlen((char *)ap_cfg.ap.ssid);
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;   /* 配网页内填凭据，热点本身开放 */

    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    err = esp_wifi_start();
    if (err != ESP_OK && err != ESP_ERR_WIFI_STATE) return err;
    ESP_LOGI(TAG, "配网热点 %s 已开启，打开 http://192.168.4.1",
             ap_cfg.ap.ssid);

    httpd_handle_t server = NULL;
    httpd_config_t http_cfg = HTTPD_DEFAULT_CONFIG();
    http_cfg.stack_size = 8192;
    err = httpd_start(&server, &http_cfg);
    if (err != ESP_OK) return err;
    const httpd_uri_t root_uri = {
        .uri = "/", .method = HTTP_GET, .handler = root_get_handler,
    };
    const httpd_uri_t save_uri = {
        .uri = "/save", .method = HTTP_POST, .handler = save_post_handler,
    };
    httpd_register_uri_handler(server, &root_uri);
    httpd_register_uri_handler(server, &save_uri);
    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, not_found_handler);

    xTaskCreate(dns_hijack_task, "dns_hijack", 4096, NULL, 5, NULL);
    return ESP_OK;
}
