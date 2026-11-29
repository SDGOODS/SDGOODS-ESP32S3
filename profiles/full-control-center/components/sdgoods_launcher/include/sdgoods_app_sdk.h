/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 平台层（板级支持包 BSP）· 应用 SDK（提供给上架 app 的极薄库）
 * https://github.com/SDGOODS/SDGOODS-ESP32S3
 *
 * Copyright (c) 2026 深圳希德创新网络有限公司 (SDGOODS)
 * 「谷仓共创计划」与「谷仓 SDGOODS 开放平台」项目、谷仓次元屏（谷仓电子徽章）设备，
 *   以及本基础代码的著作权与相关权利，均归深圳希德创新网络有限公司所有。
 * SPDX-License-Identifier: Apache-2.0
 *
 * 本文件属于平台层，以 Apache-2.0 发布：可自由商用、可闭源分发。
 *
 * 第三方 / 第一方 app 在上架到启动器时，必须提供「返回启动器」入口，
 * 统一调用 sdgoods_return_to_launcher()。持久数据一律走 sdgoods_appdata_*，
 * 落在高 16M 的 appdata 分区、按 app_id 隔离（设计稿 §1 硬约束）。
 */
#pragma once

#include <stdint.h>
#include <stddef.h>

#include "esp_err.h"

/* 设备启动模式（单应用 / 多应用）检测：app 常用它来决定「返回启动器」入口是否存在、
 * 以及界面该给 Power（关机）还是 Exit（返回启动器）。判定口径见该头文件。 */
#include "sdgoods_device_mode.h"

/* 🔴 必须放在本文件最前面：下面 sdgoods_wifi_cred_cb() 的形参直接用了
 *    SDGOODS_WIFI_NAME_MAX / SDGOODS_WIFI_PASS_MAX。只 include 本头、不 include 它，
 *    任何 .c 都会撞上 "'SDGOODS_WIFI_NAME_MAX' undeclared here"。 */
#include "sdgoods_wifi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 返回启动器（factory）并重启。所有上架（多应用模式）app 的「返回」按钮统一调它。
 *
 * 返回值（v2，2026-09-19）：
 *   ESP_OK                —— 已把下次启动指到 factory 并重启（本函数的正常路径**不返回**，
 *                            因为 esp_restart() 在内部；返回 ESP_OK 只出现在极端竞态下）。
 *   ESP_ERR_INVALID_STATE —— **本固件不是「被启动器管理的 app」**（单应用主机固件，
 *                            或启动器宿主自己），此时本函数**不重启、不改 otadata**，
 *                            只打一条 `return-to-launcher refused: ...` 的 ERROR 日志。
 * ⇒ 界面上的「返回启动器」入口请先用 `sdgoods_device_is_managed_app()` 判断再显示
 *   （平台外壳/控制中心的第 5 个按钮已经这么做了）；直接调也不会出事故，但会「按了没反应」，
 *   日志里有 refusal 原因可查。
 * ⚠️ 单应用固件**不要**靠它做 OTA 后的重启：它的标准 A/B 自更新有自己的重启路径，
 *    调本函数只会被拒（见 docs/APP_SDK.md §3.3）。
 *
 * 说明：返回值从 void 改为 esp_err_t 是**向后兼容**的 —— C 允许忽略返回值，
 *      老代码原样调用照常通过编译。 */
esp_err_t sdgoods_return_to_launcher(void);

