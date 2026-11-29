/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程 · 开发工具
 * https://github.com/SDGOODS/SDGOODS-ESP32S3
 *
 * Copyright (c) 2026 深圳希德创新网络有限公司 (SDGOODS)
 * SPDX-License-Identifier: Apache-2.0
 *
 * 本文件以 Apache-2.0 发布：可自由商用。详见 LICENSING.md。
 */

/*
 * sdgoods_fontpack_fetch.c —— 语言包下载编排（精简版，2026-11-29 补进 profile）
 *
 * 背景：控制中心「语言」页点简体中文时，走弱符号 sdgoods_fontpack_fetch()
 * （见 sdgoods_cc.c 的 LANGUAGE 一节）。此前 profile 只有 CC 那个**调用方**，
 * 没有实现方 ⇒ 弱符号为 NULL ⇒ 界面恒显示「本固件不支持下载」。本文件补上实现。
 *
 * 与启动器那份（SDGOODS_LAUNCHER/main/sdgoods_fontpack_fetch.c，闭源）的差异：
 *   · 协议完全一致：GET /api/devices/me/font-pack?lang=<lang> → {fontPack:{url,sha256,bytes}}
 *     → 预签名 URL 下载 → sdg_fontpack_install()（内部会再算一遍 sha256 与逐字号校验）；
 *   · 下载走**单连接**（精简 devlink 只暴露 sdgoods_devlink_get_stream；字库包 ~136 KB，
 *     启动器自己也因包 < 192 KB 的最小并行分段而总走单连接，语义等价）；
 *   · 不做并行分片 / 测速 / 异步 sink 等应用商店链路 —— 那些依赖 pushstore/cmd，
 *     硬搬会把镜像推大并引入一堆不跑的路径。
 *
 * 错误码契约（与 CC 的 lang_err_text() 一一对应，**别改**）：
 *   INVALID_STATE=没配对 / NOT_FOUND=平台没这个语言的包 / INVALID_VERSION=端点未部署(404) /
 *   TIMEOUT=网络不通 / INVALID_CRC=下载损坏 / NO_MEM / 其它=通用失败。
 *
 * ⚠️ 所有函数都在**独立任务**里跑（CC 的 lang_dl_task，栈 ≥ 8 KB）—— 全程阻塞式 HTTPS。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "sdgoods_devlink.h"
#include "sdgoods_fontpack.h"

static const char *TAG = "fontpack-fetch";

/* 元信息响应：`{"fontPack":{"url":"<预签名>", "sha256":"<hex>", "bytes":N}}`
 * 预签名 URL 实测 ~390 B，1024 留足余量；RESP 2 KB 足够 JSON 包装。 */
#define FPK_RESP_CAP   2048
#define FPK_URL_CAP    1024
#define FPK_CLOCK_MS   5000

/* 语言名白名单：[a-z0-9-]，2..(SDG_FONTPACK_LANG_MAX-1) 字符。
 * 'en' 不需要包（界面字体本来就是 ASCII），挡在调用方语义之外。 */
static bool fpk_lang_normalize(const char *lang, char *out, size_t cap)
{
    if (!lang || cap < 3) {
        return false;
    }
    size_t n = 0;
    for (const char *p = lang; *p && n + 1 < cap; ++p) {
        const char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
            return false;
        }
        out[n++] = c;
    }
    out[n] = '\0';
    return n >= 2 && n < (size_t)SDG_FONTPACK_LANG_MAX;
}

typedef struct {
    char   url[FPK_URL_CAP];
    char   sha256[65];
    size_t bytes;
} fpk_meta_t;

static void fpk_str_copy(char *dst, size_t cap, const char *src)
{
    snprintf(dst, cap, "%s", src ? src : "");
}

/* GET /api/devices/me/font-pack?lang=<lang> → 填 m。
 * 404 = 平台没这个端点（ESP_ERR_INVALID_VERSION，重试无意义）；
 * 200 + fontPack:null = 平台有端点但没这个语言的包（ESP_ERR_NOT_FOUND）。 */
