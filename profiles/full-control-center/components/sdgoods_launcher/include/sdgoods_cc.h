/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 平台层（板级支持包 BSP）· 多应用启动器 · 控制中心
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

/*
 * sdgoods_cc.h —— 控制中心（Control Center）：**设备级统一系统浮层**，启动器与所有 app 共用
 *
 * 从当前屏「顶部下滑」唤出（`sdgoods_app_shell_bind()` 已自动接好手势，见 sdgoods_tap.h）：
 *   一级页只有 3 个圆形图标按钮（同一行居中）：**Settings / About / Exit 或 Power**。
 *   - 「Settings」→ 设置二级页，5 键：上排 Volume / Brightness / Data，
 *     下排靠左 Network / Device
 *       · Volume / Brightness → 二级滑块页，可滑动实时调节
 *       · Data   → 二级信息页（`Voltage x.xxV` / `Level nn%` / `RAM Free` / `MEM Free`，全实测）
 *       · Network → Wi-Fi 扫描 / 连接页；Device → 配对码 / MAC / 解绑页
 *   - 「About」→ 关于页
 *   - 一级页第 3 个按钮按「本固件是不是被启动器管理的 app」二选一（见 sdgoods_device_mode.h）：
 *       · 被管理 app（从 ota_N 启动）      → **Exit**：返回启动器（重启才回得去）
 *       · 启动器宿主 / 单应用主机固件（factory）→ **Power**：关机
 *         ⚠️ 2026-10-13 起「怎么关机」交给宿主决定：启动器口径 = 跳回主页 + 弹二次确认
 *            （`sdgoods_cc_power_request`），确认后才断电；单应用 / 派生宿主照旧立即断电。
 *   🔴 2026-10-02 用户口径：「控制中心的设置按钮里删除电池按钮，把电池里的电压和百分比挪到
 *     data 里，把 data 里的 slot 删除」⇒ 设置页的 **Battery 键已删**（页面本体留着，只有
 *     调试钩子 `sdgoods_cc_debug_open(2)` 还能打开），Data 页改为上面那四行。
 *   一级页底部另有小字：**联网时显示 Wi-Fi 名称（主题色）、断网时显示设备启动模式**
 *   （`SINGLE` / `MULTI`，不带 "Mode" 前缀）——2026-10-02 用户口径。
 *
 * 二级页交互：从底部横条处上滑直接关闭控制中心；从最左边起手左→右滑返回上一级；
 * 电源键短按在任意页先关闭浮层（见 sdgoods_input.c）。
 */

#pragma once

#include <stdbool.h>

#include "lvgl.h"

/* 在当前屏上绑定「从顶部下滑」手势，用于打开控制中心。
 * 启动器在创建主页时调用一次；app 侧由 sdgoods_app_shell_bind() 内部接好，无需自己调。 */
void sdgoods_cc_bind(lv_obj_t *scr);

/**
 * 顶部下滑的「过滤器」—— 开面板**之前**先问它一次，给它一个否决权（2026-10-02 加）。
 *
 * 返回值语义：`true` = 这次手势已被调用方消费掉（**不唤出**控制中心）；
 *             `false` = 照旧唤出。`cb == NULL` 撤销注册（默认 = 照旧唤出）。
 *
 * 为什么要它：主页的「极简模式」（主页上滑 → 只剩壁纸 + 时间日期）要求**下滑先退出
 * 极简**，而顶部那 70px 被本模块的捕获区（360×70、move_foreground）占着 ——
 * 从顶部起手的下滑根本到不了主页自己的手势层。所以在**开面板这个唯一岔路口**上
 * 留一个钩子，比在主页另铺一层捕获区去抢 z 序要稳（后者正是本工程反复踩的"装饰物
 * 吃触摸"那一类坑）。
 *
 * 调用方：`ui_launcher.c` 注册（极简态下滑 = 退出极简，不弹面板）。
 * ⚠️ 只在**主页**这条手势上生效；app 侧走 sdgoods_app_shell_bind() 自己那条，
 *    不受影响（app 里没有极简模式）。
 * 只允许注册一个；重复注册是覆盖。任意任务可调（只写一个指针）。
 */
