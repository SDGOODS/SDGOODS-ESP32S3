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

#include "sdgoods_wifi.h"

#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"          /* 连接守望（20s 周期）用的软件定时器 */
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

static const char *TAG = "sdgoods_wifi";
static bool s_ready;

/* ---- 连接状态（由事件回调写、其它任务只读；不涉及 LVGL，无需跨线程投递） ---- */
static volatile bool s_got_ip = false;
/* 正在跑 sdgoods_wifi_connect() 的「等 IP」过程：守望看到它必须让路 ——
 * 否则会在一次连接还没跑完时再投一次 esp_wifi_connect()，两边互相覆盖。 */
static volatile bool s_connecting = false;
/* 用户**主动**断开/换网 ⇒ 守望不许把旧网偷偷连回来（用户 2026-09-28「连了 A 再连 B」口径）。
 * 只有 sdgoods_wifi_connect() / autoconnect 会把它复位。 */
static volatile bool s_user_off = false;

/* 已保存凭据的**读取回调**，由调用方（启动器 app_sdk.c）提供，platform 层不决定存哪 ——
 * 见 sdgoods_appdata_wifi_cred_load()。
 * 🔴 定义**必须放在文件前部**（2026-09-29 的老坑，2026-10-01 又踩了一次）：
 *    原来它贴在 autoconnect_task 前面，而新加的 `wifi_watchdog_cb` 与 `on_wifi_event`
 *    都在那**之前**就要读它 ⇒ 编译报 's_cred_cb' undeclared（implicit declaration，
 *    -Werror 下直接失败）。凡是"谁都要读"的全局状态一律前置到这里。 */
static sdgoods_wifi_cred_cb_t s_cred_cb = NULL;

/* ---- 多网凭据（2026-10-01 用户口径「扫不到上一个就连别的记住过的」）----------
 * s_creds_cb 由调用方注册（给出**所有**记住过的网络，第 0 条 = 上一次连上的）。
 * 🔴 为什么要再缓存一份（s_known_*）：连接守望跑在 **esp_timer 任务**里，那个任务栈
 *    只有 3~4KB 且**绝不许阻塞** ⇒ 守望里既不能扫描、也放不下 8×(33+65)≈800B 的临时表。
 *    所以让**任务上下文**（autoconnect）把列表取出来存一份，守望只读这份缓存做轮转。
 *    刷新时机：autoconnect 开始前刷一次即可（凭据只在用户连上新网时变，那时设备在线，
 *    等下次开机自然就刷新了）。 */
static sdgoods_wifi_creds_cb_t s_creds_cb = NULL;
static char s_known_ssid[SDGOODS_WIFI_KNOWN_MAX][SDGOODS_WIFI_NAME_MAX + 1];
static char s_known_pass[SDGOODS_WIFI_KNOWN_MAX][SDGOODS_WIFI_PASS_MAX + 1];
static int  s_known_n = 0;

static char s_conn_ssid[SDGOODS_WIFI_NAME_MAX + 1] = "";
/* 前置声明：known_promote 的定义在文件下半部（多网缓存那一节），
 * 而 on_ip_event（GOT_IP）要用它 ⇒ 没有这一行 GCC 14 直接报隐式声明错误。 */
static void known_promote(const char *ssid);
/* 「这一轮连接的目标 SSID」—— 与 s_conn_ssid **不是一回事**：后者会被 DISCONNECTED
 * 事件（换网时必然会来一次）清成空串，而取证日志要说的是"正在连谁"。 */
static char s_conn_target[SDGOODS_WIFI_NAME_MAX + 1] = "";

/* ---- 换网「等到真的断开」＋「上次到底为什么失败」（2026-10-13 用户报障）--------
 * 报障原文：「wifi 在 a 的 ssid 下，用户想切到 b 的 ssid，会显示密码错误，
 *            需要关掉 wifi 再连接 b，请优化」。
 *
 * `s_disc_seq` = DISCONNECTED 事件计数。换网第一步必须先把 STA 从旧 AP 上**断干净**，
 *   而"断开"是**异步**的：`esp_wifi_disconnect()` 一返回，关联往往还在。事件序号前进
 *   才是"关联真的解除了"的权威信号（配合 `esp_wifi_sta_get_ap_info()` 双判据，见
 *   `wait_disassociated()`）。没有它就只能 `vTaskDelay(50)` 赌一把。
 *
 * `s_last_disc_reason` = 最近一次断开的真实 reason（0 = 还没记到）。**只由事件回调写**。
 *   `sdgoods_wifi_connect()` 在失败、且**动回滚之前**把它快照进 s_fail_*（回滚会再连一次，
 *   那次多半成功 ⇒ 会把这里的值覆盖掉，界面就读不到用户真正看到的那次失败了）。
 *   有了它，界面才能把「密码错了」「AP 拒绝认证」「根本扫不到这个网」分开说 ——
 *   报障里那句"会显示密码错误"正是因为没有它（旧代码只要是从键盘进来的失败一律写"密码错误"）。 */
static volatile int  s_disc_seq = 0;
static volatile int  s_last_disc_reason = 0;

/* 最近一次**连接尝试失败**的快照（供控制中心说准原因）。0 = 没有可用记录。 */
static char         s_fail_ssid[SDGOODS_WIFI_NAME_MAX + 1] = "";
static volatile int  s_fail_reason = 0;
static volatile bool s_fail_have = false;
/* 当前 IPv4 点分字符串（"192.168.1.23"），由 GOT_IP 事件当场转好；未连 = ""。
 * 长度 16 够放 "255.255.255.255"（15 字符 + 结尾 NUL）。 */
static char s_ip_str[16] = "";
static esp_event_handler_instance_t s_h_ip = NULL;
static esp_event_handler_instance_t s_h_wifi = NULL;

/* 连接状态变化通知（见 sdgoods_wifi.h 的说明）。事件任务里直接调 ⇒ 回调必须轻量、
 * 且**不许碰 LVGL**（launcher 侧的回调只做 sdgoods_lvgl_post）。 */
static sdgoods_wifi_state_cb_t s_state_cb = NULL;

void sdgoods_wifi_set_state_cb(sdgoods_wifi_state_cb_t cb)
{
    s_state_cb = cb;
}

/* 只在**状态真的翻转**时通知：esp_wifi 在重连过程中会连发 DISCONNECTED，
 * 每次都推一条刷新会把界面刷成跑马灯（也会把日志淹掉）。 */
static void wifi_notify_state(bool connected)
{
    static bool last = false;
    static bool inited = false;
    if (inited && last == connected) {
        return;
    }
    last = connected;
    inited = true;
    if (s_state_cb) {
        s_state_cb(connected);
    }
}

/* ---- 断开原因：**必须文本化** ---------------------------------------------
 * 🔴 2026-10-01 用户报障「网络经常连不上，密码是对的」：
 *    旧日志只有一句 `disconnected (reason=2)` —— 一个**数字**，现场无法判断是
 *    「密码错了」「AP 把设备踢了」「收不到信号」还是「AP 满了」，于是只能猜、只能绕过。
 * 现在每次断开都把原因**连同解释**打出来，像"密码是对的"这类报障第一时间就能分两类：
 *    reason 15/202  ⇒ 认证不过（凭据/security 模式）
 *    reason 200/201 ⇒ AP 不在（信号/SSID/信道）
 *    reason 2/4/207 ⇒ 连上过、后来掉了（AP 侧行为）⇒ 该做的事是**重连**，不是改密码。
 * 只列真机见得到的那些（≤24 是 802.11 标准码，200+ 是 ESP 私有码）。 */
static const char *wifi_reason_txt(int r)
{
    switch (r) {
        case   1: return "UNSPECIFIED";
        case   2: return "AUTH_EXPIRE(AP 侧认证过期把设备踢了)";
        case   3: return "AUTH_LEAVE";
        case   4: return "DISASSOC_INACTIVITY(太久无数据被 AP 解关联)";
        case   5: return "AP_TOOMANY(AP 关联数满了)";
        case   8: return "DISASSOC_LEAVE";
        case   9: return "NOT_AUTHED";
        case  15: return "4WAY_HANDSHAKE_TIMEOUT(密码不对最常见的一跳)";
        case  16: return "GROUP_KEY_TIMEOUT";
        case  17: return "IE_MISMATCH";
        case  18: return "INVALID_GROUP_CIPHER(安全模式不匹配)";
        case  19: return "INVALID_PAIRWISE_CIPHER(安全模式不匹配)";
        case  23: return "802_1X_AUTH_FAILED";
        case 200: return "BEACON_TIMEOUT(收不到 AP 信号)";
        case 201: return "NO_AP_FOUND(扫描不到这个 SSID)";
        case 202: return "AUTH_FAIL(AP 拒绝认证，凭据/BSSID 都可能)";
        case 203: return "ASSOC_FAIL";
        case 204: return "HANDSHAKE_TIMEOUT";
        case 205: return "CONNECTION_FAIL";
        case 207: return "ROAMING(在 AP 间切换)";
        default:  return "-";
    }
}

/* ---- 连接守望：掉了就一定连回来 -------------------------------------------
 * 🔴 2026-10-01 报障的**真正的根因**（比上面那条日志重要得多）：
 *    **IDF 的 STA 从 v4 起就不会自己重连** —— 断线后驱动停在 idle，等应用层再叫一次
 *    esp_wifi_connect()。本站原来的形态是「开机跑一次 autoconnect（3 跳）」，
 *    此后 AP 侧任何一次踢下线（路由器重启 / 信道跳变 / beacon 超时 / AUTH_EXPIRE）
 *    都会让设备**永久离线** —— 而屏上只是变成"没连"，用户看到的就是
 *    「网络经常连不上，密码是对的」。
 *     ⇒ 补一个 20s 周期的守望：只要处于「没连上 + 不是用户主动断 + 有凭据」就再叫一次。
 *
 * 为什么不干脆在 DISCONNECTED 里直接连：`esp_wifi_connect()` 在 AP 不在时会在几秒内
 *   又甩一个 DISCONNECTED 出来 ⇒ 变成每 1~2 秒一次的连|断风暴，日志被刷没、屏上状态狂闪。
 *   所以断开事件里只**快跳一次**（带 3s 节流），常态由本守望以 20s 的节奏兜底。
 * ⚠️ 回调跑在 esp_timer 任务里 ⇒ 只能调**非阻塞**的 API（esp_wifi_connect 符合）。 */