static esp_err_t fpk_query(const char *lang, bool has_time, fpk_meta_t *m)
{
    char path[96];
    const int pn = snprintf(path, sizeof(path), "/api/devices/me/font-pack?lang=%s", lang);
    if (pn <= 0 || (size_t)pn >= sizeof(path)) {
        return ESP_ERR_INVALID_ARG;
    }

    char *resp = (char *)malloc(FPK_RESP_CAP);
    if (!resp) {
        return ESP_ERR_NO_MEM;
    }
    int status = 0;
    const esp_err_t r = sdgoods_devlink_json("GET", path, NULL, has_time,
                                             resp, FPK_RESP_CAP, &status);
    if (r == ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "query: not paired -> cannot fetch a language pack");
        free(resp);
        return ESP_ERR_INVALID_STATE;
    }
    if (r != ESP_OK) {
        ESP_LOGW(TAG, "query failed: %s status=%d", esp_err_to_name(r), status);
        free(resp);
        return ESP_ERR_TIMEOUT;
    }
    if (status != 200) {
        ESP_LOGW(TAG, "query http %d (%.120s)", status, resp);
        free(resp);
        return (status == 404) ? ESP_ERR_INVALID_VERSION : ESP_FAIL;
    }

    const size_t got = strlen(resp);
    cJSON *j = cJSON_Parse(resp);
    if (!j) {
        if (got + 1 >= FPK_RESP_CAP) {
            ESP_LOGE(TAG, "query: response TRUNCATED at %u B (cap %u)",
                     (unsigned)got, (unsigned)FPK_RESP_CAP);
        } else {
            ESP_LOGW(TAG, "query: bad json (%u B): %.100s", (unsigned)got, resp);
        }
        free(resp);
        return ESP_FAIL;
    }
    free(resp);

    const cJSON *jp = cJSON_GetObjectItem(j, "fontPack");
    if (!cJSON_IsObject(jp)) {
        ESP_LOGI(TAG, "query: no pack for lang='%s' (fontPack=%s)",
                 lang, cJSON_IsNull(jp) ? "null" : "missing");
        cJSON_Delete(j);
        return ESP_ERR_NOT_FOUND;
    }
    const cJSON *jurl = cJSON_GetObjectItem(jp, "url");
    const cJSON *jsha = cJSON_GetObjectItem(jp, "sha256");
    const cJSON *jsz  = cJSON_GetObjectItem(jp, "bytes");
    if (!cJSON_IsString(jurl) || !jurl->valuestring[0]) {
        ESP_LOGW(TAG, "query: fontPack has no url");
        cJSON_Delete(j);
        return ESP_FAIL;
    }
    if (strlen(jurl->valuestring) >= sizeof(m->url)) {
        ESP_LOGE(TAG, "query: url too long (%u B)", (unsigned)strlen(jurl->valuestring));
        cJSON_Delete(j);
        return ESP_FAIL;
    }
    fpk_str_copy(m->url, sizeof(m->url), jurl->valuestring);
    m->sha256[0] = '\0';
    if (cJSON_IsString(jsha) && jsha->valuestring[0]) {
        fpk_str_copy(m->sha256, sizeof(m->sha256), jsha->valuestring);
    }
    m->bytes = cJSON_IsNumber(jsz) ? (size_t)jsz->valuedouble : 0;
    cJSON_Delete(j);

    if (m->bytes == 0 || m->bytes > SDG_FONTPACK_MAX_BYTES) {
        ESP_LOGE(TAG, "query: bad bytes=%u (limit %u)", (unsigned)m->bytes,
                 (unsigned)SDG_FONTPACK_MAX_BYTES);
        return ESP_ERR_INVALID_ARG;
    }
    ESP_LOGI(TAG, "query: lang='%s' %u B sha=%.16s… url len=%u",
             lang, (unsigned)m->bytes, m->sha256[0] ? m->sha256 : "(none)",
             (unsigned)strlen(m->url));
    return ESP_OK;
}

/* 把 devlink 的「字节进度」桥接成 CC 认的「百分比进度」。
 * 节流：百分比不变就不重复 post —— CC 的 LVGL 队列只有 8 格，68 次 read 若全投
 * 会挤掉最终 done（lang_dl_task 虽有重试兜底，但没必要制造这种压力）。 */
typedef struct {
    sdg_fontpack_progress_cb_t cb;
    void                      *ud;
    int                        last_pct;
} fpk_prog_t;

static void fpk_stream_progress(size_t done, size_t total, void *opaque)
{
    fpk_prog_t *p = (fpk_prog_t *)opaque;
    if (!p->cb || total == 0) {
        return;
    }
    int pct = (int)((done * 100) / total);   /* done ≤ total（read 上限就是剩余量） */
    if (pct > 100) {
        pct = 100;
    }
    if (pct == p->last_pct) {
        return;
    }
    p->last_pct = pct;
    p->cb(SDG_FPK_STAGE_DOWNLOAD, pct, p->ud);
}