typedef bool (*sdgoods_cc_top_swipe_filter_t)(void);
void sdgoods_cc_set_top_swipe_filter(sdgoods_cc_top_swipe_filter_t cb);

/* 打开控制中心浮层（一级页）。任意任务可调用：内部走 lv_async_call 转到 LVGL 线程执行。 */
void sdgoods_cc_open(void);

/* 关闭控制中心（含二级页），回到当前屏。
 * 🔴 **同步**：本函数立刻删掉所有 CC 层。给"程序性"调用点用 ——
 *    ui_launcher_create() 删旧屏前先关浮层、以及各 debug_open_*（它们 close 完
 *    立刻 open，非同步的话那句 open 会被 `if (s_cc) return` 吃掉）。
 *    用户手势请用下面的 sdgoods_cc_close_anim()。 */
void sdgoods_cc_close(void);

/* 关闭控制中心（含二级页）——**带收场动画**：整层「往上拖出去」（y: 当前 → −360，
 * 260ms），动画跑完才真正同步拆除（内部即 sdgoods_cc_close()）。
 *
 * 用在哪（2026-10-03 用户口径「控制中心才是整屏拖下和整屏拖上」）：
 *   各页的「底部上滑 / 左缘右滑」返回、以及电源短按关闭 —— 都是用户动作，
 *   与打开时的「整屏拖下来」配成一对。
 * ⚠️ 两条入口的差别只在**时序**，别互相替换：
 *   · 需要"关完立刻就是干净状态、下一句就要用"的场合（如上）必须用同步那条；
 *   · 用户手势用本条，且**不要在它后面紧跟 sdgoods_cc_open()** ——
 *     那 260ms 里 s_cc 还在，open 会先同步落干净再重建（内部已兜住，但没必要绕）。
 * ⚠️ 必须从 LVGL 线程调用（会建 lv_anim / 碰对象树）。 */
void sdgoods_cc_close_anim(void);


/* 调试用（串口控制台钩子，供真机离线截图核验，不参与正常交互流程）：
 *   which = 0 → 控制中心一级页；1 → 数据二级页；2 → 电量二级页（UI 入口已于 2026-10-02 删除，
 *              只剩这个钩子还能打开它）；
 *           3 → 音量滑块页；4 → 亮度滑块页。
 * 任意任务可调用：内部走 lv_async_call 转到 LVGL 线程执行。 */
void sdgoods_cc_debug_open(int which);

/* 打开控制中心的「网络」（Wi-Fi）页 —— 直接落在二级页上（背后是设置页）。
 *
 * 用途（用户 2026-10-01 口径）：主页点未安装的推送项时设备没联网，弹窗里那枚
 *   「去连接 Wi-Fi」按这里跳过去。所以它是**产品功能**，不是调试钩子 ——
 *   与 `sdgoods_cc_debug_open(5)`（串口 'n'）走同一条实现，
 *   免得以后改页面栈时两条路径悄悄不一致。
 * 任意任务可调用：内部走 sdgoods_lvgl_post 转到 LVGL 线程执行。 */
void sdgoods_cc_open_wifi(void);

