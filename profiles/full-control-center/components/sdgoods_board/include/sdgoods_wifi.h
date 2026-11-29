/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 平台层（板级支持包 BSP）
 * https://github.com/SDGOODS/SDGOODS-ESP32S3
 *
 * Copyright (c) 2026 深圳希德创新网络有限公司 (SDGOODS)
 * 「谷仓共创计划」与「谷仓 SDGOODS 开放平台」项目、谷仓次元屏（谷仓电子徽章）设备，
 *   以及本基础代码的著作权与相关权利，均归深圳希德创新网络有限公司所有。
 * SPDX-License-Identifier: Apache-2.0
 *
 * 本文件属于平台层，以 Apache-2.0 发布：可自由商用、可闭源分发，
 * 只需保留本声明并携带 NOTICE 文件。详见 LICENSING.md。
 */

#pragma once

#include <stdbool.h>      /* 🔴 必须有：下面 sdgoods_wifi_is_connected / cred_cb 用 bool，
                           *    缺了它 sdgoods_wifi.c 会报 unknown type name 'bool'，
                           *    连带把 .c 里的 s_cred_cb 类型也搞坏（编译全崩）。 */
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define SDGOODS_WIFI_NAME_MAX  32
#define SDGOODS_WIFI_PASS_MAX  64
/* 🔴 控制中心「网络」页一次最多列出几个网络。2026-09-27 由 5 抬到 10（用户口径
 *    「默认显示最强信号的 10 个 ssid」）。sdgoods_wifi_scan() 内部已按 rssi 从强到弱
 *    排序、且同名只留信号最强的那条，所以这里就是「信号最强的 10 个」。
 *    ⚠️ 列表区做成可垂直滚动（见 sdgoods_cc.c 的 wifi_list 一节），10 条才够得着。 */
#define SDGOODS_WIFI_SCAN_N    10

/* 扫描到的一条网络（2026-09-27 新增：控制中心网络页要按信号强度排序、要标加密）。
 * rssi 为负 dBm（越大越强，如 -45 > -80）；secure=1 表示需要密码（WPA/WPA2/WPA3）。 */
typedef struct {
    char    ssid[SDGOODS_WIFI_NAME_MAX + 1];
    int8_t  rssi;
    uint8_t secure;
} sdgoods_wifi_ap_t;

esp_err_t sdgoods_wifi_init(void);

/* 旧接口：只取 SSID，按信号强度从强到弱返回至多 max_n 个。 */
int sdgoods_wifi_list(char names[][SDGOODS_WIFI_NAME_MAX + 1], size_t max_n);

/* 带详情的扫描（同一名字只留信号最强的那条，按 rssi 从强到弱排序）。
 * 返回值：>=0 = 实际条数；<0 = 扫描失败。out 最多写 max_n 条。 */
int sdgoods_wifi_scan(sdgoods_wifi_ap_t *out, size_t max_n);

/* 当前链路自证（调试键 `{wf!`）：ssid / 信道 / rssi / 协商到的物理模式 / IP。
 * 判「下载为什么慢」时第一眼看这个 —— 只有 2.4G 的机型在拥挤信道上就是会慢，
 * 那是环境问题，改代码解决不了。详见 sdgoods_wifi.c 里的实现注释。 */
void sdgoods_wifi_dump(void);

/* 连接（阻塞，由调用方派生的任务调用，不要在 LVGL 线程里直呼）。
 * 开放网络传 pass = NULL 或 ""。成功拿到 IP 才返回 ESP_OK。 */
esp_err_t sdgoods_wifi_connect(const char *ssid, const char *pass);

void sdgoods_wifi_disconnect(void);
bool sdgoods_wifi_is_connected(void);          /* STA 已拿到 IP */
const char *sdgoods_wifi_conn_ssid(void);      /* 当前连上的 SSID（未连返回 ""） */

/* 当前 STA 的 IPv4 地址，点分十进制（如 "192.168.1.23"）。
 * 🔴 未连接 / 还没拿到 IP 时返回**空串**（不是 NULL）⇒ 可以直接丢给界面显示；
 *    判「有没有地址」用 `ip[0] != '\0'`，不要判指针非空。
 * 实现上是在 IP_EVENT_STA_GOT_IP 回调里**当场**转好字符串存下来（见 sdgoods_wifi.c
 * 的 on_ip_event）⇒ 读它是纯内存拷贝，任何任务、任何时候都能调，不必加锁、不阻塞。
 * ⚠️ 不要在 LVGL 线程里现调 esp_netif_get_ip_info() 现查：那要拿 netif 的锁，
 *    与正在重连的事件任务存在耦合；事件里存一份是零成本且无竞态的。 */
const char *sdgoods_wifi_ip_str(void);

