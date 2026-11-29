/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 完整控制中心 profile（从谷仓牧场移植，Apache-2.0）
 * Copyright (c) 2026 深圳希德创新网络有限公司 (SDGOODS)
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * 谷仓牧场（SUPERFARM）· 设备 ↔ 谷仓开放平台 链路（精简实现）
 *
 * 见 sdgoods_devlink.h 顶部「为什么有这份文件」。这里只写三件事：
 *   ① 身份：令牌存 NVS，开机读回；
 *   ② 配对：POST /api/devices/pair（无鉴权）→ 拿 token 落盘；
 *   ③ 解绑：POST /api/devices/me/unpair（带 token）→ 清本地。
 *
 * ⚠️ 闭源工程。
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>   /* setenv：夜间效果要按北京时间判定 */
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"   /* heap_caps_malloc(PSRAM)：头像原图约 4.6~28 KB */
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#include "sdgoods_devlink.h"
#include "sdgoods_nvs.h"     /* sdgoods_nvs_ensure：别自己 nvs_flash_init（平台统一入口） */
#include "sdgoods_wifi.h"

static const char *TAG = "devlink";

#define NVS_NS        "devlink"
#define NVS_KEY_TOKEN "token"

#define HTTP_TIMEOUT_MS 15000
/* 响应体上限：token 48 hex + deviceId / name / mode + 一层 JSON 包装，
 * 512 足够且留足余量。**别压到 256** —— 名字长的设备会被静默截断成非法 JSON。 */
#define RESP_CAP        512

static char        s_token[160];
static char        s_last_err[96];
static char        s_server[128] = SDGOODS_DEVLINK_DEFAULT_SERVER;
static bool        s_inited = false;
static bool        s_nvs_ok = false;
static nvs_handle_t s_nvs = 0;

/* ---------------------------------------------------------------- 小工具 --- */

static void set_err(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_last_err, sizeof(s_last_err), fmt, ap);
    va_end(ap);
}

/* 时间是否可信：SNTP 之前 RTC 从 1970 起算，证书校验（有效期）必然失败。
 * 门槛取 2023-11-14（1700000000）—— 本项目所有证书的 notBefore 都在这之后。 */
static bool clock_is_valid(void)
{
    return time(NULL) > (time_t)1700000000;
}

static void sntp_start_if_needed(void)
{
    if (clock_is_valid() || esp_sntp_enabled()) {
        return;
    }
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "ntp.aliyun.com");   /* MAX_SERVERS=1，只能设一个 */
    esp_sntp_init();
}