/* 「设备」页配对码键盘（P2）的无人手入口。
 * 为什么需要：串口只能送**单个字符**（见 sdgoods_console.c 的 `b >= 32 && b < 127`），
 *   而 6 位配对码要点 6 次键 ⇒ 约定 `'0'..'9'` = 点该数字键、`'~'` = 点 OK 键。
 *   ⚠️ 调用方（launcher_main.c）必须**先问 devkey_open()** 再解释这几个字符，
 *   否则 `'6'..'9'` 原有的主页合成手势语义会被静默吃掉。
 *
 * 🔴 2026-09-29：自建的 12 键小键盘已删除，配对码改用**共享滑选键盘**（KB_PAGE_PAIR 页，
 *   与 Wi-Fi 密码页同一套）。对调用方**契约不变**（还是那 11 个字符），但语义精确成：
 *   「当前开着的键盘是不是配对码页」—— 见 sdgoods_cc.c 的 devkey_open()（= kb_is_pair_page()）。
 *   ⚠️ 因此**同一个字符在别的页上是别的意思**：密码页上 `'0'..'9'` 只是普通数字键，
 *     而那几个字符在 launcher_main.c 另有主页合成手势的用途。这就是"先问再解释"的原因。
 *   ⚠️ 数字键在配对码页是**每键 span=2**（3 列 × 4 行：1..9 / DEL 0 OK），所以
 *     `devkey_tap` 内部走 `sdgoods_cc_debug_kb_key_center()` 取**实时键心**，
 *     而不是照旧键盘那套写死坐标 —— 换键盘几何时不需要改这里。
 * 任意任务可调用：前两个只读静态状态，tap 内部走 sdgoods_tap_synth（自带投递）。 */
bool sdgoods_cc_debug_devkey_open(void);
void sdgoods_cc_debug_devkey_tap(int digit);   /* digit: 0..9 */
void sdgoods_cc_debug_devkey_ok(void);
/* 设备页 / 解绑确认弹窗里四枚可点对象的合成点按（全部走合成触摸，顺带验「点得到」）：
 *   0 → 页内 Pair  (中心 (117,196))  —— 开配对码键盘（共享滑选键盘的配对码页）
 *   1 → 页内 Unpair(中心 (243,196))  —— **开**解绑确认弹窗（2026-09-29 起不再一按就解绑）
 *   2 → 弹窗里 Unpair（红键）        —— 真的执行解绑
 *   3 → 弹窗里 Cancel（灰键）        —— 取消（与点弹窗外的遮罩同效）
 * 🔴 2/3 的坐标是从弹窗面板的**实时**左上角推出来的（不是写死的屏幕常量）：
 *    面板改了尺寸 / 对齐 / 按钮偏移也不会**静默**打空。
 * ⚠️ 设备页没开 ⇒ 一律 no-op；which=2/3 而弹窗没开 ⇒ 打一行 WARN 后 no-op。 */
void sdgoods_cc_debug_devtap(int which);

/* 「关于 → 重置」这条链的**无人手入口**（串口合成点按，2026-10-10）。
 *   which = 0 → 打开关于页（控制中心 → About）
 *           1 → 点页内「重置」键（开第 1 级弹窗）
 *           2 → 点弹窗左键（①「删除 APP 和数据」 / ②「取消」）
 *           3 → 点弹窗右键（①「还原」       / ②「确认」）
 * 为什么需要：这条链没有真手走不完（顶滑唤出 → 点图标 → 两级弹窗），而确认之后
 * 设备会**当场重启**、串口随即消失 ⇒ 没有任何"事后补验"的机会。
 * 全部走合成触摸（验的是"点得到"，不是"函数能调"）；坐标从实时对象推，不写死。
 * ⚠️ 页 / 弹窗没开时打一行 WARN 后 no-op（合成手势打空没有任何回执）。
 * 任意任务可调用（合成点按自带投递）。 */
void sdgoods_cc_debug_resettap(int which);

/* 设备页「身份第 2 行」的配对态**三态**覆盖（`{pair1!` / `{pair0!` / `{pairr!`）。
 * 🔴 为什么要有它：验「Paired 改用主题绿」+「已配对时 Pair 键置灰」+「未配对时 Unpair
 *    置灰」这几条口径，需要机器**在两态之间来回切**；而真实切换两个方向都不可重复
 *    （看成已配对要先去网页生成一枚码、再在圆屏上敲 6 位数字；看成未配对要把机器真解绑）。
 *    这个开关只改 `paired` 这一个取值的来源，屏上仍走**真实**渲染路径
 *    （同一个 dev_state_refresh() / dev_btn_set_disabled()）⇒ 量到的就是真颜色。
 * 🔴 v = +1 强制已配对 / -1 强制未配对 / 0 跟随真实令牌。
 *    必须能**减**（-1）而不能只有"或"式的 +1：本机平时真的有令牌，
 *    "或"的写法造不出未配对态 ⇒ 「Unpair 置灰」这条口径会永远验不到（2026-10-01 踩过）。
 * ⚠️ 纯显示开关，不写 flash、不动令牌、重启即失效。
 * ⚠️ 必须在 **LVGL 线程**上调用（串口侧经 sdgoods_lvgl_post 转发）。 */
