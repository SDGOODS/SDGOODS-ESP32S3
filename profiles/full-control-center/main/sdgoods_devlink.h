/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 完整控制中心 profile（从谷仓牧场移植，Apache-2.0）
 * Copyright (c) 2026 深圳希德创新网络有限公司 (SDGOODS)
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * 谷仓牧场（SUPERFARM）· 设备 ↔ 谷仓开放平台 链路（精简版）
 *
 * 为什么有这份文件：控制中心（components/sdgoods_launcher/src/sdgoods_cc.c）
 * 的「设备」页用 6 个**弱符号**接平台链路，未接线的固件里它们全是 NULL
 * ⇒ 页面上直接显示「本固件不支持」，配对按钮置灰。本文件把这 6 个符号接上。
 *
 * 与启动器那份（SDGOODS_LAUNCHER/main/sdgoods_devlink.{c,h}）的关系：
 *   · **签名一字不改** —— 弱符号是对 ABI 的承诺，改一个字符就成了另一只符号；
 *   · 只实现「配对 / 解绑 / 身份」这一小片。启动器那份还带推送列表、心跳、
 *     远程指令、预签名下载、并行分片、测速……那些都依赖 pushstore / cmd /
 *     ui_push_install / wallpaper，属于应用商店的链路，本工程（单应用离线游戏）
 *     一个都不需要，硬搬会把镜像从 5MB 推到 6MB+ 并引入四五条我们根本不跑的路径。
 *   · 令牌不再落 /appdata/device/token.cfg，改存 **NVS**：本工程的 /appdata 只用来
 *     放 Wi-Fi 凭据与存档，少一条 FAT 写路径就少一条掉电损坏的面。
 *
 * ⚠️ 闭源工程。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

/* 平台服务根地址（代码内部再拼 /api/...）。与启动器同口径：生产站。 */
#define SDGOODS_DEVLINK_DEFAULT_SERVER "https://sdgoods.ai"

/* 配对码位数。与平台侧 PAIR_CODE_LENGTH 必须一致（server/routes/devices.ts）。 */
#define SDGOODS_DEVLINK_PAIR_CODE_LEN 6

/**
 * 开机初始化：把令牌从 NVS 读回内存。幂等、不阻塞、**不依赖 Wi-Fi**。
 * 必须在控制中心创建之前调（设备页进页时就读 `sdgoods_devlink_token()` 判状态）。
 */
esp_err_t sdgoods_devlink_init(void);

/**
 * 用配对码换设备令牌。内部 `POST /api/devices/pair`（无鉴权）。
 * 失败原因写进 `sdgoods_devlink_last_error()`，设备页直接显示那句话。
 *
 * 返回：ESP_OK / ESP_ERR_INVALID_ARG（码不是 6 位）/ ESP_ERR_INVALID_STATE（没联网）/
 *      ESP_FAIL（平台拒绝：码无效或过期）/ 其它传输层错误。
 * ⚠️ **阻塞**（一次 TLS 握手 + HTTP 往返，秒级）⇒ 只能在自带栈的任务里调。
 *    控制中心的 dev_pair_task 就是这么用的（栈 ≥ 8KB）。
 */
esp_err_t sdgoods_devlink_pair(const char *code);

/** 存入设备令牌（NULL / 空串 = 清除）。落 NVS 并立即生效。 */
esp_err_t sdgoods_devlink_set_token(const char *token);

/** 当前令牌；未配对返回**空串**（不是 NULL）⇒ 可直接 `tok[0] != '\0'`。 */
const char *sdgoods_devlink_token(void);

/** 本机 MAC（"AA:BB:CC:DD:EE:FF"，18 字节含 NUL）。cap < 18 时什么都不写。 */
void sdgoods_devlink_mac_str(char *out, size_t cap);

/** 最近一次失败的人话原因（设备页显示用）。成功不清它（与启动器一致）。 */
const char *sdgoods_devlink_last_error(void);

/**
 * 完整「取消配对」：先 `POST /api/devices/me/unpair` 告诉平台，再清本地令牌。
 * 🔴 第 2 步不看第 1 步的结果 —— 用户按的是"取消配对"，必须立刻生效。
 * ⚠️ 阻塞（HTTPS 往返）⇒ 只能在自带栈的任务里调。
 */