/* 等时间同步。返回 true = 可以走证书校验；false = 只能不校验（仍加密）。 */
static bool sntp_wait_sync(int timeout_ms)
{
    if (clock_is_valid()) {
        return true;
    }
    sntp_start_if_needed();

    const int64_t t0 = esp_timer_get_time();
    while ((esp_timer_get_time() - t0) < (int64_t)timeout_ms * 1000) {
        if (clock_is_valid()) {
            ESP_LOGI(TAG, "time synced: %lld", (long long)time(NULL));
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    ESP_LOGW(TAG, "sntp timeout after %dms -> will use insecure TLS", timeout_ms);
    return false;
}

static void build_api_url(char *out, size_t cap, const char *path)
{
    size_t n = strlen(s_server);
    while (n > 0 && s_server[n - 1] == '/') {
        n--;
    }
    snprintf(out, cap, "%.*s%s", (int)n, s_server, path);
}

void sdgoods_devlink_mac_str(char *out, size_t cap)
{
    if (!out || cap < 18) {
        return;
    }
    uint8_t mac[6] = { 0 };
    /* ESP_MAC_WIFI_STA：平台的设备识别口径（与报给 /devices/pair 的那个一致）。 */
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        snprintf(out, cap, "--:--:--:--:--:--");
        return;
    }
    snprintf(out, cap, "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

/* ------------------------------------------------------------------ HTTP --- */

/* 一条请求收完整个响应体。只用于平台自己的小接口（配对 / 解绑），
 * 不做流式下载 —— 那是启动器 devlink 的活儿，本工程没有。 */
static esp_err_t http_req(const char *method, const char *url, const char *token, bool verify,
                          const char *req_body, char *body, size_t body_cap, int *out_status)
{
    *out_status = 0;
    if (body_cap) {
        body[0] = '\0';
    }

    esp_http_client_config_t cfg = {
        .url               = url,
        .timeout_ms        = HTTP_TIMEOUT_MS,
        .buffer_size       = 512,
        .buffer_size_tx    = 512,
        .keep_alive_enable = false,
    };
    if (method && strcmp(method, "POST") == 0) {
        cfg.method = HTTP_METHOD_POST;
    }
    if (strncmp(url, "https://", 8) == 0 && verify) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    }

    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) {
        return ESP_ERR_NO_MEM;
    }

    /* token 为空 ⇒ **完全不设** Authorization。配对是全平台唯一的无鉴权写端点，
     * 带一个 "Bearer (null)" 反而会被判成令牌无效。 */
    if (token && token[0]) {
        char auth[192];
        snprintf(auth, sizeof(auth), "Bearer %s", token);
        esp_http_client_set_header(h, "Authorization", auth);
    }
    esp_http_client_set_header(h, "Accept", "application/json");

    /* 每条设备侧请求都带本机 MAC：平台据此把 Device.mac 填上
     * （只在那一列还是空时采纳）。未配对时也照发 —— MAC 与身份是两件事。 */
    char mac_hdr[24];
    sdgoods_devlink_mac_str(mac_hdr, sizeof(mac_hdr));
    if (mac_hdr[0]) {
        esp_http_client_set_header(h, "X-Device-Mac", mac_hdr);
    }
    if (req_body) {
        esp_http_client_set_header(h, "Content-Type", "application/json");
    }

    const size_t req_len = req_body ? strlen(req_body) : 0;
    esp_err_t err = esp_http_client_open(h, (int)req_len);
    if (err != ESP_OK) {
        esp_http_client_cleanup(h);
        return err;
    }
    if (req_len > 0) {
        const int w = esp_http_client_write(h, req_body, (int)req_len);
        if (w != (int)req_len) {
            ESP_LOGW(TAG, "request body write: %d/%u", w, (unsigned)req_len);
            esp_http_client_close(h);
            esp_http_client_cleanup(h);
            return ESP_FAIL;
        }
    }

    (void)esp_http_client_fetch_headers(h);

    int total = 0;
    while (body_cap > 1 && (size_t)total < body_cap - 1) {
        const int r = esp_http_client_read(h, body + total, (int)(body_cap - 1 - (size_t)total));
        if (r <= 0) {
            break;
        }
        total += r;
    }
    if (body_cap) {
        body[total] = '\0';
    }

    *out_status = esp_http_client_get_status_code(h);
    esp_http_client_close(h);
    esp_http_client_cleanup(h);
    return ESP_OK;
}

/* ------------------------------------------------------------- 身份 / 持久化 --- */

esp_err_t sdgoods_devlink_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }
    s_inited = true;

    s_token[0] = '\0';
    s_last_err[0] = '\0';

    /* 🔴 时区：SNTP 只给 UTC，`localtime_r()` 不加这句就永远按 UTC 走 ——
     *    北京时间 20:00 会被算成 UTC 12:00，夜间效果永远不出现（2026-11-27 夜间方案前置）。
     *    TZ 只是 libc 的解析规则，不联网也生效；真正的"时间可信"仍由 clock_is_valid() 判。 */
    setenv("TZ", "CST-8", 1);
    tzset();

    /* 开机即挂 SNTP 轮询（2026-11-29）：控制中心一级页顶部时钟的显示门槛是
     *   `sdgoods_wifi_is_connected() && time(NULL) > 1700000000`，而在此之前
     *   SNTP 只在 pair/unpair/avatar 这些 HTTPS 请求里被 sntp_wait_sync() 顺带启动
     *   ⇒ 纯联网、不点任何设备操作的固件里 time 永远停在 1970，时钟恒空、证书校验恒降级。
     *   在这里主动挂上后，ESP-IDF 的 SNTP 会自己周期 poll，连上网即同步、断网自动重试，
     *   sntp_start_if_needed() 幂等（已启用或已同步则直接返回），pair 路径复用同一实例。
     *   ⚠️ 必须在 sdgoods_wifi_init() 之后调用（main.c 已按此顺序接线）：SNTP 依赖 netif。 */
    sntp_start_if_needed();

    /* 平台统一的 NVS 保障：控制中心、i18n 都会调，幂等。
     * 本模块可能被「没走过 app_shell_init」的路径调到（串口调试），所以自己也保一次。 */
    sdgoods_nvs_ensure();

    const esp_err_t r = nvs_open(NVS_NS, NVS_READWRITE, &s_nvs);
    if (r != ESP_OK) {
        /* 退化：只有内存里的身份，重启即丢。配对本身仍可用，只是要重配。
         * 这条日志必须留着 —— 否则"配好了重启又变未配对"会被归因到平台。 */
        ESP_LOGW(TAG, "nvs_open('%s') failed: %s (token will not persist)",
                 NVS_NS, esp_err_to_name(r));
        return ESP_OK;
    }
    s_nvs_ok = true;

    size_t len = sizeof(s_token);
    esp_err_t gr = nvs_get_str(s_nvs, NVS_KEY_TOKEN, s_token, &len);
    if (gr != ESP_OK) {
        s_token[0] = '\0';
    }
    ESP_LOGI(TAG, "init: token_len=%u server=%s",
             (unsigned)strlen(s_token), s_server);
    return ESP_OK;
}