void sdgoods_cc_debug_set_pair_force(int v);

/* 「按了没反应」离线定位（串口控制台钩子，见 sdgoods_cc.c 里的实现）：
 * 逐颗键做一次 LVGL 真实命中测试，报告键心命中的是键自己还是别的控件。
 * 任意任务可调用：读的都是静态状态，无需转线程。 */
void sdgoods_cc_debug_hitprobe(void);

/* 「布局体检」（串口 `{geo!`，2026-10-23）。量**当前这一屏**的每一个可点目标：
 *   ① 可见四角是否在显示圆内（≤176）；② 有效命中最短边是否 ≥56（含外扩）；
 *   ③ 下缘是否压到底部横条区（>326）。
 * 存在的理由：`sdgoods_swipe_up.c` 里那条「有效圆 R≈137 / y≳269 不上报」是 2026-09-27 的
 *   误判，2026-10-04 标定已证伪（raw 顶到 0/359、映射无缩放）。它当年把一批控件压进屏幕
 *   中部；现在按"面板覆盖全屏 + 目标不能太小"重新铺开，就需要一个**量屏幕而不是读代码**
 *   的判据 ⇒ 改完布局跑它，`small=0 clipped=0 bottom=0` 才算完。
 * ⚠️ 必须在 LVGL 线程上调用（串口侧经 sdgoods_lvgl_post 转发）。 */
void sdgoods_cc_geometry_lint(const char *page);

/* 网络页那枚 Wi-Fi 开关的**当前**中心坐标（供串口调试键 'L' 合成点按用）。
 * 🔴 为什么需要它：开关有**两档纵向位置**（用户 2026-09-27 第 13 条：关 ⇒ 屏内正中
 *    cy=180、开 ⇒ 靠底 cy=250），写死一个 y 会在另一档上打空 —— 而「打空」在这套
 *    合成手势里没有回执，表现为「按了没反应」，最难查。
 *    页面没开（开关对象不存在）时回退到「开」那一档（'L' 的用法本来就是先 'n' 再 'L'）。
 * 任意任务可调用：只读 LVGL 对象坐标，走 sdgoods_cc_debug_* 同一条「不转线程」的路子。 */
void sdgoods_cc_debug_wifi_switch_center(int *x, int *y);

/* 「换网失败」这条**真实 UI 路径**的无人手入口（串口 `{wff:<ssid>!`，2026-10-13）。
 * 为什么需要：用户报障的原话是「连着 A 想切 B 会**显示密码错误**」—— 要证伪它，
 *   光有平台层记下 `reason=201` 不够（那只证明"输入侧"对了），必须拿到**屏上那一句**
 *   的逐字证据。而键盘那条路（点网络行 → 输密码 → OK）没有顺手的无人手入口。
 * 做法：**原样复刻 `kb_ok()` 的后半段**（设 `s_wifi_target` → 置"正在连接…" →
 *   `xTaskCreate(wifi_connect_task)`）⇒ 失败分支一字不改地真跑一遍，于是它自己打的
 *       `wifi connect '<ssid>' failed (…): reason=N verdict='<屏上那句话>', back_to='…'`
 *   就是**屏上文案的逐字证据**；同时网络页状态行也被真实写了一遍，可截图核。
 * ⚠️ ssid 里**不能有** BSP 控制台保留字（`? s S X R`——本机真网就叫 `S26U`）。
 *    假网用 `NOPEAP` 这类安全串；含保留字的网请改用别的入口。
 * ⚠️ 内部延时 4s 才起连接任务：网络页"进页即扫"结束会**无条件重写**状态行。
 * 任意任务可调用（内部投递到 LVGL 线程）；纯验收钩子，重启即失效。 */