#define SDGOODS_WIFI_WD_PERIOD_US  (20u * 1000000u)
#define SDGOODS_WIFI_WD_MIN_GAP_MS 3000     /* 断开事件里那次"快跳"的节流间隔 */
static esp_timer_handle_t s_wd_timer  = NULL;
static int64_t            s_last_reconn_us = 0;
static unsigned           s_wd_tries  = 0;

/* ---- 守望也会「换网」-------------------------------------------------------
 * 2026-10-01 用户口径的另一半：AP **永久**消失了（换了路由器 / 搬家 / SSID 改了），
 * 光在原地重连同一个网是**永远连不回来**的。所以守望连续 SDGOODS_WIFI_WD_ROTATE_TICKS
 * 个周期（默认 2 × 20s = 40s）还没连上，就换下一个记住过的网再试。
 * 🔴 为什么这里**不扫描**：守望跑在 esp_timer 任务里，扫描是阻塞的（最坏 6.5s）、
 *    还会打断开正在进行的收发 ⇒ 只能按 s_known_* 缓存的顺序轮转（顺序 = 调用方给的，
 *    第 0 条是上一次连上的）。"扫得到才试"这件事由**开机自动连**那条路负责。 */
#define SDGOODS_WIFI_WD_ROTATE_TICKS  2
static int  s_wd_net       = 0;    /* 守望当前在试第几个已存网络 */
static int  s_wd_net_ticks = 0;    /* 在同一个网上已经耗了几个周期 */

/* 非阻塞地「换到某个网并发起连接」—— 守望专用（不能等、不能扫）。 */
static void wd_connect_to(const char *ssid, const char *pass)
{
    wifi_config_t cfg = { 0 };
    strlcpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid));
    if (pass && *pass) {
        strlcpy((char *)cfg.sta.password, pass, sizeof(cfg.sta.password));
    }
    /* authmode 阈值放宽为 OPEN 的理由与 sdgoods_wifi_connect() 里那行完全相同
     * （写成 WPA_WPA2_PSK 会把 WPA2/WPA3 混合与纯 WPA3 的家宽判成不合格）。 */
    cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    const esp_err_t e1 = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    if (e1 != ESP_OK) {
        ESP_LOGW(TAG, "watchdog: set_config('%s') -> %s", ssid, esp_err_to_name(e1));
        return;
    }
    const esp_err_t e = esp_wifi_connect();
    if (e != ESP_OK && e != ESP_ERR_WIFI_CONN) {
        ESP_LOGW(TAG, "watchdog: esp_wifi_connect -> %s", esp_err_to_name(e));
    }
}

static void wifi_watchdog_cb(void *arg)
{
    (void)arg;
    if (!s_ready || s_got_ip || s_connecting || s_user_off) {
        return;
    }

    if (s_known_n > 0) {                 /* 多网：按缓存顺序轮转 */
        s_wd_net_ticks++;
        if (s_wd_net_ticks > SDGOODS_WIFI_WD_ROTATE_TICKS) {
            s_wd_net_ticks = 0;
            s_wd_net = (s_wd_net + 1) % s_known_n;
            ESP_LOGW(TAG, "watchdog: still offline -> rotate to saved net %d/%d '%s'",
                     s_wd_net + 1, s_known_n, s_known_ssid[s_wd_net]);
        }
        if (s_wd_net >= s_known_n) {
            s_wd_net = 0;
        }
        s_wd_tries++;
        ESP_LOGW(TAG, "watchdog: offline %u tick(s) -> reconnect '%s'",
                 s_wd_tries, s_known_ssid[s_wd_net]);
        s_last_reconn_us = esp_timer_get_time();
        wd_connect_to(s_known_ssid[s_wd_net], s_known_pass[s_wd_net]);
        return;
    }

    if (!s_cred_cb) {
        return;
    }
    char ssid[SDGOODS_WIFI_NAME_MAX + 1] = { 0 };
    char pass[SDGOODS_WIFI_PASS_MAX + 1] = { 0 };
    if (!s_cred_cb(ssid, pass) || ssid[0] == '\0') {
        return;   /* 调用方没凭据：连什么都没得连，安静等着 */
    }
    s_wd_tries++;
    ESP_LOGW(TAG, "watchdog: offline %u tick(s) -> reconnect '%s'", s_wd_tries, ssid);
    s_last_reconn_us = esp_timer_get_time();
    wd_connect_to(ssid, pass);
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base; (void)id; (void)data;

    /* 🔴 2026-09-27 用户反馈「连接 ssid a 之后又连 ssid b，列表里 b 不变绿、
     *    上面的连接文案也不显示 b」——根因就在这两行的**顺序**上：
     *      · sdgoods_wifi_connect() 一进来就把 s_conn_ssid 预写成目标 ssid（乐观写法），
     *        紧接着调用 esp_wifi_disconnect() 甩掉旧 AP；
     *      · 那个 DISCONNECTED 事件是**异步**投递的，往往在预写之后才被处理
     *        ⇒ on_wifi_event() 把 s_conn_ssid 清成空串；
     *      · 而这里原来只置 s_got_ip，**不补名字** ⇒ 连上之后「已连接=true、名字=空」。
     *    表现就是：状态行显示 "Connected"（后面没有名字）、列表里没有任何一行是绿的
     *    （第 1 次连接没事，因为那时没有旧连接 ⇒ 不产生 DISCONNECTED 事件）。
     *    ⇒ 名字以**当前真正关联上的 AP**为准（esp_wifi_sta_get_ap_info），不信预写值：
     *      这样无论两个事件谁先谁后，最终落下来的名字都是对的。 */
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        strlcpy(s_conn_ssid, (const char *)ap.ssid, sizeof(s_conn_ssid));
    }
    s_got_ip = true;
    /* 🔴 IP 就在**本事件的 data 里**（ip_event_got_ip_t.ip_info.ip），当场转成点分字符串存下。
     *    控制中心网络页要在开关下方显示它（用户 2026-09-28 第 15 条），而那时若现调
     *    esp_netif_get_ip_info() 要拿 netif 锁、还可能与正在重连的事件任务耦合；
     *    在这里存一份是零成本、零竞态的做法。见 sdgoods_wifi_ip_str()。 */
    if (data) {
        const ip_event_got_ip_t *e = (const ip_event_got_ip_t *)data;
        esp_ip4addr_ntoa(&e->ip_info.ip, s_ip_str, sizeof(s_ip_str));
    } else {
        s_ip_str[0] = '\0';     /* 理论上 GOT_IP 一定带 data，兜底别留旧地址 */
    }
    ESP_LOGI(TAG, "got ip, ap='%s', ip='%s'", s_conn_ssid, s_ip_str);
    /* 连上了 ⇒ 守望的换网进度归零：下次再掉线先试**这个刚连上的网**，而不是接着上次
     * 轮转停下的位置继续（那个网可能正是连不上的那个）。
     * 🔴 但「s_wd_net = 0」只有在**缓存第 0 条就是刚连上的那个**时才等于上一句话 ——
     *    所以这里必须先把刚连上的提到第 0 位。少了这一句，掉线后就会被指向别的网
     *    （autoconnect 连上时不落盘 ⇒ cred.cfg 陈旧 ⇒ 第 0 条是**更早**那个网），
     *    真机实测会把设备拖离当前网并一直离线，见 known_promote() 的注释。 */
    known_promote(s_conn_ssid);
    s_wd_net = 0;
    s_wd_net_ticks = 0;
    /* 真的拿到地址了 ⇒ 通知界面去显示 IP（用户 2026-09-28：「ip 要真的连接上才会显示出来」）。 */
    wifi_notify_state(true);
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base;
    if (id == WIFI_EVENT_STA_DISCONNECTED) {
        s_got_ip = false;
        s_conn_ssid[0] = '\0';
        s_ip_str[0] = '\0';     /* 地址随连接一起失效：界面必须立刻不再显示它 */
        wifi_event_sta_disconnected_t *e = (wifi_event_sta_disconnected_t *)data;
        /* 2026-10-01：数字 reason 看不懂 ⇒ 文本化（映射表见 wifi_reason_txt）。 */
        ESP_LOGW(TAG, "disconnected (reason=%d %s)", (int)e->reason,
                 wifi_reason_txt((int)e->reason));
        /* 2026-10-13：把这一拍记下来，供**换网等待**与**界面文案**用（两处都不许自己猜）。
         * ⚠️ 顺序无所谓，但两句都必须在这条分支里 —— 别挪到下面的快跳之后：
         *    快跳里 `s_connecting` 那一支会 `return`，挪下去就漏记了。 */
        s_disc_seq++;
        s_last_disc_reason = (int)e->reason;
        /* 🔴 自发掉线（AP 关了 / 走出范围 / 路由器重启）也必须通知界面：
         *    否则网络页那行灰色 IP 会**留着上一次的地址**，看着像还连着
         *    （用户 2026-09-28 明确口径：「不能显示之前的 ip」）。 */
        wifi_notify_state(false);

        /* 🔴 掉线的**第一次**立刻补连一次（快），其余交给 20s 周期的守望（慢但无限）。
         *    IDF 的 STA 不会自己重连（详见 wifi_watchdog_cb 的注释）⇒ 少了这两条之一，
         *    用户看到的就是"网络经常连不上"。
         *    ⚠️ 3s 节流：AP 真的不在时「connect → DISCONNECTED」只要 1~2 秒，
         *       不过滤就会变成连|断风暴（既刷屏日志、又让 status 行疯狂闪）。
         *    ⚠️ 用户主动断开的那次**不补**（他在换网 / 有意下线）。 */
        const int64_t now = esp_timer_get_time();
        /* 🔴 取证：s_connecting 挡下快跳时**必须**留一条日志。
         *    换网这种态真机很难造（要有两个 AP），排查时若没有这条，就只能靠读代码
         *    推断"应该被抢了"。打出来的是"**假如没有这行判断，此刻 STA 会被指回哪个网**"，
         *    ⇒ 修复版自己就能给出反例证据（3s 限流，避免重连期刷屏）。 */
        if (s_connecting) {
            static int64_t last_suppressed_us = 0;
            if (now - last_suppressed_us > 3000000) {
                last_suppressed_us = now;
                ESP_LOGW(TAG, "fast-path suppressed: '%s' still connecting -> "
                              "without the s_connecting guard STA would be re-pointed to '%s'",
                         s_conn_target[0] ? s_conn_target : "?",
                         (s_known_n > 0 && s_wd_net < s_known_n) ? s_known_ssid[s_wd_net]
                                                                 : "(last saved net)");
            }
            return;
        }
        /* 🔴 2026-10-01 补 `!s_connecting`（**这就是「连着 A 时连不上 B」的根因**）：
         *    sdgoods_wifi_connect() 为了换网会先 esp_wifi_disconnect() 甩掉 A，
         *    而这次断开是**会投递 DISCONNECTED 事件**的 —— 事件一到，这里的快跳就会
         *    拿 s_known_ssid[s_wd_net]（= 刚被甩掉的 A）去 set_config + connect，
         *    把 STA 的目标**从 B 抢回 A** ⇒ B 永远连不上。
         *    这正好解释了用户的观察：「**必须先手动断开 A** 才能连上 B」——
         *    手动断开之后，connect() 内部那次 disconnect 就不再产生新的 DISCONNECTED
         *    事件（STA 本来就断着）⇒ 快跳无从插手 ⇒ B 连得上。
         *    守望回调早就有这个判断（见 wifi_watchdog_cb），快跳这条路径漏了。 */
        if (!s_user_off && !s_connecting && s_ready &&
            (now - s_last_reconn_us) > (SDGOODS_WIFI_WD_MIN_GAP_MS * 1000)) {
            /* 多网：快跳也用守望当前盯着的那个网（与守望轮转共用同一个下标，
             * 否则两边各连各的、互相覆盖 STA 配置）。 */
            if (s_known_n > 0) {
                if (s_wd_net >= s_known_n) {
                    s_wd_net = 0;
                }
                ESP_LOGW(TAG, "disconnected -> reconnect '%s' now", s_known_ssid[s_wd_net]);
                s_last_reconn_us = now;
                wd_connect_to(s_known_ssid[s_wd_net], s_known_pass[s_wd_net]);
            } else if (s_cred_cb) {
                char ssid[SDGOODS_WIFI_NAME_MAX + 1] = { 0 };
                char pass[SDGOODS_WIFI_PASS_MAX + 1] = { 0 };
                if (s_cred_cb(ssid, pass) && ssid[0] != '\0') {
                    ESP_LOGW(TAG, "disconnected -> reconnect '%s' now", ssid);
                    s_last_reconn_us = now;
                    wd_connect_to(ssid, pass);
                }
            }
        }
    }
}