esp_err_t sdgoods_devlink_set_token(const char *token)
{
    snprintf(s_token, sizeof(s_token), "%s", token ? token : "");

    if (s_nvs_ok) {
        esp_err_t r;
        if (s_token[0]) {
            r = nvs_set_str(s_nvs, NVS_KEY_TOKEN, s_token);
        } else {
            r = nvs_erase_key(s_nvs, NVS_KEY_TOKEN);
            if (r == ESP_ERR_NVS_NOT_FOUND) {
                r = ESP_OK;
            }
        }
        if (r == ESP_OK) {
            r = nvs_commit(s_nvs);
        }
        if (r != ESP_OK) {
            ESP_LOGE(TAG, "token persist failed: %s", esp_err_to_name(r));
            set_err("令牌保存失败（重启后需重新配对）");
        }
    }

    if (s_token[0]) {
        ESP_LOGI(TAG, "device token set (%u chars)", (unsigned)strlen(s_token));
    } else {
        ESP_LOGW(TAG, "device token cleared (unpaired)");
    }
    return ESP_OK;
}

const char *sdgoods_devlink_token(void)
{
    return s_token;
}

const char *sdgoods_devlink_last_error(void)
{
    return s_last_err;
}

/* ------------------------------------------------------------------ 配对 --- */