void sdgoods_cc_debug_connect_fail(const char *ssid);

/* 网络页里「**盘上记住的那个 ssid**」所在行的可点中心（供串口调试键 '-' 合成点按用）。
 * 用途：点行那条路要用「库里的密码**预填**进密码页」这条分支（用户 2026-09-28 第 15 条），
 *   要**真机**验证它，就必须真的点到那一行 —— 而 `'o'` 只能点第 1 行，列表又按 RSSI 排序，
 *   第 1 行未必是它。
 * 找不到（页面没开 / 没存过凭据 / 该 ssid 不在本次扫描结果里 / 行被滚出视口）返回 false。
 * 任意任务可调用（只读静态状态 + LVGL 滚动量）。 */
bool sdgoods_cc_debug_saved_row_center(int *x, int *y);

/* 多 SSID 密码库（/appdata/wifi/nets.cfg）的两个串口钩子，供第 15/17 条**无人手**自证。
 * 为什么需要：第 15 条的要害是「**按 ssid 分条记**」—— 库里同时有 a、b 两条时，点 a 要填
 *   a 的密码、点 b 要填 b 的。而无人在旁时**没法往键盘里敲密码**（合成点按只能顺序走一遍
 *   每一颗键），所以第二条记录只能由代码造。
 *   · ']' seed  ：把**当前扫描列表里第一个「不是已记住的那个」加密网络**写进库，密码用固定
 *                 测试串 WIFI_NET_SEED_PASS（15 字符，刻意避开常见的 8~12 位，便于与真实
 *                 密码的长度区分）⇒ 屏上那一行会多出一把钥匙，点它预填的是**它自己的**值。
 *   · '[' reset ：清库（app_sdk 的 net_forget_all：删 nets.cfg，随后会从 cred.cfg 迁回
 *                 真实的那条）。**用完必须按一下 '['** —— 测试条目会画出一把连不上的钥匙。
 * ⚠️ 两者都**不碰 cred.cfg**（「上次连上的那个网络」）⇒ 最坏情况也只是库脏，不影响开机重连。
 * 任意任务可调用：seed 只读扫描缓存 + 写文件（nets.cfg 的既有并发约定见 app_sdk.c
 * net_save 的说明），页面刷新一律走 sdgoods_lvgl_post()。 */
void sdgoods_cc_debug_wifi_net_seed(void);
void sdgoods_cc_debug_wifi_net_reset(void);

/* 键盘上「按 token 取某颗键的当前中心坐标」（供串口调试键 '@' 合成点按用）。
 * 为什么需要：`'U'`（逐颗点按）跑到 #10 就会被 Sym 切到符号页，而「大小写键 Aa」只在字母页
 *   ⇒ 想点它、验「大写锁定 = 整键翻转（白底 + 主题色字）」就**没有别的路**；
 *   而坐标又绝不能写死：键盘有 12 张表、两页、还有 span 键，写死必打空，
 *   合成手势打空**没有任何回执**（表现为「按了没反应」，最难查的一类）。
 * 🔴 认的是**键表 token**（"Shift" / "Sym" / "ABC" / "DEL" / "OK" / 单字符），
 *    **不是屏上画的字面量** —— 大小写键屏上画 "Aa"、token 却是 "Shift"。
 * 键盘页没开、或该 token 不在当前这一页 ⇒ 返回 false（x/y 置 0）。
 * 任意任务可调用：只读 LVGL 对象坐标 + 静态键表。 */
bool sdgoods_cc_debug_kb_key_center(const char *token, int *x, int *y);