esp_err_t sdgoods_wifi_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_RETURN_ON_ERROR(err, TAG, "nvs");
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "event");
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "wifi_init");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "mode");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start");

    /* 事件订阅只做一次：最重要的两条是「拿到 IP」（连接成功的判据）与
     * 「STA 断开」（被 AP 踢掉 / 密码错 → 立刻把状态清掉，别让 UI 还显示已连接）。 */
    if (s_h_ip == NULL) {
        esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                            on_ip_event, NULL, &s_h_ip);
        esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                            on_wifi_event, NULL, &s_h_wifi);
    }

    /* 🔴 2026-10-01：把「连接守望」拉起来（20s 周期，掉了就一定连回来）。
     *    放在这里而不是 sdgoods_wifi_autoconnect() 里：那条路只在 app 真的调了才存在，
     *    而守望是**整机级**的兜底（覆盖"开机那 3 跳之后被 AP 踢下线"这整类情况）。
     *    cb 里自带「没凭据不连 / 用户主动断不连 / 正在连接就让路」三重保护 ⇒ 常驻无害。 */
    if (s_wd_timer == NULL) {
        const esp_timer_create_args_t tcfg = {
            .callback = wifi_watchdog_cb,
            .name     = "wifi_wd",
        };
        esp_err_t te = esp_timer_create(&tcfg, &s_wd_timer);
        if (te != ESP_OK) {
            ESP_LOGW(TAG, "watchdog timer create failed: %s", esp_err_to_name(te));
        } else {
            te = esp_timer_start_periodic(s_wd_timer, SDGOODS_WIFI_WD_PERIOD_US);
            if (te != ESP_OK) {
                ESP_LOGW(TAG, "watchdog timer start failed: %s", esp_err_to_name(te));
            } else {
                /* 这条必须有：守望在"连着"的状态下**什么都不打**，
                 * 没有它就分不清"守望在跑"和"压根没建起来"。 */
                ESP_LOGI(TAG, "watchdog armed: re-connect every %us while offline",
                         (unsigned)(SDGOODS_WIFI_WD_PERIOD_US / 1000000u));
            }
        }
    }

    s_ready = true;
    return ESP_OK;
}

/* 驱动一次最多取回多少条原始记录（只用于排序，不直接给用户看）。 */
#define SDGOODS_WIFI_SCAN_RAW_MAX  64

/* 一次扫描，把结果按 **rssi 强→弱** 填进 out（最多 cap 条），返回条数；失败返回 -1。
 * ⚠️ esp_wifi_scan_start(..., true) 是**阻塞**的（13 个信道走完，典型 1~2s，最坏 6.5s），
 *    调用方必须**在派生的任务里**调它，不能在 LVGL 线程里直呼。
 * 🔴 cap 由调用方定：控制中心网络页要 10 条（SDGOODS_WIFI_SCAN_N），而「已记住网络
 *    的候选匹配」要扫全一点（弱信号的家里网可能排不进前 10），见 SDGOODS_WIFI_SCAN_ALL_N。 */
static int scan_sorted(sdgoods_wifi_ap_t *out, size_t cap)
{
    if (!out || cap == 0) {
        return -1;
    }
    if (!s_ready && sdgoods_wifi_init() != ESP_OK) {
        return -1;
    }

    /* ⚠️ dwell 时间直接决定「附近能扫出多少条」：active 扫描是**发探测请求、等应答**，
     *    远处弱信号 AP 常常来不及回包就被跳过了 —— 用户口径「显示附近 10 个信号」，
     *    而 300ms 实测只扫到 5 条（raw=5）。抬到 500ms 给弱 AP 留出应答窗口。
     *    ⚠️ 代价：13 个信道 × 500ms ≈ 6.5s 最坏耗时。扫描跑在派生的任务里，
     *       界面停在 "Scanning..." 不会卡死，所以宁可慢一点也要扫全。 */
    wifi_scan_config_t cfg = {
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active.min = 150,
        .scan_time.active.max = 500,
    };
    if (esp_wifi_scan_start(&cfg, true) != ESP_OK) {
        return -1;
    }

    uint16_t ap_num = 0;
    ESP_ERROR_CHECK(esp_wifi_scan_get_ap_num(&ap_num));
    if (ap_num == 0) {
        return 0;
    }
    /* ⚠️ 旧实现在这里硬截到 32 条 —— 但驱动返回的记录**不按信号强弱排序**（按信道顺序），
     *    密集楼下超过 32 个信号时，排在后面的强信号会被无声丢掉。抬到 64 条反正后面
     *    只用插入排序维护一张 top-cap 有序表，多出的几条记录内存开销可以忽略。 */
    if (ap_num > SDGOODS_WIFI_SCAN_RAW_MAX) {
        ap_num = SDGOODS_WIFI_SCAN_RAW_MAX;
    }

    wifi_ap_record_t *recs = calloc(ap_num, sizeof(*recs));
    if (!recs) {
        return -1;
    }
    uint16_t got = ap_num;
    if (esp_wifi_scan_get_ap_records(&got, recs) != ESP_OK) {
        free(recs);
        return -1;
    }

    /* 按信号从强到弱收下**每一条**扫到的网络 —— **不做同名合并**。
     * 🔴 2026-09-27 用户口径：旧实现把同名 SSID（典型场景是路由器的 2.4G / 5G 起了
     *    同一个名字）合成一条 —— 真机日志 `raw=4 kept=2`，用户连着两次反馈
     *    「ssid 数量不对 / 只显示 2 个」。改成一条记录一条，列表条数 = 无线实际扫到的条数。
     * ⚠️ 收集**不能**写成「先取前 cap 条再排序」：那样先遇到的弱信号会把后遇到的
     *    强信号挤掉 —— 附近信号一多，列表里反而没有最强的那个。这里用插入排序维护
     *    一张有序的 top-cap 表。
     *
     * 🔴 2026-10-01 修一个**真 bug**：旧写法是 `if (all_n >= cap) continue;`
     *    ⇒ 表一收满，后面**再强的信号也一律丢弃**（注释写着"只有比队尾更强才插得进来"，
     *      代码根本没实现这句）。表现是「信号最强的那个有时不在列表里」，取决于信道顺序
     *      —— 正好也让"已记住但信号弱/排位靠后的网"在候选匹配时扫不到。
     *      现在收满后先比队尾：不够强才丢，更强就挤掉队尾再插到正确位置。 */
    memset(out, 0, cap * sizeof(*out));
    size_t n = 0;
    for (uint16_t i = 0; i < got; i++) {
        const char *ssid = (const char *)recs[i].ssid;
        if (!ssid[0]) {
            continue;                     /* 空 SSID = 隐藏网络，列出来没意义 */
        }
        const int8_t r = (int8_t)recs[i].rssi;
        size_t p = n;
        if (n >= cap) {
            if (r <= out[cap - 1].rssi) {
                continue;                 /* 表已满且不比队尾强 ⇒ 丢掉 */
            }
            p = cap - 1;                  /* 比队尾强 ⇒ 挤掉队尾 */
        }
        while (p > 0 && r > out[p - 1].rssi) {   /* 插到合适位置，比它弱的统统往后挪一格 */
            out[p] = out[p - 1];
            p--;
        }
        strlcpy(out[p].ssid, ssid, SDGOODS_WIFI_NAME_MAX + 1);
        out[p].rssi = r;
        out[p].secure = (recs[i].authmode != WIFI_AUTH_OPEN) ? 1 : 0;
        if (n < cap) {
            n++;
        }
    }
    /* ---- 2.4G 信道占用分布（2026-10-01「下载好慢」加的探针）----------------
     * 为什么需要：设备只有 2.4G，而同一时刻 Mac 走 5G 拉同一条链 425 KB/s、
     * 设备只有 7~16 KB/s ⇒ 怀疑 2.4G 被邻居挤了。要看**证据**而不是猜：
     * 本机所在信道上有几个邻居 AP、最强的一个有多强（>-70 dBm 就算实打实的干扰源）。
     * 每次扫描都会打，排查「为什么变慢」时先看这一行。 */
    {
        int cnt[14], best[14];
        for (int c = 0; c < 14; c++) { cnt[c] = 0; best[c] = -128; }
        for (uint16_t i = 0; i < got; i++) {
            const int ch = recs[i].primary;
            if (ch >= 1 && ch <= 13) {
                cnt[ch]++;
                if ((int8_t)recs[i].rssi > best[ch]) { best[ch] = (int8_t)recs[i].rssi; }
            }
        }
        char line[160];
        int off = 0;
        for (int c = 1; c <= 13 && off < (int)sizeof(line) - 16; c++) {
            if (cnt[c] == 0) { continue; }
            off += snprintf(line + off, sizeof(line) - (size_t)off,
                            " ch%02d:%d(%d)", c, cnt[c], best[c]);
        }
        ESP_LOGI(TAG, "scan: 2.4G channel load ->%s", line[0] ? line : " none");
    }
    free(recs);

    /* raw = 驱动报的原始条数，n = 真正留下来的条数。
     * n < raw 的两种正常原因：① 空 SSID 的隐藏网络被跳过；② 扫到的比 cap 多，弱者被淘汰。
     * 排查「列表条数不对」时先看这一行，别靠猜。 */
    ESP_LOGI(TAG, "scan: raw=%u kept=%u, top=%s rssi=%d secure=%d",
             (unsigned)ap_num, (unsigned)n,
             n ? out[0].ssid : "-", n ? out[0].rssi : 0, n ? out[0].secure : 0);
    return (int)n;
}