/* ---- 连接状态变化通知（2026-09-28 用户口径：「ip 要真的连接上才会显示出来，
 *      不能显示之前的 ip」）----------------------------------------------------
 * 为什么必须有这条：界面（控制中心网络页那行灰色 IP、状态行、列表高亮）原来只在
 *   **页面自己的动作**里刷新（进页 / 扫完 / 连上 / 开关翻转 / 弹窗断开）⇒
 *   **自发掉线**（AP 关了、走出范围、路由器重启）时，屏上会一直留着上一次的地址，
 *   看着像是还连着。这里把状态变化**主动**告诉调用方：
 *     · IP_EVENT_STA_GOT_IP       ⇒ connected = true （此刻 ip_str / conn_ssid 已就绪）
 *     · WIFI_EVENT_STA_DISCONNECTED ⇒ false
 *     · sdgoods_wifi_disconnect()   ⇒ false（不等异步事件，立刻通知）
 *     · sdgoods_wifi_connect() 开头清状态时 ⇒ false（换连新网络期间别显示旧地址）
 * 🔴 回调在 **Wi-Fi 事件任务**上下文里执行（**不是** LVGL 线程）⇒ 回调里只能投递：
 *    launcher 侧一律走 sdgoods_lvgl_post()，**绝对不能碰 LVGL 对象**（会并发改
 *    LVGL 那几条无锁链表 ⇒ 崩溃，见 sdgoods_lvgl.h）。
 * 回调只带一个 bool；要地址/名字就在回调里调 sdgoods_wifi_ip_str() /
 *    sdgoods_wifi_conn_ssid()（都是纯内存读，跨任务安全）。
 * 🔴 平台层内部已**去重**：只有状态真的翻转才回调一次（重连期 esp_wifi 会连发
 *    DISCONNECTED，不去重会把界面刷成跑马灯、日志也被淹掉）。
 * 传 NULL 注销；重复注册 = 覆盖旧的那个。 */
typedef void (*sdgoods_wifi_state_cb_t)(bool connected);
void sdgoods_wifi_set_state_cb(sdgoods_wifi_state_cb_t cb);

/* ---- 已存凭据 -------------------------------------------------------------
 * 平台层**不决定**凭据存哪里（那是调用方的存储策略）：
 * 🔴 开发底线（见 `docs/RED_LINE.md`）—— 应用数据只许落在高 16M 的 appdata 分区，
 *    只有「appdata 拿不到」的精简分区表固件才允许退 NVS。启动器那侧（sdgoods_cc.c）
 *    把凭据写进 /appdata/wifi/cred.cfg，并通过下面这个回调喂给自动重连。 */
typedef bool (*sdgoods_wifi_cred_cb_t)(char ssid[SDGOODS_WIFI_NAME_MAX + 1],
                                       char pass[SDGOODS_WIFI_PASS_MAX + 1]);

/* 开机自动连：非阻塞，内部起一个低优先级任务，延迟 SDGOODS_WIFI_AUTO_DELAY_MS
 * 后调用 cred_cb 取凭据并静默重试（失败不打搅用户）。app_main 里调一次即可。
 * cred_cb 返回 true = 拿到可用凭据；传 NULL 则直接什么都不做。
 * 🔴 若同时注册了 creds_cb（见下），自动连走**多网**策略（扫描 → 挑候选 → 逐个试）。 */
#define SDGOODS_WIFI_AUTO_DELAY_MS   3000
void sdgoods_wifi_autoconnect(sdgoods_wifi_cred_cb_t cred_cb);

/* ---- 多网凭据（2026-10-01 用户口径）----------------------------------------
 * 「wifi 可以尝试扫描有密码的 ssid 进行连接，第一个扫描的应该是上一次连接过的，
 *   如果第一个 ssid 不存在，就再尝试其他连接过并且有密码的 ssid」
 *
 * 分工不变（平台层**不决定**凭据存哪）：调用方一次性把**所有记住过的网络**交出来，
 * 平台层负责「扫一次 → 取交集 → 排优先级 → 逐个试」。
 *
 * 🔴 顺序即优先级：**第 0 条必须是「上一次连上的那个」**（cred.cfg 那条）。
 *    后续条目的顺序只在「不做扫描」的守望轮转里兜底用（见 sdgoods_wifi.c），
 *    正常开机路径会按信号强度重排，所以传什么顺序都不影响"先试谁"。
 * 返回条数（0 = 一个都没有 / 开关关着）；out 最多写 max 条。
 * 密码可以是空串（开放网络），但不能是 NULL。 */
#define SDGOODS_WIFI_KNOWN_MAX  8     /* 与 SDGOODS_WIFI_NET_MAX 同量级；平台层独立定义，
                                       * 不 include launcher 的头（那会造成反向依赖） */
typedef int (*sdgoods_wifi_creds_cb_t)(char ssids[][SDGOODS_WIFI_NAME_MAX + 1],
                                       char passes[][SDGOODS_WIFI_PASS_MAX + 1],
                                       int max);
void sdgoods_wifi_set_creds_cb(sdgoods_wifi_creds_cb_t cb);