/* 触摸边缘探针（串口 'e' 开 / 再发 'e' 关）：全屏黑底画布 + 参考环 r=178，
 * 手指划过的每个面板上报坐标都留白点 —— 沿屏幕边缘画一圈再截图，
 * 即可量出 CST816 的真实可触区域（2026-09-27「靠屏幕的字母按不动」定位用）。
 * 任意任务可调用：内部投递到 LVGL 线程建浮层。 */
void sdgoods_cc_debug_touchprobe_open(void);

/* 控制中心（含二级滑块页）当前是否处于打开状态 */
bool sdgoods_cc_is_open(void);

/* 「控制中心的**任意一层**在场吗」—— 比 sdgoods_cc_is_open() 更宽：
 * 后者**故意**漏了设备页（s_dev），因为电源短按依赖它把「设备页在场」判成「没开着」
 * （详见 sdgoods_cc.c 里 sdgoods_cc_is_open() 的注释）。
 * 本函数把 **cc/slider/data/volt/about/set/wifi/kb/dev/lang 全部十层**都算在内，
 * 供「不能把用户正在看的页面拆掉」的那类调用方使用（2026-10-11 主页重建推迟，
 * 见 ui_launcher.c 的 ui_launcher_create()）。
 * 与 sdgoods_cc_close() 的收层清单**必须一一对应**：那里关掉哪几层，这里就数哪几层
 * （那边的判据行是 `s_cc || s_slider || s_data || s_volt || s_about || s_set ||
 *   s_wifi || s_kb || s_dev || s_lang`）。 */
bool sdgoods_cc_any_page_open(void);

/* 🔴🔴 2026-10-13：**豁免「CC 打开 ⇒ 下载让路」** —— 语言包下载专用。
 *
 * 【它修的是一个逻辑上必然的死锁】
 *   `sdgoods_devlink_get_stream_ex()` 的读循环开头有一条让路（2026-10-12 加）：
 *       while (sdgoods_cc_any_page_open()) { vTaskDelay(50); }   // 不设超时上限
 *   本意是「CC 盖住屏幕时，下载的 TCP/TLS 动态缓冲别把内部 DMA 打碎 ⇒ 防刷屏撞
 *   NO_MEM 花屏」。但 **语言页本身就在控制中心里**（CC → 设置 → 语言）：
 *       ⇒ 用户在语言页点「简体中文」时 CC 必然开着
 *       ⇒ 让路条件恒真（且无上限）
 *       ⇒ 任务建得起来、`query` 也拿得到地址（那条路走 devlink_json，**不经过**本
 *         循环），但 **stream 一个字节都不收**。
 *   真机证据（2.2.11，归档 `verify_shots/dl_swipe_yield_2026-10-12/`）：
 *       I cc: lang: 下载任务已创建（内部栈 7680 B …）
 *       I fpk-fetch: query: lang='zh' 136790 B sha=9e0a7628c87c0d7a… url len=393
 *       （之后 300 s 零日志）
 *       I cc: lang: 已有下载在飞 -> 本次点击忽略        ← s_lang_busy 永不清
 *       I devlink: background net PAUSED (download streaming)   ← 常挂
 *   ⇒ 用户看到的就是「下载中文字库永远不动 / 再点没反应」。
 *
 * 【语义】置 true = 「现在有 CC **内部**发起的下载在跑，别让路」。
 *   devlink 那条 while 的条件变成 `any_page_open() && !dl_yield_exempt()`。
 *   · 应用整包下载（`ui_push_install`）**不豁免**，保持 10-12 的原行为；
 *   · 语言包下载（语言页的 `lang_dl_task`）**在自己的生命周期内**开 / 关。
 * ⚠️ 豁免期间**仍会**抢内部 DMA（与 10-12 那次同源的花屏风险）—— 取舍是明确的：
 *    语言页只有一屏静态内容、用户就在看进度条，比"下载永远不动"好得多。
 * ⚠️ 跨任务读写（下载任务写、devlink 读），只读一个 bool ⇒ 与 `s_lang_busy`
 *    同一口径：最坏只是多让/少让一拍，不会错乱对象树。 */