int sdgoods_wifi_scan(sdgoods_wifi_ap_t *out, size_t max_n)
{
    if (!out || max_n == 0) {
        return -1;
    }
    if (max_n > (size_t)SDGOODS_WIFI_SCAN_N) {
        max_n = (size_t)SDGOODS_WIFI_SCAN_N;
    }
    return scan_sorted(out, max_n);
}

/* ---- 「已记住的网络」× 「当前扫得到的网络」= 连接候选（2026-10-01）----------
 * 用户口径：「wifi 可以尝试扫描有密码的 ssid 进行连接，第一个扫描的应该是上一次
 *   连接过的，如果第一个 ssid 不存在，就再尝试其他连接过并且有密码的 ssid」。
 *
 * 为什么必须先扫一次再连，而不是挨个硬试：
 *   记住过的网络常常有 3~5 个（家 / 公司 / 手机热点…），而人只在一个地方。
 *   硬试的话每个网都要等满 12s 才判失败 ⇒ 开机可能干等一分钟去连一个压根不在的网。
 *   先扫一次（最多 6.5s）把"不在范围内"的那些**当场剔除**，剩下的才值得花时间。
 *
 * ⚠️ 隐藏 SSID 的网络扫不到 ⇒ 走不到候选里。所以调用方在"候选为空"时必须有一条
 *    不扫描的兜底路径（见 autoconnect_task）。 */
#define SDGOODS_WIFI_SCAN_ALL_N  32   /* 候选匹配留多少条扫描结果（界面只要 10 条，
                                       * 但记住的网可能信号很弱、排不进前 10） */

void sdgoods_wifi_set_creds_cb(sdgoods_wifi_creds_cb_t cb)
{
    s_creds_cb = cb;
    s_known_n  = 0;            /* 换回调 ⇒ 旧缓存立刻作废 */
}

/* 把调用方给的凭据列表取回来存一份，供守望在不阻塞、不占栈的前提下轮转。
 * ⚠️ 栈需求 ~800B ⇒ **只能在任务上下文**调，别放进 esp_timer 回调。 */
static void known_refresh(void)
{
    if (!s_creds_cb) {
        s_known_n = 0;
        return;
    }
    char ss[SDGOODS_WIFI_KNOWN_MAX][SDGOODS_WIFI_NAME_MAX + 1];
    char pp[SDGOODS_WIFI_KNOWN_MAX][SDGOODS_WIFI_PASS_MAX + 1];
    const int n = s_creds_cb(ss, pp, SDGOODS_WIFI_KNOWN_MAX);
    s_known_n = (n > 0 && n <= SDGOODS_WIFI_KNOWN_MAX) ? n : 0;
    for (int i = 0; i < s_known_n; i++) {
        strlcpy(s_known_ssid[i], ss[i], sizeof(s_known_ssid[i]));
        strlcpy(s_known_pass[i], pp[i], sizeof(s_known_pass[i]));
    }
    ESP_LOGI(TAG, "known nets: %d%s", s_known_n, s_known_n ? "" : " (none saved)");
}

/* 在多网缓存里按名字找密码（换网失败要回退到旧网时用它）。
 * 找到 ⇒ 拷密码并返回 true；没找到 ⇒ 返回 false（**不动** pass）。 */
static bool known_find(const char *ssid, char *pass, size_t passlen)
{
    if (!ssid || !*ssid) {
        return false;
    }
    for (int i = 0; i < s_known_n; i++) {
        if (strcmp(s_known_ssid[i], ssid) == 0) {
            if (pass && passlen) {
                strlcpy(pass, s_known_pass[i], passlen);
            }
            return true;
        }
    }
    return false;
}

/* ---- 让 in-memory 缓存兑现「第 0 条 = 上一次连上的」这条契约 ---------------------
 * 🔴 为什么必须由平台层**自己**保证，「调用方会给对顺序」这个假设不成立
 *    （2026-10-07 真机确定性复现）：
 *      调用方 sdgoods_wifi_creds_cb() 的第 0 条取自 **cred.cfg**，而 cred.cfg 全工程
 *      **只有「控制中心手动连成功」那一条路会写**（sdgoods_cc.c 的 wifi_connect_task）；
 *      **autoconnect 连上了却不落盘** ⇒ 设备真连的是 B，缓存第 0 条还是更早的 A。
 *      真机证据（两个 SSID 都是占位名：旧的那个 = 扫不到的陈旧网，新的那个 = 实际连上的网）：
 *          cred loaded from appdata: ssid='OldAP'       ← 陈旧
 *          known 'OldAP': not in scan -> skip
 *          autoconnect: 'HomeAP' → connected: HomeAP    ← 真连上的是 HomeAP（这一步没落盘）
 *          `{netdrop!` ⇒ disconnected -> reconnect 'OldAP' now
 *                      ⇒ reason=201 NO_AP_FOUND ×N ⇒ 设备被拖离 HomeAP 且**一直离线**
 *      而 launcher_main.c 里 `{netdrop!` 那段注释自己写的期望就是 `reconnect 'HomeAP'`。
 *    ⇒ 两个消费方（掉线快跳 / 守望轮转）都直接读 s_known_ssid[s_wd_net]，且都以
 *      **0 = 「先试上次那个」** ⇒ 只要第 0 条不是刚连上的，一掉线就会被指向别的网。
 *
 * ⚠️ 这里**只动内存顺序、绝不写盘**：即便 cred.cfg 仍旧陈旧，本次开机内的
 *    快跳 / 守望 / 候选排序也全都正确（开机那条路本来就靠"扫不到就跳过"自愈）。
 *    跨重启的落盘是另一个问题，且**不能在事件任务里做**：本函数所在的事件任务栈很小
 *    （见 sdkconfig 的 `CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE`），而落盘要跑 FAT I/O
 *    并重写 nets.cfg ⇒ 必须投递到某个正常任务上下文去做。
 * ⚠️ 只交换 0↔i，不动其余相对顺序：轮转顺序本身有意义（后面几条仍按"较近连过"排列）。 */
static void known_promote(const char *ssid)
{
    if (!ssid || !*ssid) {
        return;
    }
    if (s_known_n <= 0) {
        /* 缓存空：没什么可提的，但别静默 —— 此时掉线只能靠 cred_cb 那条兜底。 */
        ESP_LOGI(TAG, "known[0] promote skipped: cache empty (connected '%s')", ssid);
        return;
    }
    if (strcmp(s_known_ssid[0], ssid) == 0) {
        return;                     /* 已经在第 0 位（手动连那条路就是这种） */
    }
    for (int i = 1; i < s_known_n; i++) {
        if (strcmp(s_known_ssid[i], ssid) != 0) {
            continue;
        }
        char ts[SDGOODS_WIFI_NAME_MAX + 1];
        char tp[SDGOODS_WIFI_PASS_MAX + 1];
        strlcpy(ts, s_known_ssid[0], sizeof(ts));
        strlcpy(tp, s_known_pass[0], sizeof(tp));
        strlcpy(s_known_ssid[0], s_known_ssid[i], sizeof(s_known_ssid[0]));
        strlcpy(s_known_pass[0], s_known_pass[i], sizeof(s_known_pass[0]));
        strlcpy(s_known_ssid[i], ts, sizeof(s_known_ssid[i]));
        strlcpy(s_known_pass[i], tp, sizeof(s_known_pass[i]));
        /* 🎯 这条日志**自己就是本缺陷的证据**：打印的 `slot i` 就是"陈旧的那条当时
         *    排在第 i 位"；i > 0 即证「第 0 条不是刚连上的」。排查掉线连错网先看它。 */
        ESP_LOGI(TAG, "known[0] promoted: '%s' (was '%s', slot %d)",
                 s_known_ssid[0], ts, i);
        return;
    }
    /* 连上的网不在缓存里（凭据来自 cred_cb 等其它来源，缓存还没刷新）。
     * ⚠️ 这里**必须报**：静默的话，「第 0 条不是刚连上的」又变回那种查不出来的状态
     *    —— 而那正是本模块最容易栽的一类失效。 */
    ESP_LOGW(TAG, "known[0] NOT promoted: '%s' not in cache (%d net(s)); "
                  "a disconnect would re-point STA to '%s'",
             ssid, s_known_n, s_known_ssid[0]);
}