esp_err_t sdgoods_devlink_pair(const char *code)
{
    if (!code || strlen(code) != (size_t)SDGOODS_DEVLINK_PAIR_CODE_LEN) {
        set_err("配对码必须是 %d 位数字", SDGOODS_DEVLINK_PAIR_CODE_LEN);
        return ESP_ERR_INVALID_ARG;
    }
    if (!sdgoods_wifi_is_connected()) {
        /* 不联网连请求都发不出去；给出可读原因，设备页直接显示这句。 */
        set_err("设备未联网，请先到「网络」页连 Wi-Fi");
        return ESP_ERR_INVALID_STATE;
    }

    const bool verify = sntp_wait_sync(5000);

    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char body[192];
    snprintf(body, sizeof(body),
             "{\"code\":\"%s\",\"mac\":\"%02X%02X%02X%02X%02X%02X\"}",
             code, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    char url[192];
    build_api_url(url, sizeof(url), "/api/devices/pair");
    ESP_LOGI(TAG, "POST %s (pair by code, mac=%02X:%02X:%02X:%02X:%02X:%02X, tls=%s)",
             url, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
             verify ? "verify" : "insecure");

    char resp[RESP_CAP];
    int status = 0;
    const esp_err_t r = http_req("POST", url, NULL, verify, body,
                                 resp, sizeof(resp), &status);
    if (r != ESP_OK) {
        set_err("配对失败：网络错误（%s）", esp_err_to_name(r));
        ESP_LOGW(TAG, "pair transport error: %s", esp_err_to_name(r));
        return r;
    }
    if (status != 200) {
        set_err("配对失败：平台返回 %d（配对码可能已过期）", status);
        ESP_LOGW(TAG, "pair failed: http %d (%.120s)", status, resp);
        return ESP_FAIL;
    }

    /* 用 cJSON 而不是手抠字符串：token 是 48 hex，手抠遇到转义会静默截断，
     * 得到一个"长得像令牌"的坏值，症状是心跳 401 却查不出原因。 */
    cJSON *j = cJSON_Parse(resp);
    const cJSON *jt = j ? cJSON_GetObjectItem(j, "token") : NULL;
    if (!cJSON_IsString(jt) || !jt->valuestring[0]) {
        if (j) {
            cJSON_Delete(j);
        }
        set_err("配对失败：响应里没有令牌");
        return ESP_FAIL;
    }
    char tok[160];
    snprintf(tok, sizeof(tok), "%s", jt->valuestring);
    const cJSON *jn = cJSON_GetObjectItem(j, "name");
    ESP_LOGI(TAG, "paired ok: device='%s' token_len=%u",
             cJSON_IsString(jn) ? jn->valuestring : "-", (unsigned)strlen(tok));
    cJSON_Delete(j);

    set_err("");   /* 成功即清掉上一次的失败原因，避免设备页残留旧错误 */
    return sdgoods_devlink_set_token(tok);
}

/* ------------------------------------------------------------------ 解绑 --- */

esp_err_t sdgoods_devlink_unpair_local(char *reason, size_t cap)
{
    sdgoods_devlink_set_token(NULL);
    if (reason && cap) {
        snprintf(reason, cap, "已取消配对");
    }
    return ESP_OK;
}

esp_err_t sdgoods_devlink_unpair(char *reason, size_t cap)
{
    char old[sizeof(s_token)];
    snprintf(old, sizeof(old), "%s", s_token);

    if (old[0] && sdgoods_wifi_is_connected()) {
        const bool verify = sntp_wait_sync(3000);
        char url[192];
        build_api_url(url, sizeof(url), "/api/devices/me/unpair");
        char resp[256];
        int status = 0;
        const esp_err_t r = http_req("POST", url, old, verify, "{}",
                                     resp, sizeof(resp), &status);
        if (r == ESP_OK && status == 200) {
            ESP_LOGI(TAG, "unpair: platform notified");
        } else {
            /* 🔴 通知失败**不阻挡**本地解绑：用户按的是"取消配对"，
             * 不能因为网络不好就拒绝执行（那会让用户以为按钮坏了）。
             * 平台侧那张卡会在心跳超时后自然变离线。 */
            ESP_LOGW(TAG, "unpair: platform notify failed (%s, http %d) -> local only",
                     esp_err_to_name(r), status);
        }
    } else if (old[0]) {
        ESP_LOGW(TAG, "unpair: offline -> local only");
    }

    return sdgoods_devlink_unpair_local(reason, cap);
}

/* ---------------------------------------------------------------- 设备头像 --- */

/* 平台「设备列表」里给这台设备设的那张图：裸 RGB565、高字节在前、边长由长度反推。
 * 两档尺寸（48×48 = 4608 B / 120×120 = 28800 B）都要认 —— 老设备上传的是 48，
 * 新上传的是 120，网页侧也是按长度反推的（store.js 的 avatar565Preview）。
 * 🔴 千万不要按 120 硬解老图：会把 48 的图撕成斜纹（网页那边踩过同款）。 */
#define AVATAR_MAX_BYTES 28800

/* 🔴 2026-11-27 真机纠错：`/api/devices/me/avatar` **不是**像素端点，它返回一段指路的
 * JSON（实测 77 字节）：
 *     {"path":"/api/devices/<devId>/avatar.565","ver":"<版本>"}
 * 像素在 `path` 上，而且那个端点**匿名可读**（网页 my.html 的 fetchAvatarDataUrl 就是
 * 不带 Authorization 直接取，服务端注释：cuid 不可猜 + 只暴露用户自己传的图）。
 * 第一版把元数据当像素读 ⇒ total=77、边长反推失败（`avatar: bad size 77`）。
 * ⇒ 两步：① 带令牌问元数据；② 按 path（+`?v=`版本）匿名取裸像素。
 *   元数据请求带上 `?v=` 之外的缓存头没有意义 —— 我们自己按令牌前缀决定何时重拉。 */
static esp_err_t http_get_blob(const char *url, const char *token, bool verify,
                               uint8_t **out_buf, int *out_total)
{
    *out_buf = NULL;
    *out_total = 0;

    esp_http_client_config_t cfg = {
        .url               = url,
        .timeout_ms        = HTTP_TIMEOUT_MS,
        .buffer_size       = 1024,
        .buffer_size_tx    = 512,
        .keep_alive_enable = false,
    };
    if (strncmp(url, "https://", 8) == 0 && verify) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    }

    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) {
        return ESP_ERR_NO_MEM;
    }
    if (token && token[0]) {
        char auth[192];
        snprintf(auth, sizeof(auth), "Bearer %s", token);
        esp_http_client_set_header(h, "Authorization", auth);
    }
    esp_http_client_set_header(h, "Accept", "application/octet-stream");

    esp_err_t r = esp_http_client_open(h, 0);
    if (r != ESP_OK) {
        esp_http_client_cleanup(h);
        return r;
    }

    const int64_t clen = esp_http_client_fetch_headers(h);
    const int status = esp_http_client_get_status_code(h);
    if (status != 200) {
        esp_http_client_close(h);
        esp_http_client_cleanup(h);
        ESP_LOGW(TAG, "avatar: blob http %d", status);
        return (status == 404) ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }

    /* chunked 时 clen = -1；此时按上限读，最终用实际 total 反推边长。
     * ⚠️ 平台若某天换了更大的档位（>28800），这里会截断 —— 那时边长反推会先失败，
     *    日志里能看到 total 打满 28800，属于「该改常量了」的信号。 */
    size_t cap = (clen > 0 && clen <= AVATAR_MAX_BYTES) ? (size_t)clen : AVATAR_MAX_BYTES;
    uint8_t *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (!buf) {
        esp_http_client_close(h);
        esp_http_client_cleanup(h);
        ESP_LOGE(TAG, "avatar: no PSRAM for %u bytes", (unsigned)cap);
        return ESP_ERR_NO_MEM;
    }

    int total = 0;
    while ((size_t)total < cap) {
        const int n = esp_http_client_read(h, (char *)buf + total, (int)(cap - (size_t)total));
        if (n <= 0) {
            break;
        }
        total += n;
    }
    esp_http_client_close(h);
    esp_http_client_cleanup(h);

    *out_buf = buf;
    *out_total = total;
    return ESP_OK;
}