/* ---- appdata：按 app_id 隔离的持久数据目录（高 16M 的 appdata 分区）----
 * 每个 app 用自己唯一的 app_id 当目录名，互不越界；卸载/开机孤儿清理会整目录回收。
 *
 * ⚠️⚠️ 平台分区表**不一定有** appdata 分区（2026-09-19 补记，SDK 文档此前没写）：
 *   多应用固件（含本平台的 app0 / 启动器）都有；**单应用固件若自带精简分区表，
 *   很可能只有 nvs + factory**。此时 sdgoods_appdata_mount() 返回 ESP_ERR_NOT_FOUND，
 *   而路径根本不存在 —— **拿着拼出来的路径直接 fopen/mkdir 会失败，甚至写坏别处**。
 *   官方建议：单应用固件沿用平台分区表（见 docs/SINGLE_APP_FIRMWARE.md），
 *   但 app 代码仍必须写兜底分支，因为**第三方固件不受你控制**：
 *
 *     char dir[64];
 *     const bool fat_ok = (sdgoods_appdata_begin(SDG_APP_ID, dir, sizeof(dir)) == ESP_OK);
 *     if (fat_ok) {
 *         // 大对象（日志、音频、缓存、多文件）走 FAT 文件，快且不磨损 NVS
 *         ...
 *     } else {
 *         // 退 NVS：适合几百字节以内的键值（设置、计数、上次状态）
 *         sdgoods_nvs_ensure();          // 平台层统一入口，别自己 nvs_flash_init
 *         nvs_open("myapp", NVS_READWRITE, &h); ...
 *     }
 *
 * 一句话判据：**「appdata 拿不到」是正常返回值，不是异常** —— 必须能跑通第二条路。
 * 想让界面/日志反映真实存储位置，用 sdgoods_appdata_available() 一句话判断。 */

/* 本固件的分区表里是否存在 appdata(data/fat) 分区。**只查找、不挂载**，随时可调。 */
bool sdgoods_appdata_available(void);

/* ★ 推荐入口：挂载 appdata → 建好本 app 的私有目录 → 返回可用的绝对路径。
 *   out 收到形如 "/appdata/<app_id>"，之后自己拼子文件即可：
 *
 *     char dir[64], path[96];
 *     if (sdgoods_appdata_begin(SDG_APP_ID, dir, sizeof(dir)) == ESP_OK) {
 *         snprintf(path, sizeof(path), "%s/log.txt", dir);   // ← 自己补 '/' ✓
 *     }
 *
 *   🔴 **返回的路径没有尾斜杠**（2026-10-05 实测订正；此前本注释写成带斜杠的
 *      "/appdata/<app_id>/"，照它写 `"%s%s"` 会拼出 "/appdata/launcherlog.txt"）。
 *      实现见 app_sdk.c 的 sdgoods_appdata_path_for()：`snprintf("%s/%s", base, app_id)`。
 *      想省事可以照抄 `%s/%s` 的两段式拼法，别信"末尾自带 /"。
 *
 *   ESP_OK                 —— 目录已就绪，out 有效
 *   ESP_ERR_NOT_FOUND      —— 本固件没有 appdata 分区（单应用精简分区表）⇒ **退 NVS**
 *   ESP_ERR_INVALID_ARG / ESP_ERR_INVALID_SIZE —— 参数问题（app_id 为空 / out 太小）
 *   其他（ESP_ERR_NO_MEM、ESP_FAIL…）—— 挂载或建目录失败 ⇒ 同样退 NVS
 *   ⚠️ 失败时 out 的内容不可用，**不要**用它的半成品路径去 fopen。 */
esp_err_t sdgoods_appdata_begin(const char *app_id, char *out, size_t out_len);

/* 挂载 appdata 分区（幂等：重复调用安全）。返回 ESP_OK 表示可用。
 * 一般不用直接调 —— 用 sdgoods_appdata_begin() 更省事（它连目录一起建好）。 */
esp_err_t sdgoods_appdata_mount(void);

/* 卸载 appdata 分区。 */
void sdgoods_appdata_unmount(void);

/* 取得某 app 的私有目录绝对路径（如 "/appdata/<app_id>"，**无尾斜杠**）。
 * out 至少 64 字节。 */
esp_err_t sdgoods_appdata_path_for(const char *app_id, char *out, size_t out_len);