int sdgoods_wifi_known_candidates(char ssids[][SDGOODS_WIFI_NAME_MAX + 1],
                                  char passes[][SDGOODS_WIFI_PASS_MAX + 1],
                                  int max)
{
    if (!ssids || !passes || max <= 0 || s_known_n <= 0) {
        return 0;
    }
    sdgoods_wifi_ap_t aps[SDGOODS_WIFI_SCAN_ALL_N];
    const int an = scan_sorted(aps, SDGOODS_WIFI_SCAN_ALL_N);
    if (an < 0) {
        return 0;      /* 扫描失败 ⇒ 一个候选都不给，宁可让调用方走"硬试上一个"的兜底 */
    }

    /* 候选 = 已记住的网络在扫描结果里的那些；排序键：
     *   ① **上一次连过的**（下标 0）只要扫得到就永远置顶 —— 用户口径的"第一个"；
     *   ② 其余按 rssi 强→弱（都扫到了，先试更可能连上的那个）。 */
    struct { int idx; int8_t rssi; } c[SDGOODS_WIFI_KNOWN_MAX];
    int cn = 0;
    for (int k = 0; k < s_known_n; k++) {
        bool seen = false;
        int8_t r = -127;
        for (int a = 0; a < an; a++) {
            if (strcmp(aps[a].ssid, s_known_ssid[k]) == 0) {
                r = aps[a].rssi;
                seen = true;
                break;
            }
        }
        if (!seen) {
            ESP_LOGI(TAG, "known '%s': not in scan -> skip", s_known_ssid[k]);
            continue;
        }
        int p = cn;
        const int floor = (cn > 0 && c[0].idx == 0) ? 1 : 0;   /* 下标 0 那条锁在最前 */
        while (p > floor && r > c[p - 1].rssi) {
            c[p] = c[p - 1];
            p--;
        }
        c[p].idx  = k;
        c[p].rssi = r;
        cn++;
    }

    const int n = (cn < max) ? cn : max;
    for (int i = 0; i < n; i++) {
        strlcpy(ssids[i],  s_known_ssid[c[i].idx], SDGOODS_WIFI_NAME_MAX + 1);
        strlcpy(passes[i], s_known_pass[c[i].idx], SDGOODS_WIFI_PASS_MAX + 1);
    }
    /* 这条日志是"为什么选了它"的唯一证据：saved = 记住了几个，scanned = 扫到几个，
     * first = 真正会先试谁。排查「开机连到了奇怪的网」先看这一行。 */
    ESP_LOGI(TAG, "known candidates: %d (saved=%d scanned=%d) first='%s'",
             n, s_known_n, an, n ? ssids[0] : "-");
    return n;
}

/* 当前链路自证（调试键 `{wf!`，2026-10-01「下载好慢」加的探针）。
 * 🔴 判吞吐问题时**第一眼看这一行**，别先去怀疑代码：
 *   · rssi ≥ -55 才算好；-65 以下吞吐会明显掉；-75 以下基本跑不动。
 *   · 11n=1 才是 HT（MCS 速率）；只有 11g=1 说明没协商上 HT，速率腰斩。
 *   · ch 配合上面 `scan: 2.4G channel load` 一起看：本机信道的邻居越多、越强，
 *     空口争抢越狠。ESP32-S3 **只有 2.4G**，拥挤信道上就是会慢 —— 那是环境
 *     问题，换固件/改代码都解决不了，只能改路由器信道或靠近 AP。 */
void sdgoods_wifi_dump(void)
{
    if (!s_ready) {
        ESP_LOGW(TAG, "link: wifi not initialized");
        return;
    }
    /* 发射功率：**回读驱动里的实际值**，不引用 `34` 那个字面量。
     * 判据意义（2026-10-22 用户问「现在 wifi 功率是多少」）：`connect_raw()` 里那句
     *   `esp_wifi_set_max_tx_power(34)` 的返回值是**被丢掉的**，光看代码只能证明"想设成 8.5"。
     *   这里回读一次才算自证 —— 若哪天它在 `esp_wifi_start()` 之前就被调用（会返回
     *   ESP_ERR_WIFI_NOT_INIT 而静默失败），回读值会是 PHY 上限 20dBm，一眼就能看出来。
     * 入参/返回单位都是 **0.25 dBm** ⇒ 34 = 8.5dBm。不用 %f（newlib 精简 printf 未必开浮点）。
     * ⚠️ 这是 `max` 而不是"此刻每个速率上的实际功率"：驱动会按速率/信道/法规做回退，
     *    实际值只会 ≤ 这个数。
     * ⚠️ 必须排在"是否已关联"那道门**之前**：没连上 AP 时也要能读到功率，
     *    否则这句话就问不出答案（第一版写在门后，`link: not associated` 之后直接 return）。 */
    {
        int8_t txp = -1;          /* ⚠️ 驱动签名是 `int8_t *`（单位 0.25dBm，±127 ⇒ 足够） */
        const esp_err_t etp = esp_wifi_get_max_tx_power(&txp);
        ESP_LOGI(TAG, "link: tx max=%d (=%d.%02d dBm, %s) phy_cap=%d dBm",
                 (int)txp, (int)txp * 25 / 100, ((int)txp * 25) % 100, esp_err_to_name(etp),
                 (int)CONFIG_ESP_PHY_MAX_WIFI_TX_POWER);
    }

    wifi_ap_record_t ap;
    memset(&ap, 0, sizeof(ap));
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        ESP_LOGW(TAG, "link: not associated (got_ip=%d connecting=%d user_off=%d)",
                 (int)s_got_ip, (int)s_connecting, (int)s_user_off);
        return;
    }
    ESP_LOGI(TAG, "link: ssid='%s' ch=%d rssi=%d auth=%d 11b=%d 11g=%d 11n=%d 11ax=%d ip=%s",
             (const char *)ap.ssid, (int)ap.primary, (int)ap.rssi, (int)ap.authmode,
             (int)ap.phy_11b, (int)ap.phy_11g, (int)ap.phy_11n, (int)ap.phy_11ax,
             s_ip_str[0] ? s_ip_str : "-");
}

int sdgoods_wifi_list(char names[][SDGOODS_WIFI_NAME_MAX + 1], size_t max_n)
{
    if (!names || max_n == 0) {
        return -1;
    }
    sdgoods_wifi_ap_t aps[SDGOODS_WIFI_SCAN_N];
    int n = sdgoods_wifi_scan(aps, max_n > SDGOODS_WIFI_SCAN_N ? SDGOODS_WIFI_SCAN_N : max_n);
    if (n < 0) {
        return -1;
    }
    for (int i = 0; i < n; i++) {
        strlcpy(names[i], aps[i].ssid, SDGOODS_WIFI_NAME_MAX + 1);
    }
    return n;
}

/* ---- 连接 / 断开 / 状态 --------------------------------------------------- */

/* 等驱动**真的**从旧 AP 上下来（换网第一步）。**双判据**，上限 timeout_ms：
 *   ① `s_disc_seq` 前进 —— 收到了 DISCONNECTED 事件（关联已解除的权威信号）；
 *   ② `esp_wifi_sta_get_ap_info()` 失败 —— 此刻确实没有关联着的 AP。
 * 为什么要等（2026-10-13 报障）：`esp_wifi_set_config()` 的文档返回值里明确列着
 *   `ESP_ERR_WIFI_STATE: WiFi still connecting when invoke esp_wifi_set_config`
 *   —— STA 还挂在旧 AP 上（或正在重连）时写配置会被**驱动拒掉**，这一次连接就胎死腹中，
 *   界面只会看到一句失败。而"断开"是异步的：`esp_wifi_disconnect()` 返回时关联往往还在。
 *   ⇒ 旧顺序（set_config 在前）本质是拿一个 vTaskDelay(50) 去赌事件已经处理完，
 *     网络一抖就赌输；用户"先把 Wi-Fi 开关关掉再连"之所以必成，正是因为那一步把 STA
 *     断到了 idle，set_config 再也撞不上。
 * ⚠️ 必须在**协议栈空闲**时返回 true：`i >= 1` 那半个条件给驱动留 20ms 落定
 *    （刚 disconnect 完的第一拍 get_ap_info 可能还没更新）。 */
#define SDGOODS_WIFI_IDLE_WAIT_MS   1500   /* 等"真的解除关联"的上限（超了照样往下走） */
#define SDGOODS_WIFI_CFG_TRIES      3      /* set_config 重试次数（对 ESP_ERR_WIFI_STATE） */
#define SDGOODS_WIFI_CONN_RETRY_MS  150    /* ESP_ERR_WIFI_CONN 瞬态重试前的间隔 */