void sdgoods_cc_set_dl_yield_exempt(bool on);
bool sdgoods_cc_dl_yield_exempt(void);

/* 开机恢复音量 / 亮度：从 NVS 读出掉电前保存的值并应用到硬件（无记录则保持出厂默认）。
 * 由使用方在进入首屏时调用一次。 */
void sdgoods_cc_settings_restore(void);

/* 读「用户设定的亮度」（0~100，无 NVS 记录时为出厂默认 80）。
 *
 * 给**启动流程**用：软复位（含「从 app 回启动器」）会「先建主页（内部已 restore 用户亮度）
 * → 再亮屏」，启动流程若硬编 set_backlight(80) 会把刚恢复的用户值覆盖掉。
 * 用本函数取用户意图值去点亮，冷启动与软复位两条路径就都正确了。
 *
 * ⚠️ 不是 sdgoods_lcd_get_backlight()：那个是**瞬时值**，开机动画期 / 息屏期为 0，
 *   拿它去点屏会把「临时熄灭」当成用户偏好。 */
uint8_t sdgoods_cc_brightness_get(void);

/* 以「用户显式设定」的语义改亮度（0~100，内部钳到 1..100）并**立即落盘**。
 * 供「清除数据 / 还原出厂」这类马上重启的路径用；普通调节走滑块自带的防抖落盘。 */
void sdgoods_cc_brightness_set(uint8_t pct);

/* 「控制中心 → 关于 → 重置 → 还原」那一步：把音量 / 亮度在 NVS 里的记录**删掉**，
 * 重启后回到出厂默认。
 *
 * 🔴 删记录（nvs_erase_key）而不是写默认值 —— 免得"出厂默认"这个常量在调用方
 *    再抄一份、将来与 `sdgoods_cc_settings_restore()` 分叉。
 *
 * 供 main/ 的 sdgoods_reset.c（还原档）调用；任意任务可调（只做 NVS 读写）。
 * ⚠️ 它是**重启前**的最后一步：清完之后别再调 sdgoods_cc_flush()，那会立刻写回当前值。 */
void sdgoods_cc_settings_clear(void);

/* 强制立即把当前音量 / 亮度落盘到 NVS（取消挂起的防抖定时器）。
 * 在「进 app / 关机 / 返回启动器」等会立即重启断电前调用，确保最近一次调节不丢失。 */
void sdgoods_cc_flush(void);

/* 读电池电压并换算成电量百分比（控制中心 **Data 页** 与启动器主页底部状态行共用，
 * 保证同一块电池在两处显示的百分比永远一致，不会各写一份阈值后漂移。
 * ⚠️ 2026-10-02 之前它还服务「电量」二级页 —— 那个 UI 入口已按用户口径删掉，
 *    页面本体仍在，只能由调试钩子 sdgoods_cc_debug_open(2) 打开）。
 * 返回 0~100；读数失败（平台层返回 0.f）返回 -1。
 * v_out 可传 NULL，否则回填本次采样的电压（伏特；失败时为 0）。 */
int sdgoods_cc_bat_read(float *v_out);

/* 电源键短按钩子（注册到 sdgoods_set_power_short_handler）：
 * 若控制中心 / 滑块页打开则关闭并返回 true（事件已消费），否则返回 false。
 * 使「短按电源先关浮层」优先于「主页熄屏」。 */
bool sdgoods_cc_power_short(void);

/* ---- 「关机键」的宿主接管钩子（2026-10-13，弱默认在 sdgoods_cc.c，启动器强符号覆盖）----
 *
 * 用户口径（2026-10-13）：「主页长按电源键或是控制中心点击关机按钮**跳到主页弹窗 2 次确认
 * 关机**」⇒ 一级页第 3 键（Power）不再"一按就断电"，而是把决定权交给宿主。
 *
 * 语义：**true = 宿主已接管这次点击**（本模块什么都不做；宿主要自己负责收掉 CC / 回主页 /
 *   弹确认框，最终由 `sdgoods_cc_power_off_now()` 断电）；**false = 照旧立即断电**。
 *
 * 🔴 弱默认（本组件里定义）返回 false ⇒ **单应用 / 派生宿主行为与 2.2.20 及以前一字不差**
 *    （派生工程整文件替换 sdgoods_cc.c/.h 时不会因为多了这一条而改变关机行为）。
 * ⚠️ 调用上下文 = **LVGL 线程**、且在**按钮自己的事件回调里**：实现只许"置标志 / 投递"，
 *    别就地删 CC 层（那是"在事件处理中删掉事件源"），也别做重活。 */