esp_err_t sdgoods_devlink_fetch_avatar(uint8_t **out_buf, int *out_edge)
{
    if (out_buf) {
        *out_buf = NULL;
    }
    if (out_edge) {
        *out_edge = 0;
    }
    if (!s_token[0]) {
        return ESP_ERR_INVALID_STATE;      /* 未配对：没有可拉的头像 */
    }
    if (!sdgoods_wifi_is_connected()) {
        return ESP_ERR_INVALID_STATE;
    }

    const bool verify = sntp_wait_sync(3000);

    /* ---- ① 元数据：这台设备有没有头像、像素在哪 ---- */
    char meta_url[192];
    build_api_url(meta_url, sizeof(meta_url), "/api/devices/me/avatar");

    char meta[512];
    int status = 0;
    esp_err_t r = http_req("GET", meta_url, s_token, verify, NULL, meta, sizeof(meta), &status);
    if (r != ESP_OK) {
        ESP_LOGW(TAG, "avatar: meta req failed: %s", esp_err_to_name(r));
        return r;
    }
    if (status == 404) {
        /* 平台没给这台设备设头像 —— 正常状态，别刷 ERROR、也别重试。 */
        ESP_LOGI(TAG, "avatar: none set (404)");
        return ESP_ERR_NOT_FOUND;
    }
    if (status != 200) {
        ESP_LOGW(TAG, "avatar: meta http %d", status);
        return ESP_FAIL;
    }

    cJSON *j = cJSON_Parse(meta);
    const cJSON *jpath = j ? cJSON_GetObjectItemCaseSensitive(j, "path") : NULL;
    const cJSON *jver  = j ? cJSON_GetObjectItemCaseSensitive(j, "ver") : NULL;
    if (!cJSON_IsString(jpath) || !jpath->valuestring || jpath->valuestring[0] != '/') {
        ESP_LOGW(TAG, "avatar: meta has no path (%.80s)", meta);
        cJSON_Delete(j);
        return ESP_ERR_INVALID_RESPONSE;
    }
    char path[160];
    snprintf(path, sizeof(path), "%s", jpath->valuestring);
    char ver[40] = "";
    if (cJSON_IsString(jver) && jver->valuestring) {
        snprintf(ver, sizeof(ver), "%s", jver->valuestring);
    }
    cJSON_Delete(j);

    /* ---- ② 像素：匿名端点（不带 Authorization，与网页同一条 URL 口径） ---- */
    char blob_url[224];
    build_api_url(blob_url, sizeof(blob_url), path);
    if (ver[0]) {
        const size_t n = strlen(blob_url);
        snprintf(blob_url + n, sizeof(blob_url) - n, "?v=%s", ver);
    }

    uint8_t *buf = NULL;
    int total = 0;
    r = http_get_blob(blob_url, NULL, verify, &buf, &total);
    if (r != ESP_OK) {
        return r;
    }

    int edge = 0;
    for (int e = 1; e <= 256; e++) {
        if (e * e * 2 == total) {
            edge = e;
            break;
        }
    }
    if (!edge) {
        ESP_LOGW(TAG, "avatar: bad size %d from %s (edge check failed)", total, path);
        heap_caps_free(buf);
        return ESP_ERR_INVALID_SIZE;
    }

    *out_buf = buf;
    *out_edge = edge;
    ESP_LOGI(TAG, "avatar: %d bytes -> %dx%d (ver=%s)", total, edge, edge,
             ver[0] ? ver : "-");
    return ESP_OK;
}