/* ---- 换网语义（2026-10-01 用户口径）----------------------------------------
 * 「连接 wifi b 时自动断开 wifi a；如果 b 连不上，再自动连回 a」
 *
 * sdgoods_wifi_connect() 现在**自带**这两件事，调用方什么都不用改：
 *   ① 进来先 esp_wifi_disconnect() 甩掉当前连接（换网的"自动断开 A"）；
 *   ② 失败后**当场**回退到换之前连着的那个网（"连不上就连回 A"），
 *      密码从多网缓存里取；取不到就打日志说明、保持离线。
 * 🔴 返回值**不会因为回滚成功而变成 ESP_OK** —— B 确实没连上，不能骗调用方。
 *    想知道设备现在什么状态，调 sdgoods_wifi_is_connected() / conn_ssid()。
 *    控制中心那侧的文案是 "Connect failed, back to <A>"（见 sdgoods_cc.c）。 */
#define SDGOODS_WIFI_ROLLBACK_NOTE  "connect() rolls back to the previous net on failure"

/* 连一个**已经存过密码**的网（密码从多网缓存取，查不到按开放网络试）。
 * 主要是串口验收通道 `{conn:<ssid>!` 用：真机上要造「换网/换网失败」那一态，
 * 只靠 UI 点按太难复现。返回值与 sdgoods_wifi_connect() 同义。 */
esp_err_t sdgoods_wifi_connect_saved(const char *ssid);

/* ---- 「上一次连接失败到底为什么」（2026-10-13 报障）--------------------------------
 * 报障原文：「wifi 在 a 的 ssid 下，用户想切到 b 的 ssid，会显示**密码错误**，
 *            需要关掉 wifi 再连接 b，请优化」。
 * 换网顺序那一半在 `connect_raw()` 里修（先断干净 → 再 set_config → 再 connect，
 * 与 IDF 官方 `roaming_app.c` 的 `trigger_legacy_roam()` 一致）；**这一半是"把话说准"**：
 * 旧代码只要这次连接是从键盘页发起的，失败就一律写「密码错误」——
 *   扫不到这个网(201) / AP 拒绝认证(202) / 收不到信号(200) / 已经回滚回 A，
 * 全都说成"密码错了" ⇒ 用户只会反复改密码，最后靠关 Wi-Fi 开关自救。
 *
 * 返回 `wifi_event_sta_disconnected_t.reason`（**0 = 没有可用记录**，界面走兜底文案）。
 * 常用档：
 *   15 4WAY_HANDSHAKE_TIMEOUT / 23 802_1X_AUTH_FAILED → 密码或加密方式不对
 *   202 AUTH_FAIL                                      → AP 拒绝认证
 *   200 BEACON_TIMEOUT / 201 NO_AP_FOUND / 204 / 205   → 这个网络连不上 / 不在范围内
 * `*ssid_out`（可传 NULL）指向失败的那个 SSID（内部静态缓冲，别长期持有；无记录时是 ""）。
 * 🔴 快照在 `sdgoods_wifi_connect()` **失败、且回滚之前**写入 ⇒ 读到的**永远是用户看到
 *    失败的那一次的原因**，不会是回滚那一枪的。纯内存读，任何任务可调。 */
int sdgoods_wifi_fail_reason(const char **ssid_out);

/* 扫一次（**阻塞** 1~6.5s），把「已记住 ∩ 当前扫得到」的网络按优先级排好返回：
 *   ① 上一次连过的那条只要扫得到就**永远第一**；② 其余按 rssi 强→弱。
 * 返回值就是可直接喂给 sdgoods_wifi_connect() 的候选条数；0 = 一个都扫不到 / 没记住任何网。
 * ⚠️ 只能在派生的任务里调（内部扫描阻塞，且要 ~2KB 栈）。 */
int sdgoods_wifi_known_candidates(char ssids[][SDGOODS_WIFI_NAME_MAX + 1],
                                  char passes[][SDGOODS_WIFI_PASS_MAX + 1],
                                  int max);

/* ---- 吞吐增强（2026-09-30 加：下载提速）-----------------------------------
 * ESP-IDF 默认 WIFI_PS_MIN_MODEM（DTIM 间歇收听）。弱信号/远路由下收发窗口被
 * 压到极窄，实测 HTTPS 吞吐塌到 ~3-12 KB/s（2MB 固件要 3 分钟）。
 * 下载大文件前调 perf_boost(true) 切 WIFI_PS_NONE（全速收发），结束后调 false
 * 恢复默认省电。必须在 esp_wifi_start 之后调（本组件 init 后即可）；
 * 未连接/未初始化时调用无副作用。 */
void sdgoods_wifi_perf_boost(bool on);

/* ---- 验收通道：模拟一次「AP 把设备踢下线」-------------------------------------
 * 2026-10-01 加：用于验证「掉线一定会重连」（连接守望）。
 * 与 sdgoods_wifi_disconnect() 的唯一区别是**不挂封条** —— 前者代表用户主动断开
 * （守望必须让路），本函数代表自发掉线（守望必须出手）。
 * 串口键 `{netdrop!` 调它。判据见 .c 里 debug_drop 的注释。 */
void sdgoods_wifi_debug_drop(void);