static bool wait_disassociated(int disc_seq0, int timeout_ms)
{
    const int iters = timeout_ms / 20;
    for (int i = 0; i < iters; i++) {
        if (s_disc_seq != disc_seq0) {
            return true;
        }
        wifi_ap_record_t ap;
        if (i >= 1 && esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return false;
}

/* 一次完整的「设定目标 → 甩掉旧连接 → 发起连接 → 等 IP」（阻塞，最多 ~12s）。
 * 🔴 与旧实现的**唯一**区别：s_connecting 的置位/清位由本函数自己管，且**调用方
 *    可以在它返回后紧接着再调一次**（换网失败回滚就是这么做的）—— 那期间同样
 *    不许守望/快跳插手，否则回滚会被抢回旧网、永远做不成（见 sdgoods_wifi_connect）。 */
static esp_err_t connect_raw(const char *ssid, const char *pass)
{
    /* 🔴 2026-09-28「不能显示之前的 ip」：**换连新网络时先把旧地址作废并通知界面**。
     *    这一句到「新网络真的拿到 IP」之间通常有 1~3 秒，不做的话屏上还挂着 a 的旧地址，
     *    看着像已经连上 b 了。与下面 esp_wifi_disconnect() 产生的 DISCONNECTED 通知是
     *    同一件事，wifi_notify_state() 自带去重 ⇒ 不会推两次刷新。 */
    /* 用户（或调用方）明确要连 ⇒ 解除"主动断开"封条，守望可以正常接管了。 */
    s_user_off  = false;
    s_connecting = true;   /* 让守望在这一次连接跑完之前别插手 */
    s_got_ip = false;
    s_ip_str[0] = '\0';
    strlcpy(s_conn_ssid, ssid, sizeof(s_conn_ssid));
    strlcpy(s_conn_target, ssid, sizeof(s_conn_target));   /* 取证用（不被 DISCONNECTED 清掉） */
    wifi_notify_state(false);

    wifi_config_t cfg = { 0 };
    /* 🔴 2026-09-27 真机抓到的硬伤：**SSID 忘了拷进 config**。cfg 全零 + 只设了
     *    password/authmode，esp_wifi_set_config() 一律报 ESP_ERR_WIFI_SSID（0x3002），
     *    connect 任务这边就成了「点哪个都连不上」。 */
    strlcpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid));
    if (pass && *pass) {
        strlcpy((char *)cfg.sta.password, pass, sizeof(cfg.sta.password));
        /* 🔴 2026-10-01：authmode 阈值从 `WIFI_AUTH_WPA_WPA2_PSK` 放宽为 OPEN。
         *    这个字段是「**最低**可接受的安全等级」—— 但它同时是**候选 AP 的过滤器**：
         *    写成 WPA_WPA2_PSK 时，市面上一批默认 WPA2/WPA3 **混合**或纯 WPA3(SAE)
         *    的家宽/随身 Wi-Fi 会因"协商到的等级不匹配"被判不合格 ⇒
         *    `NO_AP_FOUND(201)` / `AUTH_FAIL(202)` ⇒ 现象正是"密码是对的却连不上"。
         *    ESP32-S3 支持 WPA3(SAE)，交给驱动按 AP 公告的能力自协商最稳；
         *    保留 `> OPEN` 这种"最低门槛"反而只会误伤合法 AP（用户输的就是这个网）。 */
        cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    } else {
        cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    }

    /* 🔴 2026-10-11：PMF(802.11w) 管理帧保护。WPA2/WPA3 **混合** 与纯 WPA3(SAE) 的 AP 要求 PMF；
     *    之前 cfg 全零 ⇒ `pmf_cfg = {capable:0, required:0}` ⇒ STA 不宣告 PMF 能力 ⇒
     *    AP 在认证阶段直接 deauth（真机症状正是 `reason=2 AUTH_EXPIRE`，「密码对却连不上」）。
     *    `capable=true / required=false`：既能连「要求 PMF 的 WPA3」，也能连「不要 PMF 的 WPA2」。 */
    cfg.sta.pmf_cfg.capable  = true;
    cfg.sta.pmf_cfg.required = false;

    /* 🔴🔴 2026-10-11：**限制发射功率**（真根因）。已知 ESP32 在部分 AP —— 尤其手机热点 ——
     *    上，靠得很近时以最大功率发射会让 AP 收不到/收错 STA 的认证/关联帧 ⇒ 现象正是
     *    `reason=2 AUTH_EXPIRE`（认证/关联超时、AP 全程不回应，而屏上却显示"密码错误"）。
     *    真机：S26U rssi=-21（贴脸）时 SAE 认证 4s 超时、WPA2 关联 1s 超时，全程无任何回应。
     *    上游依据：espressif/arduino-esp32 issue #6767、StackOverflow "ESP32 AUTH EXPIRE"
     *    （标准解法 = WiFi.setTxPower(WIFI_POWER_8_5dBm)）。
     *    `esp_wifi_set_max_tx_power` 入参单位 0.25dBm ⇒ 34 = **8.5dBm**（须在 esp_wifi_start 后调）。 */
    esp_wifi_set_max_tx_power(34);   /* 8.5 dBm */

    esp_err_t e = esp_wifi_set_mode(WIFI_MODE_STA);
    if (e != ESP_OK) {
        return e;
    }

    /* ---- ① 先把 STA 从旧 AP 上**断干净**（2026-10-13 报障的修法）-------------------
     * 顺序取自 **IDF 官方换 AP 参考实现**
     *   components/esp_wifi/wifi_apps/roaming_app/src/roaming_app.c
     *   `trigger_legacy_roam()`：issue_disconnect → set_config → connect。
     * 本站旧顺序是 `set_config → disconnect → 50ms → connect`，与官方相反，而且
     * `set_config` 在"还连着旧 AP"时会被驱动以 `ESP_ERR_WIFI_STATE` 拒掉（见
     * wait_disassociated 的说明）—— 那正是用户看到的「连着 A 时切 B 报失败，
     * 关掉 Wi-Fi 开关再连就好」。
     * ⚠️ `s_last_disc_reason` 在这里清零：紧跟着的那次 DISCONNECTED 是**我们自己**
     *    主动断的（reason=1 UNSPECIFIED），不配当"这次连接失败的原因"。
     *    之后若真的认证失败，事件会再写一次真原因（15/202/200…）。 */
    const int disc_seq0 = s_disc_seq;
    const esp_err_t ed = esp_wifi_disconnect();
    s_last_disc_reason = 0;
    const bool idle = wait_disassociated(disc_seq0, SDGOODS_WIFI_IDLE_WAIT_MS);
    /* 🔴 这一行是换网顺序的**唯一取证点**：它出现在 `set_config` 之前，且带上了
     *    "断开这一枪的返回码 + STA 是否真的到了 idle"。判据：`sta idle`。
     *    `still-busy(timeout)` 说明 1.5s 内都没等到解除关联 —— 那是真异常，
     *    会带着下面 set_config 的重试日志一起看。 */
    ESP_LOGI(TAG, "connect_raw: switching to '%s' -> disconnect(%s), sta %s; then set_config",
             ssid, esp_err_to_name(ed), idle ? "idle" : "still-busy(timeout)");

    /* ---- ② 写配置（对 ESP_ERR_WIFI_STATE 重试）-----------------------------------
     * 即使上面等到 idle，驱动内部仍可能因为"上一拍的切换还没收尾"而给一次
     * ESP_ERR_WIFI_STATE。旧代码在这里**直接 return**（一次机会）⇒ 网络一抖就整条失败。
     * 重试是安全的：`esp_wifi_set_config` 是幂等的纯配置写入，没写进去就再写一次。 */
    esp_err_t e2 = ESP_FAIL;
    for (int i = 0; i < SDGOODS_WIFI_CFG_TRIES; i++) {
        e2 = esp_wifi_set_config(WIFI_IF_STA, &cfg);
        if (e2 == ESP_OK) {
            break;
        }
        ESP_LOGW(TAG, "connect_raw: set_config('%s') -> %s (try %d/%d)",
                 ssid, esp_err_to_name(e2), i + 1, SDGOODS_WIFI_CFG_TRIES);
        vTaskDelay(pdMS_TO_TICKS(120));
    }
    if (e2 != ESP_OK) {
        return e2;
    }

    /* 50ms 的呼吸：与官方参考实现一致，给驱动把"刚写好的配置"落进内部状态的时间。
     * ⚠️ 它**不是**用来等断开的 —— 等断开是上面那一段的职责，别再把它当保险。 */
    vTaskDelay(pdMS_TO_TICKS(50));
    esp_err_t e3 = esp_wifi_connect();
    if (e3 == ESP_ERR_WIFI_CONN) {
        /* 🔴 文档里 ESP_ERR_WIFI_CONN = "WiFi internal error, station or soft-AP control
         *    block wrong"，是**瞬态**：驱动刚处理完上一次断开/切换时会给这个码，
         *    隔一下再叫一次就成了。旧代码把它和"真连不上"一律当失败判死 ⇒ 白扔一次机会。 */
        ESP_LOGW(TAG, "connect_raw: esp_wifi_connect -> ESP_ERR_WIFI_CONN (transient), retry once");
        vTaskDelay(pdMS_TO_TICKS(SDGOODS_WIFI_CONN_RETRY_MS));
        e3 = esp_wifi_connect();
    }
    if (e3 != ESP_OK) {
        s_conn_ssid[0] = '\0';
        s_connecting = false;
        return e3;
    }

    /* 等 IP：最多 **12s**（2026-10-01 从 8s 放宽）。
     * 8s 在拥挤的 2.4G 环境不够：扫描 + 认证 + DHCP Discover/Offer 这一串，
     * 弱信号或邻居密集时能拖到 10s 以上 ⇒ 明明下一次就能连上，却被判超时绕走，
     * 这也是"经常连不上"的一分子（不是失败，是**判失败判早了**）。
     * 代价：autoconnect 3 跳最坏从 ~26s 变 ~38s —— 换来的是不再靠运气。 */
    for (int i = 0; i < 120 && !s_got_ip; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (!s_got_ip) {
        s_conn_ssid[0] = '\0';
        ESP_LOGW(TAG, "connect %s timeout", ssid);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "connected: %s", s_conn_ssid);
    return ESP_OK;
    /* ⚠️ s_connecting **故意不在本函数里清**：换网失败紧接着要回滚，回滚期间同样
     *    需要这面旗子挡住守望/快跳。清位统一由 sdgoods_wifi_connect() 收尾时做。 */
}

/* ---- 换网失败 ⇒ 自动回退到换之前连着的那个网（2026-10-01 用户口径）----------
 * 「连接 wifi b 时自动断开 wifi a，如果连接不上再自动连接 wifi a」
 *
 * 为什么**必须**在平台层当场做，而不是交给守望兜底：守望是 **20s 周期**的，
 * 用户点完看到 "Connect failed" 之后要干等半分钟以上才可能自己回来，这半分钟里
 * 设备是**离线**的（推送/下载/列表全断）。回滚是**当场**的：失败的那一秒就往回连。
 *
 * 密码从哪来（逐级放宽）：
 *   ① 多网缓存 s_known_*（autoconnect 刷的，含 nets.cfg 里所有记住过的网）；
 *   ② 缓存空/过时 ⇒ 重新向调用方要一次（known_refresh：UI 刚存过密码时必走这条）；
 *   ③ 还查不到 ⇒ 用 cred_cb 的第 0 条（通常就是上次连上的那个）碰运气；
 *   ④ 都没有 ⇒ 放弃并打日志说明原因 —— 不做无凭据的瞎试。 */
static bool rollback_to(const char *prev)
{
    char pass[SDGOODS_WIFI_PASS_MAX + 1] = "";
    bool have = known_find(prev, pass, sizeof(pass));
    if (!have && s_creds_cb) {
        known_refresh();                  /* ~800B 栈 ⇒ 只能在任务上下文调，这里安全 */
        have = known_find(prev, pass, sizeof(pass));
    }
    if (!have && s_cred_cb) {
        char s2[SDGOODS_WIFI_NAME_MAX + 1] = "";
        char p2[SDGOODS_WIFI_PASS_MAX + 1] = "";
        if (s_cred_cb(s2, p2) && s2[0] != '\0' && strcmp(s2, prev) == 0) {
            strlcpy(pass, p2, sizeof(pass));
            have = true;
        }
    }
    if (!have) {
        ESP_LOGW(TAG, "rollback: no saved password for '%s' -> stay offline", prev);
        return false;
    }
    ESP_LOGW(TAG, "rollback: reconnecting previous '%s'", prev);
    const esp_err_t r = connect_raw(prev, pass);
    ESP_LOGW(TAG, "rollback: '%s' -> %s", prev, r == ESP_OK ? "ok" : "FAILED");
    return r == ESP_OK;
}

esp_err_t sdgoods_wifi_connect(const char *ssid, const char *pass)
{
    if (!ssid || !*ssid) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ready && sdgoods_wifi_init() != ESP_OK) {
        return ESP_FAIL;
    }
    /* 新的一枪开始 ⇒ 上一次的失败记录立刻作废：界面那条"刚才为什么失败"不该跨这一次
     * 连接存活（否则用户改完密码再连、仍然失败时，读到的原因可能是上一轮的）。 */
    s_fail_have = false;

    /* 🔴 「换网之前连着的那个网」必须**在下面改 s_conn_ssid 之前**读下来 ——
     *    它是回滚的唯一依据。同一个网重连（= 重试，不是换网）⇒ 不记（prev 为空），
     *    否则连不上时会拿"自己"当回滚目标，白等一个 12s。 */
    char prev[SDGOODS_WIFI_NAME_MAX + 1] = "";
    if (s_got_ip && s_conn_ssid[0] != '\0' && strcmp(s_conn_ssid, ssid) != 0) {
        strlcpy(prev, s_conn_ssid, sizeof(prev));
        ESP_LOGI(TAG, "connect: switching '%s' -> '%s' (rollback armed)", prev, ssid);
    }

    const esp_err_t r = connect_raw(ssid, pass);
    if (r == ESP_OK) {
        s_fail_have = false;      /* 成功了 ⇒ 上一次的失败记录作废 */
        s_connecting = false;
        return ESP_OK;
    }
    /* 🔴🔴 失败原因的**快照必须在这里做**（下面一动回滚就晚了）：
     *    回滚会再连一次、而且多半成功 ⇒ 那一枪会把 `s_last_disc_reason` 覆盖成
     *    "回滚这次的结果"（成功路径上它被 connect_raw 清成 0），界面在回滚**之后**
     *    才刷新，读到的就不是用户刚刚看到的那次失败了。
     * ⚠️ 所以不能把这段判断塞进控制中心：那侧拿到的是"事后的世界"，看不到失败的因。
     *    平台层在这里留下一份不可变的快照，界面只负责把码翻译成人话（i18n 在 UI 侧）。 */
    strlcpy(s_fail_ssid, ssid, sizeof(s_fail_ssid));
    s_fail_reason = s_last_disc_reason;   /* 0 = 没等到断开事件（超时/瞬态），界面走兜底文案 */
    s_fail_have = true;
    ESP_LOGW(TAG, "connect '%s' failed (%s), last disconnect reason=%d %s -> snapshot for UI",
             ssid, esp_err_to_name(r), s_fail_reason, wifi_reason_txt(s_fail_reason));
    if (prev[0] != '\0') {
        ESP_LOGW(TAG, "connect '%s' failed (%s) -> rollback to '%s'",
                 ssid, esp_err_to_name(r), prev);
        (void)rollback_to(prev);
    }
    s_connecting = false;
    return r;      /* 🔴 回滚成功也**照旧返回失败**：B 确实没连上，不能骗调用方。
                    *    调用方想知道现状就读 sdgoods_wifi_conn_ssid() / is_connected()。 */
}