/* sdgoods_fontpack_fetch() —— 弱符号（CC 侧 extern）的实现。 */
esp_err_t sdgoods_fontpack_fetch(const char *lang,
                                 sdg_fontpack_progress_cb_t on_progress, void *ud)
{
    char want[SDG_FONTPACK_LANG_MAX];
    if (!fpk_lang_normalize(lang, want, sizeof(want))) {
        ESP_LOGE(TAG, "fetch: bad lang '%s'", lang ? lang : "(null)");
        return ESP_ERR_INVALID_ARG;
    }
    if (strcmp(want, "en") == 0) {
        ESP_LOGE(TAG, "fetch: 'en' needs no pack");
        return ESP_ERR_INVALID_ARG;
    }

    /* 立即报 0%：让进度条在**元信息查询之前**就现身。此前 query(几秒)+下载(十几秒)
     * 全程零回调，界面像卡死；这里先亮进度条，后续由字节回调一路推到 100%。 */
    fpk_prog_t prog = { .cb = on_progress, .ud = ud, .last_pct = 0 };
    if (on_progress) {
        on_progress(SDG_FPK_STAGE_DOWNLOAD, 0, ud);
    }

    /* 时间闸：不可信时走「不校验证书链、仍加密」的降级；完整性由 install 的 sha256 保证。 */
    const bool has_time = sdgoods_devlink_clock_ready(FPK_CLOCK_MS);
    if (!has_time) {
        ESP_LOGW(TAG, "fetch: clock not trusted -> TLS chain verification disabled");
    }

    /* 最多两轮：第二轮的唯一目的是刷新过期的预签名地址（403）。 */
    for (int attempt = 0; attempt < 2; ++attempt) {
        fpk_meta_t m;
        memset(&m, 0, sizeof(m));
        esp_err_t r = fpk_query(want, has_time, &m);
        if (r != ESP_OK) {
            return r;
        }

        uint8_t *buf = (uint8_t *)heap_caps_malloc(m.bytes, MALLOC_CAP_SPIRAM);
        if (!buf) {
            buf = (uint8_t *)malloc(m.bytes);
        }
        if (!buf) {
            ESP_LOGE(TAG, "fetch: cannot allocate %u B", (unsigned)m.bytes);
            return ESP_ERR_NO_MEM;
        }

        size_t written = 0;
        int status = 0;
        prog.last_pct = 0;   /* 403 换址重试：进度从头再报，别让界面停在旧百分比 */
        r = sdgoods_devlink_get_stream(m.url, "application/octet-stream", has_time,
                                       buf, m.bytes, &written, &status,
                                       fpk_stream_progress, &prog);
        if (r != ESP_OK && status == 403 && attempt == 0) {
            ESP_LOGW(TAG, "download 403 (presigned expired) -> refresh and retry once");
            free(buf);
            continue;
        }

        esp_err_t out = ESP_OK;
        if (r != ESP_OK) {
            ESP_LOGW(TAG, "download failed: %s status=%d recv=%u",
                     esp_err_to_name(r), status, (unsigned)written);
            out = ESP_ERR_TIMEOUT;
        } else if (written != m.bytes) {
            ESP_LOGE(TAG, "fetch: short read %u/%u", (unsigned)written, (unsigned)m.bytes);
            out = (written == 0) ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_CRC;
        } else {
            if (on_progress) {
                on_progress(SDG_FPK_STAGE_VERIFY, -1, ud);
            }
            /* 平台层重新算 sha256 + 逐字号校验 + 原子落盘；这是完整性真判据。 */
            out = sdg_fontpack_install(buf, written, m.sha256[0] ? m.sha256 : NULL);
            if (out == ESP_OK) {
                ESP_LOGI(TAG, "fetch: '%s' installed (%u B, sha %.16s…)",
                         want, (unsigned)written, m.sha256[0] ? m.sha256 : "(unverified)");
            } else {
                ESP_LOGE(TAG, "fetch: install failed: %s", esp_err_to_name(out));
            }
        }
        free(buf);
        return out;
    }

    ESP_LOGE(TAG, "fetch: presigned url expired twice -> give up");
    return ESP_FAIL;
}

/* sdgoods_fontpack_installed() —— CC 侧另一个弱符号，用于进页显示「已装 / 未装」。
 * 判据：`<lang>.meta` 存在且非空（install 的提交点，见 sdgoods_fontpack.c）。 */
bool sdgoods_fontpack_installed(const char *lang)
{
    char want[SDG_FONTPACK_LANG_MAX];
    if (!fpk_lang_normalize(lang, want, sizeof(want)) || strcmp(want, "en") == 0) {
        return false;
    }
    char dir[256];
    if (sdg_fontpack_dir(dir, sizeof(dir)) != ESP_OK) {
        return false;
    }
    char meta[288];
    snprintf(meta, sizeof(meta), "%s/%s.meta", dir, want);
    FILE *f = fopen(meta, "r");
    if (!f) {
        return false;
    }
    const bool ok = (fgetc(f) != EOF);
    fclose(f);
    return ok;
}