bool sdgoods_cc_power_request(void);

/* 「回主页 + 电源二次确认」统一入口（2026-11-29 用户口径，全勾选控制中心通用）。
 * 两个电源入口（控制中心 Power 键 / 电源键短按）都调它，行为完全一致：
 *   · 先关掉控制中心浮层（回主页）；
 *   · 单应用模式 → 弹「是否关机」→ 确认才 sdgoods_cc_power_off_now()；
 *   · 多应用模式 → 弹「是否跳到启动器」→ 确认才 sdgoods_multi_app_exit_to_launcher()。
 * 内部走 lv_async_call（可在任意上下文调用，含 LVGL 事件回调与平台输入轮询）；
 * 弹窗建在屏幕根、不随控制中心销毁，关 CC 后仍可见。
 * 短按入口的用法：app 的 power_short 钩子在主页时调本函数并返回 true（消费本次短按）。 */
void sdgoods_cc_power_confirm(void);

/* 真正断电（静音 → 音量/亮度落盘 → `sdgoods_power_off()`）。
 * 🔴 与「关机键」共用**同一条**实现：用户口径把"长按电源键"与"点关机键"合并成一个结果，
 *    前置动作必须一致，否则从长按那条走过来的关机会丢掉"先静音"（爆音根因，2026-09-30 修）。
 * ⚠️ 任意任务可调（内部走 `lv_async_call`）⇒ 别在输入事件回调里直接调它（会阻塞 800ms）。 */
void sdgoods_cc_power_off_now(void);

/* 串口 `{cctap!` 的无人手入口：**合成点按一级页那枚「关机键」**（Power）。
 *
 * 用途 = 走通「控制中心点击关机按钮 ⇒ 跳到主页弹窗二次确认」那条链（2026-10-13 口径）
 *   —— 这颗键没有别的无人手办法：合成手势只能给"整屏某点"，而键心只有 LVGL 自己知道。
 * 🔴 坐标从**实时对象**推，不写死；键不存在（Exit 态 / 小鸟上下文 / 页没开）⇒ 打一行
 *    WARN 后 no-op（合成点按打空没有回执，是本工程最难查的一类）。
 * 任意任务可调用（内部投递到 LVGL 线程）。纯验收钩子，重启即失效。 */
void sdgoods_cc_debug_pwrtap(void);

/* ---- 应用上下文（按当前 app 定制控制中心）----------------------------------
 * 控制中心是启动器与所有 app 共用的设备级统一浮层，但某些 app（如小鸟游戏）希望在使用时
 * 屏蔽部分系统按钮、并把第三个键换成「返回主页」而不是关机 / 退出启动器。
 * 由应用层在进入 / 离开该 app 时调用设置；平台层通用逻辑据此调整布局，
 * 不把具体 app 的细节写死在控制中心里。DEFAULT 表示标准控制中心。 */
typedef enum {
    SDGOODS_CC_CTX_DEFAULT = 0,  /* 标准：Settings / About + 第 3 键按设备模式选 Power 或 Exit */
    SDGOODS_CC_CTX_BIRD,        /* 小鸟游戏：一级页只留 Volume / Brightness / Home 三键 */
} sdgoods_cc_app_ctx_t;

/* 设置控制中心的应用上下文（0 / DEFAULT 恢复标准行为）。由应用层调用。 */
void sdgoods_cc_set_app_ctx(sdgoods_cc_app_ctx_t ctx);