/* ---- 🔴 开发底线的示范实现：Wi-Fi 凭据存哪里 ------------------------------
 *
 * **开发底线（2026-09-27 用户定）：所有应用数据只许存在高 16M 的 appdata 分区**
 * （分区表 `appdata, data, fat, 0x1000000, 0x1000000`，即 /appdata/ 下）：
 *   · 平台刷机 / 装卸载 app 都不会碰它，数据长期安全；
 *   · 按 app_id 隔离，卸载即回收，不会多个 app 互相写坏；
 *   · NVS 只有 24KB 且会被整机清 NVS 连带抹掉，**只放设备级小设置**
 *     （音量 / 亮度 / 语言 / 跳过开机动画），**不许存业务数据**。
 * 唯一允许退 NVS 的情形：本固件分区表没有 appdata 分区（单应用精简分区表） ⇒
 * sdgoods_appdata_mount() 返回 ESP_ERR_NOT_FOUND，那是**正常返回值**，必须能跑通。
 *
 * 下面四个函数就是这套策略的样板，新增任何「应用数据」照抄这个结构即可。 */
bool sdgoods_appdata_wifi_cred_save(const char *ssid, const char *pass);
bool sdgoods_appdata_wifi_cred_load(char *ssid, size_t ssid_len,
                                    char *pass, size_t pass_len);
void sdgoods_appdata_wifi_cred_clear(void);

/* ---- 多 SSID 密码库：记住「每个连过的网络」的密码 ----------------------------
 * 与 cred.cfg 的**分工**（两者都在 /appdata/wifi/ 下，同一套开发底线，绝不写 NVS）：
 *   · cred.cfg —— **上一次**成功连接的 ssid+pass，只服务「开机 / 开关打开时的静默重连」；
 *   · nets.cfg —— **每个连过**的网络的 ssid+pass，服务「点某个网络时把密码填回输入框」。
 * 用户 2026-09-28 第 15 条：「wifi 连接 ssid a，然后再连接 ssid b，然后再点击 ssid a
 *   进去应该可以看到之前输入的密码，然后点 ok 又可以连接 ssid a」——
 *   只存「上一次」是不够的：再点 a 时盘上已经是 b 的密码 ⇒ 只能重输。必须按 ssid 分条记。
 *
 * 🔴 调用方**不需要**分别调用：sdgoods_appdata_wifi_cred_save() 已经顺带把这条并入
 *    nets.cfg（单一调用点 ⇒ 「记住上次」与「记住这个网络」永远不会只写一半）。
 *
 * 文件格式（/appdata/wifi/nets.cfg，一个网络占两行）：
 *     ssid=<SSID>
 *     pass=<PASS>
 * 容量上限 SDGOODS_WIFI_NET_MAX 条，超出时淘汰**文件里最旧的一条**（典型场景是家里 +
 * 公司两三个网络，8 条足够；不做淘汰 UI）。同一个 ssid 再保存 = **就地更新**，不占新槽。
 *
 * 🔴 **一次性迁移（本库晚于 cred.cfg 引入）**：老设备上「已经连过的那个网络」只躺在
 *    cred.cfg 里、本库是空的 ⇒ 升级后点它反而看到**空**密码框（明明记得却要重输，与第 15 条
 *    的语义直接冲突）。所以库的读接口在 **nets.cfg 不存在**时会先把 cred.cfg 那条搬进来
 *    （只在不存在时做 ⇒ 用户删掉某条后不会被复活；搬运用 net_save 这唯一写入口）。 */
#define SDGOODS_WIFI_NET_MAX  8

/* 记住 / 更新一个网络。ssid 为空 ⇒ false。appdata 拿不到 ⇒ false（只警告，不落 NVS）。 */
bool sdgoods_appdata_wifi_net_save(const char *ssid, const char *pass);

/* 查某个 ssid 记过的密码。
 *   找到 ⇒ true，并把密码写进 pass（该网络是开放的 ⇒ 写入空串，仍返回 true）；
 *   没记过 ⇒ false（pass 被清空）。
 * ⚠️ pass 至少给 SDGOODS_WIFI_PASS_MAX + 1 字节。 */
bool sdgoods_appdata_wifi_net_load(const char *ssid, char *pass, size_t pass_len);

/* 调试用：把库里每条打一行 INFO 日志（ssid + 密码**长度**，不打印密码明文），返回条数。
 * 给串口调试键用 —— 手连 a、再连 b 之后按一下，串口就能看到两条都在库里。 */