esp_err_t sdgoods_devlink_unpair(char *reason, size_t cap);

/** 本地半边：只清令牌，不发网络请求。给「解绑请求失败」的兜底路径用。 */
esp_err_t sdgoods_devlink_unpair_local(char *reason, size_t cap);

/**
 * 拉设备头像（平台「设备列表」里给这台设备设置的那张图）。
 *
 * `GET /api/devices/me/avatar`（Bearer 设备令牌）→ **裸 RGB565**：
 *   · 每像素 16 位，**高字节在前**（与本工程 `LV_COLOR_16_SWAP=1` 的内存格式一致，
 *     拿到即可直接当 `LV_IMG_CF_TRUE_COLOR` 用，不需要换字节）；
 *   · 边长不写在响应里，由字节数反推：`edge = sqrt(len / 2)`（平台同时存 48×48 与 120×120
 *     两档，见网页 store.js 的 avatar565/avatar565Preview）。
 *
 * 成功时 `*out_buf` 是 **PSRAM** 里的一块（调用方 `heap_caps_free`），`*out_edge` 为边长。
 * 未配对 / 未联网 / 平台没设头像（404 或空体）一律返回错误，`*out_buf = NULL`。
 * ⚠️ **阻塞**（TLS + 下载，秒级）⇒ 只能在自带栈的任务里调。
 */
esp_err_t sdgoods_devlink_fetch_avatar(uint8_t **out_buf, int *out_edge);

/* ---- 语言包下载用的两个通用能力（2026-11-29 补；签名与启动器那份一致）--------
 * 控制中心「语言」页点中文要走弱符号 sdgoods_fontpack_fetch()（应用层实现），
 * 那条实现需要：①带设备令牌问平台要预签名地址；②等可信时间。精简 devlink 原只暴露
 * 配对/头像，这里把底下**已有**的 http_req / sntp_wait_sync 包成公共 API 供它用，
 * 不重复实现 HTTP，也不引入启动器的 pushstore / 并行分片等重链路。 */

/**
 * 带设备令牌的 HTTP 请求。`path` 是 `/api/...` 相对路径（内部拼 s_server）。
 * 未配对时返回 ESP_ERR_INVALID_STATE；传输失败返回其它错误。
 * `has_time=false` 时跳过证书链校验（仍加密；完整性由上层 sha256 保证）。
 * `resp` 收到 NUL 结尾的文本（JSON）；`*out_status` 回填 HTTP 状态码。
 * ⚠️ 阻塞（TLS 往返，秒级）⇒ 只能在自带栈的任务里调。
 */
esp_err_t sdgoods_devlink_json(const char *method, const char *path, const char *body,
                               bool has_time, char *resp, size_t resp_cap, int *out_status);

/**
 * 等 SNTP 把时间同步到可信（> 2023）。已可信立即 true；超时 false（上层走不校验证书链的
 * 降级路径）。内部复用与 pair 相同的 sntp 实例，幂等。
 */
bool sdgoods_devlink_clock_ready(int timeout_ms);

/**
 * 下载进度回调（在下载任务上下文里跑，非 LVGL 线程 ⇒ 回调里只做轻量 post）。
 * `done` / `total` 都是字节；`total` = buf_cap（平台声明的长度）。
 */
typedef void (*sdgoods_devlink_progress_cb_t)(size_t done, size_t total, void *ud);

/**
 * 从预签名 URL 下载二进制到 `buf`（单连接；`accept` 可为 "application/octet-stream"）。
 * 成功返回 ESP_OK，`*out_total` = 实际字节数；HTTP 非 200 回填 `*out_status`。
 * `on_progress` 可为 NULL；每次 `esp_http_client_read` 成功读到数据后回调一次。
 * ⚠️ 阻塞（TLS + 下载，秒级）⇒ 只能在自带栈的任务里调。
 */
esp_err_t sdgoods_devlink_get_stream(const char *url, const char *accept, bool has_time,
                                     uint8_t *buf, size_t buf_cap, size_t *out_total,
                                     int *out_status,
                                     sdgoods_devlink_progress_cb_t on_progress, void *ud);