/* --------------------------------------------------- 语言包下载用的通用能力 --- */

esp_err_t sdgoods_devlink_json(const char *method, const char *path, const char *body,
                               bool has_time, char *resp, size_t resp_cap, int *out_status)
{
    if (!path || !resp || resp_cap < 2) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_token[0]) {
        if (out_status) {
            *out_status = 0;
        }
        return ESP_ERR_INVALID_STATE;   /* 未配对：界面据此说「先去设备页配对」 */
    }
    char url[256];
    build_api_url(url, sizeof(url), path);
    return http_req(method, url, s_token, has_time, body, resp, resp_cap, out_status);
}

bool sdgoods_devlink_clock_ready(int timeout_ms)
{
    return sntp_wait_sync(timeout_ms);
}

esp_err_t sdgoods_devlink_get_stream(const char *url, const char *accept, bool has_time,
                                     uint8_t *buf, size_t buf_cap, size_t *out_total,
                                     int *out_status,
                                     sdgoods_devlink_progress_cb_t on_progress, void *ud)
{
    if (!url || !buf || !out_total) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_total = 0;
    if (out_status) {
        *out_status = 0;
    }

    esp_http_client_config_t cfg = {
        .url               = url,
        .timeout_ms        = HTTP_TIMEOUT_MS,
        /* 2KB→8KB：弱网下每次 read 往返一次，buffer 越大往返次数越少、下载越快；
         * 8192 内部 RAM 无害（下载任务创建后内部最大块仍有 63KB）。 */
        .buffer_size       = 8192,
        .buffer_size_tx    = 512,
        .keep_alive_enable = false,
    };
    if (strncmp(url, "https://", 8) == 0 && has_time) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    }
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) {
        return ESP_ERR_NO_MEM;
    }
    esp_http_client_set_header(h, "Accept", accept ? accept : "application/octet-stream");

    esp_err_t r = esp_http_client_open(h, 0);
    if (r != ESP_OK) {
        esp_http_client_cleanup(h);
        return r;
    }
    (void)esp_http_client_fetch_headers(h);
    const int status = esp_http_client_get_status_code(h);
    if (out_status) {
        *out_status = status;
    }
    if (status != 200) {
        esp_http_client_close(h);
        esp_http_client_cleanup(h);
        return ESP_FAIL;
    }

    size_t total = 0;
    while (total < buf_cap) {
        const int n = esp_http_client_read(h, (char *)buf + total, (int)(buf_cap - total));
        if (n <= 0) {
            break;
        }
        total += n;
        if (on_progress) {
            on_progress(total, buf_cap, ud);
        }
    }
    *out_total = total;
    esp_http_client_close(h);
    esp_http_client_cleanup(h);
    return ESP_OK;
}