/* ---- 「上一次连接失败到底为什么」——给界面说准话的**唯一**来源（2026-10-13 报障）----
 * 报障原文：「wifi 在 a 的 ssid 下，用户想切到 b 的 ssid，会显示密码错误，
 *            需要关掉 wifi 再连接 b，请优化」。
 * 前一半（换网顺序）在 connect_raw 里修了；**后一半就是这条接口** ——
 * 旧代码里控制中心只要"这一次连接是从键盘页发起的"就一律写「密码错误」，
 * 于是「扫不到这个网(201)」「AP 拒绝认证(202)」「收不到信号(200)」「已经回滚回 A」
 * 全都被说成"密码错了"，用户当然会去反复改密码、最后只能靠关开关自救。
 *
 * 返回值 = `wifi_event_sta_disconnected_t.reason`（0 表示没有可用记录）。
 * 常用档（完整表见 wifi_reason_txt）：
 *   15 4WAY_HANDSHAKE_TIMEOUT / 23 802_1X_AUTH_FAILED → 密码或加密方式不对
 *   202 AUTH_FAIL                                      → AP 拒绝认证
 *   200 BEACON_TIMEOUT / 201 NO_AP_FOUND / 204 / 205    → 这个网络连不上/不在
 * ⚠️ 快照在 `sdgoods_wifi_connect()` **失败、且回滚之前**写入 ⇒ 本函数读到的**永远是
 *    用户看到失败的那一次的因**，不会是回滚那次的。
 * ⚠️ 只在任务上下文读（纯内存读，无锁）：`*ssid_out` 指向内部静态缓冲，别长期持有。 */
int sdgoods_wifi_fail_reason(const char **ssid_out)
{
    if (ssid_out) {
        *ssid_out = s_fail_have ? s_fail_ssid : "";
    }
    return s_fail_have ? s_fail_reason : 0;
}

void sdgoods_wifi_disconnect(void)
{
    if (!s_ready) {
        return;
    }
    /* 🔴 2026-10-01：给守望挂封条。
     *    没有它，用户点「断开」1 秒后守望会立刻把同一个网连回来 ——
     *    看着就像"点了没用"（也正是"我明明断线了它又连，我没法换网"那类投诉）。
     *    ⚠️ 只在这里挂：connect() 会解封 ⇒ 换网/重新连接一切照旧。 */
    s_user_off = true;
    esp_wifi_disconnect();
    s_got_ip = false;
    s_conn_ssid[0] = '\0';
    s_ip_str[0] = '\0';         /* 同 on_wifi_event：断开即清地址 */
    wifi_notify_state(false);   /* 并**立刻通知界面**收起 IP 行（不等异步的 DISCONNECTED 事件） */
}

bool sdgoods_wifi_is_connected(void)
{
    return s_got_ip;
}

const char *sdgoods_wifi_conn_ssid(void)
{
    return s_conn_ssid;
}

const char *sdgoods_wifi_ip_str(void)
{
    return s_ip_str;
}

/* ---- 验收通道：**模拟一次自发掉线**（看连接守望有没有把网拉回来）--------------
 * 🔴 为什么必须有它：守望是「掉线也要连回来」这条口径的**唯一执行者**，而真机很难
 *    在想要的时间点上制造一次 AP 踢下线（路由器重启不可预约、拔电源要跑过去）。
 *    没有这条通道，"掉了会重连"就只能停留在"代码看起来对"，而不是真机判据。
 *
 * 它与 sdgoods_wifi_disconnect() 的**唯一**区别是不给守望挂封条（s_user_off 保持原样）
 * ⇒ 走的正是自发掉线那条路径。串口键 `{netdrop!` 调它。
 *
 * 期望的一段日志（判据）：
 *     W (…) sdgoods_wifi: disconnected (reason=8 DISASSOC_LEAVE)
 *     W (…) sdgoods_wifi: disconnected -> reconnect 'HomeAP' now  ← 快跳（3s 节流）
 *     I (…) sdgoods_wifi: got ip, ap='HomeAP', ip='…'             ← 几秒内回来
 * 快跳没成功时由 20s 周期的守望兜底：`watchdog: offline N tick(s) -> reconnect 'HomeAP'`。 */
void sdgoods_wifi_debug_drop(void)
{
    if (!s_ready) {
        return;
    }
    ESP_LOGW(TAG, "debug drop: simulate an AP-initiated disconnect");
    (void)esp_wifi_disconnect();
}