int sdgoods_appdata_wifi_net_dump(void);

/* 取出库里记过的**所有 ssid**（不含密码），返回条数。
 * out 是「条 × (SDGOODS_WIFI_NAME_MAX+1)」的二维数组，调用方按 `char a[N][33]` 传即可。
 * 🔴 为什么要这个批量接口而不是逐条 net_load()：控制中心网络页一屏最多 10 行，要给每行
 *    判「有没有存过密码」（有就画一把钥匙图标，用户 2026-09-28 第 17 条），逐行调
 *    net_load() 就是 fopen 10 次；本函数**只打开一次**文件、把 ssid 一次取出来，
 *    调用方随后在内存里比对。库最多 SDGOODS_WIFI_NET_MAX 条，一次取完不截断。
 * 文件不存在 / appdata 拿不到 ⇒ 返回 0（out 全部清成空串）。 */
int sdgoods_appdata_wifi_net_list(char ssids[][SDGOODS_WIFI_NAME_MAX + 1], int max);

/* 把整个密码库清空（删掉 nets.cfg 文件本身）。返回 true = 文件已不在。
 * 🔴 删文件 ⇒ 上面那条**一次性迁移**会在下次用到库时再把 cred.cfg 那条搬回来
 *    （即「清空」的实际结果 = 只留下当前连着的那个网络的密码），这正是我们要的语义：
 *    nets.cfg 是**可重建的缓存**，cred.cfg 才是权威的「上次连上的是谁」。
 * 调试用途（串口 '[' 键）与将来的「清除已记住的密码」设置项共用本函数。 */
bool sdgoods_appdata_wifi_net_forget_all(void);

/* Wi-Fi 总开关（控制中心网络页底部那枚拨动开关）的持久化：/appdata/wifi/on.cfg。
 * 与凭据同族、同一个分区，同样**绝不写 NVS**。
 *   save：写 on=1 / on=0；appdata 拿不到时返回 false（**不落 NVS**，只打警告）。
 *   load：返回当前开关状态。
 * 🔴 **默认「关」（用户 2026-09-27 口径：「默认 wifi 是关闭的」）**：
 *    文件不存在（首次开机 / 恢复出厂）/ 文件内容坏了 / appdata 挂不上 ⇒ 一律返回 false。
 *    配套界面口径（同日第 13 条）：关着的时候网络页只有一枚**屏内正中**的 OFF 开关、
 *    不显示任何文案（`Wi-Fi off` 那句已删）⇒ 首次开机就是这个干净画面。
 *    「默认关」不等于锁死：开关在控制中心网络页里随时能打开（存不下来时下次开机回到关）。
 * 🔴 save 只负责落盘：断开连接 / 重新扫描由调用方（sdgoods_cc.c 的网络页）自己决定。
 * 🔴 开机自动重连**读同一个文件**门控（见 sdgoods_wifi_cred_cb），所以这里改状态
 *    就等于改了「下次开机连不连」。 */
bool sdgoods_appdata_wifi_enabled_save(bool on);
bool sdgoods_appdata_wifi_enabled_load(void);

/* 喂给 sdgoods_wifi_autoconnect() 的凭据回调（由启动器 app_main 直接传函数名）。
 * 只给「上一次连上的那一条」（cred.cfg）。 */
bool sdgoods_wifi_cred_cb(char ssid[SDGOODS_WIFI_NAME_MAX + 1],
                          char pass[SDGOODS_WIFI_PASS_MAX + 1]);

/* 喂给 sdgoods_wifi_set_creds_cb() 的**多网**凭据回调（2026-10-01）。
 * 一次把所有记住过的网络交出去：**第 0 条 = 上一次连上的**，其后来自 nets.cfg。
 * 返回条数（0 = 开关关着 / 一个都没记住）。平台层据此做「扫描 → 挑候选 → 逐个试」。 */
int sdgoods_wifi_creds_cb(char ssids[][SDGOODS_WIFI_NAME_MAX + 1],
                          char passes[][SDGOODS_WIFI_PASS_MAX + 1], int max);

#ifdef __cplusplus
}
#endif