/* ---- 验收通道：连一个**已存过密码**的网（串口键 `{conn:<ssid>!`）----------------
 * 为什么必须有它：「连着 A 时去连 B」这个 bug 的正/反例都**只能在真机上造**
 * （要真有两个 AP 才测得准，而真机现场往往只有一个）。有了这条通道，脚本就能
 *   ① 连一个**不存在**的 SSID ⇒ 造出「换网失败」那一态，看有没有自动回滚；
 *   ② 连另一个**存在**的网 ⇒ 看换网成不成功、有没有被旧网抢回去。
 * 密码取自多网缓存（必要时刷新一次），查不到就按**开放网络**试（多半会失败，
 * 但日志会说清楚是"没存过密码"而不是"连不上"）。 */
esp_err_t sdgoods_wifi_connect_saved(const char *ssid)
{
    if (!ssid || !*ssid) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ready && sdgoods_wifi_init() != ESP_OK) {
        return ESP_FAIL;
    }
    char pass[SDGOODS_WIFI_PASS_MAX + 1] = "";
    bool have = known_find(ssid, pass, sizeof(pass));
    if (!have && s_creds_cb) {
        known_refresh();
        have = known_find(ssid, pass, sizeof(pass));
    }
    if (!have) {
        ESP_LOGW(TAG, "connect_saved: no password stored for '%s' -> try as open net", ssid);
    }
    return sdgoods_wifi_connect(ssid, pass);
}

/* ---- 开机自动连 -----------------------------------------------------------
 * 凭据**由调用方提供**（platform 层不决定存哪），"已经连着就不折腾"。 */

/* 开机自动连的重试次数上限。🔴 为什么"只试一次"是硬伤（2026-09-29 真机，P2 配对验收暴露）：
 *
 * 现场：设备页点配对报 `device: pair failed: pair: wifi not connected`。查下去发现
 * 那不是配对的锅 —— `sdgoods_devlink_pair()` 第一句就是 `sdgoods_wifi_is_connected()`
 * 前置检查，而**设备根本没连上网**。
 *
 * 连续冷启动实测（修复前 5 次 3 成 2 败；失败点固定）：
 *   I (4192) sdgoods_wifi: autoconnect: OldAP
 *   W (4262) sdgoods_wifi: disconnected (reason=202)   ← AUTH_FAIL，+80ms 就来了
 *   W (12242) sdgoods_wifi: connect OldAP timeout      ← 内部等 IP 满 8s
 *   W (12242) sdgoods_wifi: autoconnect failed: OldAP  ← 原来到此为止 ⇒ 整机永久离线
 *
 * 归因（**先证伪过一个错误猜想，记下来免得下次重走**）：一开始怀疑是 `sdgoods_wifi_connect()`
 * 里那句无条件 `esp_wifi_disconnect()` 异步投递的 DISCONNECTED 与 connect 抢驱动锁；
 * 改成"只有一个真的关联着 AP 时才断开"后**重测 6 次仍然是 5 次失败、失败点一字不变**
 * ⇒ 该猜想证伪，那句 disconnect 与本案无关（已改回原样，不动它）。
 * 真正对得上现象的解释是 **AP 侧**：上一轮的同 MAC 关联在 AP 里还没老化，设备重新上电
 * 立刻重新认证就被回 AUTH_FAIL；等到下一次尝试（8.8s 后）那条陈旧记录已过期 ⇒ 必成。
 * 这正好解释"永远只坑第 1 次、且卡在固定时刻"。
 *
 * ⇒ 结论：**根因是"失败即退出"**。三次 × 每次内部 8s，最坏 ~26s，用户可接受；
 *    换来的是"插上就一定能连上"，而不是"看运气，运气不好要手动进网络页点一次"。
 * ⚠️ 别把这里当成"AP 坏了"的兜底：reason=202 只在冷启动第一跳出现，第 2 跳必成，
 *    所以重试是**对症**的，不是掩盖问题。 */
#define SDGOODS_WIFI_AUTO_TRIES 3

/* ---- 多网自动连（2026-10-01 用户口径）--------------------------------------
 * 逐网试，而不是死磕一个：
 *   · 第一个候选（上一次连过的）保留 **3 跳** —— 冷启动第一跳被 AP 回 AUTH_FAIL 是
 *     真机常态（旧关联没老化），第 2 跳必成，这个容错必须留着；
 *   · 其余候选各 **1 跳**：它们能进候选就说明**扫得到**，扫得到还连不上多半是密码改了
 *     / AP 拒绝，再等 12s 也没用，不如早点换下一个；
 *   · 一轮最多试 SDGOODS_WIFI_AUTO_MAX_NETS 个网，且整轮有
 *     SDGOODS_WIFI_AUTO_BUDGET_MS 总预算 ⇒ 最坏不会把开机拖成"永远在连网"。 */
#define SDGOODS_WIFI_AUTO_TRIES_FIRST  3
#define SDGOODS_WIFI_AUTO_TRIES_OTHER  1
#define SDGOODS_WIFI_AUTO_MAX_NETS     4
#define SDGOODS_WIFI_AUTO_BUDGET_MS    60000

static void autoconnect_task(void *p)
{
    (void)p;
    vTaskDelay(pdMS_TO_TICKS(SDGOODS_WIFI_AUTO_DELAY_MS));
    if (s_got_ip) {
        goto done;
    }

    /* 先把调用方的凭据列表取回来（同时给守望备一份缓存）。 */
    known_refresh();

    if (s_known_n > 0) {
        char cs[SDGOODS_WIFI_KNOWN_MAX][SDGOODS_WIFI_NAME_MAX + 1];
        char cp[SDGOODS_WIFI_KNOWN_MAX][SDGOODS_WIFI_PASS_MAX + 1];
        int n = sdgoods_wifi_known_candidates(cs, cp, SDGOODS_WIFI_KNOWN_MAX);
        if (n > SDGOODS_WIFI_AUTO_MAX_NETS) {
            n = SDGOODS_WIFI_AUTO_MAX_NETS;
        }
        if (n > 0) {
            const int64_t t0 = esp_timer_get_time();
            for (int i = 0; i < n; i++) {
                const int tries = (i == 0) ? SDGOODS_WIFI_AUTO_TRIES_FIRST
                                           : SDGOODS_WIFI_AUTO_TRIES_OTHER;
                for (int t = 0; t < tries; t++) {
                    if ((esp_timer_get_time() - t0) / 1000 > SDGOODS_WIFI_AUTO_BUDGET_MS) {
                        ESP_LOGW(TAG, "autoconnect: %ums budget exhausted -> stop",
                                 (unsigned)SDGOODS_WIFI_AUTO_BUDGET_MS);
                        goto done;
                    }
                    ESP_LOGI(TAG, "autoconnect: '%s' (net %d/%d, attempt %d/%d)",
                             cs[i], i + 1, n, t + 1, tries);
                    if (sdgoods_wifi_connect(cs[i], cp[i]) == ESP_OK) {
                        goto done;
                    }
                    if (t + 1 < tries) {
                        vTaskDelay(pdMS_TO_TICKS(800));
                    }
                }
            }
            ESP_LOGW(TAG, "autoconnect failed: %d known net(s) tried", n);
            goto done;
        }
        /* 🔴 记住过、但**一个都扫不到**（换了地方 / AP 全关了 / 目标网是隐藏 SSID）
         * ⇒ 不能就此罢手：兜底硬试「上一次连上的」那条，隐藏网络只能这么连上。 */
        ESP_LOGW(TAG, "autoconnect: no saved net visible -> fall back to the last one");
    }

    if (!s_cred_cb) {
        goto done;
    }
    char ssid[SDGOODS_WIFI_NAME_MAX + 1];
    char pass[SDGOODS_WIFI_PASS_MAX + 1];
    ssid[0] = pass[0] = '\0';
    s_cred_cb(ssid, pass);
    if (ssid[0] == '\0') {
        goto done;                      /* 调用方没凭据：静默退出 */
    }
    for (int i = 0; i < SDGOODS_WIFI_AUTO_TRIES; i++) {
        ESP_LOGI(TAG, "autoconnect: %s (attempt %d/%d)", ssid, i + 1, SDGOODS_WIFI_AUTO_TRIES);
        if (sdgoods_wifi_connect(ssid, pass) == ESP_OK) {
            goto done;
        }
        if (i + 1 < SDGOODS_WIFI_AUTO_TRIES) {
            vTaskDelay(pdMS_TO_TICKS(800));
        }
    }
    ESP_LOGW(TAG, "autoconnect failed: %s (%d attempts)", ssid, SDGOODS_WIFI_AUTO_TRIES);
done:
    vTaskDelete(NULL);
}

void sdgoods_wifi_autoconnect(sdgoods_wifi_cred_cb_t cred_cb)
{
    if (!cred_cb) {
        return;
    }
    if (!s_ready && sdgoods_wifi_init() != ESP_OK) {
        return;
    }
    if (s_got_ip) {
        return;
    }
    s_cred_cb = cred_cb;
    /* ⚠️ 栈 4096 → 6144：多网路径里 known_candidates() 要一张 32 条扫描表（~1.2KB），
     *    加上候选的 ssid/pass 各 8 份（~0.8KB），4096 只剩不到 2KB 给 connect 与日志，
     *    栈溢出是**随机崩溃**最难查的那种 ⇒ 直接给足。 */
    xTaskCreate(autoconnect_task, "wifi_auto", 6144, NULL, 2, NULL);
}

void sdgoods_wifi_perf_boost(bool on)
{
    /* 未初始化（init 没跑过）时 esp_wifi_set_ps 会报 INVALID_STATE —— 静默跳过即可：
     * 那种状态下也没有下载可言。见 sdgoods_wifi.h「吞吐增强」一节的实测依据。 */
    if (!s_ready) {
        return;
    }
    const esp_err_t r = esp_wifi_set_ps(on ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM);
    if (r != ESP_OK) {
        ESP_LOGW(TAG, "perf_boost(%d): %s", on, esp_err_to_name(r));
    } else {
        ESP_LOGI(TAG, "wifi power save: %s", on ? "OFF (throughput boost)" : "ON (min modem)");
    }
}
