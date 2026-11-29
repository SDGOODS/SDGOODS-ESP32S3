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

/* 控制中心（Control Center）实现 —— **设备级统一系统浮层**，启动器与所有 app 共用。
 *
 * 顶部下滑唤出 → 一级页 3 个圆形图标按钮排成一行（Settings / About / Exit 或 Power）；
 * **开 / 合动画（2026-10-03 用户口径）**：唤出时整层「**整屏拖下来**」（y −360 → 0），
 * 关闭（底部上滑 / 左缘右滑 / 电源短按）时「**整屏拖上去**」（y → −360，跑完才真删）。
 * 实现与两条入口的差别见 `sdgoods_cc_close_anim()` 那一节。
 * 「Settings」进设置二级页 —— 上排 Volume / Brightness / Data、下排左对齐 Network / Device。
 * 点击 Volume、Brightness 进二级滑块页（可滑动实时调节）；Data 进数据页
 * （**2026-10-02 用户口径**：删掉设置页的 Battery 键，电池电压与百分比并入 Data 页）。
 * 一级页第 3 个按钮按 sdgoods_device_is_managed_app() 二选一：
 *   · 被管理 app（从 ota_N 启动）        → Exit ：返回启动器（重启才回得去）
 *   · 启动器宿主 / 单应用主机固件（factory）→ Power：关机
 * 一级页底部另有小字：**联网时显示 Wi-Fi 名称（主题色），断网时显示设备启动模式**
 * （`SINGLE` / `MULTI`，不带 "Mode" 前缀，灰色）——2026-10-02 用户口径。
 *
 * 圆屏约束：所有内容落在 360 直径圆内；浮层本身做 360×360 方块，四角天然不可见。
 * 圆形按钮的图标用 LVGL 画布在运行时绘制（白色线条 + 透明底），按钮内不放任何文字；
 * 下方 caption 仍用内置字体，与首页「图标→名称」间距保持一致。
 */

#include "sdgoods_cc.h"
#include "sdgoods_device_mode.h"
#include <stdio.h>             /* snprintf：slide perf 探针拼每步耗时串（2026-10-24） */

#include "esp_app_desc.h"      /* esp_app_get_description：单应用模式下报「当前 app 名」 */
#include "esp_mac.h"           /* esp_read_mac：关于页显示本机 MAC（2026-10-22 用户口径） */
#include "esp_heap_caps.h"     /* heap_caps_get_largest_free_block：配对任务建不起来时给出**真实余量** */
#include "esp_timer.h"         /* esp_timer_get_time：开合动画的 `prep=` 准备耗时 */
#include "driver/usb_serial_jtag.h" /* usb_serial_jtag_is_connected：电池"插 USB 变绿"（同启动器） */
#include "esp_log.h"
#include "freertos/FreeRTOS.h" /* vTaskDelay：关机前短暂停留，让 "Power Off" 文字可见 */
#include "freertos/task.h"
#include "nvs.h"               /* 音量 / 亮度掉电保存 */
/* sdgoods_wifi.h 在第 55 行统一 include（网络页：扫描 / 连接 / 已存凭据，平台层） */

#include "lvgl.h"
#include "extra/others/snapshot/lv_snapshot.h"   /* 开合动画的「条带滑动」：拍全屏快照用 */
#include "sdgoods_fonts.h"     /* 字体别名层：中文子集已移除，详见 sdgoods_fonts.h */
#include "sdgoods_lcd.h"       /* sdgoods_lcd_anim_strip/pair：整屏滑动直接写面板 */
#include "sdgoods_input.h"     /* sdgoods_touch_get_point：按键回显行读上报坐标 */
#include "sdgoods_lvgl.h"      /* sdgoods_lvgl_post：跨任务投递到 LVGL 线程的唯一入口 */
#include "sdgoods_audio.h"     /* sdgoods_audio_set/get_volume */
#include "sdgoods_power.h"     /* sdgoods_power_off */
/* ★ 2026-10-22：CC 的**所有**页面（一级 + 各二级）改用这一个仲裁层。
 * 它把「返回 / 上滑」的判据做成与亮度·音量页**同一套**（`SL_G_*` 同值）：
 *   · 上滑可在底部**任意 x** 起手（老 swipe_up 只有中间 212px）；
 *   · 返回只要「以横为主」（老 swipe_back 要求横向 2 倍以上）；
 *   · 先锁方向再判位移（先横后竖的抖动不会既返回又上滑）。
 * 🔴 2026-10-22 第二轮（用户：「这些页返回上一级的手势比较难触发」）：
 *    普通二级页的**起手带 24 → 48**、返回位移 64 → 48、角度 `adx>ady` → `adx*3>=ady*2`，
 *    并按 `PRESS_LOST` 也完成一次。**滑块页（亮度/音量）保持 24/64** —— 它有横向滑条，
 *    左沿 ≈40，扩到 48 会把"拖滑条"判成返回。⇒ 从此"同值"只对不含横向控件的页成立，
 *    这是有意的分档，不是又一次漂移（详见 sdgoods_swipe_page.c 的宏头）。
 * ⚠️ 别为了"兼容"再把那两条老捕获层加回来 —— 两者叠在同一页会**互相抢事件**
 *    （左下角重叠区），症状是"上滑有时灵有时不灵"。 */
#include "sdgoods_swipe_page.h"

#include "esp_heap_caps.h"       /* heap_caps_get_free_size：RAM 统计 */
#include "esp_vfs_fat.h"         /* esp_vfs_fat_info：读 appdata 空闲容量 */
#include "sdgoods_launcher.h"    /* 插槽数 / 已装 app 枚举 */
#include "sdgoods_app_sdk.h"     /* sdgoods_appdata_mount / unmount */
#include "sdgoods_hw_info.h"     /* sdgoods_hw_bat_v：电池电压（ADC1_CH7） */
#include "sdgoods_tap.h"         /* 全局手势策略：PRESS_LOCK + 点按位移守卫 */
#include "sdgoods_app_shell.h"   /* sdgoods_app_shell_notify_overlay：浮层开/关 → app 暂停/恢复 */
#include "sdgoods_hooks.h"       /* sdgoods_device_is_multi_app_mode / sdgoods_multi_app_exit_to_launcher：电源确认按模式分流 */
#include "sdgoods_nvs.h"        /* sdgoods_nvs_ensure：平台自己保证 NVS 可用（最小 app 可能不初始化） */
#include "sdgoods_wifi.h"       /* 网络页：扫描 / 连接（平台层） */
/* 语言包（P6 Language 页，2026-10-06）：本页要用到的只有**平台层那一半** ——
 * 状态 / 状态文案 / 字形闸门 / 下载回调类型。下载**实现**在应用层
 * （main/sdgoods_fontpack_fetch.c），本文件经**弱符号**调它（见 LANGUAGE 那一节的注释）。 */
#include "sdgoods_fontpack.h"
/* 界面语言开关与取词宏。⚠️ 本文件 2026-10-06 起才开始用它 ——
 * 在这之前控制中心各页的文案是**成片硬编码英文**（方案 §8 第 4 条点的就是这个）。 */
#include "sdgoods_i18n.h"
#include "esp_system.h"         /* esp_restart：Language 页「下载/切换成功自动重启」（重启键已删） */
#include <stdio.h>
#include <stdarg.h>             /* dev_status_set 的可变参数（设备页 P2） */
#include <string.h>
#include <time.h>     /* localtime_r：一级页顶部的 12 小时制时钟 */
#include <math.h>               /* cosf/sinf：触摸探针画参考环 */

#include "esp_ota_ops.h"        /* esp_ota_get_running_partition：运行分区（取槽编号 / 镜像大小） */
#include "esp_partition.h"      /* esp_partition_find / read：枚举 ota 槽、读运行镜像头 */
#include "sdgoods_app_info.h"   /* SDGOODS_APP_VERSION：透传 version.txt（与弹框读的 esp_app_desc.version 同源，不再 +1） */
#ifndef SDGOODS_APP_VERSION
#define SDGOODS_APP_VERSION "1.0.0"   /* 头未生成时的兜底（正常由 gen_app_info.py 注入） */
#endif

/* 控制中心功能开关：派生时 write_cc_features() 生成 cc_features.h 定义这些值。
 * 未勾选的项编译期剔除对应按钮/页面/函数（gc-sections 连带删掉专属代码）。
 * 这里给兜底全 1 —— 直接用本 profile 源码（未经派生）时行为不变。 */
#include "cc_features.h"
#ifndef SDGOODS_CC_AUDIO
#define SDGOODS_CC_AUDIO 1
#endif
#ifndef SDGOODS_CC_BRIGHTNESS
#define SDGOODS_CC_BRIGHTNESS 1
#endif
#ifndef SDGOODS_CC_DATA
#define SDGOODS_CC_DATA 1
#endif
#ifndef SDGOODS_CC_NETWORK
#define SDGOODS_CC_NETWORK 1
#endif
#ifndef SDGOODS_CC_DEVICE
#define SDGOODS_CC_DEVICE 1
#endif
#ifndef SDGOODS_CC_LANGUAGE
#define SDGOODS_CC_LANGUAGE 1
#endif
#ifndef SDGOODS_CC_BATTERY
#define SDGOODS_CC_BATTERY 1
#endif
#ifndef SDGOODS_CC_CLOCK
#define SDGOODS_CC_CLOCK 1
#endif

/* ⚠️ 2026-10-06：原 `LV_FONT_DECLARE(si_yuan_black_icon_1{4,6})` 两行**已删** ——
 *    这两个名字现在是 sdgoods_fonts.h 里的**宏**（指向运行时字体指针 sdg_ui_font_1{4,6}，
 *    语言包加载后指向中文能用的字体），LV_FONT_DECLARE 会展开成
 *    `extern const lv_font_t (*sdg_ui_font_16);` ⇒ 语法错误。
 *    声明改由 sdgoods_fonts.h 的 `extern lv_font_t *sdg_ui_font_1{4,6};` 承担。 */
/* ⚠️ 12px **ASCII 子集**（原供键盘功能键用）**v2.0.106 起已退休**：功能键改走 16px
 * （见 KB_FN_FONT），全键盘只剩一个字号 ⇒ 该字体无人引用，声明与源文件（sdgoods_board/
 * CMakeLists.txt 的 fonts/si_yuan_black_fn_12.c）已一并移除，省一点 flash。
 * 留此注释只是让后来者知道 `si_yuan_black_fn_12.c` 曾经存在、以及它为什么退休。 */
/* 20px **ASCII 子集**：只给键盘页**输入框**里的文字用（用户 2026-09-28：输入文字偏小）。
 * 同样不挂 fallback（字符集封闭），生成命令见该文件头部 Opts 行。 */
LV_FONT_DECLARE(si_yuan_black_fn_20);

/* 控制中心各按钮的图标：用 LVGL 画布在运行时绘制（白色线条 + 透明底），
 * 不放任何文字字形——满足「按钮内不要用文字显示」。画布缓冲用固定大小的池子，
 * 每次打开控制中心前 s_cc_icon_n 归零，每个按钮各占一个槽位，关闭/重开复用。 */
#define CC_ICON_SZ  48
typedef enum {
    CC_ICON_NONE = 0,
    CC_ICON_VOL,   /* 声音 */
    CC_ICON_BRI,   /* 亮度 */
    CC_ICON_PWR,   /* 电源 */
    CC_ICON_DATA,  /* 数据 */
    CC_ICON_BAT,   /* 电量（电池电压）。⚠️ 2026-10-02 起**没有任何按钮引用它** —— 用户口径
                    * 「设置里删除电池按钮，把电池里的电压和百分比挪到 data 里」。
                    * 绘制保留备用（枚举值本身不吃图标槽，只有被 make_round_btn 用到的
                    * 图标才占 CC_ICON_SLOTS 的一格，所以留它没有 BSS 代价）。 */
    CC_ICON_INFO,  /* 关于 */
    CC_ICON_HOME,  /* 返回主页（小鸟游戏上下文下的第 5 键） */
    CC_ICON_SET,   /* 设置（二级设置页入口，把声音/亮度/数据/电池收进去） */
    CC_ICON_WIFI,  /* 网络（二级设置页入口，把 Wi-Fi 扫描 / 连接收进去） */
    CC_ICON_DEV,   /* 设备（二级设备页入口：实心圆盘 + 右上角斜置挂片。2026-09-29 新增；
                    * 造型在当日按用户给的参考图 PIC/dev.png 重做过一版，见该 case） */
    CC_ICON_MUTE,  /* 静音（2026-10-02 新增）。**它不在控制中心的图标池里** —— 唯一用处是
                    * 音量滑块页下方那枚静音键，且那枚键自带缓冲 s_mute_icon_buf，
                    * 不占 CC_ICON_SLOTS（为什么必须自带，见 make_mute_btn 上方的注释）。 */
    CC_ICON_LANG,  /* 语言（2026-10-06 新增）：设置页第 6 键「Language」的入口图标。
                    * 造型 = 地球（外圈 + 赤道 + 一条竖子午线），选它的理由见那个 case。 */
} cc_icon_t;

/* 图标缓冲槽位数：一级控制中心 3 个图标（设置/关于/电源）+ 设置二级页 **6** 个
 * （声音/亮度/数据/网络/设备/语言）＝ **9**，恰好用满（按钮创建处按同一个数收口）。
 * ⚠️ 上面那个「网络/设备」之间**不要**插加粗号：斜杠紧跟两个星号会拼出 C 注释的起始
 *    符号 ⇒ `-Werror=comment` 直接编译失败（本文件 2026-09-29 刚踩过，注释里别写它）。
 * 🔴 沿革（三个方向都走过，别再随手改）：
 *    2026-09-29 从 8 **扩到 9** —— 设置页第 6 键「Device」由文字按钮改回圆形图标键
 *      （用户口径「我们设备是一个圆形的徽章……」），而当年它退化成文字按钮的唯一原因
 *      就是「池子 8 槽被 3+5 占满」。
 *    2026-10-02 又**缩回 8** —— 用户口径「控制中心的设置按钮里删除电池按钮，把电池里的
 *      电压和百分比挪到 data 里」⇒ 设置页变回 5 键，池子按「恰好用满」收回一格，BSS −9216 B。
 *    2026-10-06 **再扩回 9** —— 语言包 P6：设置页加第 6 键「Language」（见 open_set 的注释）。
 *      于是池子又回到「3 + 6 = 9，恰好用满」，BSS +9216 B（一个 48×48 的 ARGB8888 画布）。
 *      ⚠️ 这笔 BSS 是**内**部 RAM（静态数组，不走 PSRAM）—— 加槽前先确认 heap 有余量，
 *         别为了"好看"再加第 10 个图标键。
 * ⚠️ 缓冲区是静态池、不动态分配 ⇒ 没有失败路径，但也意味着**同屏图标总数不能超过
 *    CC_ICON_SLOTS**：以后再加图标键必须同步抬高这个数，并回头核对下面的 s_btn_ctx 池。 */
#define CC_ICON_SLOTS 9

/* 🔴🔴 2026-10-18 真机定案：这 9 个 48×48 ARGB8888 画布 = **82,944 B**，原来直接放 `.bss`
 *    ⇒ 吃的是**内部 RAM**（静态数组不走 PSRAM）。2.2.39 开机日志：
 *        HEAP[app_main/start]     dma_largest=31744 dma_free=103595
 *        HEAP[after-lvgl+touch+hw] dma_largest=13312 dma_free=13535
 *        HEAP[after-wallpaper]     dma_largest=0     dma_free=19
 *        lcd: draw_bitmap FAILED x:0 y:0 w:360 h:360 err=0x101
 *    内部 DMA 池被静态量挤干到 **19 B**，LVGL 连 4092 B 的 SPI 弹跳块都拿不到 ⇒
 *    **每一帧都失败 ⇒ 整屏黑**。用户看到的就是「launcher 起不来」（其实 CPU、Wi-Fi、
 *    /sync 全都正常，只有画面没有）。
 *    ⚠️ 别再算「差 9 KB 而已」：整型数组落 `.bss` 时是**和 WiFi/LVGL 抢同一块内部池**，
 *       而 WiFi 一口就吃掉 65 KB、LVGL 初始化又吃掉 90 KB。余量只有 13 KB 时再加 9 KB
 *       就会把最大连续块打成 0 —— 这正是 2.2.27（还能画，余 14.8 KB）与 2.2.39（全黑）
 *       之间那 14.4 KB 静态增长的杀伤面。
 *    ⇒ 改成 **PSRAM 里懒分配**。画布只由 CPU 读写（lv_draw_sw 软件渲染 + 合成时当图源），
 *      **从来不做 SPI DMA 的源** ⇒ 放 PSRAM 语义完全等价；代价只是开控制中心时画 9 个
 *      48×48 的慢一点（一帧内完成，用户无感）。
 *    ⇒ PSRAM 分配失败才退回内部 RAM（宁可更紧，也不能没图标），并打一行日志留证据。 */
static lv_color32_t *s_cc_icon_pool;   /* [CC_ICON_SLOTS][CC_ICON_SZ*CC_ICON_SZ]，懒分配 */

static lv_color32_t *cc_icon_slot(int i)
{
    return s_cc_icon_pool + (size_t)i * (size_t)CC_ICON_SZ * (size_t)CC_ICON_SZ;
}

/* 懒分配图标池；成功一次后常驻（控制中心反复开关不再分配/释放 ⇒ 无碎片增长）。
 * 返回 false = 两块内存都拿不到（PSRAM 被占满且内部也没有）⇒ 调用方跳过画布，
 * **不要**继续用空指针画图。 */
static bool cc_icon_pool_ensure(void)
{
    /* 注意：本函数位置在 `TAG` 定义（文件下半部）之前，故日志直接用同一个字面量 "cc"，
     * 与 TAG 完全一致；不要为此把函数挪到 600 行之后（那样就把图标池的定案拆散了）。 */
    if (s_cc_icon_pool) {
        return true;
    }
    const size_t bytes = (size_t)CC_ICON_SLOTS * (size_t)CC_ICON_SZ *
                         (size_t)CC_ICON_SZ * sizeof(lv_color32_t);
    s_cc_icon_pool = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    const char *where = "PSRAM";
    if (!s_cc_icon_pool) {
        ESP_LOGW("cc", "icon pool: PSRAM alloc failed (%u B) -> internal fallback",
                 (unsigned)bytes);
        s_cc_icon_pool = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        where = "internal";
    }
    if (!s_cc_icon_pool) {
        ESP_LOGE("cc", "icon pool: no memory for %u B -> control center icons disabled",
                 (unsigned)bytes);
        return false;
    }
    ESP_LOGI("cc", "icon pool: %u B in %s (internal DMA largest=%u free=%u)",
             (unsigned)bytes, where,
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    return true;
}

/* 图标缓冲槽的「页基线」：sdgoods_cc_open() 建一级页时把 s_cc_icon_n 归零并记下本基数，
 * 一级页的 N 个按钮就从 [base, base+N) 各占一个槽；设置二级页固定从 base+N 开始。
 * 🔴 绝不允许在打开二级页 / 返回时把 s_cc_icon_n 归零：一级页的按钮**不会被销毁**，
 * 它们的画布仍指向自己那个静态槽 —— 一归零，二级页的图标就会原地覆盖一级页的，
 * 「进设置 → 返回」之后一级页三个按钮的图标全变成二级页的（实测 bug，2026-09-27 修）。
 * 正确做法像现在这样：每页各占各的槽，二级页每次重建都从 base+N 重新分配（永不回落）。 */
static int s_cc_icon_base = 0;
static int s_cc_icon_n = 0;

/* 控制中心的应用上下文：由应用层在进入 / 离开某 app 时设置（如小鸟游戏隐藏部分按钮、
 * 改写第 5 键语义）。默认 DEFAULT = 标准 6 按钮控制中心。 */
static sdgoods_cc_app_ctx_t s_app_ctx = SDGOODS_CC_CTX_DEFAULT;

void sdgoods_cc_set_app_ctx(sdgoods_cc_app_ctx_t ctx)
{
    s_app_ctx = ctx;
}

/* 第 5 键在「小鸟游戏」上下文下的语义：返回主页（而非关机 / 退出启动器）。
 * 先关掉控制中心浮层，再走应用外壳的 leave(false) → 调回主页（apps_show = ui_home_show），
 * 并发 close_to_app 清掉小鸟屏。顺序必须是「关 CC 在前」：leave 会删掉当前活动屏，
 * 而 CC 是活动屏的子对象，先 leave 再关 CC 会变成对野指针 lv_obj_del。 */
static void home_to_home_async(void *p)
{
    (void)p;
    sdgoods_cc_close();
    sdgoods_app_shell_leave(false);
}
static void tap_home(void *ud)
{
    (void)ud;
    ESP_LOGI("cc", "tap: Home -> back to home");
    lv_async_call(home_to_home_async, NULL);
}

static void cc_icon_draw(lv_obj_t *canvas, cc_icon_t kind)
{
    lv_canvas_fill_bg(canvas, lv_color_black(), LV_OPA_TRANSP);

    lv_draw_line_dsc_t line;
    lv_draw_line_dsc_init(&line);
    line.color = lv_color_white();
    line.width = 4;
    line.opa = LV_OPA_COVER;

    lv_draw_arc_dsc_t arc;
    lv_draw_arc_dsc_init(&arc);
    arc.color = lv_color_white();
    arc.width = 4;
    arc.opa = LV_OPA_COVER;
    arc.rounded = 0;

    lv_draw_rect_dsc_t fill;
    lv_draw_rect_dsc_init(&fill);
    fill.bg_color = lv_color_white();
    fill.bg_opa = LV_OPA_COVER;
    fill.radius = 5;
    fill.border_width = 0;

    lv_point_t p[2];

    switch (kind) {
    case CC_ICON_PWR:
        /* 圆环 + 顶部竖线（常见电源符号） */
        lv_canvas_draw_arc(canvas, 24, 24, 15, 0, 360, &arc);
        p[0].x = 24; p[0].y = 5;  p[1].x = 24; p[1].y = 17;
        lv_canvas_draw_line(canvas, p, 2, &line);
        break;

    case CC_ICON_BRI: {
        /* 中心实心圆（r=6）+ 八向「圆头」光芒：线段两端各叠一枚 6×6 小圆点，
         * 拼成胶囊形光芒，比旧版（r=5 方头光芒）更饱满圆润。
         * ⚠️ 不用 line.round_start/end：canvas 假显示环境下 draw_sw_line 的
         * 圆头路径（内部转 lv_draw_rect）画不出来，实测光芒整体消失，
         * 故用「线段 + 端点小圆」手工拼出圆头。 */
        lv_draw_rect_dsc_t dot;
        lv_draw_rect_dsc_init(&dot);
        dot.bg_color = lv_color_white();
        dot.bg_opa = LV_OPA_COVER;
        dot.radius = LV_RADIUS_CIRCLE;
        dot.border_width = 0;

        lv_canvas_draw_rect(canvas, 18, 18, 12, 12, &fill);   /* radius=半边 -> 即 r=6 实心圆 */
        for (int i = 0; i < 8; i++) {
            int32_t a = i * 45;
            int32_t s = lv_trigo_sin(a);
            int32_t c = lv_trigo_cos(a);
            /* ⚠️ lv_trigo_sin/cos 返回 ±32767（LV_TRIGO_SIN_MAX），必须 >> LV_TRIGO_SHIFT(15)
             * 归一化，否则半径会放大 32 倍（11*32767/1024≈352px），光芒画到 48×48 画布之外
             * 整体不可见（实测踩坑：光芒全部消失只剩中心圆）。 */
            lv_coord_t x0 = (lv_coord_t)(24 + ((11 * c) >> LV_TRIGO_SHIFT));
            lv_coord_t y0 = (lv_coord_t)(24 + ((11 * s) >> LV_TRIGO_SHIFT));
            lv_coord_t x1 = (lv_coord_t)(24 + ((16 * c) >> LV_TRIGO_SHIFT));
            lv_coord_t y1 = (lv_coord_t)(24 + ((16 * s) >> LV_TRIGO_SHIFT));
            p[0].x = x0;
            p[0].y = y0;
            p[1].x = x1;
            p[1].y = y1;
            lv_canvas_draw_line(canvas, p, 2, &line);
            lv_canvas_draw_rect(canvas, x0 - 3, y0 - 3, 6, 6, &dot);   /* 内端圆头 */
            lv_canvas_draw_rect(canvas, x1 - 3, y1 - 3, 6, 6, &dot);   /* 外端圆头 */
        }
        break;
    }

    case CC_ICON_VOL: {
        /* 音箱主体（圆角矩形）+ 锥盆（梯形）+ 两道声波弧 */
        lv_draw_rect_dsc_t spk;
        lv_draw_rect_dsc_init(&spk);
        spk.bg_color = lv_color_white();
        spk.bg_opa = LV_OPA_COVER;
        spk.radius = 2;
        spk.border_width = 0;
        lv_canvas_draw_rect(canvas, 8, 17, 9, 14, &spk);

        lv_point_t tri[4];
        tri[0].x = 17; tri[0].y = 18;
        tri[1].x = 17; tri[1].y = 30;
        tri[2].x = 27; tri[2].y = 36;
        tri[3].x = 27; tri[3].y = 12;
        lv_canvas_draw_polygon(canvas, tri, 4, &spk);

        arc.rounded = 1;
        lv_canvas_draw_arc(canvas, 27, 24, 13, 320, 40, &arc);
        lv_canvas_draw_arc(canvas, 27, 24, 19, 315, 45, &arc);
        break;
    }

    case CC_ICON_MUTE: {
        /* 静音（2026-10-02）：**与 CC_ICON_VOL 完全同形**（音箱主体 + 锥盆 + 两道声波弧，
         * 三个几何逐字照抄，就是为了两者形影一致）+ 一道斜杠。
         *
         * 🔴 沿革（一天内改了两轮，两次都是真机/预演看图后否掉的，别再退回去）：
         *   ① 第 1 版 =「喇叭 + 短斜杠、**不画声波**」：斜杠取 (13,39)→(35,9)，端点太靠内
         *      ⇒ 中段整段埋在锥盆里、只露出两小截，走向又与锥盆斜边接近 ⇒ 放大看是
         *      「一个被掰歪的喇叭」，读不出"静音"。
         *   ② 第 2 版 =「喇叭 + 角对角长斜杠 (7,41)→(41,7)、仍不画声波」：斜杠本身清楚了，
         *      但用户口径是「logo 右边也要有 2 条弧，这样比较协调」⇒ 静音态与有声态
         *      轮廓不一致，看着像两个不同的图标。
         *   ③ 本版（定稿）= 有声态原样 + 斜杠。难点从"斜杠够不够长"变成"斜杠会不会
         *      与声波黏成一坨"，于是把斜杠**向左侧平移、并略微加陡**成 (3,44)→(35,6)。
         *
         * 🔴 斜杠走向为什么要偏左（这是本 case 唯一需要想清楚的一步，有量化依据）：
         *    声波弧心 (27,24)、两道弧的外半径 13 / 19。**任何穿过图标中心的 45° 斜杠，
         *    其到弧心的垂距都只有 2px 出头**（(7,41)-(41,7) 实测 2.12px）⇒ 斜杠是从
         *    弧的**洞里**穿过去的，不会真的与弧带相交，但会在**右上角**贴着最外弧的上端点
         *    (40.4,10.6) 收尾 —— 实测末端距该点仅 **2.9 渲染px**，经 JPEG 抗锯齿后就是
         *    一条"钩子"，那一版预演图里肉眼可见糊在一起。
         *    改 (3,44)→(35,6) 后：末端距最外弧上端点 **5.8 渲染px**，两者清楚分开；
         *    而斜杠本身仍有 **≈39 渲染px** 长（几乎贯穿整个画布对角线），左下、右上
         *    各露出一大截 ⇒ 「划过去的斜杠」依旧一眼可读，同时两道声波完整保留。
         * 越界核对（线宽 5 ⇒ 端点各向外扩半个线宽的垂直分量）：左下角 (1.1,45.6)、
         *    右上角 (36.9,7.6)，全在 48×48 内。
         * ⚠️ 线宽用**本 case 局部**的 dsc，不碰共用的 line（width=4），
         *    也不给斜杠加圆头 —— canvas 假显示环境下 draw_sw_line 的圆头路径画不出来
         *    （CC_ICON_BRI 踩过）。 */
        lv_draw_rect_dsc_t spk_m;
        lv_draw_rect_dsc_init(&spk_m);
        spk_m.bg_color = lv_color_white();
        spk_m.bg_opa = LV_OPA_COVER;
        spk_m.radius = 2;
        spk_m.border_width = 0;
        lv_canvas_draw_rect(canvas, 8, 17, 9, 14, &spk_m);   /* 音箱主体（同 CC_ICON_VOL） */

        lv_point_t mtri[4];
        mtri[0].x = 17; mtri[0].y = 18;
        mtri[1].x = 17; mtri[1].y = 30;
        mtri[2].x = 27; mtri[2].y = 36;
        mtri[3].x = 27; mtri[3].y = 12;
        lv_canvas_draw_polygon(canvas, mtri, 4, &spk_m);     /* 锥盆 */

        /* 两道声波弧：与 CC_ICON_VOL **逐字相同**（含 rounded=1）。
         * 注意这里改的是共享的 arc 画笔 —— 在 CC_ICON_VOL 里它也被就地改成 rounded=1，
         * 而 cc_icon_draw() 每次都重新 lv_draw_arc_dsc_init()，所以是安全的。 */
        arc.rounded = 1;
        lv_canvas_draw_arc(canvas, 27, 24, 13, 320, 40, &arc);
        lv_canvas_draw_arc(canvas, 27, 24, 19, 315, 45, &arc);

        lv_draw_line_dsc_t slash;
        lv_draw_line_dsc_init(&slash);
        slash.color = lv_color_white();
        slash.width = 5;
        slash.opa = LV_OPA_COVER;
        lv_point_t sp[2];
        sp[0].x = 3;  sp[0].y = 44;
        sp[1].x = 35; sp[1].y = 6;
        lv_canvas_draw_line(canvas, sp, 2, &slash);          /* 斜杠（最后画，压在最上层） */
        break;
    }

    case CC_ICON_DATA: {
        /* 三条递增竖条（柱状图）：表示「数据 / 存储」 */
        lv_draw_rect_dsc_t bar;
        lv_draw_rect_dsc_init(&bar);
        bar.bg_color = lv_color_white();
        bar.bg_opa = LV_OPA_COVER;
        bar.radius = 2;
        bar.border_width = 0;
        /* 基线 y=38，三条柱宽 8、高 10/18/26，左起 x=11/21/31 */
        lv_canvas_draw_rect(canvas, 11, 28, 8, 10, &bar);
        lv_canvas_draw_rect(canvas, 21, 20, 8, 18, &bar);
        lv_canvas_draw_rect(canvas, 31, 12, 8, 26, &bar);
        break;
    }

    case CC_ICON_BAT: {
        /* 电池：外框用 4 条矩形拼（不依赖边框绘制路径，稳）+ 正极凸点 + 内部电量条。
         * 外框 x6..36 / y14..34，凸点 x36..42，整体中心恰好落在 (24,24)。 */
        lv_canvas_draw_rect(canvas, 6,  14, 30, 3,  &fill);   /* 上边 */
        lv_canvas_draw_rect(canvas, 6,  31, 30, 3,  &fill);   /* 下边 */
        lv_canvas_draw_rect(canvas, 6,  14, 3,  20, &fill);   /* 左边 */
        lv_canvas_draw_rect(canvas, 33, 14, 3,  20, &fill);   /* 右边 */
        lv_canvas_draw_rect(canvas, 36, 20, 6,  8,  &fill);   /* 正极凸点 */
        lv_canvas_draw_rect(canvas, 11, 19, 18, 9,  &fill);   /* 电量条 */
        break;
    }

    case CC_ICON_INFO: {
        /* 信息符号「i」：顶部实心圆点 + 下方竖线（关于页图标） */
        lv_canvas_draw_rect(canvas, 21, 9, 6, 6, &fill);    /* 圆点 */
        lv_canvas_draw_rect(canvas, 21, 20, 6, 16, &fill);  /* 竖线 */
        break;
    }

    case CC_ICON_HOME: {
        /* 房子：三角屋顶 + 方身 + 黑色小门（「返回主页」语义） */
        lv_draw_line_dsc_t roof;
        lv_draw_line_dsc_init(&roof);
        roof.color = lv_color_white();
        roof.width = 4;
        roof.opa = LV_OPA_COVER;
        lv_point_t r[2];
        r[0].x = 9;  r[0].y = 23;  r[1].x = 24; r[1].y = 9;
        lv_canvas_draw_line(canvas, r, 2, &roof);
        r[0].x = 24; r[0].y = 9;   r[1].x = 39; r[1].y = 23;
        lv_canvas_draw_line(canvas, r, 2, &roof);
        /* 方身（复用 fill：白底圆角方块） */
        lv_canvas_draw_rect(canvas, 13, 23, 22, 16, &fill);
        /* 门（黑矩形挖空） */
        lv_draw_rect_dsc_t door;
        lv_draw_rect_dsc_init(&door);
        door.bg_color = lv_color_black();
        door.bg_opa = LV_OPA_COVER;
        door.radius = 0;
        door.border_width = 0;
        lv_canvas_draw_rect(canvas, 20, 30, 8, 9, &door);
        break;
    }

    case CC_ICON_SET: {
        /* 齿轮：空心外圈 + 中心方孔 + 8 个外齿（「设置」图标） */
        lv_draw_arc_dsc_t ring;
        lv_draw_arc_dsc_init(&ring);
        ring.color = lv_color_white();
        ring.width = 4;
        ring.opa = LV_OPA_COVER;
        lv_canvas_draw_arc(canvas, 24, 24, 18, 0, 360, &ring);   /* 外圈（r=18） */
        lv_canvas_draw_rect(canvas, 20, 20, 8, 8, &fill);        /* 中心方孔 */
        for (int i = 0; i < 8; i++) {
            int32_t a = i * 45;
            int32_t s = lv_trigo_sin(a);
            int32_t c = lv_trigo_cos(a);
            /* 同上：±32767 必须 >> LV_TRIGO_SHIFT(15) 归一化，否则齿会飞出画布。 */
            lv_coord_t cx = (lv_coord_t)(24 + ((21 * c) >> LV_TRIGO_SHIFT));
            lv_coord_t cy = (lv_coord_t)(24 + ((21 * s) >> LV_TRIGO_SHIFT));
            lv_canvas_draw_rect(canvas, cx - 3, cy - 3, 6, 6, &fill);
        }
        break;
    }

    case CC_ICON_WIFI: {
        /* Wi-Fi：底部实心圆点 + 三道同心弧（开口朝上）。
         * 🔴 2026-09-27 第 5 次真机反馈（用户：「网络的 wifi 图标弧度太小」）⇒ 两处一起改，
         *    单改张角只治一半（详见下）：
         *  ① 张角 40/50/60° → **统一 100°**。旧值在半径 6 上的矢高只有 0.24px、
         *     曲率比（矢高/弦）0.09~0.13 ⇒ 画出来是「小山尖 / 折线」，不是同心弧。
         *     100° 把曲率比提到 0.233（三弧一致，看起来才是同一族圆弧）。
         *  ② 半径 6/12/18 → **10/17/24**。🔴 前提：LVGL 的 radius 是**外**半径、
         *     width 向**内**长（lv_draw_sw_arc.c:84-95：area_in = area_out 内缩 width
         *     ⇒ 环带 = [r-width, r]）。按此口径旧版环带 = [2,6]/[8,12]/[14,18]，
         *     而底圆点 r=3 与内弧环带 [2,6] **径向重叠 1px**，再加上圆心还偏 1px
         *     （弧心 y=33、点心 y=32）⇒ 点与内弧糊成一坨，这是「不像 wifi」的另一半原因。
         *     新半径让「点边(3) → 弧1内沿(6) → 弧2内沿(13) → 弧3内沿(20)」的径向间隙
         *     **均匀 3px**，且底圆点与弧心**同心**（dx=dy=0）。
         *  弧心一并从 (24,33) 下移到 **(24,35)**：新包围盒 x[5.6,42.4] y[11,38]、
         *    盒心 (24,24.5) ≈ 画布中心（zoom 的 pivot 在 (24,24)）⇒ 图标在圆钮里不偏。
         *    越界核对：最外点 x=5.6>0、最高点 y=11>0，48×48 画布装得下。
         *  角度仍守 LVGL「顺时针、y 向下」约定 ⇒ 270° 为正上方，220~320 即「上半那一段」。
         *  ⚠️ 只改了**这个 case**，共用的 arc 画笔（width=4 / 白 / rounded=0）没动，
         *    其它图标（音量声波 80/90°、齿轮、电源环）不受影响。 */
        lv_canvas_draw_rect(canvas, 21, 32, 6, 6, &fill);          /* 底点：圆心(24,35) r=3，与弧心同心 */
        lv_canvas_draw_arc(canvas, 24, 35, 10, 220, 320, &arc);    /* 环带 [ 6,10] */
        lv_canvas_draw_arc(canvas, 24, 35, 17, 220, 320, &arc);    /* 环带 [13,17] */
        lv_canvas_draw_arc(canvas, 24, 35, 24, 220, 320, &arc);    /* 环带 [20,24] */
        break;
    }

    case CC_ICON_DEV: {
        /* 实心圆盘 + 右上角斜置小挂片。
         * 🔴 2026-09-29 第 2 版：用户给了参考图（PIC/dev.png）后重做。第 1 版（同日上午）
         *    是「挂绳小环 + 连接柱 + 徽章圆环 + 中心点」的**线稿**；参考图是**实心**造型，
         *    三处根本差别：① 主体从「圆环 + 中心点」变成**一整块实心圆盘**；
         *    ② 右上角不是上方独立的留白小环，而是**贴在圆盘右上缘外侧的一枚斜置胶囊**
         *    （挂片 / 挂绳扣）；③ 挂片轴向**垂直于该处的半径**（＝沿圆的切线方向躺），
         *    不是沿半径往外戳 —— 这是参考图最容易看错的一点。
         *
         * 几何按参考图实测反推。参考图 171×190，白像素包围盒 x36..143 / y41..144：
         *   圆盘 bbox x36..139 / y41..144 ⇒ 直径 103、圆心 (87.5, 92.5)
         *   挂片 bbox x130..143 / y54..70 ⇒ 22×17 斜胶囊：厚 8、轴向与**竖直**夹角 33°
         *   挂片中心 (136.5, 62) ⇒ 圆心 → 挂片中心 57.7、比 R(51.6) 远 6.1 ⇒ 缝 ≈ 6.1−4 = 2.1
         *   径向单位向量 (0.849, −0.529) 与挂片轴向 (0.545, 0.839) 点积 ≈ 0.02 ⇒ **互相垂直** ✓
         * 本图标缩放系数 34 / 103 = 0.330，落位（48×48 画布）：
         *   圆盘  34×34 外接方框 ⇒ d=34、占 x5..38 / y7..40 ⇒ 圆心 (21.5, 23.5)
         *   挂片  轴向 (40,11) → (42,14)：与竖直夹角 atan(2/3) = 33.7° ≈ 参考 33° ✓
         *   配平  圆盘圆心取 (21.5,23.5) 而**不是**画布中心：挂片把视觉重量全拉到右上，
         *         圆盘左移 2.5px 后整体包围盒 x5..43 / y7..40，中心 =（24, 23.5）
         *         ≈ 画布中心 ⇒ 图标在圆钮里不偏（make_round_btn 的 zoom pivot 锁 (24,24)）。
         *   ⚠️ 两处**故意放大**（照抄比例在小尺寸下会糊掉，见下面的实测复盘）：
         *      挂片线宽 参考 8×0.330 = 2.6 → 取 **4**（渲染 3.3px）；缝隙 参考 2.1 → 取 **≈4**
         *      （渲染 3.3px，比参考宽，是为了在 JPEG + zoom 抗锯齿下仍能看见那道缝）。
         *   ⚠️ 越界核对：最右 43、最上 9、最左 5、最下 40，全在 48×48 内 ✓
         *
         * 🔴 实测复盘（**别照抄参考图比例**，这是本 case 最重要的一条）：
         *    第 1 版严格按比例做（挂片厚 3、长 6.6、缝 2.2），烧上机后量化截图得到：
         *      圆盘 x262..288 / y217..243（27×27 ✓ 位置正中）
         *      挂片只有 x288..290 / y219..222 —— **3×4 像素的一条小尾巴**，
         *      且缝被 JPEG 压到只剩 2px、看着和圆盘连成一体。
         *    根因：参考图是在 171px 宽度下按 103px 圆盘展示的，比本图标（圆盘 27px）
         *    大约 4 倍 ⇒ 同比例的特征在小尺寸下必然缩成一粒。
         *    ⇒ 定式：**参考图定形状，尺寸要按「最终渲染像素」重新定**；
         *      凡是「渲染后小于 4px」的特征，要么放大到 ≥3px，要么干脆不画。
         *
         * 🔴 圆盘用 rect + LV_RADIUS_CIRCLE 画，**不要**用 arc(width=r) 拼实心弧：
         *    lv_draw_sw_rect.c:145 `rout = LV_MIN(dsc->radius, short_side >> 1)` 会把半径
         *    clamp 到短边一半 ⇒ 34×34 得 rout=17，经 radius mask 挖成正圆且边缘自带
         *    抗锯齿；这条路径比实心弧稳（实测圆盘 27×27、边缘干净）。
         * 🔴 挂片的圆头**不用** line.round_start/end：canvas 假显示环境下 draw_sw_line 的
         *    圆头路径（内部转 lv_draw_rect）画不出来（CC_ICON_BRI 踩过，整条光芒消失），
         *    故沿用「线段 + 两端小圆点」手工拼圆头（4×4 + radius clamp 到 2 ⇒ 正圆）。
         * ⚠️ 本 case 只用**局部**画笔（disc / tab_line），不碰共用的 arc / line 的配置；
         *    `fill` 仅作为「白底圆角块」用于两枚圆头。其它图标不受影响。 */
        lv_draw_rect_dsc_t disc;
        lv_draw_rect_dsc_init(&disc);
        disc.bg_color = lv_color_white();
        disc.bg_opa = LV_OPA_COVER;
        disc.radius = LV_RADIUS_CIRCLE;   /* 被 clamp 成 17 ⇒ 正圆 */
        disc.border_width = 0;
        lv_canvas_draw_rect(canvas, 5, 7, 34, 34, &disc);   /* 圆盘：圆心 (21.5,23.5) r=17 */

        lv_draw_line_dsc_t tab_line;
        lv_draw_line_dsc_init(&tab_line);
        tab_line.color = lv_color_white();
        tab_line.width = 4;
        tab_line.opa = LV_OPA_COVER;
        p[0].x = 40; p[0].y = 11;
        p[1].x = 42; p[1].y = 14;
        lv_canvas_draw_line(canvas, p, 2, &tab_line);
        lv_canvas_draw_rect(canvas, 38, 9,  4, 4, &fill);   /* 上端圆头，中心 (40,11) */
        lv_canvas_draw_rect(canvas, 40, 12, 4, 4, &fill);   /* 下端圆头，中心 (42,14) */
        break;
    }

    case CC_ICON_LANG: {
        /* 地球（语言 / 语言包）：外圈 + 赤道 + 一条竖子午线。
         *
         * 🔴 为什么是「地球」而不是「文 / A / 语音气泡」：
         *    ① 这个键的语义是「**语言**」（切界面语言），不是「翻译一句文本」——
         *       地球是通用设备（手机 / 播放器 / 相机）里「语言」的既定符号，
         *       用户不用学；
         *    ② 它**不能含任何字形**。本图标要在用户**还没装语言包**时显示
         *       （那正是他要进来装包的时刻），此时屏上只有 montserrat（纯 ASCII）
         *       ⇒ 画「文」或「译」这类汉字会变成方框；画「A」则与"字体/字母"
         *       混淆，且和别的字母键不好区分。几何图形没有这个依赖。
         *    ③ 与一级页/设置页其它图标同族：都是「线宽 3~4 的白色几何线稿」。
         *
         * 几何（48×48 画布，圆心锁画布正中 (24,24) —— 与 make_round_btn 的
         * zoom pivot 一致，否则图标在圆钮里会偏）：
         *   外圈：arc(r=17, width=3)  ⇒ 环带 [14,17]，包围盒 x7..41 / y7..41
         *                              （LVGL 的 radius 是**外**半径、width 向内长，
         *                                与 CC_ICON_WIFI 那条注释同口径）
         *   赤道：横线 y=24、x 8..40、宽 3 —— 两端各留 1px 嵌进环带，看着是"接住"的
         *   子午线：半宽 a=8 / 半高 b=17 的椭圆，**12 段折线**凑出（LVGL 的画布只有
         *           `lv_canvas_draw_arc`（正圆），没有椭圆 ⇒ 只能折线）。
         *           段长 ≈ 4.4px，经 make_round_btn 的 zoom 208/256（≈81%）后 ≈ 3.6px，
         *           在这个尺寸上是连续曲线，看不出折角。
         *   包围盒核对：x ∈ [16,32]（椭圆）、y ∈ [7,41]（椭圆与环带取并），
         *              整体 x ∈ [7,41] / y ∈ [7,41]，全在 48×48 内 ✓
         *              ⚠️ 单靠椭圆 a=8 只有 x16..32；若把它换成 a=15（"大地球"）
         *                 会与环带 [14,17] 相切糊成实心 ⇒ 8 是刻意的："大陆轮廓感"
         *                 靠赤道 + 细长子午线就够了。
         * 🔴 画笔全用**本 case 局部**的（globe_ring / globe_line），不碰共用的
         *    arc / line —— 共用的那两个被 CC_ICON_VOL 就地改成了 rounded=1
         *    （见 make_mute_btn 上方的沿革），借来画折线会得到圆头短线、椭圆的
         *    接缝会鼓出来。 */
        lv_draw_arc_dsc_t globe_ring;
        lv_draw_arc_dsc_init(&globe_ring);
        globe_ring.color = lv_color_white();
        globe_ring.width = 3;
        globe_ring.opa = LV_OPA_COVER;
        globe_ring.rounded = 0;
        lv_canvas_draw_arc(canvas, 24, 24, 17, 0, 360, &globe_ring);

        lv_draw_line_dsc_t globe_line;
        lv_draw_line_dsc_init(&globe_line);
        globe_line.color = lv_color_white();
        globe_line.width = 3;
        globe_line.opa = LV_OPA_COVER;

        p[0].x = 8;  p[0].y = 24;                 /* 赤道 */
        p[1].x = 40; p[1].y = 24;
        lv_canvas_draw_line(canvas, p, 2, &globe_line);

        /* `lv_trigo_sin/cos` 返回 ±32767（LV_TRIGO_SHIFT = 15），必须先乘半径再
         * 右移 15 归一化 —— 直接当整数用会飞出画布（CC_ICON_SET 的齿轮踩过）。 */
        for (int i = 0; i < 12; i++) {
            const int32_t a0 = (int32_t)(i * 30);
            const int32_t a1 = (int32_t)((i + 1) * 30);
            lv_point_t mp[2];
            mp[0].x = (lv_coord_t)(24 + ((8  * lv_trigo_sin(a0)) >> LV_TRIGO_SHIFT));
            mp[0].y = (lv_coord_t)(24 - ((17 * lv_trigo_cos(a0)) >> LV_TRIGO_SHIFT));
            mp[1].x = (lv_coord_t)(24 + ((8  * lv_trigo_sin(a1)) >> LV_TRIGO_SHIFT));
            mp[1].y = (lv_coord_t)(24 - ((17 * lv_trigo_cos(a1)) >> LV_TRIGO_SHIFT));
            lv_canvas_draw_line(canvas, mp, 2, &globe_line);
        }
        break;
    }
    default:
        break;
    }
}

static const char *TAG = "cc";

/* 🔴 平台主题色。**2026-10-02 从「设备」页那一节（原 :2214）再往上移到文件头部** ——
 *    因为滑块页（open_slider，本文件 :1065 一带）也要用它把**滑块配色改成主题色**，
 *    而滑块页排在设备页之前 ⇒ 宏必须比两者都先见。
 *    （更早的历史：原在网络页那一节，2026-09-29 为「设备」页先移到 :2214。）
 *    移动宏是安全的（同一翻译单元内只要求「使用点之前可见」），但源位置**不能留副本**，
 *    否则 -Werror 下直接 `"CC_COLOR_THEME" redefined`。 */
#define CC_COLOR_THEME          0xA1E307

/* 一级浮层（控制中心）与二级浮层（滑块页 / 数据页）；二者可同时存在（覆盖在控制中心之上）。 */
static lv_obj_t *s_cc = NULL;
static lv_obj_t *s_slider = NULL;

/* 一级页那枚**关机键**（Power）的句柄 —— 只服务串口调试钩子 `{cctap!`
 * （`sdgoods_cc_debug_pwrtap()`：合成点按"关机键"的**实时**中心）。
 *
 * 🔴 为什么必须留着句柄、而不能在钩子里写死 (276,169)：
 *    CC 一级页第 3 键按"本固件是不是被启动器管理的 app"二选一（Exit / Power，见构建处），
 *    而且**几何**本身也是可以改的（2026-09-26 从 218 挪到 169）。写死坐标的话，
 *    若哪天是 Exit 态或几何又动过，合成点按会**打空** —— 而打空在这套合成手势里
 *    **没有任何回执**（症状是"按了没反应"，本工程最难查的一类，见 sdgoods_cc_debug_resettap 的说明）。
 * ⇒ 非 Power 态（= Exit）时本句柄恒为 NULL，钩子据此拒绝并打 WARN，绝不盲点。
 * ⚠️ 随 `s_cc` 一起失效 ⇒ `sdgoods_cc_close()` 里必须置空（同下面那两个句柄的纪律）。 */
static lv_obj_t *s_btn_l1_pwr = NULL;

/* ---- 一级页底部：只剩电池（2026-11-27 用户口径）--------------------------------
 * 用户原话：「不管是单应用还是多应用模式，这里单应用和多应用模式的应用都不用显示了，
 *            只显示电量」。
 * ⇒ 2026-10-02 那套「联网显示 SSID / 断网显示 SINGLE·MULTI」的两态文案**整段删除**
 *   （`s_cc_mode_lbl` / `cc_mode_fit` / `cc_mode_refresh` / 全部 `CC_MODE_*` 一并删掉）：
 *   这一行现在只承担一件事 —— 电量。
 * ⚠️ 联网时的 SSID 也一并没有了（它和模式串共用同一个 label）。要恢复得另起一个对象，
 *    别再塞回这里 —— 用户明确要求"只显示电量"。
 *
 * 定时器仍在（1s）：电池读数会变（USB 插拔、掉电），但**只在画法变化时才落笔**
 * （见 cc_bat_refresh 的「先比后写」）。生命周期与 label 时代一致：随 s_cc 销毁，
 * 所以 close 里必须先杀定时器再删 s_cc。 */
static lv_timer_t *s_cc_bat_timer = NULL;

/* ---- 一级页顶部时钟（用户 2026-11-27 18:54）--------------------------------------
 * 口径：**联网 + 时间已同步**才显示；12 小时制、只到分钟（"6:54 PM"）。
 *   · 没联网 / 没同步 → 空字符串（不建占位、不显示 12:00 AM，那比不显示更糟）；
 *   · 与电池共用同一个 1 秒定时器：两者都是"秒级状态位"，各开一个只会互相插队；
 *   · 文案变了才 set_text（label 自适宽，set_text 会改尺寸 ⇒ 必须跟着重排一次）。 */
static lv_obj_t *s_cc_clock      = NULL;
static char      s_cc_clock_last[16];

/* ---- 一级页底部「电池」小图标（2026-11-27 用户口径：「把启动器的电池显示移植到这里」）----
 * 参照启动器主页顶栏那枚（`SDGOODS_LAUNCHER/main/ui_launcher.c` 的 bat_widget_* 一节），
 * 但**只搬电池本身**：启动器那一组是 [Wi-Fi][云朵][电池] 三项联动居中的状态条，
 * 而 CC 一级页的语义是「设置/关于/电源」，多两个网络徽标会把底部挤满，也与
 * 那行「SSID / SINGLE」重复表达同一件事。
 *
 * 几何与口径（与启动器**逐值相同**，这样两处截图可以直接对像素）：
 *   外框 24×15、边框 2、圆角 3；内部 4 个 3×7 方块；格距 2；左/右内缩 1、上/下内缩 2；
 *   正极凸点 3×7、距框 1px。亮几格 = ceil(pct/25)（1% 也亮一格），空格全透明。
 *   颜色：未插电 = 白/低电红(≤20%)，外框与凸点 = 浅灰白；插 USB = 全部主题绿。
 *
 * 🔴 为什么百分比仍走 `sdgoods_cc_bat_read()`：它是全工程唯一的「电压 → 百分比」换算处，
 *    与「设置 → 电池」二级页同源 ⇒ 两处数字永远对得上。自己另取 ADC 必然出现
 *    「主页 62%、电量页 60%」这种没人能解释的差。
 * 🔴 正极凸点必须是**页(父对象)的子对象**，不能做成外框子对象：LVGL 默认把子对象裁到
 *    父对象边界内，凸点整个在框外 ⇒ 真机上完全看不到（启动器 2026-09-27 实证）。
 * 🔴 每 1 秒的定时器**先比后写**：`set_style_bg_color/border_color` 对相同值不是 no-op，
 *    照样标脏重绘 ⇒ 无条件写就等于每秒白刷一次电池。 */
#define CC_BAT_W            24
#define CC_BAT_H            15
#define CC_BAT_BORDER       2
#define CC_BAT_RADIUS       3
#define CC_BAT_SEG_N        4
#define CC_BAT_SEG_INSET_X  1
#define CC_BAT_SEG_INSET_Y  2
#define CC_BAT_SEG_GAP      2
#define CC_BAT_SEG_W        ((CC_BAT_W - 2 * CC_BAT_BORDER - 2 * CC_BAT_SEG_INSET_X \
                              - (CC_BAT_SEG_N - 1) * CC_BAT_SEG_GAP) / CC_BAT_SEG_N)   /* = 3 */
#define CC_BAT_SEG_H        (CC_BAT_H - 2 * CC_BAT_BORDER - 2 * CC_BAT_SEG_INSET_Y)    /* = 7 */
#define CC_BAT_SEG_X0       CC_BAT_SEG_INSET_X                                        /* = 1 */
#define CC_BAT_CAP_W        3
#define CC_BAT_CAP_H        7
#define CC_BAT_CAP_GAP      1
/* 电池的垂直锚点（顶边）：底部提示横条在 y=334，电池贴它上方。
 * 306 是原来那行文字的行框顶（BOTTOM_MID -36 ⇒ 底 324、14px 行框高 18），
 * 沿用它可以保证「去掉文字后电池的位置与之前一模一样」。 */
/* 顶部时钟的 y（TOP_MID 对齐，16px 字 ⇒ 占 74..94）。
 * 标题在 y=40（约到 60），一级页图标顶在 135 ⇒ 74 既不压标题也不挤图标。 */
#define CC_CLOCK_Y          74

#define CC_BAT_ROW_TOP      306
#define CC_BAT_Y            (CC_BAT_ROW_TOP + 1)   /* 307：让 15 高的框在 18 高的行框里居中 */
#define CC_BAT_OFF_COLOR    0xE0E0E5              /* 浅灰白：未插电的框/凸点（同启动器） */
#define CC_BAT_LOW_COLOR    0xFF453A              /* 低电红 = Apple systemRed dark（同启动器） */
#define CC_BAT_LOW_PCT      20

static lv_obj_t *s_cc_bat_body = NULL;      /* 外框（格子的父对象） */
static lv_obj_t *s_cc_bat_cap  = NULL;      /* 正极凸点（页的子对象，见上面的 🔴） */
static lv_obj_t *s_cc_bat_seg[CC_BAT_SEG_N];/* 4 个格子；只改颜色/透明度，不碰几何 */
static int       s_cc_bat_paint    = -1;    /* 低 4 位=亮格数，bit4..5=颜色档；-1=还没画过 */
static int       s_cc_bat_seg_last = -1;    /* 日志锚点：只在格数变化时打一行 */

/* 当前滑块页的标题（"Volume" / "Brightness"）。只为日志服务：两个滑块页的
 * VALUE_CHANGED 日志原本都是同一句 `slider value -> N%`，串口上**分不出是哪一页**
 * ⇒ 「亮度的断言」实际可能被音量那行满足（假阳性）。带上下标就没有歧义了。 */
static const char *s_slider_title = "?";
static lv_obj_t *s_data = NULL;   /* 数据二级页（与滑块页平级，可同时存在） */

/* ---- 数据页「可用 RAM」行的实时刷新（2026-10-23 用户口径）------------------
 * 用户原话：「data 页面，ram 的值改为实时显示」。
 * 原实现只在 open_data() 里读一次 ⇒ 页面开着时那个数字是**打开那一刻的快照**，
 * 装 app / 开控制中心 / 网络收发都会改变堆占用，屏上却纹丝不动（看着像假数据）。
 *
 * 三个句柄必须**成对**管理（建页时 create、离页时 del）：
 *   · 回调会写 s_data_ram_lbl，而那个 label 是 s_data 的子对象、随父一起被释放
 *     ⇒ 先杀定时器、再删对象。顺序反了就是"每秒对已释放地址写一次"。
 *   · s_data 有三个销毁出口（data_back / open_data 里的重建 / cc 整体关闭），
 *     全部走 data_page_dispose()，漏一个就会留下指向旧页的定时器。
 * 落笔前先比字符串：`lv_label_set_text()` 对**相同内容**不是 no-op（它会重排 + 整块
 * 失效重绘），每秒白刷一次会把左上角那行刷出斜着的断口（同 cc_mode_refresh 的教训）。 */
static lv_obj_t   *s_data_ram_lbl = NULL;
static lv_timer_t *s_data_timer   = NULL;
static char        s_data_ram_last[40];
static lv_obj_t *s_volt = NULL;   /* 电量二级页（同上） */
static lv_obj_t *s_about = NULL;  /* 关于二级页 */
static lv_obj_t *s_set = NULL;    /* 设置二级页（声音/亮度/数据/电池的收口页，与上面三者平级） */

/* ---- 关于页「重置」的两级弹窗 + 进度层（2026-10-10 用户口径）----------------
 *
 * 交互链：关于页 [重置] → ①「选档」弹窗 → ②「二次确认」弹窗 → ③全屏进度层 → 重启。
 *
 * 🔴 为什么要三级而不是"一点就做"：这两档都**不可逆**（删掉的应用、清掉的 Wi-Fi
 *    凭据和配对关系都拿不回来），与「网络页断开网络」「设备页解绑」同一条纪律。
 *
 * 🔴 进度层**必须建在 lv_scr_act() 上**（不是 s_about 的子对象）：
 *    s_about 上绑了 `swipe_up_bind(s_about, sdgoods_cc_close_anim)`（上滑关控制中心）。
 *    进度层若是它的子对象，那次上滑可能把控制中心整层关掉 —— 用户看到的就是
 *    "删除中"的提示突然消失、回到主页，而擦除还在跑。挂在屏幕根上并
 *    `move_foreground()` ⇒ 起手点落在它上面，所有手势都被它吃掉（它可点但不绑回调）。
 *
 * 🔴 句柄在 `about_back()` / `sdgoods_cc_close()` 里清（普通弹窗随页销毁），
 *    但**进度层不清**：它要一直活到 `esp_restart()`。
 *
 * ⚠️ 档位常量与 main 侧 `sdgoods_reset_kind_t` **必须同值**（0=APPS / 1=FACTORY）：
 *    组件层**不能** include main 的头文件（依赖方向 main → components），
 *    所以这里各写一份并在两边都注明；改一边必须改另一边（2026-10-10）。 */
#define ABOUT_RESET_APPS     0   /* 删除 app 和数据（保留 wifi / 配对 / 壁纸） */
#define ABOUT_RESET_FACTORY  1   /* 还原：连 wifi / 配对 / 壁纸 / 设置一起清 */
static lv_obj_t *s_about_dlg       = NULL;  /* ①/② 的面板（两个弹窗不会同时开） */
static lv_obj_t *s_about_dlg_scrim = NULL;  /* ①/② 的遮罩（点它 = 取消） */
static lv_obj_t *s_about_prog      = NULL;  /* ③ 进度层（建在屏幕根上，活到重启） */
static lv_obj_t *s_about_prog_lbl  = NULL;  /* ③ 里那行文案（完成时要改它） */
static int       s_about_stage     = 0;     /* 0=无弹窗 1=选档 2=二次确认 */
static int       s_about_kind      = ABOUT_RESET_APPS;  /* ② 确认的是哪一档 */
static bool      s_about_busy      = false; /* 已在跑（吞掉重复点击） */

/* 关于页的 tap 上下文池：页内 1 键 + 弹窗 4 个可点对象（遮罩 / 左键 / 右键 / 第 3 键）。
 * ⚠️ 与设备页同一条纪律（DEV_CTX_* 的注释）：**回调可以共用、槽绝不共用** ——
 *    槽里存的是「哪个对象 → 哪个 cb」，两个活着的对象共用一槽，后绑的会覆盖前者。
 * 🔴 定义在这里（而不是关于页那一节）是因为 open_about() 建那枚键时就要用它，
 *    而 C 要求先声明后使用。
 * 🔴 2026-10-12 晚：`ABOUT_CTX_N` 4 → **5**（选档弹窗加了第 3 枚键 —— 用户口径
 *    「reset弹窗，要加取消按钮」）。池子是按"同一时刻活着的对象数"备的：页内 1 键 +
 *    ① 的 4 个可点对象（遮罩 + 3 枚键）= 5；② 只有 3 个（遮罩 + 2 枚键）⇒ 5 够用。
 *    ⚠️ 少备一槽的后果**不是崩溃**，而是"第 3 枚键点了没反应 / 触发了隔壁的动作"
 *       （后绑的 cb 覆盖前者）—— 这类静默错配在圆屏上极难查，所以宁可多留一槽。 */
#define ABOUT_CTX_N      5
#define ABOUT_CTX_RESET  0   /* 页内「重置」键 */
#define ABOUT_CTX_SCRIM  1   /* 弹窗遮罩（点它 = 取消，与左键同回调但各占一槽） */
#define ABOUT_CTX_LEFT   2   /* 弹窗左键：①「删除 APP 和数据」 ②「取消」 */
#define ABOUT_CTX_RIGHT  3   /* 弹窗右键：①「还原」           ②「确认」 */
#define ABOUT_CTX_THIRD  4   /* ① 的第 3 枚（最下）=「取消」（实心主题色）；② 不用 */
static sdgoods_tap_ctx_t s_about_ctx[ABOUT_CTX_N];

/* 前向声明：关于页那枚键的回调与弹窗的关闭函数，定义都在 open_about() **之后**
 * （弹窗那一整节在它后面），而 open_about() / about_back() 要用它们。
 * ⚠️ 漏声明的报错是 `static declaration of ... follows non-static declaration`
 *    （隐式声明先把它当 extern int(...)）—— 别去改类型，把原型提前即可。 */
static void tap_about_reset(void *ud);
static void about_dlg_close(void);

/* （原「设备」入口键专用的 s_dev_entry_ctx 已于 2026-09-29 删除：Device 键从 make_text_btn
 *  改回 make_round_btn 后，点按上下文由那个函数**自己的页基线池**（s_btn_ctx）分配 ——
 *  再留一份专用 ctx 就是两套机制并存，纯负担。设备页本体的句柄仍定义在设备页那一节。） */

/* 滑块页的当前应用到回调与数值标签（同一时刻仅一个滑块页，用静态量足够） */
static void (*s_apply)(int) = NULL;
static lv_obj_t *s_val_label = NULL;

/* 滑块本体。原先它是 open_slider() 的局部量、外面拿不到 —— 音量页的静音键需要
 * **反写**滑块位置（把音量置 0 / 恢复），所以必须留一个句柄。 */
static lv_obj_t *s_slider_sl = NULL;

/* 本页是否带静音键（只有音量页 true）。滑块拖动回调靠它决定要不要同步静音图标
 * 与「上次非零音量」—— 亮度页既没有静音键也没有这套语义，不能跟着动。 */
static bool s_slider_mute = false;

/* 本页滑块下限（音量 0 / 亮度 CC_BRI_MIN=1）。
 * 🔴 2026-10-22：手势层"全屏横滑调值"也用这一个数 —— 亮度页若按 0 兜底，
 *    横滑拖到最左就会把 0 存成「用户偏好」⇒ 下次开机黑屏且屏上无法自救。
 *    **唯一写入点**在 open_slider()，别在 sl_g_apply 里另写一个数。 */
static int s_sl_min = 0;


/* ---- 音量页「静音」键（2026-10-02 用户需求）---------------------------------
 * 用户原话：「在调节音量下面增加一个静音按钮，用图标表示，点击音量设置为 0，
 *            再点击恢复之前的音量值」。
 * 落点 = **音量滑块页**（open_slider("Volume", ...)）里滑块正下方那枚圆形图标键；
 *        亮度页不加（用户说的是「调节音量」，亮度没有静音语义）。
 *
 * 🔴 为什么不复用 make_round_btn()（这是本节最容易踩的一脚）：
 *    它的图标取自 s_cc_icon_buf、点按上下文取自 s_btn_ctx，而这两个池都是
 *    「一次控制中心会话内**单调递增**」的（s_cc_icon_n / s_btn_ctx_n 只在
 *    sdgoods_cc_open() 归零）。滑块页却是**可以被反复打开 / 关闭**的二级页 ——
 *    每开一次就多吃一格，第 4 次起 `slot >= CC_ICON_SLOTS` 被 clamp 回最后一格
 *    ⇒ 静音图标会原地覆盖设置页「设备」键的图标；点按上下文同理会被两个按钮共用
 *    （正是 s_btn_ctx 注释里记着的那个老 bug：多点几次就点谁都触发最后一个动作）。
 *    ⇒ 所以本键**自带**缓冲与上下文（下面几个 static），不管开关多少次都只用自己那一份。
 *    这与网络页自带 s_wifi_ctx 池是同一条约定：**各页各用各的池**。 */
#define MUTE_BTN_D    68    /* 圆键直径：与一级页 / 设置页的圆键同源（圆内几何已验证） */
/* 键心 y —— 2026-10-22 用户口径：「静音键往下挪，要在进度条和小横条中间」。
 *   滑块占 168..192（中心 180、高 24），底部横条中心 334（HINT_CY_CC，条高 5 ⇒ 顶 331.5）
 *   ⇒ 上下等距 = (192 + 331.5) / 2 ≈ 261.75 ⇒ 取 **263**：
 *      键占 229..297 ⇒ 距滑块 **37px**、距横条顶 **34.5px**（视觉等距，差 2.5px 看不出来）。
 *   旧值 250（占 216..284）是「紧贴滑块」那一版：距滑块 24、距横条 50，明显偏上。
 *   圆内核对：最远点 |OC| = sqrt(110² + 83²) ≈ 137.8，+ r34 = 171.8 < 180 ✓ */
#define MUTE_BTN_CY  263

/* 恢复音量时的兜底值：只有「本次开机以来音量一直是 0（NVS 里存的也是 0），
 * 用户点静音键想恢复声音」这一种情况会用到 —— 此时没有"之前的音量"可恢复，
 * 给一个能听见的默认值。取 10 = 音频组件的出厂默认（sdgoods_audio.c:75 `s_vol_pct = 10`）。 */
#define CC_VOL_UNMUTE_FALLBACK  10

static lv_obj_t    *s_mute_btn = NULL;      /* 静音键本体（随滑块页一起销毁） */
static lv_obj_t    *s_mute_cv  = NULL;      /* 键里的图标画布（切状态时重画它） */
static bool         s_muted    = false;     /* 当前是否静音（= 音量 0）。只为「状态没变就别重画」 */
static int          s_vol_pre_mute = CC_VOL_UNMUTE_FALLBACK;  /* 「之前的音量值」 */
/* 本键专用的点按上下文（理由见上）。静态 ⇒ 没有失败路径；对象销毁后重新绑定时
 * sdgoods_tap_bind() 会把每个字段重写一遍（sdgoods_tap.c:90-95），可以反复复用。 */
static sdgoods_tap_ctx_t s_mute_ctx;
/* 本键专用的图标缓冲，48×48×4 = 9216 B。**不放进 s_cc_icon_buf**（理由见上）。
 * 同一时刻只有一页滑块 ⇒ 一份足够。
 * 🔴 2026-10-18 与 s_cc_icon_pool 同因改动：静态数组落 `.bss` 吃内部 RAM，改成 PSRAM 懒分配。
 *    （同样只由 CPU 读写，不做 DMA 源。） */
static lv_color32_t *s_mute_icon_buf;

/* 前向声明：二级页从底部小横条上滑直接返回主页时调用 */
void sdgoods_cc_close(void);

/* 点按守卫上下文池：每个按钮一份（静态存储，不做动态分配 ⇒ 没有失败路径）。 */
/* ⚠️ 这张池**只服务 make_round_btn() 建的圆形图标按钮**（一级页 3 + 设置页 5 = 8）。
 *    网络页的列表行 / 文字按钮走**它自己的池** s_wifi_ctx（见 open_wifi 一节）：
 *    网络页一次要绑 5 行 + 3 个底部按钮 = 8 个守卫，若塞进这里会把 CC_BTN_MAX 顶到 16 以上，
 *    BSS 白烧。各页各用各的池，谁也不踩谁。
 *    ⚠️ 配套的图标缓冲 s_cc_icon_buf 槽数（CC_ICON_SLOTS）**必须与这里的用量同步**：
 *       两者用同一组按钮、各取各的槽，一个不够另一个也一定不够。 */
/* 12 = 一级控制中心 3 个（设置/关于/电源）+ 设置二级页 5 个（声音/亮度/数据/网络/设备）
 * + 余量。⚠️ 两个页面**共用**这张静态池：一级页的守卫上下文在 set_back 之后仍然有效
 * （还有用），所以打开设置页时**不能**把 s_btn_ctx_n 归零 —— 那会覆盖一级页已绑定的槽位，
 * 导致「回控制中心后点按钮触发错动作」。池子够大 ⇒ 各占各的，互不踩。
 * 🔴 沿革：2026-09-27 设置页加第 5 键「网络」⇒ 3+5 = 8 槽；
 *    2026-09-29 加第 6 键「设备」（由文字按钮改回圆图标键）⇒ 3+6 = 9 槽；
 *    2026-10-02 删「电池」键（内容并入 Data 页）⇒ 回到 3+5 = 8 槽。从 12 起始终够。
 *
 * 🔴 页基线（2026-09-27 修的实际 bug，别再退回旧写法）：
 *    `s_btn_ctx_n` 只在 `sdgoods_cc_open()` 里归零，而 `open_set()` / `about_back()` 之类
 *    只删对象、**不清计数**。于是第二次打开设置页时 n 已经停在 7：第一只按钮取 slot 7，
 *    之后 `slot >= CC_BTN_MAX` 被 clamp 回最后一个槽 ⇒ **同一页的 4 只按钮全部绑到
 *    s_btn_ctx[7]**，最后绑定的 tap_bat 胜出 ⇒ 点「音量/亮度/数据」都打开**电池页**。
 *    （`tap_bat` 那枚键本身已于 2026-10-02 按用户口径删除；这里保留的是当年现场，别去 grep 它。）
 *    这正是用户报的 bug（第一次进设置页正常、第二次起全错）。
 *    修法与图标池 s_cc_icon_base 同构：每页从自己的页基线重新分配，绝不复用旧槽。 */
#define CC_BTN_MAX 12
static sdgoods_tap_ctx_t s_btn_ctx[CC_BTN_MAX];
static int               s_btn_ctx_n  = 0;
static int               s_btn_ctx_base = 0;   /* 本页在池中的起始槽（open_cc 置 0） */
static int               s_btn_l1_n     = 3;   /* 一级页占用的槽数（当前两分支都是 3） */

/* 圆形图标按钮：在 parent 上以 (cx,cy) 为圆心画直径 d 的圆形按钮，
 * 中心用画布画图标（无文字），下方放 caption 说明；点击触发 cb。 */
static lv_obj_t *make_round_btn(lv_obj_t *parent, int cx, int cy, int d,
                               cc_icon_t icon, const char *caption,
                               sdgoods_tap_cb_t cb, void *ud)
{
    lv_obj_t *btn = lv_obj_create(parent);
    lv_obj_set_size(btn, d, d);
    lv_obj_set_pos(btn, cx - d / 2, cy - d / 2);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x2C2C2E), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x3A3A3C), LV_STATE_PRESSED);

    if (icon != CC_ICON_NONE && cc_icon_pool_ensure()) {
        int slot = s_cc_icon_n;
        /* 🔴 上限是 CC_ICON_SLOTS（= 图标缓冲的槽数），不是写死的 8：
         *    2026-09-29 池子从 8 扩到 9（设置页加了「设备」键），这里必须跟着走 ——
         *    写死的话第 9 个键会静默复用第 8 个槽，两个按钮的图标互相覆盖。 */
        if (slot >= CC_ICON_SLOTS) {
            ESP_LOGW(TAG, "icon pool overflow (n=%d base=%d): clamp to %d",
                     s_cc_icon_n, s_cc_icon_base, CC_ICON_SLOTS - 1);
            slot = CC_ICON_SLOTS - 1;
        }
        s_cc_icon_n++;
        lv_obj_t *cv = lv_canvas_create(btn);
        lv_canvas_set_buffer(cv, cc_icon_slot(slot), CC_ICON_SZ, CC_ICON_SZ,
                             LV_IMG_CF_TRUE_COLOR_ALPHA);
        lv_obj_set_style_bg_opa(cv, LV_OPA_TRANSP, 0);   /* 画布本身透明，只显图标 */
        cc_icon_draw(cv, icon);
        lv_obj_center(cv);
        /* 图标相对画布整体缩小（画布仍是 48×48，按钮直径不变）：canvas 继承 lv_img，
         * zoom 256=100%，这里取 ~81% 让线条图形在圆里更透气（用户要求：按钮大小不变、
         * 图标小一点）。pivot 锁在画布中心，缩放向心收缩；开抗锯齿避免边缘锯齿。 */
        lv_img_set_pivot(cv, CC_ICON_SZ / 2, CC_ICON_SZ / 2);
        lv_img_set_antialias(cv, true);
        lv_img_set_zoom(cv, 208);
        /* 关键：关掉画布的可点击，否则点击会被画布吃掉、按钮的 CLICKED 收不到
         * （与 ui_launcher.c 的圆形图标 ic 处理一致：清掉 CLICKABLE 让命中穿透到按钮）。 */
        lv_obj_clear_flag(cv, LV_OBJ_FLAG_CLICKABLE);
    }

    if (caption) {
        lv_obj_t *cap = lv_label_create(parent);
        lv_label_set_text(cap, caption);
        lv_obj_set_style_text_font(cap, &si_yuan_black_icon_14, 0);
        lv_obj_set_style_text_color(cap, lv_color_hex(0xE0E0E5), 0);
        /* 图标→文字间距 6px（比首页 pad_row=14 更紧凑，圆屏下方更省空间） */
        lv_obj_align_to(cap, btn, LV_ALIGN_OUT_BOTTOM_MID, 0, 6);
    }

    if (cb) {
        /* 走点按守卫：只有「按下期间位移 ≤ 24px」才真的触发动作。
         * 这样「按在按钮上滑走再松手」（无论滑到别的按钮还是页面空白）都不会误触。 */
        int slot = s_btn_ctx_n;
        if (slot >= CC_BTN_MAX) {
            /* 不该走到这里：每页都在自己的页基线重新分配，池子也够大。真到了就是
             * 「多个按钮绑同一个槽」的前兆（静默错动作），必须留痕而不是悄悄 clamp。 */
            ESP_LOGW(TAG, "tap ctx pool overflow (n=%d base=%d): clamp to %d",
                     s_btn_ctx_n, s_btn_ctx_base, CC_BTN_MAX - 1);
            slot = CC_BTN_MAX - 1;
        }
        s_btn_ctx_n++;      /* 每页开头会从页基线重设，跨页不会互相覆盖 */
        sdgoods_tap_bind(btn, &s_btn_ctx[slot], cb, ud);
    }
    return btn;
}

/* 底部小横条（home 指示）：提示「从底部往上滑返回主页」。
 * 🔴 位置口径沿革（2026-09-27 一天内改了三次，别再动它）：
 *    ① (180,336) 屏幕最底部 —— 但捕获带一度只有 104×44 @ (128,306)，
 *       用户「上滑很难触发」；于是把横条跟捕获带一起挪到了 y 249（②），
 *       结果用户直接问「上滑返回首页的小横条怎么移动到上面了」。
 *    ⇒ ③ 定稿：**横条回到屏幕最底部（HINT_CY_CC = 336，视觉如旧）**，
 *       改由**捕获带铺满下方**（y 232..360）来保证它确实能被滑到 ——
 *       面板在 y≳270 不上报，但手指从底边往上滑时，进入可报区的第一帧才被
 *       当成 PRESSED，所以只要带覆盖到最下沿，从底边起手的那一滑必然落在带内。
 *       完整推导见 sdgoods_swipe_up.c 的宏头（第四版）。
 * 短而灰，纯指示用；非点击性（CLICKABLE 关掉），让起手于底部的上滑穿透到捕获层触发返回。
 * ⚠️ 横条本身落在面板不上报的 y 区间里，所以「照着横条位置滑」要滑得长一点才会触发；
 *    这是该面板的物理限制，不是缺陷。 */
static void make_bottom_hint(lv_obj_t *parent, int cy)
{
    lv_obj_t *bar = lv_obj_create(parent);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, 36, 5);
    lv_obj_set_pos(bar, 180 - 18, cy - 2);   /* 居中对齐 (180,cy)，落在圆内 */
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x9A9A9E), 0);   /* 灰色指示条 */
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(bar, LV_RADIUS_CIRCLE, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE);
}

/* 小横条的 y（= 调用方传进 make_bottom_hint 的 cy）。
 *   HINT_CY_CC —— CC 各页：贴在**屏幕最底部**（用户 2026-09-27 明确要求「放回屏幕最底部」）。
 *                 它能被滑到，靠的是捕获带铺满下方（y 232..360，见 sdgoods_swipe_up.c）。
 * 🔴 **键盘页（s_kb）没有这一条** —— 原 `HINT_CY_KB` 宏已删（2026-09-29）。
 *    规则：**横条与「底部上滑返回」同生共死**。
 *    那条横条在 CC 各页是"上滑回主页"的**视觉提示**；而用户要求键盘页取消该手势
 *    （键盘占 y141..266、捕获带从 y232 起铺到屏底、两条带子重叠 34px ⇒ 打字时手指
 *    稍微往上带一下就把整层 CC 收掉、已输入内容全丢）⇒ 手势一没，横条就成了**假提示**
 *    （按下去什么都不发生），必须一起删。用户原话：
 *      「如果上滑返回主页手势失效，页面的下方的小横条也要同时删除」。
 *    ⇒ 以后哪一页要取消上滑，**同页的 make_bottom_hint 也要一起摘**，别只删手势。
 *    ⚠️ 两个宏当初数值相同（都是 336）但语义不同；现在只剩语义站得住的那一个。
 * ⚠️ 别再让 HINT_CY_CC 跟着「捕获带中心」走 —— 那正是被用户否掉的中间态（y 249）。 */
#define HINT_CY_CC   336

/* ==========================================================================
 * ---- 布局政策 + 「体检」（2026-10-23 起；串口 `{geo!`）----------------------
 *
 * 为什么要有这一段：2026-09-27 那条「有效圆 R≈137 / y≳269 不上报坐标」的**误判**
 * 让一批控件被"压"进屏幕中部 —— 缩小、上移、行距拉不开，源头写在
 * `sdgoods_swipe_up.c` 的宏头里。2026-10-04 的 9 靶心标定把它证伪了：
 *   · raw 能顶到量程两端（display_x→359、display_y→358）⇒ **面板覆盖整块圆屏**；
 *   · `map_raw_to_lvgl()` 是纯旋转+镜像、**没有缩放**（增益必须保持 1000）。
 * 2026-10-05 又定位到"边缘按不准"的真正病因：**目标太小** ——
 *   指尖接触面 ≈ 8~10mm ≈ **63~79px**、瞄准噪声 **±10~35px**，
 *   而当年键盘的键只有 25×28、Wi-Fi 开关只有 30 高，与接触面同量级 ⇒ 必然常落空。
 *
 * ⇒ 现行判据只有三条（**不再有"下缘 ≤267"这一条**）：
 *   ① 可见四角在显示圆内：角点距屏心 ≤ **176**（物理圆 180，留 4px 边框）；
 *   ② 可点目标的**有效命中**最短边 ≥ **56**（含 `lv_obj_set_ext_click_area` 的外扩）；
 *   ③ 可点目标下缘 ≤ **326**（底部横条 36×5 @ y 334..339 是装饰、不参与命中；
 *      控件压上去等于把横条当按钮）。
 *
 * `sdgoods_cc_geometry_lint()` 按这三条量**当前这一屏**（直接读对象树，
 * 不看源码、不认宏）⇒ 改完布局必须让 `small=0 clipped=0 bottom=0`，
 * 否则就是"看着调好了、其实还有目标按不上"。
 * ⚠️ 合成触摸（`{x,y,dx,dy,frames!`）绕过面板 ⇒ 它命中不等于手指命中，
 *    所以验收要看**这个函数量出来的几何** + 真机手指，不看"点中了"的日志。
 *
 * 🔴 第一版（同日晚）跑出来 5/6 的"红"其实是**体检器自己的误报**，2026-10-23 逐条修掉
 *    —— 判据必须先在**已知正确的页面**上判绿，否则它只会训练人忽略红灯。四条修正：
 *    ⓐ **屏外对象不是目标**：主页图标行是横向可滚的行，右边两格整块在 x=418..721，
 *       永远显示不出来；不跳过就会把"本来就不在屏上"报成"出圆"。
 *    ⓑ **容器不是目标**：可点且内部还有 ≥2 个可点子对象的，是"平面/容器"
 *       （键盘整块、图标行、遮罩），它自己不该按 ② 判尺寸 —— 判它的键就好。
 *       原来的写法把 336×260 的键盘垫判成 `CLIPPED LOW`（它本来就该铺到屏底）。
 *    ⓒ **满屏条带不做角点判**：状态栏 360×70、标题带这类横贯全屏的条带，四个角
 *       按定义就在圆外（宽 360 的矩形角必超 R176）。对角点判据无意义 ⇒ 改判
 *       **条带中心**是否在 r≤176（它承载的内容本来就是居中的）。
 *    ⓓ **先裁到屏幕再量**：`lv_obj_get_coords()` 给的是**未裁**的逻辑坐标，
 *       横向滚出屏的格子、被父容器裁掉的边，都要先裁 0..359 再算角点与尺寸。
 *    ⚠️ 剩下的红必须逐个解释清楚，不许靠调阈值消掉。 */
#define CC_GEO_SAFE_R     176   /* 可见角点到屏心的最大距离 */
#define CC_GEO_HIT_MIN     56   /* 有效命中最短边（= 指尖接触面下沿 63 的保守值） */
#define CC_GEO_BOTTOM_MAX 326   /* 可点控件下缘上限（横条上沿 334 再留 8px） */

typedef struct {
    int targets;   /* 参与判定的可点目标数 */
    int small;     /* ② 命中尺寸不足 */
    int clipped;   /* ① 可见角点出圆 */
    int bottom;    /* ③ 压到底部横条区 */
    int disabled;  /* 置灰的（不参与判定，只报数） */
    int grid;      /* 密集网格（键盘）：走"最近键心"算法，不做 ② 判定 */
    int plane;     /* 容器/遮罩：只递归、不判定（见上面 ⓑ） */
    int offscr;    /* 整块在屏外（滚动行里的其它格，见上面 ⓐ） */
    int covered;   /* 被上层不透明页面盖住（底层页残留的键，见 geo_lint_covered） */
    int scrolled;  /* 自身够大、只是没完全滚进视口（见下面 ⓖ） */
} cc_geo_tally_t;

/* 类名标签。LVGL 8 的 `lv_obj_class_t` 没有 name 字段 ⇒ 只能比指针。
 * 有它才可能一眼看出 `24x17 SMALL` 是"标题 label"还是"真的按键"
 * —— 只报坐标不报类型，排查就退化成猜。 */
static const char *geo_lint_cls(lv_obj_t *o)
{
    if (lv_obj_check_type(o, &lv_label_class))     { return "lbl"; }
    if (lv_obj_check_type(o, &lv_btn_class))       { return "btn"; }
#if LV_USE_BTNMATRIX
    if (lv_obj_check_type(o, &lv_btnmatrix_class)) { return "bmx"; }
#endif
#if LV_USE_SLIDER
    if (lv_obj_check_type(o, &lv_slider_class))    { return "sld"; }
#endif
#if LV_USE_SWITCH
    if (lv_obj_check_type(o, &lv_switch_class))    { return "sw"; }
#endif
#if LV_USE_IMG
    if (lv_obj_check_type(o, &lv_img_class))       { return "img"; }
#endif
#if LV_USE_IMGBTN
    if (lv_obj_check_type(o, &lv_imgbtn_class))    { return "imgbtn"; }
#endif
#if LV_USE_ARC
    if (lv_obj_check_type(o, &lv_arc_class))       { return "arc"; }
#endif
#if LV_USE_BAR
    if (lv_obj_check_type(o, &lv_bar_class))       { return "bar"; }
#endif
#if LV_USE_TEXTAREA
    if (lv_obj_check_type(o, &lv_textarea_class))  { return "ta"; }
#endif
    return "obj";
}

/* 取对象第一个 label 子对象的文字，纯粹为了日志可读（"这 200×44 到底是谁"）。
 * 没有 label 子对象就返回空串 —— 坐标本身已经够定位。 */
static void geo_lint_name(lv_obj_t *o, char *buf, size_t cap)
{
    buf[0] = '\0';
    uint32_t n = lv_obj_get_child_cnt(o);
    for (uint32_t i = 0; i < n && i < 3; i++) {
        lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        if (c && lv_obj_check_type(c, &lv_label_class)) {
            const char *t = lv_label_get_text(c);
            if (t && t[0]) {
                snprintf(buf, cap, "%s", t);
                return;
            }
        }
    }
}

/* 把矩形裁到**所有祖先的可见区**（不是只裁到屏幕）。
 * 🔴 为什么非有不可：`lv_obj_get_coords()` 给的是**内容坐标** —— Wi-Fi 列表是个
 *    360×141 的滚动视口（y 90..231），里面第 5、6 行的 y 会报到 274..313、320..359。
 *    只裁屏幕的话，这两行就成了"出圆 + 压到底部"，而它们**根本没显示出来**
 *    （2026-10-23 真机 wifi 页 2 CLIPPED / 1 LOW 全是这么来的）。
 *    祖先里任何一级把自己裁掉，对象就按可见部分量。 */
static void geo_lint_clip_ancestors(lv_obj_t *o, lv_area_t *a)
{
    lv_obj_t *p = lv_obj_get_parent(o);
    while (p) {
        lv_area_t b;
        lv_obj_get_coords(p, &b);
        if (b.x1 > a->x1) { a->x1 = b.x1; }
        if (b.y1 > a->y1) { a->y1 = b.y1; }
        if (b.x2 < a->x2) { a->x2 = b.x2; }
        if (b.y2 < a->y2) { a->y2 = b.y2; }
        p = lv_obj_get_parent(p);
    }
}

/* 祖先里是否有**真正的滚动视口**（不含屏幕本身）。
 *
 * ⚠️ 必须把屏幕排除掉：`lv_scr_act()` 默认带 SCROLLABLE 标志，若不排除，任何被屏幕边缘
 *    裁过一刀的对象都会被算成"可以滚进来"，这条豁免就退化成"所有贴边对象都不判"。
 *    判法：屏幕没有父对象 ⇒ 走到 `!lv_obj_get_parent(p)` 就停。 */
static bool geo_lint_anc_scrollable(lv_obj_t *o)
{
    for (lv_obj_t *p = lv_obj_get_parent(o); p; p = lv_obj_get_parent(p)) {
        if (!lv_obj_get_parent(p)) { break; }          /* p 是屏幕：不算视口 */
        if (lv_obj_has_flag(p, LV_OBJ_FLAG_SCROLLABLE)) { return true; }
    }
    return false;
}

/* 是否被**上层不透明兄弟**整块盖住。
 *
 * 为什么必须判：控制中心的二级页是 `lv_scr_act()` 的**平级兄弟**（open_data/open_about
 * 都 `lv_obj_create(scr)` 再 `move_foreground`），而一级页那三个圆键**没有被销毁** ——
 * 它们仍 CLICKABLE、仍占着 (84,169) 等坐标。不判遮盖，量关于页时会连带量到
 * 「设置/关于/Power」三枚底层键（第一轮 `about targets=4` 就是这么来的）。
 * 那些键用户**根本点不到**（被不透明页面盖住），把它们算进分母只会掩盖真问题：
 * 一页 4 个"目标"里 3 个是假的，剩下那个 24×17 的小家伙反而看不见了。
 *
 * 判据：从自己往上逐级看，**同级里排在后面（z 更高）且 bg_opa==COVER** 的对象
 * 是否把自己的矩形整块包住。只要有一级满足，就是"点不到"。
 * ⚠️ 只认 COVER：半透明遮罩（弹窗的 scrim）盖住的对象仍然看得见、也可能被点到
 *    （遮罩自己就是"点外面=取消"的目标），不能一律算遮盖。 */
static bool geo_lint_covered(lv_obj_t *o)
{
    lv_obj_t *cur = o;
    lv_obj_t *p   = lv_obj_get_parent(o);
    while (p) {
        lv_area_t a;
        lv_obj_get_coords(cur, &a);
        const int32_t n = (int32_t)lv_obj_get_child_cnt(p);
        for (int32_t i = n - 1; i >= 0; i--) {
            lv_obj_t *s = lv_obj_get_child(p, i);
            if (s == cur) { break; }        /* 只看排在它后面的（z 更高） */
            if (!s || lv_obj_has_flag(s, LV_OBJ_FLAG_HIDDEN)) { continue; }
            if (lv_obj_get_style_bg_opa(s, 0) < LV_OPA_COVER) { continue; }
            lv_area_t b;
            lv_obj_get_coords(s, &b);
            if (b.x1 <= a.x1 && b.y1 <= a.y1 && b.x2 >= a.x2 && b.y2 >= a.y2) {
                return true;
            }
        }
        cur = p;
        p   = lv_obj_get_parent(p);
    }
    return false;
}

/* 这个对象挂了几条事件回调 —— **只上报、不参与判定**。
 *
 * 🔴 曾经想用它当"装饰件"的判据（`ev==0` ⇒ 点了没反应 ⇒ 不该按 ② 判），
 *    2026-10-23 真机 2.2.94 一轮就把它证伪了：**推送页那 2 个格子 `ev` 也是 0**，
 *    因为本工程的点按走 `sdgoods_tap` 的**共享派发**，不是每个对象各自挂 cb。
 *    于是"整页 targets=0 -> PASS"——一条把真目标吃光、还报绿的判据，比没有更糟。
 *    ⇒ 现在只把 `ev=` 打在 geo 行里供人读（配合类名/坐标判断"这是不是按键"），
 *      判定仍然只看 ①②③。
 * 取的是 `_lv_obj_spec_attr_t::event_dsc_cnt`（该结构体在 lv_obj.h 里是公开的）。 */
static uint32_t geo_lint_ev(lv_obj_t *o)
{
    return o->spec_attr ? (uint32_t)o->spec_attr->event_dsc_cnt : 0u;
}

static void geo_lint_walk(lv_obj_t *o, cc_geo_tally_t *t)
{
    const uint32_t n = lv_obj_get_child_cnt(o);

    /* 这一层的可点子对象数：≥12 视为**密集网格**（键盘）。键盘的键只有 30×48，
     * 永远过不了 ② —— 但它有"最近键心"滑选（`kb_hit_index`）兜着，不是靠落点精度。
     * ⇒ 只对它做 ①③ 判定，② 单独计入 `grid`，别让一个必然红的项把整页判成 FAIL。
     * ⚠️ 阈值取 12 而≥8：Wi-Fi 列表一屏 10 行、行高 40 也是"偏小"的真问题，必须照报。 */
    uint32_t click_n = 0;
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        if (c && lv_obj_has_flag(c, LV_OBJ_FLAG_CLICKABLE) &&
            !lv_obj_has_flag(c, LV_OBJ_FLAG_HIDDEN)) {
            click_n++;
        }
    }
    const bool grid = (click_n >= 12);

    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        if (!c) { continue; }
        if (lv_obj_has_flag(c, LV_OBJ_FLAG_HIDDEN)) {
            /* 隐藏对象也报一行：不报的话"某个目标凭空消失"就没法解释，
             * 绿了也不知道是真绿还是它刚好被藏起来了。 */
            ESP_LOGI(TAG, "geo skip: idx=%d %s [%dx%d] why=hidden", (int)i,
                     geo_lint_cls(c), (int)lv_obj_get_width(c), (int)lv_obj_get_height(c));
            continue;
        }
        lv_area_t box;
        lv_obj_get_coords(c, &box);
        /* ⓐ 整块在屏外（横向滚动行里没滚进来的格子）：不是目标，连递归都不用。 */
        if (box.x2 < 0 || box.x1 > 359 || box.y2 < 0 || box.y1 > 359) {
            t->offscr++;
            ESP_LOGI(TAG, "geo skip: idx=%d %s [%dx%d] why=offscr box=%d..%d,%d..%d",
                     (int)i, geo_lint_cls(c), (int)lv_obj_get_width(c),
                     (int)lv_obj_get_height(c),
                     (int)box.x1, (int)box.x2, (int)box.y1, (int)box.y2);
            continue;
        }
        /* ⓕ 被上层不透明页面整块盖住（底层页面残留的键）：用户点不到，不算目标。
         *    ⚠️ 连递归都不用：它的子对象同样被盖住。 */
        if (geo_lint_covered(c)) {
            t->covered++;
            ESP_LOGI(TAG, "geo skip: idx=%d %s [%dx%d] why=covered box=%d..%d,%d..%d",
                     (int)i, geo_lint_cls(c), (int)lv_obj_get_width(c),
                     (int)lv_obj_get_height(c),
                     (int)box.x1, (int)box.x2, (int)box.y1, (int)box.y2);
            continue;
        }
        if (!lv_obj_has_flag(c, LV_OBJ_FLAG_CLICKABLE)) {
            geo_lint_walk(c, t);   /* 不可点的容器里还可能有按钮 */
            continue;
        }
        /* ⓑ 可点容器：内部还有 ≥2 个可点子对象 ⇒ 它是"平面"（键盘垫 / 图标行 / 遮罩），
         * 不是离散目标。判它自己的尺寸只会把"本来就该铺满"判成红。 */
        uint32_t inner_click = 0;
        const uint32_t cn = lv_obj_get_child_cnt(c);
        for (uint32_t k = 0; k < cn; k++) {
            lv_obj_t *g = lv_obj_get_child(c, (int32_t)k);
            if (g && lv_obj_has_flag(g, LV_OBJ_FLAG_CLICKABLE) &&
                !lv_obj_has_flag(g, LV_OBJ_FLAG_HIDDEN)) {
                inner_click++;
            }
        }
        if (inner_click >= 2) {
            t->plane++;
            ESP_LOGI(TAG, "geo skip: idx=%d %s [%dx%d] why=plane(container,%u click kids)",
                     (int)i, geo_lint_cls(c), (int)lv_obj_get_width(c),
                     (int)lv_obj_get_height(c), (unsigned)inner_click);
            geo_lint_walk(c, t);
            continue;
        }
        /* ⓔ 垫子/遮罩：可点、内部没有可点子对象、却铺掉 ≥40% 屏幕面积的，是"吸收点按的
         *    底板"（键盘那块 336×259 的垫子就是），不是目标 —— 它本来就该铺到屏底。
         *    没有这条，键盘垫会被 ③ 判成 `LOW`，而它明明连按钮都不是。 */
        if (inner_click == 0 &&
            (int32_t)lv_obj_get_width(c) * (int32_t)lv_obj_get_height(c) >= 51840) {  /* 40% */
            t->plane++;
            ESP_LOGI(TAG, "geo skip: idx=%d %s [%dx%d] why=plane(backdrop)",
                     (int)i, geo_lint_cls(c), (int)lv_obj_get_width(c),
                     (int)lv_obj_get_height(c));
            geo_lint_walk(c, t);
            continue;
        }
        /* 整屏的页面根 / 遮罩：同样是"平面" —— 只递归、不判定。
         * ⚠️ 但里面可能有真按钮（弹窗就挂在遮罩之上），必须继续往里走。 */
        if (lv_obj_get_width(c) >= 300 && lv_obj_get_height(c) >= 300) {
            t->plane++;
            ESP_LOGI(TAG, "geo skip: idx=%d %s [%dx%d] why=plane(page-root)",
                     (int)i, geo_lint_cls(c), (int)lv_obj_get_width(c),
                     (int)lv_obj_get_height(c));
            geo_lint_walk(c, t);
            continue;
        }
        if (lv_obj_has_state(c, LV_STATE_DISABLED)) {
            t->disabled++;
            continue;
        }

        /* ⓓ 先裁到屏幕：`lv_obj_get_coords()` 是**未裁**的逻辑坐标，
         * 横向滚出屏的格子、被父容器吃掉的边，都得先裁再量。 */
        lv_area_t box_c = box;
        if (box_c.x1 < 0)   { box_c.x1 = 0; }
        if (box_c.y1 < 0)   { box_c.y1 = 0; }
        if (box_c.x2 > 359) { box_c.x2 = 359; }
        if (box_c.y2 > 359) { box_c.y2 = 359; }
        geo_lint_clip_ancestors(c, &box_c);
        if (box_c.x2 < box_c.x1 || box_c.y2 < box_c.y1) {
            t->offscr++;      /* 被祖先裁空 = 完全看不见，不是目标 */
            ESP_LOGI(TAG, "geo skip: idx=%d %s [%dx%d] why=clipped-by-parent",
                     (int)i, geo_lint_cls(c), (int)lv_obj_get_width(c),
                     (int)lv_obj_get_height(c));
            continue;
        }

        /* ⓖ **被滚动视口截断、但自身够大的行**：真正的目标是"滚进来之后的那一整行"，
         *    视口里露出的十几像素是「下面还有」的暗示（Wi-Fi 列表就是这么设计的），
         *    拿这一小条去撞 ② 只会得到一个永远消不掉的假红。
         * 🔴 这条豁免**自己也必须能被证伪**：条件是 `own 最短边 ≥ CC_GEO_HIT_MIN` ——
         *    对象本身就不够大的（行高 40 的旧 Wi-Fi 行）**拦不住**，照样报 SMALL。
         *    真机自证（2026-10-23）：只加这条规则、行高仍 40 ⇒ wifi 页依旧 `small=4`；
         *    行高提到 56 之后才变成 `scrolled` ⇒「把行改小必红」是验过的。
         * ⚠️ 还必须真有滚动祖先：被普通容器裁掉的对象没有"滚进来"这条路。
         * 🔴 2026-10-24 第十一次口径把行高降到 50 + `WIFI_ROW_HIT_PAD` 3（设计命中 56）
         *    ⇒ 这里必须改用**设计命中**（own + 2×ext）而不是 own：否则"视觉矮了、
         *    命中没矮"的行会被判 SMALL —— 那正是这条豁免要挡的假红。
         *    仍是可证伪的：40 高且**不扩**命中区的行 = 40 < 56 ⇒ 照样红。 */
        const bool cut_by_anc = (box_c.x1 != box.x1 || box_c.x2 != box.x2 ||
                                 box_c.y1 != box.y1 || box_c.y2 != box.y2);
        if (cut_by_anc) {
            const lv_coord_t ow = (lv_coord_t)(box.x2 - box.x1 + 1);
            const lv_coord_t oh = (lv_coord_t)(box.y2 - box.y1 + 1);
            lv_area_t raw_hit;                 /* 未裁的命中区（含 ext_click_pad） */
            lv_obj_get_click_area(c, &raw_hit);
            const lv_coord_t ext = (lv_coord_t)((raw_hit.x2 - raw_hit.x1 + 1) - ow) / 2;
            const lv_coord_t hit_min = ((ow < oh) ? ow : oh) + 2 * ext;
            if (hit_min >= CC_GEO_HIT_MIN && geo_lint_anc_scrollable(c)) {
                t->scrolled++;
                ESP_LOGI(TAG, "geo skip: idx=%d %s [%dx%d] why=scrolled vis=%d..%d,%d..%d "
                         "hit_min=%d(ext=%d)",
                         (int)i, geo_lint_cls(c), (int)lv_obj_get_width(c),
                         (int)lv_obj_get_height(c),
                         (int)box_c.x1, (int)box_c.x2, (int)box_c.y1, (int)box_c.y2,
                         (int)hit_min, (int)ext);
                continue;
            }
        }

        lv_area_t hit;
        lv_obj_get_click_area(c, &hit);   /* 真实命中区（含 ext_click_pad） */
        lv_area_t hit_c = hit;
        if (hit_c.x1 < 0)   { hit_c.x1 = 0; }
        if (hit_c.y1 < 0)   { hit_c.y1 = 0; }
        if (hit_c.x2 > 359) { hit_c.x2 = 359; }
        if (hit_c.y2 > 359) { hit_c.y2 = 359; }
        geo_lint_clip_ancestors(c, &hit_c);

        const lv_coord_t w = (lv_coord_t)(box_c.x2 - box_c.x1 + 1);
        const lv_coord_t h = (lv_coord_t)(box_c.y2 - box_c.y1 + 1);
        /* ⓒ 满屏条带（状态栏 / 标题带 / 底部条）：宽或高 ≥300 ⇒ 角点按定义就在圆外，
         * 改判**中心**。它承载的内容是居中的，两端超出圆边属于版面本身。 */
        const bool band = (w >= 300 || h >= 300);

        int rr;
        if (band) {
            const int cx = ((int)box_c.x1 + box_c.x2) / 2 - 180;
            const int cy = ((int)box_c.y1 + box_c.y2) / 2 - 180;
            int d2 = cx * cx + cy * cy;
            rr = 0;
            while ((rr + 1) * (rr + 1) <= d2) { rr++; }
        } else {
            /* ① 可见四角：取最远的那个角。
             * 🔴 但**被屏幕边缘裁过的对象**不能这么算：横向滚动行里露一半的格子，
             *    它的"外角"落在面板的圆角死区里（屏幕角落本来就不显示），把它判成
             *    "出圆"等于说"这个永远没法整块看见的格子必须挪走" —— 无解。
             *    ⇒ 裁过的对象改用 **max(中心距, 最内侧角距)**：它的真实可见部分
             *    基本就是"靠屏心那一半"。 */
            const bool cut = (box_c.x1 != box.x1 || box_c.x2 != box.x2 ||
                              box_c.y1 != box.y1 || box_c.y2 != box.y2);
            int d2max = 0;
            const lv_coord_t xs[2] = { box_c.x1, box_c.x2 };
            const lv_coord_t ys[2] = { box_c.y1, box_c.y2 };
            if (cut) {
                const int cx = ((int)box_c.x1 + box_c.x2) / 2 - 180;
                const int cy = ((int)box_c.y1 + box_c.y2) / 2 - 180;
                d2max = cx * cx + cy * cy;
                /* 最内侧角 = 离屏心最近的那个角 */
                int d2min = 0x7FFFFFFF;
                for (int k = 0; k < 4; k++) {
                    const int dx = (int)xs[k & 1] - 180;
                    const int dy = (int)ys[k >> 1] - 180;
                    const int d2 = dx * dx + dy * dy;
                    if (d2 < d2min) {
                        d2min = d2;
                    }
                }
                if (d2min > d2max) {
                    d2max = d2min;
                }
            } else {
                for (int k = 0; k < 4; k++) {
                    const int dx = (int)xs[k & 1] - 180;
                    const int dy = (int)ys[k >> 1] - 180;
                    const int d2 = dx * dx + dy * dy;
                    if (d2 > d2max) {
                        d2max = d2;
                    }
                }
            }
            rr = 0;
            while ((rr + 1) * (rr + 1) <= d2max) { rr++; }
        }

        const lv_coord_t hw = (lv_coord_t)(hit_c.x2 - hit_c.x1 + 1);
        const lv_coord_t hh = (lv_coord_t)(hit_c.y2 - hit_c.y1 + 1);
        const lv_coord_t eff = (hw < hh) ? hw : hh;

        char nm[40];
        geo_lint_name(c, nm, sizeof(nm));

        t->targets++;
        if (grid) { t->grid++; }
        const bool bad_r = (rr > CC_GEO_SAFE_R);
        const bool bad_h = (!grid && eff < CC_GEO_HIT_MIN);
        const bool bad_b = (box_c.y2 > CC_GEO_BOTTOM_MAX);
        if (bad_r) { t->clipped++; }
        if (bad_h) { t->small++; }
        if (bad_b) { t->bottom++; }

        ESP_LOGI(TAG, "geo: %s %s [%ux%u] box=%d..%d,%d..%d eff=%dx%d r=%d%s%s%s%s "
                      "idx=%d p=%dx%d kids=%u ev=%u",
                 geo_lint_cls(c), nm[0] ? nm : "-",
                 (unsigned)w, (unsigned)h,
                 (int)box_c.x1, (int)box_c.x2, (int)box_c.y1, (int)box_c.y2,
                 (int)hw, (int)hh, rr,
                 band ? " BAND" : "",
                 bad_r ? " CLIPPED" : "", bad_h ? " SMALL" : "",
                 bad_b ? " LOW" : "",
                 (int)i, (int)lv_obj_get_width(o), (int)lv_obj_get_height(o),
                 (unsigned)lv_obj_get_child_cnt(c), (unsigned)geo_lint_ev(c));
        /* ② 不达标时再把它的**子对象**逐个报出来：`[24x17] obj` 这种只有坐标的
         * 日志没法定位（"这是标题？是状态灯？还是真的小按键？"）。有了这一行，
         * 24×17 里那 4 个 6×6 的圆点会自己说明它是一只页码指示器。 */
        if (bad_h) {
            char dbuf[128] = "";
            const uint32_t cn2 = lv_obj_get_child_cnt(c);
            for (uint32_t k = 0; k < cn2 && k < 4; k++) {
                lv_obj_t *g = lv_obj_get_child(c, (int32_t)k);
                char tmp[40];
                snprintf(tmp, sizeof(tmp), " c%u=%s%dx%d%s", (unsigned)k, geo_lint_cls(g),
                         (int)lv_obj_get_width(g), (int)lv_obj_get_height(g),
                         lv_obj_has_flag(g, LV_OBJ_FLAG_HIDDEN) ? "H" : "");
                strncat(dbuf, tmp, sizeof(dbuf) - strlen(dbuf) - 1);
            }
            ESP_LOGW(TAG, "geo:   ^-- small target's children:%s",
                     dbuf[0] ? dbuf : " (none)");
        }
        /* 子对象里也可能有可点目标（按钮内嵌按钮这种少见，但别漏） */
        geo_lint_walk(c, t);
    }
}

void sdgoods_cc_geometry_lint(const char *page)
{
    cc_geo_tally_t t = { 0 };
    ESP_LOGI(TAG, "=== geo lint: page=%s (judge: r<=%d, hit>=%d, bottom<=%d) ===",
             page ? page : "?", CC_GEO_SAFE_R, CC_GEO_HIT_MIN, CC_GEO_BOTTOM_MAX);
    geo_lint_walk(lv_scr_act(), &t);
    const bool green = (t.small == 0 && t.clipped == 0 && t.bottom == 0);
    ESP_LOGI(TAG, "=== geo lint done: page=%s targets=%d small=%d clipped=%d bottom=%d "
                  "disabled=%d grid=%d plane=%d offscr=%d covered=%d scrolled=%d -> %s ===",
             page ? page : "?", t.targets, t.small, t.clipped, t.bottom, t.disabled, t.grid,
             t.plane, t.offscr, t.covered, t.scrolled, green ? "PASS" : "FAIL");
}

/* ---- 音量 / 亮度掉电保存（NVS） ------------------------------------------ */

#define CC_NVS_NS      "sdg_cc"
#define CC_NVS_KEY_VOL "vol"
#define CC_NVS_KEY_BRI "bri"

/* 亮度**用户意图值**（0~100）：落盘存的是它，不是背光 PWM 的瞬时值。
 *
 * 为什么不直接存 `sdgoods_lcd_get_backlight()`：那是**瞬时值**，会被三种「临时熄灭」
 * 改掉 —— ①开机动画期间（sdgoods_boot.c 刻意先保持 0，动画播完才点亮）；
 * ②息屏低功耗（sdgoods_power_suspend_toggle 压 0）；③关机前（power_off 压 0）。
 * 任何一次落盘撞上这三种状态，就会把 0 写进 NVS ⇒ 下次开机 `restore` 直接把背光
 * 按成 0 ⇒ **用户看到黑屏**。而息屏状态本身是 RAM-only、重启就没了，
 * 所以那个 0 纯粹是「临时态泄漏」，不是任何人的偏好。
 *
 * 只有**用户显式调节**（亮度滑块 → apply_backlight）和**NVS 恢复**才更新它。
 * 默认 60（用户要求：派生应用 / 控制中心默认亮度 60%）。 */
static uint8_t s_bri_user = 60;

/* 🔴 **亮度滑块的最小可调值 = 1%，拖不到 0（用户 2026-09-27 要求）**。
 *
 * 为什么不能留 0：0% 与「临时熄灭」在数值上完全无法区分（开机动画期 / 息屏 / 关机前
 * 背光本来就是 0）。用户一旦把滑块拖到最左端存成 0，下次开机就是**黑屏**，
 * 而且**屏上没有任何自救手段**（连控制中心都看不见，只能重新烧写或清 NVS）。
 * 1% 虽然极暗，但面板还有余光 ⇒ 用户看得见界面、能自己调回来。
 *
 * 两条配套规则（写侧 + 读侧，缺一不可）：
 *   · 滑块：`lv_slider_set_range(sl, CC_BRI_MIN, 100)` ⇒ 用户**根本拖不到** 0；
 *     apply_backlight() 也按同一下限钳位（防调试键等旁路路径直接传 0）。
 *   · 读：NVS 里的值 < 下限仍视为**无效记录**（旧版污染留下的 0），保持默认不覆盖。
 * 于是「写侧跳过不写」那条已经不再必要（滑块最低 1 永远满足下限），
 * 但保留 CC_BRI_PERSIST_MIN 与它同名，是为了读侧那道防旧数据的护栏不受影响。 */
#define CC_BRI_MIN 1
#define CC_BRI_PERSIST_MIN CC_BRI_MIN

/* 把当前音量 / 亮度写入 NVS（关机断电前必须已落盘，故变更后防抖 + 关页/关机即时落盘）。
 * ⚠️ 必须先 sdgoods_nvs_ensure()：控制中心现在是**每个 app 默认自带**的能力，而最小 app
 * 可能从不 nvs_flash_init（不碰 wifi/ble）⇒ nvs_open 直接失败、音量/亮度静默不保存
 * （实测过：app 里点 Exit 时打出 `W cc: nvs_open save failed`）。 */
static void cc_settings_save(void)
{
    sdgoods_nvs_ensure();
    nvs_handle_t h;
    if (nvs_open(CC_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open save failed");
        return;
    }
    nvs_set_u8(h, CC_NVS_KEY_VOL, (uint8_t)sdgoods_audio_get_volume());
    /* ⚠️ 存 s_bri_user（用户意图值）而不是 sdgoods_lcd_get_backlight()（瞬时值）——
     *    后者在开机动画 / 息屏 / 关机前都是 0，会把「临时熄灭」当成用户偏好写进 NVS
     *    ⇒ 下次开机 restore 成 0 ⇒ **黑屏**。详见 s_bri_user / CC_BRI_PERSIST_MIN。
     * ⚠️ 低于下限时**跳过写入**（而不是钳到下限）：钳位会凭空造出一个「偏好」，
     *    而跳过能让 NVS 里保留的更早的正常值继续生效 —— 那才是用户真正的设置。
     *    滑块最低 1% ⇒ 这条几乎不会触发；它现在只兜住「旁路路径传进来的 0」
     *    （调试入口、将来有人放开滑块下限等），读侧那道旧数据护栏才是主力。 */
    const bool bri_ok = (s_bri_user >= CC_BRI_PERSIST_MIN);
    if (bri_ok) {
        nvs_set_u8(h, CC_NVS_KEY_BRI, s_bri_user);
    }
    nvs_commit(h);
    nvs_close(h);
    /* 与 sdgoods_cc_settings_restore() 的 `restore: …` 成对：写入侧也留一行日志，
     * 这样「某个 app 里音量/亮度不对」可以直接用
     *   grep -E "restore:|save:" 串起「谁写的 → 谁读的」整条链。
     * ⚠️ 打的是**真正落盘的结果**，不是 s_bri_user 原值 —— 否则日志写 bri=0 而 NVS
     *    里根本没被改（还是上一个值），拿日志对 NVS 会对不上。
     * ⚠️ 额外带上「息屏中」标记：息屏（短按电源键）会把背光强制压到 0，
     *    这行标记是定位这类「亮度神秘变 0」的唯一线索。 */
    char bri_txt[48];
    if (bri_ok) {
        snprintf(bri_txt, sizeof(bri_txt), "%d", (int)s_bri_user);
    } else {
        snprintf(bri_txt, sizeof(bri_txt), "unchanged (live %d < floor %d, skipped)",
                 (int)s_bri_user, CC_BRI_PERSIST_MIN);
    }
    ESP_LOGI(TAG, "save: vol=%d%% bri=%s%s -> NVS ns='%s'",
             sdgoods_audio_get_volume(), bri_txt,
             sdgoods_power_is_suspended() ? " (screen suspended!)" : "", CC_NVS_NS);
}

/* 防抖定时器：滑块拖动会高频触发 VALUE_CHANGED，不能每次都写 NVS（磨损 flash）。
 * 停止调节 800ms 后才真正落盘一次。 */
static lv_timer_t *s_save_timer = NULL;

static void save_timer_cb(lv_timer_t *t)
{
    s_save_timer = NULL;
    cc_settings_save();
    /* 一次性：本回调执行完就停掉这个定时器。
     *
     * ⚠️ 必须设 **0**，不能设 1（旧版设 1，注释还写着「执行完即自动删除」，是错的）。
     *    `lv_timer_create()` 给的初值是 **-1（无限）**，而 lv_timer_exec 的顺序是
     *      original = repeat_count;  if (repeat_count > 0) repeat_count--;
     *      cb();                     if (repeat_count == 0) lv_timer_del();
     *    设 1 ⇒ 本次执行完 repeat_count=1 ≠ 0 ⇒ **不删**；800ms 后再来一次（先减到 0，
     *    回调里又被设回 1）⇒ 永久循环。
     * 真机症状：`cc: save:` 每 800ms 连刷（实测一轮出现 23 行）—— 等于每 800ms 写一次
     *    NVS，永不停歇（磨损 flash，也让日志里的「谁写的→谁读的」链条淹没在噪声里）。
     * 设 0 ⇒ 第 320 行 `repeat_count == 0` 成立 ⇒ 本轮回调结束后被删除。
     * （源码：components/lvgl/src/misc/lv_timer.c:300-327） */
    lv_timer_set_repeat_count(t, 0);
}

static void save_timer_arm(void)
{
    if (s_save_timer) {
        lv_timer_del(s_save_timer);
    }
    s_save_timer = lv_timer_create(save_timer_cb, 800, NULL);
}

/* 强制立即落盘（进 app / 关机前调用，因为之后会立即重启断电）：
 * 取消挂起的防抖定时器并马上写一次 NVS。 */
void sdgoods_cc_flush(void)
{
    if (s_save_timer) {
        lv_timer_del(s_save_timer);
        s_save_timer = NULL;
    }
    cc_settings_save();
}

/* 「还原」档用的那一步：把音量 / 亮度在 NVS 里的记录**删掉**（不是写默认值）。
 *
 * 🔴 用 `nvs_erase_key` 而不是 `nvs_set_u8(默认值)`：
 *    · 写默认值等于把"出厂默认"这个常量**再抄一遍**到调用方，将来默认值一改
 *      （比如亮度从 60 变 80）这里就分叉 —— 而 `restore()` 那条路读不到记录时会
 *      自己保持 `s_bri_user` 的初值，那才是唯一该说话的地方；
 *    · 删掉之后「有没有设置过」这件事本身也丢了，与真正的新机状态一致。
 *
 * ⚠️ **刻意不碰 `s_save_timer`**：本函数从**重置任务（非 LVGL 线程）**调用，
 *    而 LVGL 定时器只能由 LVGL 线程碰。风险只有一种 —— 用户此刻正在拖滑块、
 *    有个 800ms 防抖没落盘，清完之后它又写回去。这在"点还原"的操作序列里
 *    不可能发生（弹了两层确认 + 进度页），且本函数是重启前的最后一步。
 * 任意任务可调（只做 NVS 读写）。 */
void sdgoods_cc_settings_clear(void)
{
    sdgoods_nvs_ensure();
    nvs_handle_t h;
    if (nvs_open(CC_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "settings clear: nvs_open failed (nothing to clear)");
        return;
    }
    nvs_erase_key(h, CC_NVS_KEY_VOL);
    nvs_erase_key(h, CC_NVS_KEY_BRI);
    nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "settings clear: NVS ns='%s' vol/bri erased -> factory defaults after reboot",
             CC_NVS_NS);
}

/* 开机恢复（由启动器在主页创建后调用、以及 app 侧在 sdgoods_app_shell_init() 里调用；
 * NVS 无记录则保持出厂默认）。
 * 同样先 ensure：启动器不调 sdgoods_app_shell_init()，这条路径就是它唯一的 NVS 保障点。
 *
 * ★ 这是音量/亮度**跨 app 同步**的唯一入口：每次「进 app」都是重启，能跨固件传递
 *   状态的只有 NVS，所以每个固件启动都必须走一遍这里。
 * ⚠️ 必须打日志（哪怕只是 INFO）：这条路径以前完全无声，于是「在 A 里调好的音量，
 *   进 B 又变回去了」这种问题在串口上**看不出任何迹象**，只能靠肉眼比对屏幕。
 *   现在两侧都会打 `restore: vol=.. bri=..`，跨 app 的一致性可以直接用日志断言。 */
/* 自动亮度（详见下方 AUTO_BRI_* 一节）的前向声明与共享变量：
 * 这些必须在 settings_restore()（本函数，会调 auto_bri_boot）以及亮度页开关
 * （make_auto_bri_switch / tap_auto_bri）之前可见。 */
static void auto_bri_boot(void);
static void auto_bri_set(bool on);
static lv_obj_t   *s_auto_sw   = NULL;   /* 亮度页的自动亮度开关（不是音量页） */
#define AUTO_SW_CY   263
#define AUTO_SW_W    72
#define AUTO_SW_H    30
static bool sl_auto_rect_hit(lv_point_t p);

void sdgoods_cc_settings_restore(void)
{
    sdgoods_nvs_ensure();
    nvs_handle_t h;
    if (nvs_open(CC_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "restore: no NVS record yet (keep factory defaults: vol=%d bri=%d)",
                 sdgoods_audio_get_volume(), (int)s_bri_user);
        return;   /* 首次开机尚无记录 */
    }
    uint8_t vol = 0, bri = 0;
    const bool has_vol = (nvs_get_u8(h, CC_NVS_KEY_VOL, &vol) == ESP_OK);
    const bool has_bri = (nvs_get_u8(h, CC_NVS_KEY_BRI, &bri) == ESP_OK);
    nvs_close(h);

    if (has_vol) {
        sdgoods_audio_set_volume(vol);
    }
    if (has_bri) {
        if (bri >= CC_BRI_PERSIST_MIN) {
            s_bri_user = bri;          /* 同步「用户意图值」：后续落盘以它为准 */
            sdgoods_lcd_set_backlight(bri);
        } else {
            /* 低于下限 ⇒ **无效记录**，不是用户偏好（见 CC_BRI_PERSIST_MIN）。
             * 这条分支是给「旧版每次软复位都把 bri=0 写进 NVS」那台设备准备的修复路径：
             * 不修的话用户开机即黑屏，而屏上没有任何手段能调回来。
             * 保持默认（s_bri_user，出厂 80）并把面板点亮，让下一次落盘把它彻底修好。 */
            ESP_LOGW(TAG, "restore: NVS bri=%u < floor %d -> invalid record, keep %u (screen stays visible)",
                     (unsigned)bri, CC_BRI_PERSIST_MIN, (unsigned)s_bri_user);
            sdgoods_lcd_set_backlight(s_bri_user);
        }
    }
    ESP_LOGI(TAG, "restore: vol=%d%%%s bri=%d%s (from NVS ns='%s')",
             sdgoods_audio_get_volume(), has_vol ? "" : "(no record)",
             (int)s_bri_user, has_bri ? "" : "(no record)", CC_NVS_NS);
    /* 自动亮度：全局 1 秒定时器在这里启动一次（LVGL 已初始化，幂等）。
     * ⚠️ 必须放在亮度恢复之后 —— 基准取的就是刚恢复的 s_bri_user。 */
    auto_bri_boot();
}

/* 「用户设定的亮度」的公开访问点 —— 给**启动流程**用（sdgoods_boot.c）。
 *
 * 为什么需要它、以及为什么返回 s_bri_user 而不是 sdgoods_lcd_get_backlight()：
 *   软复位（含「从 app 回启动器」）的快路径顺序是「先建主页 → 再亮屏」，而建主页内部
 *   会调 sdgoods_cc_settings_restore() **把用户亮度应用上去了**；启动流程如果紧接着
 *   再 set_backlight(80)，就把刚恢复的用户值又覆盖掉 ⇒ 表现为「每次回启动器亮度都是 80%」。
 *   冷启动走的是开机动画路径，restore 在 set_backlight(80) **之后**，顺序相反 ⇒ 看起来正常，
 *   这正是该 bug 长期没被发现的原因。
 *   直接问「用户设定的亮度是多少」再点亮，两条路径就都对了。
 *
 * ⚠️ 不能改用 sdgoods_lcd_get_backlight()：那是**瞬时值**，开机动画期 / 息屏期会是 0，
 *   拿它去点屏等于把「临时熄灭」当成用户偏好（黑屏事故的另一条路径）。
 *   无 NVS 记录时返回出厂默认 80（与 sdgoods_lcd_get_backlight() 为 0 不同）。 */
uint8_t sdgoods_cc_brightness_get(void)
{
    return s_bri_user;
}

/* 以「用户显式设定」的语义改亮度，并**立即落盘**。
 * 给「清除数据 / 还原出厂」这类紧接着就重启的路径用：只动 PWM 不写 NVS 的话，
 * 重启后会被 NVS 里的旧值盖回去。（普通滑块走 800ms 防抖落盘，不要用它。） */
void sdgoods_cc_brightness_set(uint8_t pct)
{
    if (pct < CC_BRI_MIN) {
        pct = CC_BRI_MIN;
    }
    if (pct > 100) {
        pct = 100;
    }
    s_bri_user = pct;
    sdgoods_lcd_set_backlight(pct);
    nvs_handle_t h;
    if (nvs_open(CC_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, CC_NVS_KEY_BRI, pct);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "brightness set by host: %u%% (saved)", (unsigned)pct);
}

/* ---- 自动亮度（2026-11-29 用户口径）--------------------------------------
 * 开关默认关；打开后：
 *   · 30 s 没触摸屏幕 → 亮度降到「基准 × 60%」；
 *   · 60 s 没触摸 → 再降一档，降到「基准 × 60% × 60%」；
 *   · 一旦有触摸 → 立刻恢复到基准亮度。
 * 基准 = 用户显式设定的亮度 s_bri_user（拖动滑块 / 宿主 set 都会更新它）；
 * 降级只改 PWM 瞬时值，**绝不碰 s_bri_user / NVS** —— 否则自动降下来的暗度会被
 * 当成用户偏好落盘，下次开机就是暗屏（与「临时熄灭不能存 NVS」同一条纪律）。
 *
 * 实现：一个 1 秒 lv_timer（在 settings_restore 里启动，全局存活、与 CC 页解耦），
 * 每拍读 `sdgoods_touch_last_press_ms()` 算空闲秒数定档；触摸后下一拍即恢复。
 * 开关状态存 NVS（`abri`），默认 0=关 —— 没记录时绝不自动启用。 */
#define CC_NVS_KEY_ABRI      "abri"
#define AUTO_BRI_TICK_MS     1000
#define AUTO_BRI_STEP1_MS    30000   /* 30 s → 第一档 */
#define AUTO_BRI_STEP2_MS    60000   /* 60 s → 第二档 */
#define AUTO_BRI_FACTOR      60      /* 每档 ×60%（降 40%） */

static bool        s_auto_bri_on    = false;  /* 开关：默认关 */
static uint8_t     s_auto_bri_base  = 60;     /* 基准亮度（= s_bri_user 的快照） */
static int         s_auto_bri_stage = -1;     /* 当前档：-1=未降级 0=基准 1=×0.6 2=×0.36 */
static lv_timer_t *s_auto_bri_timer = NULL;

/* 读开关状态（NVS 无记录 = 关）。供建开关UI与定时器共用。 */
static bool auto_bri_load(void)
{
    sdgoods_nvs_ensure();
    nvs_handle_t h;
    if (nvs_open(CC_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    uint8_t v = 0;
    const esp_err_t ge = nvs_get_u8(h, CC_NVS_KEY_ABRI, &v);
    nvs_close(h);
    ESP_LOGI(TAG, "auto-bri: load key='%s' err=%s v=%u", CC_NVS_KEY_ABRI,
             esp_err_to_name(ge), (unsigned)v);
    return (ge == ESP_OK) && (v != 0);
}

/* 写开关状态：开时把当前用户亮度设为基准，关时立刻恢复基准。 */
static void auto_bri_set(bool on)
{
    s_auto_bri_on = on;
    if (on) {
        s_auto_bri_base  = s_bri_user;    /* 以用户当前亮度为基准 */
        s_auto_bri_stage = 0;
    } else {
        s_auto_bri_stage = -1;
        sdgoods_lcd_set_backlight(s_bri_user);   /* 关掉即恢复用户亮度 */
    }
    ESP_LOGI(TAG, "auto-bri: %s (base=%u%%)", on ? "ON" : "OFF", (unsigned)s_bri_user);
    /* 单独落盘（不阻塞 cc_settings_save 的防抖节拍）：开关要立即生效，重启后保持。 */
    sdgoods_nvs_ensure();
    nvs_handle_t h;
    const esp_err_t oe = nvs_open(CC_NVS_NS, NVS_READWRITE, &h);
    if (oe == ESP_OK) {
        const esp_err_t se = nvs_set_u8(h, CC_NVS_KEY_ABRI, on ? 1 : 0);
        const esp_err_t ce = nvs_commit(h);
        nvs_close(h);
        ESP_LOGI(TAG, "auto-bri: persist key='%s'=%d set=%s commit=%s",
                 CC_NVS_KEY_ABRI, on ? 1 : 0, esp_err_to_name(se), esp_err_to_name(ce));
    } else {
        ESP_LOGW(TAG, "auto-bri: persist FAILED open=%s", esp_err_to_name(oe));
    }
}

/* 1 秒定时器：算空闲档位 → 只在档位变化时写 PWM（不碰 s_bri_user）。
 * 触摸恢复也走这里：只要 idle < 30 s 就是 0 档（基准）。 */
static void auto_bri_tick(lv_timer_t *t)
{
    (void)t;
    if (!s_auto_bri_on) {
        return;
    }
    /* 用户在这 1 秒内调过亮度 ⇒ 基准跟着走（拖动滑块改了 s_bri_user）。 */
    if (s_auto_bri_base != s_bri_user) {
        s_auto_bri_base = s_bri_user;
    }
    const int64_t idle_ms = esp_timer_get_time() / 1000 - sdgoods_touch_last_press_ms();
    int stage = 0;
    if (idle_ms >= AUTO_BRI_STEP2_MS) {
        stage = 2;
    } else if (idle_ms >= AUTO_BRI_STEP1_MS) {
        stage = 1;
    }
    if (stage == s_auto_bri_stage) {
        return;   /* 档位没变：别每拍都写 PWM */
    }
    s_auto_bri_stage = stage;
    int pct = (int)s_auto_bri_base;
    for (int i = 0; i < stage; ++i) {
        pct = (pct * AUTO_BRI_FACTOR) / 100;
    }
    if (pct < CC_BRI_MIN) {
        pct = CC_BRI_MIN;   /* 亮度页拖不到 0：自动降级也不该熄屏 */
    }
    sdgoods_lcd_set_backlight((uint8_t)pct);
    ESP_LOGI(TAG, "auto-bri: idle=%lldms stage=%d -> %d%% (base=%u%%)",
             (long long)idle_ms, stage, pct, (unsigned)s_auto_bri_base);
}

/* 全局启动（幂等）：在 settings_restore 末尾调，LVGL 此时已初始化。 */
static void auto_bri_boot(void)
{
    s_auto_bri_on    = auto_bri_load();
    s_auto_bri_base  = s_bri_user;
    s_auto_bri_stage = s_auto_bri_on ? 0 : -1;
    if (s_auto_bri_on && !s_auto_bri_timer) {
        s_auto_bri_timer = lv_timer_create(auto_bri_tick, AUTO_BRI_TICK_MS, NULL);
    }
    ESP_LOGI(TAG, "auto-bri: boot %s (base=%u%%)",
             s_auto_bri_on ? "ON" : "OFF (default)", (unsigned)s_auto_bri_base);
}

/* ---- 二级滑块页 ----------------------------------------------------------- */

/* 把静音图标刷成 muted_now 对应的样子（喇叭 / 带斜杠的喇叭）。
 * 🔴 状态没变就**什么都不做**：拖动音量时本函数每帧都会被调到，无脑重画 48×48 画布
 *    纯属浪费（本工程刚做过一轮「下载期 UI 卡顿」治理 ⇒ 别在这儿再开一个抖动源）。
 * 重画后不必手动 lv_obj_invalidate()：cc_icon_draw() 第一件事就是 lv_canvas_fill_bg()，
 * 它内部会标脏（lv_canvas.c:513）。 */
static void mute_sync_icon(bool muted_now)
{
    if (s_muted == muted_now) {
        return;
    }
    s_muted = muted_now;
    if (s_mute_cv) {
        cc_icon_draw(s_mute_cv, muted_now ? CC_ICON_MUTE : CC_ICON_VOL);
    }
}

/* 音量页「改音量」的唯一出口：音频 + 滑块位置 + 数值标签 + 静音图标 + 防抖落盘，
 * 一条链走完。静音键点按走这里；滑块**拖动**那条路走 slider_event_cb（它本来就每帧
 * 被 LVGL 自己叫着，不需要也不该再回头调本函数，否则会自己改自己的滑块）。
 *
 * ⚠️ lv_slider_set_value() 内部只到 lv_bar_set_value()，**不会**发 VALUE_CHANGED
 *    （lv_bar.c:570 那条路径只做 invalidate；发事件的是**拖动**路径 lv_slider.c:248）
 *    ⇒ 这里不会把 slider_event_cb 再叫一遍，也就不存在「设两次音量」的递归。 */
static void vol_apply(int vol)
{
    sdgoods_audio_set_volume(vol);
    if (s_slider_sl) {
        lv_slider_set_value(s_slider_sl, vol, LV_ANIM_OFF);
    }
    if (s_val_label) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%d%%", vol);
        lv_label_set_text(s_val_label, buf);
    }
    mute_sync_icon(vol == 0);
    save_timer_arm();
}

/* 静音键被点按：音量 >0 ⇒ 记住它并置 0；音量 ==0 ⇒ 恢复「之前的音量值」。
 * 「之前的值」= 最近一次见到的非零音量（拖动滑块、或上一次点静音时记下的），
 * 是文件级 static ⇒ 关掉页面再打开、甚至切去别的二级页再回来都还记着。 */
static void tap_mute(void *ud)
{
    (void)ud;
    const int cur = sdgoods_audio_get_volume();
    int next;
    if (cur > 0) {
        s_vol_pre_mute = cur;
        next = 0;
    } else {
        next = (s_vol_pre_mute > 0) ? s_vol_pre_mute : CC_VOL_UNMUTE_FALLBACK;
    }
    /* 日志带 saved：真机核验「恢复的是不是之前那个值」时，单看一行就能判。 */
    ESP_LOGI(TAG, "mute btn: %s -> vol=%d%% (saved=%d%%)",
             (cur > 0) ? "mute" : "unmute", next, s_vol_pre_mute);
    vol_apply(next);
}

/* 自动亮度开关被点：切换开关 + 同步开关视觉（由手势层代判，同 tap_mute）。 */
static void tap_auto_bri(void *ud)
{
    (void)ud;
    auto_bri_set(!s_auto_bri_on);
    if (s_auto_sw) {
        if (s_auto_bri_on) {
            lv_obj_add_state(s_auto_sw, LV_STATE_CHECKED);
        } else {
            lv_obj_clear_state(s_auto_sw, LV_STATE_CHECKED);
        }
    }
}

/* 建自动亮度开关（**只在亮度滑块页**调）。lv_switch + **下方**小灰字标签 "Auto"。
 * 2026-11-29 用户口径：文案只要「自动」，放在开关**下方**，灰色小一点。
 * ⚠️ 开关本体与子对象都要 clear CLICKABLE：手势层盖在最上面，点按由本层代判，
 *    否则圆点吃掉按下、开关永远切不了（同静音键注释）。 */
static void make_auto_bri_switch(lv_obj_t *parent)
{
    /* 标签在开关下方：开关中心 cy=263、高 30 ⇒ 底 278；标签 cy=296（顶约 289），
     * 与底部横条 HINT_CY_CC=336（顶 331.5）留 35px 空隙。14 号小字、0x808080 灰
     * （比标题那档 0xB8B8B8 更弱一档，不抢开关本身）。 */
    lv_obj_t *lab = lv_label_create(parent);
    lv_label_set_text(lab, SDG_T("自动", "Auto"));
    lv_obj_set_style_text_font(lab, &si_yuan_black_icon_14, 0);
    lv_obj_set_style_text_color(lab, lv_color_hex(0x808080), 0);
    lv_obj_clear_flag(lab, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(lab, LV_ALIGN_TOP_MID, 0, AUTO_SW_CY + AUTO_SW_H / 2 + 6);

    s_auto_sw = lv_switch_create(parent);
    lv_obj_set_size(s_auto_sw, AUTO_SW_W, AUTO_SW_H);
    lv_obj_set_pos(s_auto_sw, 180 - AUTO_SW_W / 2, AUTO_SW_CY - AUTO_SW_H / 2);
    lv_obj_set_style_bg_color(s_auto_sw, lv_color_hex(0x3A3A3C), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_auto_sw, lv_color_hex(CC_COLOR_THEME), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_clear_flag(s_auto_sw, LV_OBJ_FLAG_CLICKABLE);
    /* 圆点子对象也穿透 */
    lv_obj_t *knob = lv_obj_get_child(s_auto_sw, 0);
    if (knob) {
        lv_obj_clear_flag(knob, LV_OBJ_FLAG_CLICKABLE);
    }
    if (s_auto_bri_on) {
        lv_obj_add_state(s_auto_sw, LV_STATE_CHECKED);
    }
}

/* 建静音键（**只在音量滑块页**调，见 MUTE_BTN_* 那一段注释）。
 * 🔴 必须在 sdgoods_swipe_up_bind() **之前**建：那条底部捕获带会
 *    lv_obj_move_background() 把自己压到最底（sdgoods_swipe_up.c:129），
 *    只要先建键，键就自然压在带子之上、不会被吃掉点击。 */
static void make_mute_btn(lv_obj_t *parent)
{
    s_muted = (sdgoods_audio_get_volume() == 0);   /* 打开页面时按**实际**音量定初始态 */

    s_mute_btn = lv_obj_create(parent);
    lv_obj_set_size(s_mute_btn, MUTE_BTN_D, MUTE_BTN_D);
    lv_obj_set_pos(s_mute_btn, 180 - MUTE_BTN_D / 2, MUTE_BTN_CY - MUTE_BTN_D / 2);
    lv_obj_set_style_radius(s_mute_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_mute_btn, lv_color_hex(0x2C2C2E), 0);
    lv_obj_set_style_bg_opa(s_mute_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_mute_btn, 0, 0);
    lv_obj_set_style_shadow_width(s_mute_btn, 0, 0);
    lv_obj_set_style_pad_all(s_mute_btn, 0, 0);
    lv_obj_set_style_bg_color(s_mute_btn, lv_color_hex(0x3A3A3C), LV_STATE_PRESSED);
    lv_obj_clear_flag(s_mute_btn, LV_OBJ_FLAG_SCROLLABLE);

    /* 图标画布缓冲：PSRAM 优先（见 s_cc_icon_pool 上方的定案）。拿不到就不建画布 ——
     * 按钮本体仍可用（点击照常切静音），只是没有图标；绝不能拿空指针去 set_buffer。 */
    if (!s_mute_icon_buf) {
        const size_t mute_bytes = (size_t)CC_ICON_SZ * (size_t)CC_ICON_SZ * sizeof(lv_color32_t);
        s_mute_icon_buf = heap_caps_malloc(mute_bytes, MALLOC_CAP_SPIRAM);
        if (!s_mute_icon_buf) {
            s_mute_icon_buf = heap_caps_malloc(mute_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            ESP_LOGW(TAG, "mute icon buffer: PSRAM failed (%u B) -> internal fallback",
                     (unsigned)mute_bytes);
        }
    }
    if (!s_mute_icon_buf) {
        ESP_LOGE(TAG, "mute icon buffer: no memory, mute button drawn without icon");
    } else {
        s_mute_cv = lv_canvas_create(s_mute_btn);
        lv_canvas_set_buffer(s_mute_cv, s_mute_icon_buf, CC_ICON_SZ, CC_ICON_SZ,
                             LV_IMG_CF_TRUE_COLOR_ALPHA);
        lv_obj_set_style_bg_opa(s_mute_cv, LV_OPA_TRANSP, 0);
        cc_icon_draw(s_mute_cv, s_muted ? CC_ICON_MUTE : CC_ICON_VOL);
        lv_obj_center(s_mute_cv);
        /* 与 make_round_btn 同源的三步：pivot 锁画布中心 + 开抗锯齿 + zoom 208（≈81%）。
         * 按钮直径不变、图标小一点更透气，视觉上与一级页 / 设置页的圆键完全一致。 */
        lv_img_set_pivot(s_mute_cv, CC_ICON_SZ / 2, CC_ICON_SZ / 2);
        lv_img_set_antialias(s_mute_cv, true);
        lv_img_set_zoom(s_mute_cv, 208);
        /* 关掉画布的可点击，否则点击被画布吃掉、键本体收不到（同 make_round_btn 的注释）。 */
        lv_obj_clear_flag(s_mute_cv, LV_OBJ_FLAG_CLICKABLE);
    }

    sdgoods_tap_bind(s_mute_btn, &s_mute_ctx, tap_mute, NULL);
}

/* 「滑块值真的变了」的**唯一提交口**：标签 + 日志 + s_apply + 静音联动 + 防抖落盘。
 *
 * 🔴🔴 2026-10-22 抽出来的原因（不抽就会静默失效）：LVGL 的
 *   `lv_slider_set_value()` 只走到 `lv_bar_set_value()`，而 **lv_bar.c 里根本没有
 *   VALUE_CHANGED**（本仓 `lv_bar.c` grep 结果为 0 条；派发它的是**拖动路径**
 *   `lv_slider.c:248/324`）。⇒ 任何**程序化**改值都不会触发 `slider_event_cb`。
 *   全屏手势层调值走的正是 `lv_slider_set_value()`，于是出现了最难查的一种假象：
 *     · 屏上滑块动、`drag end -> N%` 照打（都读 `lv_slider_get_value`，真值）；
 *     · 但背光/音量**一点没变**，重开页面还是旧值（live 读数不变）；
 *     · 串口里 `value -> N%` **一行都没有** —— 这就是判别这条 bug 的指纹。
 *   ⇒ 手势层改完值必须**自己提交一次**，不能指望事件链。
 *   （`vol_apply()` 早就吃过同一个坑，所以它也是自己补标签+落盘的，见它的注释。） */
static void slider_commit(int v)
{
    if (s_val_label) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%d%%", v);
        lv_label_set_text(s_val_label, buf);
    }
    /* 日志：既便于串口离线核验「拖动真的改到了滑块」，也是「拖动被返回手势抢走」
     * 这类问题的判定依据（拖动却没这行 ⇒ 手势根本没到滑块手里）。 */
    ESP_LOGI(TAG, "slider[%s] value -> %d%%", s_slider_title, v);
    if (s_apply) {
        s_apply(v);
    }
    /* 音量页：让静音图标与「上次非零音量」跟着**手动**调节走 ——
     * 拖到 0 就是事实上的静音（图标切成带斜杠），从 0 拖上去则自动解除静音态。
     * 这样「点静音键」和「直接拖到 0」两条路在 UI 上表现一致，不会有"图标说着有声、
     * 实际音量是 0"这种自相矛盾的中间态。
     * ⚠️ 更新 s_vol_pre_mute 只认**非零**值：拖到 0 时不该把"之前的值"抹成 0，
     *    否则静音键就再也恢复不出声音了。 */
    if (s_slider_mute) {
        if (v > 0) {
            s_vol_pre_mute = v;
        }
        mute_sync_icon(sdgoods_audio_get_volume() == 0);
    }
    save_timer_arm();   /* 防抖落盘 */
}

static void slider_event_cb(lv_event_t *e)
{
    slider_commit(lv_slider_get_value(lv_event_get_target(e)));
}

static void slider_back(void)
{
    if (s_slider) {
        lv_obj_del(s_slider);   /* 静音键是它的子对象，随它一起销毁 */
        s_slider = NULL;
    }
    /* 🔴 四个句柄必须跟着置空：它们是**文件级 static**，会活过这一页。
     *    不置空的话，下次进亮度页时 slider_event_cb 里的 `if (s_slider_mute)` 仍为真、
     *    mute_sync_icon() 还会去重画一个**已释放**的画布 ⇒ 野指针。 */
    s_slider_sl   = NULL;
    s_mute_btn    = NULL;
    s_mute_cv     = NULL;
    s_slider_mute = false;
    s_auto_sw     = NULL;   /* 开关是 s_slider 的子对象，随它一起销毁 */
}

/* ============ 音量 / 亮度页：全屏横滑调值（2026-10-22 从 Boogoo 移植）================
 *
 * 用户口径：「控制中心的音量和亮度页面也改为全屏左右滑动，不要和返回冲突」。
 *
 * 【为什么需要一个裁决层】这一页原来同时住着三套"抢同一次按下"的东西：
 *   · 左缘返回（x≤24 起手、向右、横为主、松手 >64px）→ 回一级控制中心
 *   · 底部上滑（y≥232 起手、向上、竖为主、松手 >50px）→ 直接回主页
 *   · LVGL 滑块本体（240×24 居中）→ 自己拖
 *   "整屏随便哪儿横滑都能调值"与它们天然冲突 ⇒ 必须合成**一个决策点**：
 *   一层 360×360 的透明手势层，按下后等第一次有效移动（≥SL_G_LOCK_PX）**锁死模式**，
 *   之后整段手势只认这个模式、不再改判。
 *
 * 🔴 三条不能动的老口径（改这里时逐条对照，值必须与 sdgoods_swipe_page.c 同源）：
 *   ① 左缘返回：起点 x≤24、向右、横为主、松手 >64 —— 与 sdgoods_swipe_back 同值；
 *   ② 底部上滑：起点 y≥232、向上、竖为主、松手 >50 —— 与 sdgoods_swipe_up 同值；
 *   ③ 底部小横条仍在 HINT_CY_CC、仍不可点（make_bottom_hint 没动）。
 *   ⇒ 两条"离开本页"的手势行为与改造前完全一样，只是**现在也允许在别处横滑调值**。
 *
 * ⚠️ 为什么必须"锁模式"而不是每帧重判：三条判据看的都是**松手时的总位移**。
 *    每帧重判会让一次"先横后竖"的抖动先把值改了、再触发返回 ⇒ 既误触又白改设置。
 * ⚠️ 手势层压在**所有兄弟之上**（见 open_slider 里的建序），所以：
 *    · 滑块本身改成"只显示"（clear CLICKABLE），值只有手势层一个写入者
 *      —— 否则松手时 LVGL 和我们各写一次，轻则跳值、重则拖动途中被拉回；
 *    · 静音键的**点按**也由本层代判：它虽然在层上面看得见，但真正收到按下的是本层，
 *      而它那块（y≈229..297）正好压在"底部上滑起手带"里 —— 不由本层代判就会出现
 *      "从静音键上往上滑，有时灵有时不灵"。 */
typedef enum {
    SL_G_NONE = 0,   /* 尚未锁定 */
    SL_G_IGNORE,     /* 锁定为"本次手势不归任何功能"（竖直向下 / 斜向抖动） */
    SL_G_ADJUST,     /* 横向调值 —— 唯一会实时改值的一支 */
    SL_G_BACK,       /* 左缘右滑 → 回一级控制中心 */
    SL_G_UP,         /* 底部上滑 → 回主页 */
} sl_gmode_t;

#define SL_G_LOCK_PX    10   /* 首次有效移动（px）：小于它 = 手指抖 / 点按 */
#define SL_G_BACK_EDGE  24   /* 左缘起手上限（= SP_BACK_EDGE） */
#define SL_G_BACK_MIN   64   /* 返回所需横向位移（= SP_BACK_MIN） */
#define SL_G_UP_MIN     50   /* 上滑所需纵向位移（= SP_UP_MIN） */
#define SL_G_UP_Y0     232   /* 上滑起手下限（= SP_UP_Y0） */

/* 360px 满量程（与 Boogoo 同口径）：1px = 100/360 %。
 * 🔴 先乘后除：`(dx / 360) * 100` 在 |dx|<360 时恒为 0。 */
#define SL_G_SPAN       360

static sl_gmode_t  s_sl_mode   = SL_G_NONE;
static lv_coord_t  s_sl_x0     = 0;
static lv_coord_t  s_sl_y0     = 0;
static int         s_sl_v0     = 0;      /* 锁定那一刻的值（调值的基准） */
static bool        s_sl_mute_hit = false;
static bool        s_sl_auto_hit = false;   /* 自动亮度开关命中（亮度页，同静音键代判） */
static lv_obj_t   *s_sl_gest   = NULL;
/* s_auto_sw / AUTO_SW_* / sl_auto_rect_hit 声明在 settings_restore 之前（见上方）。 */

/* 命中区做得宽一点（手指噪声 ±10~35px，见 SW_HIT_PAD 的标定）：72×44。 */
static bool sl_auto_rect_hit(lv_point_t p)
{
    const int hx = AUTO_SW_W / 2 + 14;
    const int hy = AUTO_SW_H / 2 + 8;
    return (p.x >= 180 - hx && p.x <= 180 + hx &&
            p.y >= AUTO_SW_CY - hy && p.y <= AUTO_SW_CY + hy);
}

static const char *sl_gmode_name(sl_gmode_t m)
{
    switch (m) {
    case SL_G_ADJUST: return "adjust";
    case SL_G_BACK:   return "back";
    case SL_G_UP:     return "up";
    case SL_G_IGNORE: return "ignore";
    default:          return "none";
    }
}

/* 静音键的命中矩形：圆键 68×68，键心 (180, MUTE_BTN_CY)。外扩 8px。 */
static bool sl_mute_rect_hit(lv_point_t p)
{
    const int h = MUTE_BTN_D / 2 + 8;
    return (p.x >= 180 - h && p.x <= 180 + h &&
            p.y >= MUTE_BTN_CY - h && p.y <= MUTE_BTN_CY + h);
}

/* 写值。**只在这里写**，且走 `lv_slider_set_value()` 让滑块自己跟手，
 * 再**显式** `slider_commit()` 提交一次 —— 🔴 这一步不能省：程序化改值不派发
 * VALUE_CHANGED（见 slider_commit 上方那段），少了它，屏上滑块会动、音量/亮度却纹丝不动。 */
static void sl_g_apply(int v)
{
    if (!s_slider_sl) {
        return;
    }
    if (v < s_sl_min) {
        v = s_sl_min;
    } else if (v > 100) {
        v = 100;
    }
    if (v == (int)lv_slider_get_value(s_slider_sl)) {
        return;   /* 值没变就什么都不做：别每帧重画标签 / 重设背光 */
    }
    lv_slider_set_value(s_slider_sl, v, LV_ANIM_OFF);
    slider_commit(v);
}

static void sl_g_pressed(lv_event_t *e)
{
    (void)e;
    s_sl_mode     = SL_G_NONE;
    s_sl_v0       = 0;
    s_sl_mute_hit = false;
    s_sl_auto_hit = false;

    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) {
        return;
    }
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    s_sl_x0 = p.x;
    s_sl_y0 = p.y;
    s_sl_v0 = s_slider_sl ? (int)lv_slider_get_value(s_slider_sl) : 0;

    /* 静音键的按下态：本层盖在它上面 ⇒ 它自己收不到 PRESSED，这里代它亮一下
     * （只是改状态位，68×68 的重绘，松手/滑走就撤）。 */
    if (s_slider_mute && s_mute_btn && sl_mute_rect_hit(p)) {
        s_sl_mute_hit = true;
        lv_obj_add_state(s_mute_btn, LV_STATE_PRESSED);
    }
    /* 自动亮度开关（亮度页）：本层代判，不碰 CHECKED（那是开关的开/关状态）。 */
    if (s_auto_sw && sl_auto_rect_hit(p)) {
        s_sl_auto_hit = true;
    }
}

static void sl_g_pressing(lv_event_t *e)
{
    (void)e;
    if (s_sl_mode == SL_G_IGNORE || s_sl_mode == SL_G_BACK || s_sl_mode == SL_G_UP) {
        return;   /* 已锁定为"离开本页"或"不做" ⇒ 这一段不再改值 */
    }
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) {
        return;
    }
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    const int dx = (int)p.x - (int)s_sl_x0;
    const int dy = (int)p.y - (int)s_sl_y0;
    const int adx = dx < 0 ? -dx : dx;
    const int ady = dy < 0 ? -dy : dy;

    if (s_sl_mode == SL_G_NONE) {
        if (adx < SL_G_LOCK_PX && ady < SL_G_LOCK_PX) {
            return;   /* 还在抖动区里：什么都别定 */
        }
        /* 有移动 ⇒ 先撤掉静音键的按下态（那是"点按"的反馈，不是拖动的） */
        if (s_sl_mute_hit && s_mute_btn) {
            lv_obj_clear_state(s_mute_btn, LV_STATE_PRESSED);
            s_sl_mute_hit = false;
        }
        if (s_sl_auto_hit) {
            s_sl_auto_hit = false;   /* 移动了就不是"点开关" */
        }
        if (s_sl_x0 <= SL_G_BACK_EDGE && dx > 0 && adx > ady) {
            s_sl_mode = SL_G_BACK;            /* ① 左缘右滑（与 swipe_page 同判据） */
        } else if (s_sl_y0 >= SL_G_UP_Y0 && dy < 0 && ady > adx) {
            s_sl_mode = SL_G_UP;              /* ② 底部上滑 */
        } else if (adx > ady) {
            /* ③ 横向调值：基准点改到"锁定这一刻" —— 否则那 10px 门槛会被算进去
             *    （≈3% 的跳变，手感上就是"一碰就跳一下"）。 */
            s_sl_mode = SL_G_ADJUST;
            s_sl_x0 = p.x;
            s_sl_y0 = p.y;
            s_sl_v0 = s_slider_sl ? (int)lv_slider_get_value(s_slider_sl) : 0;
        } else {
            s_sl_mode = SL_G_IGNORE;          /* ④ 竖直向下 / 斜向：不管 */
        }
        ESP_LOGI(TAG, "slider[%s] gesture lock -> %s (start=%d,%d dx=%d dy=%d v0=%d)",
                 s_slider_title, sl_gmode_name(s_sl_mode),
                 (int)s_sl_x0, (int)s_sl_y0, dx, dy, s_sl_v0);
        return;
    }
    /* SL_G_ADJUST：实时跟手，360px 走完满量程 */
    sl_g_apply(s_sl_v0 + (dx * 100) / SL_G_SPAN);
}

/* 🔴 两个出口都必须 async：slider_back() 会 `lv_obj_del(s_slider)`，
 *    在 RELEASED 回调里删自己的父对象 = 事件派发途中销毁对象树。 */
static void sl_g_back_async(void *unused)
{
    (void)unused;
    slider_back();
}

static void sl_g_home_async(void *unused)
{
    (void)unused;
    sdgoods_cc_close_anim();
}

static void sl_g_released(lv_event_t *e)
{
    (void)e;
    const sl_gmode_t m = s_sl_mode;
    s_sl_mode = SL_G_NONE;

    lv_point_t p;
    lv_indev_t *indev = lv_indev_get_act();
    if (indev) {
        lv_indev_get_point(indev, &p);
    } else {
        p.x = s_sl_x0;
        p.y = s_sl_y0;
    }
    const int dx = (int)p.x - (int)s_sl_x0;
    const int dy = (int)p.y - (int)s_sl_y0;

    if (s_sl_mute_hit) {
        /* 手指没动过就被松开 ⇒ 这是一次静音键点按 */
        s_sl_mute_hit = false;
        if (s_mute_btn) {
            lv_obj_clear_state(s_mute_btn, LV_STATE_PRESSED);
        }
        ESP_LOGI(TAG, "slider[%s] mute btn tap (by gesture layer)", s_slider_title);
        tap_mute(NULL);
        return;
    }

    if (s_sl_auto_hit) {
        /* 手指没动过就松开 ⇒ 自动亮度开关点按 */
        s_sl_auto_hit = false;
        ESP_LOGI(TAG, "slider[%s] auto-bri switch tap (by gesture layer)", s_slider_title);
        tap_auto_bri(NULL);
        return;
    }

    switch (m) {
    case SL_G_ADJUST:
        /* 值已实时写过（sl_g_apply）；这里只报终值，**不再 commit 一次**
         * （音量/亮度都是"最后一帧即最终值"，重复 commit 只多一次落盘防抖重置）。 */
        ESP_LOGI(TAG, "slider[%s] drag end -> %d%% (dx=%d, %d px = full range)",
                 s_slider_title, s_slider_sl ? (int)lv_slider_get_value(s_slider_sl) : -1,
                 dx, SL_G_SPAN);
        break;
    case SL_G_BACK:
        if (dx >= SL_G_BACK_MIN) {
            ESP_LOGI(TAG, "slider[%s] edge swipe -> CC (dx=%d)", s_slider_title, dx);
            lv_async_call(sl_g_back_async, NULL);
        } else {
            ESP_LOGI(TAG, "slider[%s] edge swipe ignored (dx=%d < %d)",
                     s_slider_title, dx, SL_G_BACK_MIN);
        }
        break;
    case SL_G_UP:
        if (dy <= -SL_G_UP_MIN) {
            ESP_LOGI(TAG, "slider[%s] swipe up -> home (dy=%d)", s_slider_title, dy);
            lv_async_call(sl_g_home_async, NULL);
        } else {
            ESP_LOGI(TAG, "slider[%s] swipe up ignored (dy=%d > -%d)",
                     s_slider_title, dy, SL_G_UP_MIN);
        }
        break;
    default:
        break;
    }
}

static void sl_g_lost(lv_event_t *e)
{
    (void)e;
    s_sl_mode     = SL_G_NONE;
    s_sl_mute_hit = false;
    s_sl_auto_hit = false;
    if (s_mute_btn) {
        lv_obj_clear_state(s_mute_btn, LV_STATE_PRESSED);
    }
}

/* 建全屏手势层。🔴 必须在**所有兄弟之后**建（= 在最上层），并且在
 * `sdgoods_tap_normalize(s_slider)` 之前 —— 它会给缺 PRESS_LOCK 的对象补上。 */
static void make_slider_gesture(lv_obj_t *parent)
{
    lv_obj_t *g = lv_obj_create(parent);
    lv_obj_remove_style_all(g);
    lv_obj_set_size(g, 360, 360);
    lv_obj_set_pos(g, 0, 0);
    lv_obj_clear_flag(g, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g, LV_OBJ_FLAG_CLICKABLE);
    /* 手指滑出本层也要收回 RELEASED（同两条平台手势层） */
    lv_obj_add_flag(g, LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_add_event_cb(g, sl_g_pressed,  LV_EVENT_PRESSED,     NULL);
    lv_obj_add_event_cb(g, sl_g_pressing, LV_EVENT_PRESSING,    NULL);
    lv_obj_add_event_cb(g, sl_g_released, LV_EVENT_RELEASED,    NULL);
    lv_obj_add_event_cb(g, sl_g_lost,     LV_EVENT_PRESS_LOST,  NULL);
    s_sl_gest = g;
}

/* min = 滑块可拖到的**最小值**（含）：音量传 0（静音是有效值），亮度传 CC_BRI_MIN（1，
 * 见 CC_BRI_MIN 的说明 —— 拖到 0 会存成「用户偏好 0」⇒ 下次开机黑屏且屏上无法自救）。
 * with_mute = 本页是否要在滑块下方加那枚静音键（**只有音量页传 true**）。 */
static void open_slider(const char *title, int min, int init, void (*apply)(int), bool with_mute)
{
    slider_back();          /* 顺带把上一页的句柄（含静音键那几个）全部清干净 */
    s_apply = apply;
    s_slider_title = title ? title : "?";
    s_slider_mute = with_mute;
    /* 打开时的**实时值**（亮度页传的是 sdgoods_lcd_get_backlight()）。
     * 为什么要打这一行：`slider[...] value -> N%` 只在**拖动时**触发，所以「当前实际亮度
     * 是多少」在串口上是取不到的 —— 而「从 app 返回启动器后亮度变成 80」这类问题，
     * 唯一的机器可读判据就是它。没有它就只能靠肉眼看截图。 */
    /* 亮度页打上下限：真机排查「拖到最左端会不会黑屏」时，日志里必须能看出
     * 这页的滑块是从 1 起的（init 还可能因为息屏/开机动画是 0，别把它当下限的证据）。
     * mute= 是 2026-10-02 加静音键时补的：串口上要能一眼判出「这一页有没有静音键」。 */
    ESP_LOGI(TAG, "slider page '%s' opened, init=%d%% (live), range=%d..100, mute=%d",
             s_slider_title, init, min, with_mute ? 1 : 0);

    lv_obj_t *scr = lv_scr_act();
    s_slider = lv_obj_create(scr);
    lv_obj_set_size(s_slider, 360, 360);
    lv_obj_set_pos(s_slider, 0, 0);
    lv_obj_set_style_bg_color(s_slider, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_slider, LV_OPA_COVER, 0);   /* 不透明：独立二级页 */
    lv_obj_set_style_border_width(s_slider, 0, 0);
    lv_obj_set_style_pad_all(s_slider, 0, 0);
    lv_obj_clear_flag(s_slider, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(s_slider);

    lv_obj_t *t = lv_label_create(s_slider);
    lv_label_set_text(t, title);
    lv_obj_set_style_text_font(t, &si_yuan_black_icon_16, 0);
    lv_obj_set_style_text_color(t, lv_color_white(), 0);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 40);   /* 与首页标题同高 */

    s_val_label = lv_label_create(s_slider);
    char buf[16];
    snprintf(buf, sizeof(buf), "%d%%", init);
    lv_label_set_text(s_val_label, buf);
    lv_obj_set_style_text_font(s_val_label, &si_yuan_black_icon_16, 0);
    lv_obj_set_style_text_color(s_val_label, lv_color_white(), 0);
    lv_obj_align(s_val_label, LV_ALIGN_TOP_MID, 0, 72);   /* 维持与标题的间距 */

    /* 横向滑块（left→right）：min 在左、100 在右。
     * ⚠️ 必须按 min 设区间，不能设 0 再靠 apply 侧钳位 —— 滑块自己会显示到 0 位置，
     *    用户拖过去那一下就是「存 0」；区间从 1 起，最左端本身就是 1。 */
    if (min < 0) {
        min = 0;
    } else if (min > 100) {
        min = 100;
    }
    lv_obj_t *sl = lv_slider_create(s_slider);
    lv_obj_set_size(sl, 240, 24);
    lv_obj_align(sl, LV_ALIGN_CENTER, 0, 0);
    lv_slider_set_range(sl, min, 100);
    lv_slider_set_value(sl, init < min ? min : init, LV_ANIM_OFF);
    lv_obj_add_event_cb(sl, slider_event_cb, LV_EVENT_VALUE_CHANGED, NULL);
    s_slider_sl = sl;   /* 留句柄：音量页的静音键要反写它（见 vol_apply） */
    /* ★ 2026-10-22：手势层调值要用同一个下限（亮度 1：拖到 0 会存成"用户偏好 0"
     * ⇒ 下次开机黑屏）。**唯一写入点**就在这里。 */
    s_sl_min = min;

    /* 滑块配色 = **平台主题色**（2026-10-02 用户口径：「亮度和声音的滑块颜色要改为主题色」）。
     * 两个滑块页（音量 / 亮度）共用这一处创建代码 ⇒ 改一处两页同时生效。
     *
     * 默认主题给 slider 挂的是三**段**样式（components/lvgl/.../lv_theme_default.c:851-863）：
     *   · LV_PART_MAIN      （轨道 / 底槽）  ← styles->bg_color_primary_muted（bg 主题色、opa 20%）
     *   · LV_PART_INDICATOR （已选填充）    ← styles->bg_color_primary      （bg 主题色、opa 100%）
     *   · LV_PART_KNOB      （旋钮）        ← styles->knob                  （bg 主题色、opa 100%）
     * 主题样式挂在 obj 的 **theme style** 上，优先级低于 local style ⇒ 我们的 set_style 覆盖得住；
     * 但**三段必须都显式覆盖**，漏一段就留一块 LVGL 默认蓝（0x2196F3）在屏上。
     * 轨道 opa 保持 20%（与默认同一视觉重量，只换色调）—— 拉满会比原来抢眼，不取。 */
    lv_obj_set_style_bg_color(sl, lv_color_hex(CC_COLOR_THEME), LV_PART_MAIN);
    lv_obj_set_style_bg_opa  (sl, LV_OPA_20,                    LV_PART_MAIN);
    lv_obj_set_style_bg_color(sl, lv_color_hex(CC_COLOR_THEME), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sl, lv_color_hex(CC_COLOR_THEME), LV_PART_KNOB);

    /* ★ 2026-10-22：滑块**只显示**。拖动归全屏手势层（见本节开头的仲裁说明）：
     *   - 让 LVGL 自己拖，值就会被两个写入者各改一次（它自己 + 手势层），
     *     轻则数值跳、重则拖动途中被手势层"拉回"；
     *   - 关掉 CLICKABLE 也顺手消掉了"点在滑块上会跳到那个位置"的旧行为 ——
     *     那正是用户抱怨过的「一碰就跳」，现在只有拖动才改值。
     * ⚠️ `lv_slider_set_value()` 仍然可用（vol_apply / sl_g_apply 都靠它）。 */
    lv_obj_clear_flag(sl, LV_OBJ_FLAG_CLICKABLE);

    /* 🔴 建序：① 滑块（只显示）→ ② 全屏手势层 → ③ 静音键 → ④ 底部横条，
     *   最后再 `lv_obj_move_foreground(s_sl_gest)` 把手势层顶回最上层
     *   （见 make_bottom_hint 之后那一段：静音键建成后**必须**顶回来，否则它抢走按下）。
     *   静音键必须在手势层之后**创建**（这样它才画得出来），但命中权归手势层 ⇒
     *   键的命中/按下态/动作都在手势层里代判（sl_g_pressed/released），
     *   否则键那一块（y≈229..297）会吃掉"底部上滑"的起手，症状是"有时灵有时不灵"。 */
    make_slider_gesture(s_slider);

    /* 音量页独有的「静音」键：滑块正下方一枚圆形图标键。⚠️ 位置必须在
     * sdgoods_swipe_up_bind() 之前（见 make_mute_btn 的注释：捕获带会 move_background）。 */
    if (with_mute) {
        make_mute_btn(s_slider);
    } else {
        /* 亮度页（无静音键）：滑块下方放自动亮度开关。 */
        make_auto_bri_switch(s_slider);
    }

    /* 底部小横条：提示「从底部往上滑返回主页」 */
    make_bottom_hint(s_slider, HINT_CY_CC);

    /* 🔴🔴 建成之后再把手势层**顶回最上层**（2026-10-22，别删）。
     *    LVGL 的子对象命中是**逆序**的（后建者先命中）⇒ 静音键虽然"看得见"，
     *    但只要它建在手势层之后，它就会**抢走**自己那块 68×68 的按下：
     *      · 从静音键上往上滑 ⇒ 键收到 PRESSED/PRESSING 并 PRESS_LOCK 住，
     *        上滑永远到不了手势层（用户报的「有时灵有时不灵」就是这个）；
     *      · 键的 tap 也变成两套实现（它自己的 bind + 本层代判），迟早漂开。
     *    ⇒ 手势层必须盖在**所有**兄弟之上；静音键的点按由 sl_g_pressed/released
     *      用 sl_mute_rect_hit() 代判（s_mute_btn 的 sdgoods_tap_bind 保留着但不会再被触发）。
     *    判据：`slider[..] gesture layer ... click=1` 且从静音键上上滑能打出
     *      `slider[..] swipe up -> home (dy=..)`；在键上原地松手打
     *      `slider[..] mute btn tap (by gesture layer)`。 */
    lv_obj_move_foreground(s_sl_gest);

    /* 🔴 2026-10-22：原来这里挂的是 `sdgoods_swipe_page_bind(s_slider, …)`（只认"左缘返回 /
     *    底部上滑"，别处的横滑什么都不做）。现在由上面的全屏手势层统一仲裁（多出"整屏横滑
     *    调值"），两者不能同时存在 —— 两个层重叠时谁在上谁吃掉对方。
     *    判据（串口）：`slider[..] gesture layer x0..359 y0..359 click=1 slider_click=0`。 */

    /* 全局手势策略：页面与滑块都锁定按下所有权 ⇒ 在滑块旁边按下拖动不会让滑块
     * 突然「跳值」，在页面上起手拖动也不会被别人接管（见 sdgoods_tap.h）。
     * ⚠️ 必须在手势层建好之后调：它遍历的是调用那一刻已有的对象树。 */
    sdgoods_tap_normalize(s_slider);

    /* 一次性自证：手势层真的建了、铺满整屏、滑块确实不吃触摸。 */
    {
        lv_obj_update_layout(s_slider);
        lv_area_t a;
        lv_obj_get_coords(s_sl_gest, &a);
        ESP_LOGI(TAG, "slider[%s] gesture layer x%d..%d y%d..%d click=%d slider_click=%d min=%d",
                 s_slider_title, (int)a.x1, (int)a.x2, (int)a.y1, (int)a.y2,
                 (int)lv_obj_has_flag(s_sl_gest, LV_OBJ_FLAG_CLICKABLE),
                 (int)lv_obj_has_flag(sl, LV_OBJ_FLAG_CLICKABLE), s_sl_min);
    }
}

/* ---- 一级控制中心 --------------------------------------------------------- */

static void apply_backlight(int v)
{
    /* 下限用 CC_BRI_MIN（1）而不是 0：滑块区间已经是 1..100，这里再钳一次是防
     * **旁路路径**绕过滑块（调试入口、将来有人放开滑块区间）把 0 设进来 —— 0 会被
     * 存成「用户偏好」，下次开机 restore 就是黑屏。上限 100 保持不变。 */
    if (v < CC_BRI_MIN) {
        v = CC_BRI_MIN;
    } else if (v > 100) {
        v = 100;
    }
    /* 用户显式调节 ⇒ 更新「意图值」（落盘以它为准），再驱动 PWM。
     * 顺序无所谓，但先更新意图值是刻意的：即使 ledc 调用失败，NVS 里记的仍是
     * 用户想要的值，而不是一个中间态。 */
    s_bri_user = (uint8_t)v;
    sdgoods_lcd_set_backlight((uint8_t)v);
}

/* 三个按钮的点击实际工作（打开整屏二级浮层 / 关机）都较重：会创建整屏对象树并绑定手势
 * 事件回调。若直接在当前 LVGL 输入事件回调里同步执行，相当于在 indev 的事件分发过程中
 * 改动对象树与事件链表，极易使 LVGL 内部 indev 状态错乱 → 崩溃/死机。
 * 本项目 swipe 手势已统一用 lv_async_call 规避同一坑；此处三个点击处理同样延后到
 * 下一个 lv_timer_handler 节拍执行（此时当前输入手势已完全结束、indev 状态干净）。
 *
 * ⚠️ 这里用 lv_async_call 是**对的**，别"顺手统一"成 sdgoods_lvgl_post。两者解决的是
 * 两个不同问题，判据只有一条 —— **调用方是不是 LVGL 线程**：
 *   · 调用方 = LVGL 线程（本处三个点击处理、swipe_up/back 的 RELEASED 回调）：
 *       lv_async_call 只是把执行挪到下一拍，全程单线程 ⇒ 不碰并发问题，代价最小。
 *   · 调用方 ≠ LVGL 线程（console RX 任务、Wi-Fi/BLE 事件任务、esp_timer 回调）：
 *       必须 sdgoods_lvgl_post()。此时 lv_async_call 内部会与 LVGL 线程并发改同一条
 *       无锁定时器链表 ⇒ 链表指向已释放内存 ⇒ InstructionFetchError（真机已复现）。
 *   详见 components/sdgoods_board/include/sdgoods_lvgl.h。 */
static void open_vol_async(void *p)
{
    (void)p;
    /* 音量页 = 带静音键的那一页（with_mute = true，2026-10-02）。 */
    open_slider(SDG_T("声音", "Volume"), 0, sdgoods_audio_get_volume(), sdgoods_audio_set_volume, true);
}

static void open_bri_async(void *p)
{
    (void)p;
    open_slider(SDG_T("亮度", "Brightness"), CC_BRI_MIN, sdgoods_lcd_get_backlight(), apply_backlight, false);
}

static void pwr_off_async(void *p)
{
    (void)p;
    /* 先静音：避免「正在播放的 BGM / 音效」在断电瞬间被硬切产生「啪」的杂声。
     * sdgoods_audio_bgm_stop 会先淡出 BGM 再把功放(PA)/喇叭(spk)使能拉低，
     * 确保后续 sdgoods_power_off() 切断电池锁存前声音已彻底安静（根因修复）。 */
    sdgoods_audio_bgm_stop();
    cc_settings_save();      /* 关机即断电：先把音量/亮度落盘 */

    /* 宿主固件（单应用 / 启动器）关机：sdgoods_power_off() 内部已绘制 "Power Off"
     * 覆盖层（背光拉亮 + 立即刷新 + 延时 800ms）再压暗背光、切断电池锁存；
     * 此处不再重复绘制，否则会与内部那次叠成两次显示（用户反馈：出现 2 次 Power Off）。 */
    sdgoods_power_off();                      /* 显示 "Power Off" → 压暗背光 → 延时 → 切断电池锁存（深度睡眠） */
}

/* 真正断电（静音 → 音量/亮度落盘 → sdgoods_power_off()）。
 * 🔴 与上面的「关机键」**共用同一条实现**（2026-10-13）：用户口径把"长按电源键"与
 *    "点关机键"合并成同一条出口（都是「回主页 + 二次确认 → 真断电」）⇒ 前置动作必须
 *    一模一样，否则从长按那条走过来的关机会**丢掉"先静音"**（那正是 2026-09-30 修掉的
 *    爆音根因）。
 * ⚠️ 任意任务可调（内部走 lv_async_call）—— 免得在输入事件回调里做 800ms 的阻塞动作。 */
void sdgoods_cc_power_off_now(void)
{
    lv_async_call(pwr_off_async, NULL);
}

/* 「关机键」的**宿主接管**钩子（声明见 sdgoods_cc.h；启动器在 main/launcher_main.c 里
 * 用强符号覆盖它）。
 *
 * 🔴 2026-11-29 用户口径（全勾选控制中心 = 谷仓牧场完整形态）：
 *    「点击 power 和短按电源键，都要跳到主页弹窗显示是否要关机，是才关机；
 *     如果是多应用模式，就询问是否跳到启动器，是跳到启动器页面」。
 *    ⇒ 弱默认不再「一按就断电」，而是本组件自包含地弹出确认框（见文件末尾的
 *      `sdgoods_cc_power_confirm()`）；这样单应用 / 派生宿主（不提供强符号）也统一获得
 *      「回主页 + 二次确认」行为，与启动器 / 牧场口径一致。
 *    · 单应用模式 → 「是否关机」→ 确认才 `sdgoods_cc_power_off_now()`；
 *    · 多应用模式 → 「是否跳到启动器」→ 确认才 `sdgoods_multi_app_exit_to_launcher()`。
 *    ⚠️ 启动器若提供强符号仍优先（它的弹窗有锁屏/极简态等自己的一套）；本弱默认只服务
 *       没有宿主的派生/单应用工程。 */
__attribute__((weak)) bool sdgoods_cc_power_request(void)
{
    sdgoods_cc_power_confirm();
    return true;   /* 已接管：本次点击不再直接断电，交确认框决定 */
}

/* 串口 `{cctap!` 的无人手入口：**合成点按一级页那枚「关机键」**（2026-10-13 晚 加）。
 *
 * 为什么必须有：用户口径「…或是**控制中心点击关机按钮**跳到主页弹窗 2 次确认关机」
 *   这条链要经过 `on_pwr_click` → `sdgoods_cc_power_request()`（宿主强符号）→ 宿主的弹窗，
 *   而"点这颗键"**没有别的无人手办法**：串口只能合成"整屏某点"，
 *   而"这颗键的中心在哪"只有 LVGL 自己知道（几何改过一次、且 Exit/Power 二选一）。
 *   本工程对这种"必须先造出来的那一态"一贯给一个直达入口（同 `sdgoods_cc_debug_resettap`）。
 *
 * 🔴 坐标从**实时对象**推（`lv_obj_get_coords`），不写死 (276,169)：
 *    · 句柄只在"这枚键真的是 Power"时才非空（Exit 态 / 小鸟上下文 / 页没开 ⇒ NULL）；
 *    · 打空在这套合成手势里**没有回执**（症状"按了没反应"，最难查）⇒ 宁可打 WARN 拒绝。
 * ⚠️ 任意任务可调用（读坐标要先投递到 LVGL 线程 —— console 任务栈只有 4 KB）。 */
static void cc_pwrtap_async(void *p)
{
    (void)p;
    if (!s_btn_l1_pwr || !lv_obj_is_valid(s_btn_l1_pwr)) {
        ESP_LOGW(TAG, "cctap: no Power key on the CC level-1 page "
                      "(open CC with '{cc' first; Exit mode / bird ctx has none)");
        return;
    }
    lv_area_t a;
    lv_obj_get_coords(s_btn_l1_pwr, &a);
    const int x = (a.x1 + a.x2) / 2;
    const int y = (a.y1 + a.y2) / 2;
    ESP_LOGI(TAG, "cctap: synth tap on the Power key center (%d,%d) [live coords]", x, y);
    sdgoods_tap_synth(x, y, 0, 0, 4);
}

void sdgoods_cc_debug_pwrtap(void)
{
    lv_async_call(cc_pwrtap_async, NULL);
}

/* 点按守卫的适配器：守卫回调签名是 void(*)(void*)，这里转调原本的处理函数。
 * 原处理函数不使用事件参数，传 NULL 安全。
 * ⚠️ 这些处理函数在本文件里定义得较靠后（分别靠近各自的页面实现），必须先前向声明，
 *    否则适配器调用它们会触发 implicit-function-declaration（-Werror=all 直接编译失败）。 */
static void on_vol_click(lv_event_t *e);
static void on_bri_click(lv_event_t *e);
static void on_pwr_click(lv_event_t *e);
static void on_data_click(lv_event_t *e);
static void on_wifi_click(lv_event_t *e);   /* 设置页第 5 键：网络（见 open_wifi） */

/* 二级页的「开页」函数：文件中部 debug_open_wifi_async / debug_open_kb_async 要用它们，
 * 而定义分别在 open_set（设置二级页）与 open_wifi / open_kb（网络页一节，文件更靠后），
 * 必须提前声明 —— 否则隐式声明把返回类型变成 int，后面再写 static void 会直接报
 * "static declaration follows non-static declaration"。 */
static void open_set(void);
/* 「语言」二级页（P6，2026-10-06）：open_set() 里那枚「Language」图标键要调 tap_lang，
 * 而这一页的实现在 open_set() **之后**（它要用 open_set 做返回目标）⇒ 先声明。 */
static void open_lang(void);
static void tap_lang(void *ud);
static void open_wifi(void);
/* 圆屏虚拟键盘（文件末尾）。三种页面态，2026-09-29 起：
 *   open_kb(false, 预填, NULL) → 网络名页；open_kb(true, ssid, 密码) → 密码页；
 *   open_kb_pair()             → **配对码页**（设备页复用同一套滑选键盘）。
 * ⚠️ 下面那几个 kb_* 辅助函数是「设备页 ⇄ 共享键盘」之间的接口，**必须先声明**：
 *    设备页（本文件更靠前）要用它们，而实现全在键盘那一节（文件末尾）。 */
static void open_kb(bool pw_mode, const char *preset, const char *pw_prefill);
static void open_kb_pair(void);
static void kb_back(void);
static bool kb_is_pair_page(void);
static void kb_clear_input(void);
static void kb_status_set(const char *s);
/* 🔴 v2.0.103：这里原有 `static void kb_tip_close(void);`（前置提示卡的关闭函数）。
 *    提示卡随用户口径整个删除 ⇒ 声明一并删。删除清单见文件末尾那一节墓碑注释。 */
/* 「设备」二级页：open_set 里那枚「Device」图标键要调 tap_device，
 * 而设备页的实现跟在设置页之后 —— 同样先声明。 */
static void open_device(void);
static void tap_device(void *ud);
/* 文字按钮构造函数：定义在网络页那一节（文件靠后），但**设置页**（open_set）加
 * 「Device」键时就要用 ⇒ 必须在这里先声明。 */
static lv_obj_t *make_text_btn(lv_obj_t *parent, int cx, int cy, int w, int h,
                               const char *label, sdgoods_tap_cb_t cb,
                               void *ud, sdgoods_tap_ctx_t *ctx);
/* 「用盘上凭据重连一次」的启动器（定义在网络页任务那一节）：中部
 * debug_open_wifi_reconnect_async 要调它 ⇒ 必须先声明。 */
static void wifi_reconnect_start(void);

/* 网络页的开关 / 弹窗：定义在「网络页」一节（文件靠后），但**调试开页函数**
 * debug_open_wifi_dlg_async 在文件中部就要用 wifi_dlg_open() ⇒ 必须在这里先声明。
 * 🔴 这不是「多写几行冗余」：漏声明的报错是
 *    `error: static declaration of 'wifi_dlg_open' follows non-static declaration`
 *    （隐式声明先把它当 extern int(...)），而真正的原因是**定义位置靠后** ——
 *    别去改类型，把原型提前即可（2026-09-27 编译实证）。 */
static void wifi_status_set_idle(bool scan_done);
static void wifi_status_relayout(void);   /* set_text 之后重跑一次居中，见其定义处说明 */
static void wifi_status_row_show(bool show); /* 顶部状态行显隐（列表空态文案在场时让位） */
static void wifi_list_msg_align(void);       /* 列表空态文案居中 + 自证坐标 */
static void wifi_status_flush(void);
static void wifi_switch_refresh(void);
static void wifi_dlg_close(void);
static void wifi_dlg_open(const char *ssid);

static void tap_vol(void *ud)  { (void)ud; ESP_LOGI(TAG, "tap: Volume");     on_vol_click(NULL); }
static void tap_bri(void *ud)  { (void)ud; ESP_LOGI(TAG, "tap: Brightness"); on_bri_click(NULL); }
static void tap_pwr(void *ud)  { (void)ud; ESP_LOGI(TAG, "tap: Power");      on_pwr_click(NULL); }

/* 「Exit」= 返回启动器。只有「被启动器装进 ota_N 并拉起的 app」才需要它：
 * 那类 app 是独立固件，重启后 bootloader 直接进该槽，不会自动回启动器，
 * 不给出口用户就「出不去」。与 tap_pwr 由第 5 个按钮的构建处二选一。 */
static void exit_to_launcher_async(void *p)
{
    (void)p;
    /* 先静音：从「正在播放声音的 app」跳转回启动器时，硬切会产生杂声（与关机同理）。
     * 多应用模式下这一路直接跳启动器、不打任何文字（用户要求），故只做静音。 */
    sdgoods_audio_bgm_stop();
    cc_settings_save();            /* 重启即断电：先把音量/亮度落盘 */
    /* 重启进启动器，正常路径不返回。
     * ⚠️ 该调用有**模式闸门**（2026-09-19）：只有「被启动器管理的 app」才会真的重启，
     *    否则返回 ESP_ERR_INVALID_STATE 且**不重启**。本按钮只在
     *    sdgoods_device_is_managed_app() 为真时显示（见第 5 个按钮的构建处），所以
     *    理论上到不了失败分支；真到了就留一条日志 —— 此时浮层还在，用户不会「按了黑屏」。 */
    esp_err_t r = sdgoods_return_to_launcher();
    if (r != ESP_OK) {
        ESP_LOGE(TAG, "Exit refused: %s (mode=%s, boot=%s) -- staying in app",
                 esp_err_to_name(r), sdgoods_device_mode_str(), sdgoods_device_boot_partition());
    }
}

static void tap_exit(void *ud)
{
    (void)ud;
    ESP_LOGI(TAG, "tap: Exit -> launcher");
    lv_async_call(exit_to_launcher_async, NULL);
}

static void on_vol_click(lv_event_t *e)
{
    (void)e;
    lv_async_call(open_vol_async, NULL);
}

static void on_bri_click(lv_event_t *e)
{
    (void)e;
    lv_async_call(open_bri_async, NULL);
}

static void on_pwr_click(lv_event_t *e)
{
    (void)e;
    /* 2026-10-13 用户口径：「主页长按电源键或是控制中心点击关机按钮跳到主页弹窗 2 次确认关机」
     * ⇒ 先把这一次点击交给**宿主**（启动器）决定：它会把 CC 收掉、回主页并弹二次确认，
     *   用户点「关机」之后才通过 sdgoods_cc_power_off_now() 真正断电。
     * 🔴 弱默认（本文件里那个 `sdgoods_cc_power_request`）返回 false ⇒ 单应用 / 派生宿主
     *    照旧立即关机，行为不变。
     * ⚠️ 这里**不**顺手 sdgoods_cc_close()：本函数跑在按钮自己的事件回调里，
     *    就地拆掉整层 CC 属于"在事件处理中删掉事件源"；宿主那条路走的是投递，安全。 */
    if (sdgoods_cc_power_request()) {
        ESP_LOGI(TAG, "tap: Power -> host took over (back home + confirm sheet)");
        return;
    }
    lv_async_call(pwr_off_async, NULL);
}

/* ---- 数据二级页 ----------------------------------------------------------- */

/* 数据页的唯一销毁出口：**先杀定时器、再把 label 句柄清空、最后删对象**。
 * 三个出口（data_back / open_data 内重建 / 控制中心整体关闭）都调它，
 * 谁也不许直接 `lv_obj_del(s_data)` —— 那样会留下每秒写野指针的定时器。 */
static void data_page_dispose(void)
{
    if (s_data_timer) {
        lv_timer_del(s_data_timer);
        s_data_timer = NULL;
    }
    s_data_ram_lbl = NULL;
    s_data_ram_last[0] = '\0';
    if (s_data) {
        lv_obj_del(s_data);
        s_data = NULL;
    }
}

/* RAM 行的唯一写入点（开页时画一次、之后每拍一次）。
 * 口径：MALLOC_CAP_INTERNAL 的 free/total 实测（与旧实现完全同一个函数、同一个单位），
 * 只是把"读一次"变成"每秒读一次"。 */
static void data_ram_refresh(void)
{
    if (!s_data_ram_lbl || !lv_obj_is_valid(s_data_ram_lbl)) {
        return;
    }
    char buf[40];
    snprintf(buf, sizeof(buf), SDG_T("可用 RAM %u / %u KB", "RAM Free %u / %u KB"),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_total_size(MALLOC_CAP_INTERNAL) / 1024));
    /* 🔴 同值不落笔：set_text 会重排 + 整块失效，每秒白刷一次在圆屏上能看到断口。 */
    if (strcmp(buf, s_data_ram_last) == 0) {
        return;
    }
    snprintf(s_data_ram_last, sizeof(s_data_ram_last), "%s", buf);
    lv_label_set_text(s_data_ram_lbl, buf);
    /* 只在**真的变了**才打（跟着落笔走，不另开一条每秒噪声）：
     * 这是"屏上那个数是实时读的"唯一能从串口自证的证据 —— 看见两行不同值、
     * 且屏上数字与最后一行一致，就证明它不是打开页面时的快照。
     * ⚠️ 打的是 buf（落笔用的那份），不是再读一次 heap：set_text 自己会 malloc/free，
     *    重读会得到与屏上数字不同的值，那种"日志与屏不一致"纯属自己造的噪声。 */
    ESP_LOGI(TAG, "data ram: %s (live)", buf);
}

static void data_ram_timer_cb(lv_timer_t *t)
{
    (void)t;
    data_ram_refresh();
}

static void data_back(void)
{
    data_page_dispose();
}

/* 运行时解析「当前运行分区」的 app 镜像，得到 .bin 大小（含尾部 16B SHA）。
 * 直接读镜像头（魔数 0xE9，segment_count 在偏移 1）+ 各段头（8B: load_addr + data_len），
 * 不依赖 bootloader_support 的 esp_image_get_metadata。 */
static uint32_t sdgoods_app_image_size(void)
{
    const esp_partition_t *p = esp_ota_get_running_partition();
    if (!p) return 0;
    uint8_t hdr[24];
    if (esp_partition_read(p, 0, hdr, sizeof(hdr)) != ESP_OK) return 0;
    if (hdr[0] != 0xE9) return 0;                 /* ESP 镜像魔数校验 */
    int seg = hdr[1];
    if (seg <= 0 || seg > 32) return 0;
    uint32_t off   = 24;                           /* 镜像头固定 24 字节 */
    uint32_t total = 24;
    for (int i = 0; i < seg; i++) {
        uint8_t sh[8];
        if (esp_partition_read(p, off, sh, 8) != ESP_OK) return 0;
        /* 段头 8 字节 = [load_addr 4B][data_len 4B]，data_len 在偏移 4..7 */
        uint32_t data_len = (uint32_t)sh[4] | ((uint32_t)sh[5] << 8) |
                            ((uint32_t)sh[6] << 16) | ((uint32_t)sh[7] << 24);
        total += 8 + data_len;
        off   += 8 + data_len;
    }
    total += 16;                                   /* 追加的 SHA256（16B）计入 .bin 大小 */
    return total;
}

/* 数据页版式（2026-10-23：四行 → 五行，新增「存储剩余」；RAM 行改实时刷新）。
 * 🔴 2026-10-24 用户口径：「标题下方的数据要整体上下居中」。
 *    旧口径把整块视觉中心钉在 **172**（≈屏心 180），结果是"标题下方偏挤、底部留一大片空"——
 *    真机截图实测：标题墨迹止于 ~58，首行墨顶 ~84（缝 26）；末行墨底 ~261，底部提示横条
 *    顶 334（缝 73）⇒ 整块明显偏上。
 *    新口径 = 在「标题下沿 60」与「底部提示横条 334」之间居中 ⇒ 块心 **(60+334)/2 = 197**。
 *    5 行 × 节距 40 ⇒ 首行行心 = 197 − (5−1)×40/2 = 197 − 80 = **117**、
 *    末行 277（墨迹 109..285）⇒ 上下两段留白都 ≈ 49~51px，肉眼对称。
 *    LVGL 用的是「相对屏心的偏移」⇒ `DATA_LINE_DY0 = 117 − 180 = −63`。
 *    ⚠️ 行数再变时**只改 DATA_LINES 不够**：DATA_LINE_DY0 是按 5 行钉的常量，
 *      要按同一式重算：DY0 = 197 − (LINES−1)×40/2 − 180。
 *    ⚠️ 底部参照取的是提示横条（HINT_CY_CC=336，尺寸 36×5 ⇒ 334..339），不是屏幕 360：
 *      按 360 算块心会是 210，末行贴着横条只剩 ~40px，反而像"被顶下去"。
 *    圆内校验：末行行心 277、最宽的一行 "RAM Free 96 / 250 KB"（实测 ~149px ⇒ 半宽 75）
 *      ⇒ 外角 (255,285) → dx75 dy105 → **129 < 176** ✓。若以后某行文字变长到半宽 >120
 *      （例如更长的 IP/版本串），必须回来复算这一条。 */
#define DATA_LINES        5
#define DATA_LINE_RAM     2      /* 第 3 行 = 可用 RAM（唯一会自己变的一行） */
#define DATA_LINE_PITCH  40
#define DATA_LINE_DY0   (-63)    /* 首行行心相对屏心：117 − 180 */

static void open_data(void)
{
    data_page_dispose();          /* 重建前先收掉旧页的定时器 + 旧 label 句柄 */
    lv_obj_t *scr = lv_scr_act();
    s_data = lv_obj_create(scr);
    lv_obj_set_size(s_data, 360, 360);
    lv_obj_set_pos(s_data, 0, 0);
    lv_obj_set_style_bg_color(s_data, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_data, LV_OPA_COVER, 0);   /* 不透明：独立二级页 */
    lv_obj_set_style_border_width(s_data, 0, 0);
    lv_obj_set_style_pad_all(s_data, 0, 0);
    lv_obj_clear_flag(s_data, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(s_data);

    lv_obj_t *t = lv_label_create(s_data);
    lv_label_set_text(t, SDG_T("数据", "Data"));
    lv_obj_set_style_text_font(t, &si_yuan_black_icon_16, 0);
    lv_obj_set_style_text_color(t, lv_color_white(), 0);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 40);   /* 与首页 / 控制中枢标题同高 */

    /* 电池读数（2026-10-02 用户口径：原来在设置页 Battery 键那一页，现并入本页）——
     * 复用 sdgoods_cc_bat_read()，它是全工程唯一的「电压 → 百分比」换算处，
     * 主页底部状态行也用它 ⇒ 多处口径不会各自漂移。
     * ⚠️ 该函数非 static、声明在 sdgoods_cc.h（定义在本文件更靠后）⇒ 这里可以直接调。 */
    float bat_v = 0.0f;
    int bat_pct = sdgoods_cc_bat_read(&bat_v);
    char b1[32], b2[32];
    if (bat_pct >= 0) {
        snprintf(b1, sizeof(b1), SDG_T("电压 %.2fV", "Voltage %.2fV"), (double)bat_v);
        snprintf(b2, sizeof(b2), SDG_T("电量 %d%%", "Level %d%%"), bat_pct);
    } else {
        /* 读数失败 ⇒ 显示 "--" 而不是 0%，避免被误读成「没电了」 */
        snprintf(b1, sizeof(b1), SDG_T("电压 --V", "Voltage --V"));
        snprintf(b2, sizeof(b2), SDG_T("电量 --%%", "Level --%%"));
    }

    /* 插槽簿记现在**只服务下面的 raw 日志**：`Slot 已装 / 总槽` 那一行已按用户口径
     * 从页面上删除，但装机数是有用的诊断量，留在日志里便于与真机状态对照。 */
    int total = sdgoods_launcher_slot_count();
    size_t ninst = 0;
    sdgoods_slot_entry_t apps[SDGOODS_SLOT_COUNT_MAX];
    sdgoods_launcher_list_installed(apps, SDGOODS_SLOT_COUNT_MAX, &ninst);

    /* RAM：free 与 total 都由 heap_caps 实测（内部 SRAM 堆），不再使用任何写死常量。
     * ⚠️ 旧版 total 写死成「物理 512KB」标称值 —— 那是个常量、测不出来，属于假数据；
     * 已按用户要求（「data 里面的数据要是真实的」）改为实测堆总量。
     * 口径说明：MALLOC_CAP_INTERNAL 的 total 只统计「可分配的堆区」，会排除 ROM 映像、
     * .data/.bss 静态占用与 DMA 保留区，故略小于芯片标称 SRAM。free/total 同为实测口径，
     * 二者相减即「当前已用堆」，比值才有意义。 */
    uint32_t ram_free  = (uint32_t)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
    uint32_t ram_total = (uint32_t)(heap_caps_get_total_size(MALLOC_CAP_INTERNAL) / 1024);

    /* 存储：appdata FAT 分区空闲容量（挂载失败或读取失败则显示 --）。
     * ⚠️ 结尾的 unmount 自 2026-10-12 起**不真卸**（常驻挂载，见 app_sdk.c 顶部定案）；
     *    这里保留调用只是不改调用点。 */
    uint64_t st_total = 0, st_free = 0;
    int st_ok = 0;
    if (sdgoods_appdata_mount() == ESP_OK) {
        st_ok = (esp_vfs_fat_info("/appdata", &st_total, &st_free) == ESP_OK);
        sdgoods_appdata_unmount();
    }

    /* 存储 = **槽区可用空间**（§4.8 第 4 条，用户口径「看剩余空间，不是看槽」）。
     *
     * 🔴 改这里不是顺手重构，而是在修一个**必然低估**的算法（方案文档 §5.1 #13）：
     *    原先这一行取的是 appdata FAT 空闲，且只在**单应用模式**下把 `ota_0..3` 的
     *    分区大小加进去（`sdgoods_unused_slot_bytes()`，已删）。那个算法按「分区 size
     *    之和」算，而 2.0 槽区里真正可用的那部分 —— 卸载留下的**洞**、以及尾部
     *    **未分配区间** —— **根本不是分区** ⇒ 一个字节都算不到。用户听到「空间不足」
     *    来这里一查，看到的却是个偏小的数，等于无处可查。
     * ⇒ 换成 `sdgoods_launcher_space()` 的两个量，**分工不许混**：
     *    · 屏上这一行 = `free_total`（**Σ空闲**）。🔴 2026-10-08 口径修正（真机实拍：
     *      用户原话「安装后，空间看到有减少，但是删除了没有看到空间增加」）：
     *      用户问的是「**还剩**多少空间」，那就必须是**求和**。原来的 `free_single`
     *      （最大单块）在 2.0 下删应用时会**纹丝不动** —— 卸载零搬移、槽尺寸与地址
     *      原样留着，取最大之后尾部那个大洞把删掉的那块盖住了。完整论证见
     *      `sdgoods_launcher.h` 里 `free_total` 那段。
     *    · 判据 = `free_single`（`≥ app 字节 + 56 KiB`，见 `ui_push_install.c`）——
     *      碎片化时 Σ够而单块不够，拿 Σ 判会放行装不下的包。
     *    两者在 1.0 固定槽表上**逐字节相等**（`space()` 里钉的）⇒ 老设备零变化。
     *    它内部同时认 1.0 的固定槽与 2.0 的洞/尾部 ⇒ 两代的表都不用再改。
     * ⚠️ `free_slots` 明确**不上屏**（见头文件注释）：它是"空槽个数"，正属于 §4.8 要从
     *    用户界面彻底消失的那类实现细节；只在下面那条 raw 日志里留一份。 */
    sdgoods_slot_space_t spc;
    const bool spc_ok = (sdgoods_launcher_space(&spc) == ESP_OK) && (spc.total_bytes > 0);

    /* 行内容（2026-10-02 用户口径，**单/多应用一视同仁**）：
     *   「把电池里的电压和百分比挪到 data 里」+「把 data 里的 slot 删除」
     *   ⇒ 2026-10-23 起**五行**：Voltage / Level / RAM Free / App free / Storage。
     *   ⚠️ 第四行 2026-10-07 从「MEM Free（appdata FAT 空闲）」改成「Free space（槽区
     *      剩余空间）」，2026-10-23 再改名为 **App free / 应用剩余**（见下面 s1 那段）；
     *      理由见上面 spc 那段 —— 用户口径要的是"还剩多少槽区空间"，不是"app 数据盘还剩
     *      多少"；2026-10-08 起该口径落到 `free_total`（Σ空闲）。
     *   🔴 第五行 2026-10-23 新增（用户原话「加上高 16M 的剩余空间大小」）：
     *      16 MB appdata 分区（起点 0x1000000，放封面 / 壁纸 / 各 app 数据）的剩余量。
     *      它和第四行**不是一回事**，别合并：第四行决定"还能不能装 app"，第五行决定
     *      "封面 / 壁纸 / 应用数据还存不存得下"。2026-10-22 那次故障正是后者先爆
     *      （15.3 MB 被孤儿簇吃掉）而前者仍显示 2.8 MB 正常 —— 两个数分开才有诊断价值。
     * 沿革（别退回旧写法）：原来 MULTI 是三行（`Slot 已装 / 总槽` + RAM + MEM）、SINGLE 两行
     *   （RAM + MEM）；「当前跑的是哪个 app」那行更早以前就删了 —— 主页本身就在展示这个 app，
     *   再报一遍属于重复信息。 */
    char s1[40], s2[40];
    if (spc_ok) {
        /* 2026-10-23 用户口径：`Free space` → **`App free`**（中文同步为「应用剩余」）。
         * 改名不是装饰：第五行新增「存储剩余」之后，两条都是 MB 数字，
         * 原标签 "Free space" 会被读成"整机剩余空间"，与下面的存储行撞车。
         * ⇒ 第四行的定语必须是 **App**（= 装应用用的槽区），第五行才是存储。 */
        snprintf(s1, sizeof(s1), SDG_T("应用剩余 %.1f MB", "App free %.1f MB"),
                 (double)spc.free_total / (1024.0 * 1024.0));
    } else {
        /* 单应用模式的表里没有 `ota_0` ⇒ 没有槽区 ⇒ 这台机器上压根不存在"装应用"这个
         * 动作。此时画 "0.0 MB" 会被读成"空间用完了"，画 "--" 才是诚实的。 */
        snprintf(s1, sizeof(s1), SDG_T("应用剩余 -- MB", "App free -- MB"));
    }
    if (st_ok) {
        snprintf(s2, sizeof(s2), SDG_T("存储剩余 %.1f MB", "Storage %.1f MB"),
                 (double)st_free / (1024.0 * 1024.0));
    } else {
        /* 同一条口径：读不到就打 "--"，0.0 会被读成"存满了" */
        snprintf(s2, sizeof(s2), SDG_T("存储剩余 -- MB", "Storage -- MB"));
    }

    /* 日志同时打出未取整的原始值：便于把屏上数字与运行时真值逐字节核对，
     * 确认页面上每一个数都是实测的、没有被常量替换掉。
     * ⚠️ RAM 那一列是**开页那一刻**的快照（屏上那一行之后每秒刷新）⇒ 串口这行与
     *    屏上数字对不上属于正常；要追实时值看下一行 `data raw` 里的 ram_free。 */
    ESP_LOGI(TAG, "data page (%s): %s | %s | RAM Free %u / %u KB | %s | %s",
             sdgoods_device_mode_str(), b1, b2, (unsigned)ram_free, (unsigned)ram_total,
             s1, s2);
    /* 🔴 appdata 的 FAT 数字**不上屏但必须留在日志里**：它是排查"装得上、却存不下数据"
     *    这类问题的第一手证据 —— 屏上放不下第四个数字，不是把它删掉的理由。
     *  ⚠️ `fat_ok` 必须打出来：`st_ok` 不上屏之后，若日志里也没有它，这个变量就成了
     *     只写不读的死变量（`-Werror=unused-but-set-variable`）。
     *  ⚠️ `space_slots`（空槽个数）同样只在日志里 —— 屏上不许出现"槽"。 */
    ESP_LOGI(TAG, "data raw: bat_v=%.3f bat_pct=%d | ram_free=%u ram_total=%u bytes | "
                  "space_total=%u space_single=%u space_slots=%d | "
                  "fat_ok=%d fat_free=%llu fat_total=%llu bytes | installed=%u/%d",
             (double)bat_v, bat_pct,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_total_size(MALLOC_CAP_INTERNAL),
             (unsigned)spc.total_bytes, (unsigned)spc.free_single, spc.free_slots,
             st_ok, (unsigned long long)st_free, (unsigned long long)st_total,
             (unsigned)ninst, total);

    /* 五行、行距 40px（与电量页同口径），整块视觉中心仍固定 y=172：
     *   首行中心 = 172 − (5−1)×40/2 = **92** ⇒ 行心 92 / 132 / 172 / 212 / 252；
     *   末行字底 ≈262，距底部横条（≈332）还有 70px。
     * 🔴 i=2（RAM）**不写死文案**：它是实时行，内容由 data_ram_refresh() 这一个出口写。 */
    const char *lines[DATA_LINES] = { b1, b2, NULL, s1, s2 };
    for (int i = 0; i < DATA_LINES; i++) {
        lv_obj_t *l = lv_label_create(s_data);
        lv_obj_set_style_text_font(l, &si_yuan_black_icon_16, 0);
        lv_obj_set_style_text_color(l, lv_color_white(), 0);
        if (i == DATA_LINE_RAM) {
            s_data_ram_lbl = l;
            s_data_ram_last[0] = '\0';   /* 清缓存 ⇒ 开页立刻落笔，不等定时器第一拍 */
            data_ram_refresh();
        } else {
            lv_label_set_text(l, lines[i]);
        }
        lv_obj_align(l, LV_ALIGN_CENTER, 0, DATA_LINE_DY0 + i * DATA_LINE_PITCH);
    }

    /* RAM 行每 1s 刷新一次（生命周期与 s_data 严格一致，见 data_page_dispose()）。
     * ⚠️ 必须在 label 建好之后创建：定时器第一拍可能下一帧就到，句柄得已经有效。 */
    s_data_timer = lv_timer_create(data_ram_timer_cb, 1000, NULL);

    /* 底部小横条：提示「从底部往上滑返回主页」 */
    make_bottom_hint(s_data, HINT_CY_CC);

    /* 从底部横条处上滑 → 直接返回主页（关闭数据页 + 一级控制中心） */
    sdgoods_swipe_page_bind(s_data, data_back, sdgoods_cc_close_anim);

    /* 从最左边起手左→右滑 → 返回上一级（控制中心） */

    /* 全局手势策略（文字穿透 + 按下所有权锁定） */
    sdgoods_tap_normalize(s_data);
}

static void open_data_async(void *p)
{
    (void)p;
    open_data();
}

/* ---- 电量二级页（电池电压 + 电量百分比） ------------------------------------- */

/* 电压 -> 百分比 的换算端点（用户给定）：最小 3.00V = 0%，最大 4.28V = 100%。
 * ⚠️ 锂电真实放电曲线并不线性（3.7~4.0V 段最平坦，同一电压对应的剩余电量跨度很大），
 * 这里按用户给的两点做线性换算，只作粗略指示，不做库仑计式的精确电量。 */
#define SDG_BAT_V_MIN  3.00f
#define SDG_BAT_V_MAX  4.28f

/* 电池读数的**唯一**换算口径：控制中心「电量」页与启动器主页底部状态行共用。
 * 两处各写一份阈值迟早会漂移，届时同一块电池在两个界面显示不同百分比，很难查。
 * 返回 0~100 的百分比；读数失败（平台层返 0.f）返回 -1，并回填 *v_out = 0。
 * v_out 可传 NULL（只关心百分比时）。 */
int sdgoods_cc_bat_read(float *v_out)
{
    float v = sdgoods_hw_bat_v();
    if (v_out) {
        *v_out = v;
    }
    if (!(v > 0.3f)) {
        return -1;   /* ADC 未就绪 / 读数异常 ⇒ 让调用方显示 "--"，不要显示 0% */
    }
    float p = (v - SDG_BAT_V_MIN) / (SDG_BAT_V_MAX - SDG_BAT_V_MIN) * 100.0f;
    if (p < 0.0f)   p = 0.0f;
    if (p > 100.0f) p = 100.0f;   /* 充电时瞬时电压会 >4.28V */
    return (int)(p + 0.5f);
}

static void volt_back(void)
{
    if (s_volt) {
        lv_obj_del(s_volt);
        s_volt = NULL;
    }
}

static void open_volt(void)
{
    volt_back();
    lv_obj_t *scr = lv_scr_act();
    s_volt = lv_obj_create(scr);
    lv_obj_set_size(s_volt, 360, 360);
    lv_obj_set_pos(s_volt, 0, 0);
    lv_obj_set_style_bg_color(s_volt, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_volt, LV_OPA_COVER, 0);   /* 不透明：独立二级页 */
    lv_obj_set_style_border_width(s_volt, 0, 0);
    lv_obj_set_style_pad_all(s_volt, 0, 0);
    lv_obj_clear_flag(s_volt, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(s_volt);

    lv_obj_t *t = lv_label_create(s_volt);
    lv_label_set_text(t, SDG_T("电池", "Battery"));   /* 正文两行：Voltage x.xxV / Level nn% */
    lv_obj_set_style_text_font(t, &si_yuan_black_icon_16, 0);
    lv_obj_set_style_text_color(t, lv_color_white(), 0);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 40);   /* 与首页 / 控制中心标题同高 */

    /* 电池电压：平台层 sdgoods_hw_bat_v() 读 ADC1_CH7（含 x3 分压换算）返回伏特，
     * 打开本页时采样一次即可（ADC 单次转换，无需连续刷新）。
     * 换算走共用函数，与启动器主页底部状态行同口径。
     * 注意：读数失败时返回 -1，此时显示 "--" 而不是 0%，避免被误读成没电。 */
    float v = 0.0f;
    int pct = sdgoods_cc_bat_read(&v);
    const bool bat_ok = (pct >= 0);
    char vbuf[32], pbuf[32];
    if (bat_ok) {
        snprintf(vbuf, sizeof(vbuf), SDG_T("电压 %.2fV", "Voltage %.2fV"), (double)v);
        snprintf(pbuf, sizeof(pbuf), SDG_T("电量 %d%%", "Level %d%%"), pct);
    } else {
        snprintf(vbuf, sizeof(vbuf), SDG_T("电压 --V", "Voltage --V"));
        snprintf(pbuf, sizeof(pbuf), SDG_T("电量 --%%", "Level --%%"));
    }
    ESP_LOGI(TAG, "battery page: %s | %s  (raw v=%.3f)", vbuf, pbuf, (double)v);

    /* 两行（电压 / 百分比）以 40px 行距排布，整块视觉居中 */
    const char *vlines[2] = { vbuf, pbuf };
    for (int i = 0; i < 2; i++) {
        lv_obj_t *l = lv_label_create(s_volt);
        lv_label_set_text(l, vlines[i]);
        lv_obj_set_style_text_font(l, &si_yuan_black_icon_16, 0);
        lv_obj_set_style_text_color(l, lv_color_white(), 0);
        lv_obj_align(l, LV_ALIGN_CENTER, 0, -28 + i * 40);   /* 与数据页行距口径一致 */
    }

    /* 底部小横条：提示「从底部往上滑返回主页」 */
    make_bottom_hint(s_volt, HINT_CY_CC);

    /* 从底部横条处上滑 -> 直接返回主页（关闭电量页 + 一级控制中心） */
    sdgoods_swipe_page_bind(s_volt, volt_back, sdgoods_cc_close_anim);

    /* 从最左边起手左->右滑 -> 返回上一级（控制中心） */

    /* 全局手势策略（文字穿透 + 按下所有权锁定） */
    sdgoods_tap_normalize(s_volt);
}

/* ⚠️ 2026-10-02：电量页（open_volt）的 **UI 入口已按用户口径删除** ——
 * 「控制中心的设置按钮里删除电池按钮，把电池里的电压和百分比挪到 data 里」。
 * 随之删掉三个**只服务那枚按钮**的 static 函数（open_volt_async / tap_bat / on_bat_click）：
 * 留着会被 -Wunused-function 抓（本工程 -Werror）。
 * 页面本体与 s_volt 句柄**保留**：串口调试键（which=2）仍经 debug_open_volt_async 打开它，
 * 用于不依赖 UI 的自检（例如改电池换算口径时，拿它和 Data 页的数字互相印证）。
 * 🔴 真要连页面一起删，必须同时清掉 s_volt 在 sdgoods_cc_close / sdgoods_cc_is_open /
 *    调试键分发里的全部引用，别只删这一节。 */

/* which=13（语言页）的实现定义在 open_set_async() 之后（它要用 open_set 做返回目标），
 * 而分发它的 sdgoods_cc_debug_open() 在本节靠前 ⇒ 先声明。
 * ⚠️ 漏声明的报错是 `static declaration ... follows non-static declaration`
 *    （隐式声明先把它当 extern int(*)），**别去改类型，把原型提前即可**。 */
static void debug_open_lang_async(void *p);

/* 串口调试钩子：从 console_rx_task 调用，必须 marshalling 到 LVGL 线程。
 * ⚠️ 必须先 close 再 open：否则屏上已开着 CC/二级页时 cc_open() 会因 s_cc != NULL 直接返回，
 * 截回来的就是二级页（幻触经常把设备停在这个状态，会让人误判「布局没生效」）。 */
static void debug_open_cc_async(void *p)
{
    (void)p;
    sdgoods_cc_close();
    sdgoods_cc_open();
}

static void debug_open_data_async(void *p)
{
    (void)p;
    sdgoods_cc_close();
    sdgoods_cc_open();
    open_data();
}

static void debug_open_volt_async(void *p)
{
    (void)p;
    sdgoods_cc_close();
    sdgoods_cc_open();
    open_volt();
}

/* which=11：设置二级页；which=12：「设备」二级页（P2 配对码那页）。
 * ⚠️ which=12 先 open_set() 再 open_device()，是为了**复刻真实路径**：用户是从
 *    设置页点「Device」进来的，所以 s_set 必须还在（device_back() 要回它）。
 *    只 open_device() 也能看画面，但那样返回键会落到一个不存在的设置页上。 */
static void debug_open_set_async(void *p)
{
    (void)p;
    sdgoods_cc_close();
    sdgoods_cc_open();
    open_set();
}

static void debug_open_device_async(void *p)
{
    (void)p;
    sdgoods_cc_close();
    sdgoods_cc_open();
    open_set();
    open_device();
}

/* which=3：音量滑块页。滑块页的手势冲突（左缘右滑返回 vs 滑块左右拖动）
 * 只能在这一页上验证，所以必须能离线打开它。 */
static void debug_open_slider_async(void *p)
{
    (void)p;
    sdgoods_cc_close();
    sdgoods_cc_open();
    /* 与 open_vol_async 同源：带静音键，离线截到的就是用户看到的那一页。 */
    open_slider(SDG_T("声音", "Volume"), 0, sdgoods_audio_get_volume(), sdgoods_audio_set_volume, true);
}

/* which=4：**亮度**滑块页（2026-09-19 新增）。
 * 为什么要有它：音量能离线开（which=3），亮度却是「音量/亮度跨 app 同步」里
 * **同样需要被显式改一次再断言**的那一半 —— 没有入口就只能断言「恢复值等于一个
 * 从没被改过的值」，那种断言即使功能全坏也能通过（假阳性）。 */
static void debug_open_bri_async(void *p)
{
    (void)p;
    sdgoods_cc_close();
    sdgoods_cc_open();
    /* 亮度页**不带**静音键（with_mute = false）—— 用户要的是"调节音量下面"，亮度无语义。 */
    open_slider(SDG_T("亮度", "Brightness"), CC_BRI_MIN, sdgoods_lcd_get_backlight(), apply_backlight, false);
}

/* which=5：网络（Wi-Fi 发现）页。列表要等扫描任务回来才填，截图前留足 3 秒。
 * which=6：圆屏键盘（网络名页，无预填）—— 验证键位是否都在圆内、大小写切换、DEL/OK。 */
static void debug_open_wifi_async(void *p)
{
    (void)p;
    sdgoods_cc_close();
    sdgoods_cc_open();
    open_set();
    open_wifi();
}

static void debug_open_kb_async(void *p)
{
    (void)p;
    sdgoods_cc_close();
    sdgoods_cc_open();
    open_set();
    open_wifi();
    /* 🔴 开**密码页**而不是旧的「Wi-Fi Name」层：点 SSID 已经直连密码页（用户 2026-09-27
     *    口径），网络名层不再存在，留着会让 'k' 验的布局和真机对不上。
     * 🔴 2026-09-28 起喂一个**示例 SSID**（原来是 NULL）：用户口径「把 Password 删除，
     *    改为显示 SSID 名称」之后，密码页顶部那行就是 SSID —— 传 NULL 会让它空着，
     *    截图里根本看不出这条改动是否生效。用 19 字符（接近真实家用名的长度，
     *    也够压一压 y=40 那条线的圆内宽度，见 open_kb 里的算式）。 */
    open_kb(true, "ChinaNet-xK9s-2.4G", NULL);
}

/* which=10：密码页 + **超长 SSID**（32 字符，实测 248px），专供核验「顶部 SSID 行
 * 在 y=40 那条线上放不下时会自动截断成 ".."」这条收口逻辑（上限 226px，见 open_kb）。
 * 为什么值得单开一个入口：正常流程里 SSID 来自真实扫描结果，现场不一定有长名字的网络，
 * 而这条路径不验就等于「等真的遇到长名字才发现溢出圆外」。 */
static void debug_open_kb_long_async(void *p)
{
    (void)p;
    sdgoods_cc_close();
    sdgoods_cc_open();
    open_set();
    open_wifi();
    ESP_LOGI(TAG, "'%%': password page with a 32-char SSID -> expect ssid label truncated");
    open_kb(true, "ChinaNet-GUEST-2.4G-A1B2C3D4E5F6", NULL);
}

/* which=7：键盘页**预填文本**（非密码模式 open_kb(false, preset, ...) 会把 preset 写进缓冲区），
 * 用来真机量化「输入框文字居中」（用户 2026-09-27 口径「密码也是居中显示」）。
 * ⚠️ 2026-09-28 起**密码模式也会预填**了（第 15 条：点已记过的网络要把密码填回来），
 *    所以这个入口不再需要「借非密码模式」—— 保留它是因为它喂的是定长文本，
 *    量居中位置时比真密码好判读。 */
static void debug_open_kb_text_async(void *p)
{
    (void)p;
    sdgoods_cc_close();
    sdgoods_cc_open();
    open_set();
    open_wifi();
    open_kb(false, "abc123", NULL);
}

/* which=8：网络页 + **直接弹出「断开网络」确认框**（调试键 'M'）。
 * 为什么要这个入口：弹窗正常只出现在「点**当前已连接的那一行**」时，现场没连上
 * Wi-Fi 就复现不出来；而下面两条必须在真机上验过才算完成 ——
 *   ① 弹窗几何：面板 280×150 居中、两枚 116×32 按钮、标题/说明不与按钮重叠；
 *   ② 路由正确：点**遮罩**（面板外）是取消、点 Disconnect 才断开。
 *      这两颗的 ctx 槽必须各不相同（s_wifi_dlg_ctx 三槽），否则点遮罩会断开 ——
 *      本文件在控制中心二级页踩过「四个按钮共用一个槽 ⇒ 全开电池页」的同款坑。
 * ⚠️ 进来后会顺带跑一次「进页即扫」，扫描回来会 rebuild 列表；弹窗靠
 *    wifi_body_rebuild() 末尾的 move_foreground 保持在最上层（这条路径也因此被验到）。 */
static void debug_open_wifi_dlg_async(void *p)
{
    (void)p;
    sdgoods_cc_close();
    sdgoods_cc_open();
    open_set();
    open_wifi();
    wifi_dlg_open("SDGOODS-Demo");   /* 假 ssid：只为把弹窗摆到屏上 */
}

/* 调试：网络页 + **用盘上凭据重连一次**（which=9 / 串口 'W'）。
 * 用途 = 复现用户报的「连着 A 再连 B，B 不变绿、文案也不显示 B」——那条是平台层
 * 事件先后的竞态，修完必须有真机可跑的「第二次连接」路径才能验收（开机自动连是第一次，
 * 不复现）。实现在网络页任务那一节（需要访问 wifi 私有状态）。 */
static void debug_open_wifi_reconnect_async(void *p)
{
    (void)p;
    sdgoods_cc_close();
    sdgoods_cc_open();
    open_set();
    open_wifi();          /* 进页即扫；重连任务会先等这个扫描收工 */
    wifi_reconnect_start();
}

/* ---- 触摸边缘探针（2026-09-27「靠屏幕的字母按不动」定位工具）--------------
 * 背景：键盘方案A把键推到了 x 12..348（外角距圆心 172），用户真机反馈
 * 「中间的字母能按、靠屏幕边缘的按不动」。CST816 驱动层只做范围钳位、
 * **没有**圆形裁剪 ⇒ 怀疑是触摸模组有效区小于整圆，但面板缩多少没有实测值。
 * 本页显示「面板真实上报的坐标」：灰色参考环 r=178 + 一颗跟随手指的白点，
 * 每个点都打串口日志（DOWN/MOVE/UP + 距圆心偏移 + 运行 bbox）—— 沿边缘画一圈，
 * **不用截图**，串口日志就能还原出真实可触区域。
 * 用法（串口）：发 'e' 开 / 再发 'e' 关；EXIT 键在圆心（离边缘环最远，不挡轨迹）。
 * 🔴 实现上**绝不用 lv_canvas**：第一版用 360² PSRAM 画布留痕，真机一打开
 *    LVGL 任务就挂死（截图永远超时、屏上残留渲染垃圾「白圈」，控制台任务还活着），
 *    259KB 画布走 PSRAM 的渲染路径在这个板子上不可用。纯对象方案没有这个坑。
 * 🔴 2026-10-04 起浮层挂在 **`lv_scr_act()`**（不再挂 lv_layer_top）：理由是**截屏拍不到
 *    layer_top**（见 tp_open 里的完整说明）。覆盖效果不变 —— `lv_obj_move_foreground()`
 *    把本层放到 act_scr 的最前面，手势捕获带（左缘 56px 窄条 / 底部 212×128 @ (74,232)）
 *    仍被整屏遮住 ⇒ 探针量到的仍是**纯面板**能力。 */
#define TP_RING_N   72                     /* 参考环采样点数（每 5° 一颗） */
static lv_obj_t *s_tp_layer = NULL;        /* 挂在 lv_scr_act() 上的全屏浮层 */
static lv_obj_t *s_tp_dot   = NULL;        /* 跟随手指的白点 */
static lv_obj_t *s_tp_stat  = NULL;        /* 🔴 统计直接画屏上：不靠串口，截图即读数 */
/* 🔴 2026-10-04：5 → 9 个靶心（加一圈**内圈** r=100）。为什么必须加这一圈：
 *   「上报坐标绕屏中心被压缩」这条假设只靠外圈（r=176）量不出**增益**来 ——
 *   若传感器有效面比屏幕小，r=176 那个点可能压根在传感器够不着的环带上
 *   （摸上去要么无响应、要么被钳到边缘），读数就成了"贴边的假值"。
 *   两圈（r=100 / r=176）一起量还能**顺带验证线性**：
 *   两圈算出同一个 g ⇒ 纯增益，一次乘法就能修好；
 *   两圈 g 差得多 ⇒ 边缘非线性，需要分段/二次校正，别拿一次乘法糊上去。 */
#define TP_MARK_N    13
/* 🔴 2026-10-15 九 → 十三：**补上「环带」这一圈**（用户报「红色环带点击不准、有飘逸」）。
 * 为什么原来量不到：旧靶心只有 r=176（距边 4px，贴边）与 r=100（距边 80px，内部），
 *   恰好**跨过了 r 136..168（距边 12..44px）那一带** —— 而报的毛病正好落在那里。
 *   （本工程铁律：判据要能证伪；探针页覆盖不到的地方，永远只能"猜"。）
 * 新布局（顺序即索引；⚠️ 正中**必须**仍是最末一个 —— tp_open 用 `i == TP_MARK_N-1` 判它）：
 *   0..3  外圈 r=176（黄）—— 贴边带
 *   4..7  内圈 r=100（青）—— 内部带
 *   8..11 中圈 r=152（橙）—— **环带**（距边 28px，用户报的那一圈）
 *   12    正中（绿）    —— 转置/轴心判定 */
/* 🔴 2026-10-16「方块尺寸对照轮」：16/18 → 36 → **24**（用户点名 24）。
 *
 * 已完成的对照轮结果（2.2.25，36px）：环带 4 靶 |t| **18.03 → 17.80（降 1.3%）**、
 *   全 13 靶 12.51 → 12.92 ⇒ **尺寸无关，假说①（目标太小被人瞄不准）被证伪**。
 *   36px 是本工程历史上**最大**的方块（面积 16px 的 5 倍），它都不动 ⇒ 说明偏移是
 *   「手指落点本身稳定地偏」而不是「看不清中心」。24px 这一档是**中间点**，
 *   用于画出 |t|(size) 的形状（三点定曲线；若 16/24/36 三点连成一条水平线，
 *   "尺寸无关"就不只是两个点的巧合）。
 *
 * ⚠️ 三条不要读反的话：
 *   ① 探针层（s_tp_layer）**全屏吃事件**（任意处按下都上报）⇒ 方块尺寸**不参与**
 *      "能否收到数据"，它只决定"人能不能瞄准"。本轮测的是**人因**，不是命中率。
 *   ② "36px 没改动偏移" **≠** "36px 热区够用"。命中要求 |offset| ≤ 尺寸/2：
 *      实测最大外偏 +28.1px（tid=11，36px 轮）⇒ 热区**边长 ≥ 56px** 才吃得下。
 *   ③ 尺寸只影响**可视方块**；真实应用要改的是**热区**（lv_obj_set_ext_click_area）。 */
#define TP_MARK_SZ   24

/* 🔴 2026-10-16 临时取证用：单靶巡礼的**起点靶**（−1 = 正常从 0 号开始）。
 * 用途：截图量「显示位置」时需要屏幕停在**环带**那一圈（r=152，用户报的位置、
 *   也是实测偏移最大的一档）。参考环只覆盖 r=178，量不到 r=152 处的显示，
 *   所以必须让巡礼直接停在环带靶上再截图。
 * ⚠️ 取完证**必须改回 −1**，否则用户采样的起点和上文三段对照轮不一致。 */
#define TP_DEBUG_START_TID -1   /* 11 = 中·右 (332,180)。取证已完成（2026-10-16），已还原 */

static lv_obj_t *s_tp_mark[TP_MARK_N];          /* 外圈 4 + 内圈 4 + 中圈 4 + 正中 1 */
static bool      s_tp_hit[TP_MARK_N] = { false };

/* 🔴🔴 2026-10-15「单靶巡礼」：**同一时刻只显示一个靶心**，按满 TP_TOUR_TAPS 次自动跳下一个。
 *
 * 为什么必须这么改（不改则整轮数据作废）：
 *   老布局 13 个靶同屏，而**靶心身份是靠「上报坐标离谁最近」归的** —— 可"上报坐标是否偏"
 *   正是要测的东西 ⇒ **循环判据 / 期望值取自被测实现**（本工程最忌讳的一条）。
 *   实测后果：用户瞄 r=152 的橙靶，若上报被推到 r=170，就会被**归到 r=176 的黄靶** ——
 *   于是"量出"环带偏移 **+18.6px / 跨次 σ 8.43**，与终端用户口述的 **+18 / 8.55** 惊人一致。
 *   但这两组数是**同一个 artifact**，不是真相：**分不开**「用户瞄的是黄靶」与
 *   「用户瞄的是橙靶、而上报被推了 18px」。判据没有判定力。
 *   改成一次一个 ⇒ 靶心身份由**固件序列**决定，与被测坐标完全解耦。
 *   ⚠️ 顺带解决"靶心互相挤"：r=152 与 r=176 同轴只隔 24px、方块却 16px 宽，
 *      同屏时连**人**都分不开这两个靶（不只是归类问题）。 */
#define TP_TOUR_TAPS  6
static int  s_tp_tour_i    = 0;      /* 当前唯一可见的靶心索引（= 固件已知的期望点） */
static int  s_tp_tour_cnt  = 0;      /* 该靶心上已按次数 */
static bool s_tp_tour_done = false;  /* 全部靶走完 */
static int        s_tp_n = 0;              /* 计数（只数 PRESSED） */
static int        s_tp_dx = 0, s_tp_dy = 0;/* 最近一次相对靶心的偏差 */
static int s_tp_min_x = 999, s_tp_max_x = -1;
static int s_tp_min_y = 999, s_tp_max_y = -1;

/* 13 个靶心 = 期望触点。**顺序即索引**（正中必须是最后一个：tp_open 用
 * `i == TP_MARK_N-1` 判它）：
 *   0..3  外圈 r=176（上/下/左/右，黄）—— 量**能否够到**屏幕边缘
 *   4..7  内圈 r=100（上/下/左/右，青）—— 量**增益 g**（一定在传感器有效面内）
 *   8..11 中圈 r=152（上/下/左/右，橙）—— **环带**（距边 28px）
 *   12    正中（绿）—— 判「坐标转置 / 轴心是否在正中」（偏差在此必须为 0）
 * ⚠️ 靶心坐标是**期望的屏幕像素**；手指照靶心按，日志里的 t=(dx,dy) 就是偏差。
 * 🔴 正中靶是判定「坐标转置」的关键一击：sdgoods_input.c:map_raw_to_lvgl 把
 *    x/y 转置了（*out_x=y; *out_y=x），而工程里没有任何 lv_disp_set_rotation
 *    ⇒ 若显示没旋转而触摸转置了，按正中靶会报出一个偏到边上的坐标。 */
static const int s_tp_mark_xy[TP_MARK_N][2] = {
    { 180,   4 },       /* 0 外·上  r=176 */
    { 180, 356 },       /* 1 外·下  r=176 */
    {   4, 180 },       /* 2 外·左  r=176 */
    { 356, 180 },       /* 3 外·右  r=176 */
    { 180,  80 },       /* 4 内·上  r=100 */
    { 180, 280 },       /* 5 内·下  r=100 */
    {  80, 180 },       /* 6 内·左  r=100 */
    { 280, 180 },       /* 7 内·右  r=100 */
    { 180,  28 },       /* 8  中·上  r=152 ← 环带 */
    { 180, 332 },       /* 9  中·下  r=152 ← 环带 */
    {  28, 180 },       /* 10 中·左  r=152 ← 环带 */
    { 332, 180 },       /* 11 中·右  r=152 ← 环带 */
    { 180, 180 },       /* 12 🔴 正中：转置/轴心判定用 */
};

/* 🔴 单靶巡礼：只显示第 i 个靶心（其余隐藏），并把它的颜色刷回基准色。
 * 基准色与 tp_open 建靶时同一套（改颜色只改两处，别漏）。 */
static void tp_tour_apply(int i)
{
    for (int k = 0; k < TP_MARK_N; k++) {
        if (!s_tp_mark[k]) {
            continue;
        }
        if (k == i) {
            lv_obj_clear_flag(s_tp_mark[k], LV_OBJ_FLAG_HIDDEN);
            const bool is_mid   = (k == TP_MARK_N - 1);
            const bool is_inner = (k >= 4 && k < 8);
            const bool is_band  = (k >= 8 && k < 12);
            lv_obj_set_style_bg_color(s_tp_mark[k],
                                      is_mid   ? lv_color_hex(0x34C759)
                                      : is_inner ? lv_color_hex(0x00C7BE)
                                      : is_band  ? lv_color_hex(0xFF9500)
                                                 : lv_color_hex(0xFFCC00), 0);
            s_tp_hit[k] = false;
        } else {
            lv_obj_add_flag(s_tp_mark[k], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void tp_refresh(void);               /* 事件回调在它之前 ⇒ 必须提前原型 */

static void tp_event_cb(lv_event_t *e)
{
    const lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING && code != LV_EVENT_RELEASED) {
        return;
    }
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) {
        return;
    }
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    if (code != LV_EVENT_RELEASED && s_tp_dot) {
        lv_obj_set_pos(s_tp_dot, p.x - 5, p.y - 5);   /* 10x10 白点对准触点 */
        lv_obj_clear_flag(s_tp_dot, LV_OBJ_FLAG_HIDDEN);
    }
    /* bbox 只取 PRESSED/RELEASED：PRESSING 会把手指拖动算进去，污染边界。 */
    if (code != LV_EVENT_PRESSING) {
        if (p.x < s_tp_min_x) { s_tp_min_x = p.x; }
        if (p.x > s_tp_max_x) { s_tp_max_x = p.x; }
        if (p.y < s_tp_min_y) { s_tp_min_y = p.y; }
        if (p.y > s_tp_max_y) { s_tp_max_y = p.y; }
    }
    if (code == LV_EVENT_PRESSED) {
        s_tp_n++;
        /* 🔴 偏差一律相对**当前巡礼靶心** —— 身份来自固件序列，与触点无关。
         *    （老写法是"找最近靶心"，那就是循环判据：见 TP_TOUR_TAPS 的说明。） */
        const int ti = (s_tp_tour_i >= 0 && s_tp_tour_i < TP_MARK_N) ? s_tp_tour_i : 0;
        s_tp_dx = p.x - s_tp_mark_xy[ti][0];
        s_tp_dy = p.y - s_tp_mark_xy[ti][1];
        if (s_tp_mark[ti]) {
            if (!s_tp_hit[ti]) {
                s_tp_hit[ti] = true;
                lv_obj_set_style_bg_color(s_tp_mark[ti], lv_color_hex(0x34C759), 0);
            }
            s_tp_tour_cnt++;
            if (s_tp_tour_cnt >= TP_TOUR_TAPS) {
                s_tp_tour_cnt = 0;
                if (s_tp_tour_i + 1 < TP_MARK_N) {
                    s_tp_tour_i++;
                    tp_tour_apply(s_tp_tour_i);
                    ESP_LOGI(TAG, "tprobe tour: next #%d at (%d,%d)",
                             s_tp_tour_i, s_tp_mark_xy[s_tp_tour_i][0],
                             s_tp_mark_xy[s_tp_tour_i][1]);
                } else {
                    s_tp_tour_done = true;
                    ESP_LOGI(TAG, "tprobe tour: DONE (%d targets x %d taps)",
                             TP_MARK_N, TP_TOUR_TAPS);
                }
            }
        }
    }
    /* 🔴 2026-10-04 加 raw=(rx,ry)：**芯片原始坐标**。
     * 为什么要它：本行以前只有映射后的 (x,y)，于是「边缘不准」永远只能猜
     * （本页 2026-09-27 的注释就是猜"模组有效区小于整圆"，量不出小多少）。
     * 有了 raw 就能一步分开两种故障：
     *   · raw 本身就是缩着的（摸到屏幕边缘时 raw 到不了 0/359）⇒ **传感器物理覆盖**
     *     小于屏幕 ⇒ 用 `{tk<g>,<g>!` 反解增益；
     *   · raw 满量程而映射后不对 ⇒ **我们的 map_raw_to_lvgl 算错**。
     * `c=` 是相对圆心 (180,180) 的偏移；`t=` 是相对**最近靶心**的偏移（只在 DOWN 更新，
     * MOVE/UP 行里它是上一次 DOWN 的值）。raw 同样只在「读到按下」时刷新。 */
    uint16_t rawx = 0, rawy = 0;
    sdgoods_touch_get_raw(&rawx, &rawy);
    ESP_LOGI(TAG, "tprobe: %s (%3d,%3d) raw=(%3u,%3u) c=(%+d,%+d) t=(%+d,%+d) r=%3d "
                  "bbox x[%d..%d] y[%d..%d] tid=%d tgt=(%d,%d)",
             code == LV_EVENT_PRESSED ? "DOWN" : code == LV_EVENT_RELEASED ? "UP  " : "MOVE",
             (int)p.x, (int)p.y, (unsigned)rawx, (unsigned)rawy,
             (int)p.x - 180, (int)p.y - 180,
             s_tp_dx, s_tp_dy,
             (int)sqrtf((float)((p.x - 180) * (p.x - 180) + (p.y - 180) * (p.y - 180))),
             s_tp_min_x, s_tp_max_x, s_tp_min_y, s_tp_max_y,
             s_tp_tour_i, s_tp_mark_xy[s_tp_tour_i][0], s_tp_mark_xy[s_tp_tour_i][1]);
    tp_refresh();
}

/* 统计文本画在屏幕上 —— 🔴 串口日志在长采集窗口里会被 UART 缓冲吞掉
 *    （2026-09-27 实测发 'e' 开页后 sleep 120s 不读 ⇒ tprobe 一行都收不到），
 *    所以结论必须能从截图读出来。 */
static void tp_refresh(void)
{
    if (!s_tp_stat) {
        return;
    }
    lv_label_set_text_fmt(s_tp_stat,
                          "%s\n"
                          "TARGET #%d (%d,%d)  %d/%d\n"
                          "LAST dx=%+d dy=%+d",
                          s_tp_tour_done ? "TOUR DONE" : "TAP the ONE visible block",
                          s_tp_tour_i, s_tp_mark_xy[s_tp_tour_i][0],
                          s_tp_mark_xy[s_tp_tour_i][1],
                          s_tp_tour_cnt, TP_TOUR_TAPS,
                          s_tp_dx, s_tp_dy);
}

/* 🔴 2026-10-04：本页改挂在 `lv_scr_act()` 上（理由见 tp_open）。随之而来的新风险是
 *   **主页一旦重建**（refresh_home / 装完应用 / 换壁纸），LVGL 会把本层连同子对象一起删掉，
 *   而 `s_tp_layer` 等缓存指针就悬空了 ⇒ 下一次 'e' 会对已删对象 set_style（崩）。
 *   这个回调把指针清干净，并在**不是主动关**的时候打一条 WARN（否则"探针页自己没了"
 *   这件事在日志里完全看不见，只能靠用户说"屏幕上没有"）。 */
static bool s_tp_closing = false;      /* tp_close() 主动删时为 true */
static void tp_delete_cb(lv_event_t *e)
{
    (void)e;
    if (!s_tp_layer) {
        return;
    }
    s_tp_layer = NULL;
    s_tp_dot   = NULL;
    s_tp_stat  = NULL;
    for (int i = 0; i < TP_MARK_N; i++) {
        s_tp_mark[i] = NULL;
        s_tp_hit[i]  = false;
    }
    s_tp_tour_i = 0; s_tp_tour_cnt = 0; s_tp_tour_done = false;
    if (!s_tp_closing) {
        ESP_LOGW(TAG, "tprobe layer was deleted with the screen (home rebuilt?) — probe closed");
    }
}

static void tp_close(void)
{
    if (!s_tp_layer) {
        return;
    }
    s_tp_closing = true;
    lv_obj_del(s_tp_layer);        /* LV_EVENT_DELETE -> tp_delete_cb 会清指针 */
    s_tp_closing = false;
    s_tp_layer = NULL;
    s_tp_dot   = NULL;
    s_tp_stat  = NULL;
    /* 🔴 TP_MARK_N 而不是写死的 4：靶心从 5 个变 9 个后，写死的循环会漏清
     * s_tp_mark[4..8]（旧对象已随 s_tp_layer 一起删掉 ⇒ 变成悬空指针，
     * 下次打开按到那一格会在 tp_event_cb 里对已删对象 set_style ⇒ 崩）。 */
    for (int i = 0; i < TP_MARK_N; i++) {
        s_tp_mark[i] = NULL;
        s_tp_hit[i]  = false;
    }
    s_tp_tour_i = 0; s_tp_tour_cnt = 0; s_tp_tour_done = false;
    ESP_LOGI(TAG, "tprobe closed; taps=%d bbox x[%d..%d] y[%d..%d] last dx=%+d dy=%+d",
             s_tp_n, s_tp_min_x, s_tp_max_x, s_tp_min_y, s_tp_max_y, s_tp_dx, s_tp_dy);
}

static void tp_open(void)
{
    if (s_tp_layer) {
        return;
    }
    s_tp_min_x = s_tp_min_y = 999;
    s_tp_max_x = s_tp_max_y = -1;
    s_tp_n = 0;
    s_tp_dx = s_tp_dy = 0;

    /* 🔴 2026-10-04：挂 `lv_scr_act()`，**不是** `lv_layer_top()`。
     * 为什么（这一步花了一整轮才想明白）：截屏 sdgoods_screenshot.c:152 取的是
     *   `lv_scr_act()`，**拍不到 layer_top** ⇒ 探针页挂在 layer_top 时，
     *   「日志里 tprobe opened 明明白白、截回来却是主页」，而且两张图哈希不同、
     *   内容都是主页，**极容易被误读成"探针页没开 / 没渲染"**。
     *   挂到 act_scr 之后截屏就能自证（这对"手够不到屏幕"的验证是决定性的）。
     * 代价：主页重建时本层会被一并删掉 ⇒ 靠 tp_delete_cb 清指针并打 WARN。 */
    s_tp_layer = lv_obj_create(lv_scr_act());
    lv_obj_add_event_cb(s_tp_layer, tp_delete_cb, LV_EVENT_DELETE, NULL);
    lv_obj_set_size(s_tp_layer, 360, 360);
    lv_obj_set_pos(s_tp_layer, 0, 0);
    lv_obj_set_style_bg_color(s_tp_layer, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_tp_layer, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_tp_layer, 0, 0);
    lv_obj_set_style_pad_all(s_tp_layer, 0, 0);
    lv_obj_clear_flag(s_tp_layer, LV_OBJ_FLAG_SCROLLABLE);

    /* 参考环 r=178：72 颗 3x3 灰方块（每 5° 一颗）。普通 lv_obj 渲染，零风险。
     * 🔴 必须 clear CLICKABLE —— 默认主题的裸 lv_obj 可点，会抢走环附近的触摸。 */
    for (int i = 0; i < TP_RING_N; i++) {
        const float ang = (float)i * 6.2831853f / TP_RING_N;
        lv_obj_t *m = lv_obj_create(s_tp_layer);
        lv_obj_remove_style_all(m);
        lv_obj_set_size(m, 3, 3);
        lv_obj_set_pos(m, (lv_coord_t)(180 + 178 * cosf(ang)) - 1,
                          (lv_coord_t)(180 + 178 * sinf(ang)) - 1);
        lv_obj_set_style_bg_color(m, lv_color_hex(0x666666), 0);
        lv_obj_set_style_bg_opa(m, LV_OPA_COVER, 0);
        lv_obj_clear_flag(m, LV_OBJ_FLAG_CLICKABLE);
    }

    /* 跟随手指的白点（10x10）：只做显示，不抢事件。 */
    s_tp_dot = lv_obj_create(s_tp_layer);
    lv_obj_remove_style_all(s_tp_dot);
    lv_obj_set_size(s_tp_dot, 10, 10);
    lv_obj_set_style_radius(s_tp_dot, 5, 0);
    lv_obj_set_style_bg_color(s_tp_dot, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_tp_dot, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_tp_dot, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_tp_dot, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *t = lv_label_create(s_tp_layer);
    lv_label_set_text(t, "Touch Probe");
    lv_obj_set_style_text_font(t, &si_yuan_black_icon_16, 0);
    lv_obj_set_style_text_color(t, lv_color_white(), 0);
    /* 🔴 2026-10-16：y=40 是 16px 时代的排版。方块放大到 36 后，上侧的
     *   环带靶（中心 y=28 ⇒ 10..46）与内圈靶（y=80 ⇒ 62..98）会把顶部挤满
     *   ⇒ 文字下移到圆心上方那条**永久空带**（内圈上靶底 98 .. 正中靶顶 162）。 */
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 112);

    lv_obj_t *hint = lv_label_create(s_tp_layer);
    lv_label_set_text(hint, "TOUR: 1 block - tap 6x, then auto-next");
    lv_obj_set_style_text_font(hint, &si_yuan_black_icon_14, 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(0x8E8E93), 0);
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 134);

    /* 13 个靶心：外圈 4（黄）量够不够得到屏边 / 内圈 4（青）量增益 / 中圈 4（橙）量环带 /
     * 正中（绿）判轴心。
     * 🔴 比 r=178 参考环更实在：手指照靶心按 ⇒ 屏上直接读出 dx/dy 偏差。
     * 尺寸 2026-10-04 从 8/12 放大到 16/18：8px 太小，手指**根本对不准靶心**
     *   （对不准就量不出偏差，量测就白做了）。尺寸不影响判据 —— 脚本与固件
     *   都按**靶心中心**算偏差，方块只负责"看得见、点得着"。
     * 🔴 2026-10-16 再放大到 TP_MARK_SZ=36（对照轮，见该宏）—— 注意上面那句
     *   "尺寸不影响判据"只在**探针层全屏吃事件**的前提下成立：这里放大的是
     *   **可视方块**，不是热区；本轮测的是"人瞄得准不准"，不是"点不点得中"。 */
    for (int i = 0; i < TP_MARK_N; i++) {
        const int is_mid   = (i == TP_MARK_N - 1);
        const int is_inner = (i >= 4 && i < 8);
        const int is_band  = (i >= 8 && i < 12);   /* 🔴 2026-10-15 中圈 r=152 = 环带 */
        const int sz = TP_MARK_SZ;
        lv_obj_t *m = lv_obj_create(s_tp_layer);
        /* 🔴🔴 顺序不能反（2026-10-04 踩，白费一轮）：lv_obj_remove_style_all() 删的是
         *   **局部样式**（`lv_obj_remove_style(obj, NULL, LV_PART_ANY|LV_STATE_ANY)`），
         *   而 lv_obj_set_size()/lv_obj_set_pos() 恰恰**就是写局部样式**
         *   （lv_obj_set_pos → lv_obj_set_style_x/y(...,0)；set_size → set_style_width/height(...,0)）
         *   ⇒ 先 set 再 remove，宽高与坐标会被**一起抹掉**，方块退化成 0×0 完全不可见，
         *     而"不可见"在日志里毫无痕迹（事件照样上报）⇒ 表现就是用户说的
         *     「屏上只看到一块绿色，点不到别的靶」。
         *   同文件上面的参考环顺序是对的（remove → set），所以那 72 颗灰点没事。 */
        lv_obj_remove_style_all(m);
        lv_obj_set_size(m, sz, sz);
        lv_obj_set_pos(m, s_tp_mark_xy[i][0] - sz / 2, s_tp_mark_xy[i][1] - sz / 2);
        lv_obj_set_style_radius(m, 2, 0);
        lv_obj_set_style_bg_color(m, is_mid    ? lv_color_hex(0x34C759)   /* 绿：正中 */
                                    : is_inner  ? lv_color_hex(0x00C7BE)  /* 青：内圈 r=100 */
                                    : is_band   ? lv_color_hex(0xFF9500)  /* 橙：中圈 r=152 · 环带 */
                                                : lv_color_hex(0xFFCC00), /* 黄：外圈 r=176 */
                                  0);
        lv_obj_set_style_bg_opa(m, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(m, 0, 0);
        lv_obj_set_style_pad_all(m, 0, 0);
        lv_obj_clear_flag(m, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_move_foreground(m);
        s_tp_mark[i] = m;
    }

    /* 🔴 单靶巡礼起点：只让 0 号可见（其余 hide）—— 见 TP_TOUR_TAPS 的说明。
     * 取证期可用 TP_DEBUG_START_TID 直接停在指定靶（见该宏）。 */
    s_tp_tour_i    = (TP_DEBUG_START_TID >= 0 && TP_DEBUG_START_TID < TP_MARK_N)
                     ? TP_DEBUG_START_TID : 0;
    s_tp_tour_cnt  = 0;
    s_tp_tour_done = false;
    tp_tour_apply(s_tp_tour_i);

    /* 统计标签：36px 方块后改画在圆心**下方**空带（正中靶底 198 .. 内圈下靶顶 262），
     * 原来的 y=96 会被内圈上靶（62..98）与正中靶（162..198）夹住、又被文字占满。 */
    s_tp_stat = lv_label_create(s_tp_layer);
    lv_obj_set_style_text_font(s_tp_stat, &si_yuan_black_icon_14, 0);
    lv_obj_set_style_text_color(s_tp_stat, lv_color_white(), 0);
    lv_obj_align(s_tp_stat, LV_ALIGN_TOP_MID, 0, 206);
    tp_refresh();

    /* 🔴 2026-09-27：中心不放 EXIT 按钮了 —— 正中靶心才是判定「坐标转置」的关键一击，
     *    按钮会挡住它、而且一按就把探针页关掉（反而拿不到上报坐标）。
     *    关闭统一走串口 'e'（debug_open_tprobe_async 里的 toggle）。 */

    /* 整层吃事件（环点/白点/文字都已 clear CLICKABLE）⇒ 任意位置按下都报到本层。 */
    lv_obj_add_event_cb(s_tp_layer, tp_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_tp_layer, tp_event_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_tp_layer, tp_event_cb, LV_EVENT_RELEASED, NULL);

    lv_obj_move_foreground(s_tp_layer);
    ESP_LOGI(TAG, "tprobe opened: trace the edge (log only, no screenshot needed)");
}

static void debug_open_tprobe_async(void *p)
{
    (void)p;
    if (s_tp_layer) {
        tp_close();          /* 再发一次 'e' = 关（不碰触摸也能退） */
        return;
    }
    sdgoods_cc_close();
    tp_open();
}

void sdgoods_cc_debug_touchprobe_open(void)
{
    /* console 任务（4KB 栈）不得同步建对象树 —— 统一投递 LVGL 线程。 */
    sdgoods_lvgl_post(debug_open_tprobe_async, NULL);
}

void sdgoods_cc_debug_open(int which)
{
    /* 串口命令来自 console RX 任务 ⇒ 必须投递到 LVGL 线程执行。
     * ⚠️ 用 sdgoods_lvgl_post()（不是 lv_async_call）：后者会与 LVGL 线程并发改
     *    同一条无锁定时器链表 ⇒ 崩溃，详见 sdgoods_lvgl.h。 */
    /* 关闭的功能连 debug 入口一起摘掉 —— 否则这条引用链会让本该被 gc-sections
     * 剔除的页面函数留在 ELF 里（种子版控制中心踩过，这里同理解）。 */
    void (*fn)(void *) = debug_open_cc_async;
#if SDGOODS_CC_DATA
    if (which == 1) fn = debug_open_data_async;
#endif
#if SDGOODS_CC_BATTERY
    if (which == 2) fn = debug_open_volt_async;
#endif
#if SDGOODS_CC_AUDIO
    if (which == 3) fn = debug_open_slider_async;
#endif
#if SDGOODS_CC_BRIGHTNESS
    if (which == 4) fn = debug_open_bri_async;
#endif
#if SDGOODS_CC_NETWORK
    if (which == 5) fn = debug_open_wifi_async;
    if (which == 8) fn = debug_open_wifi_dlg_async;
    if (which == 9) fn = debug_open_wifi_reconnect_async;
#endif
    if (which == 6) fn = debug_open_kb_async;
    if (which == 7) fn = debug_open_kb_text_async;
    if (which == 10) fn = debug_open_kb_long_async;
    if (which == 11) fn = debug_open_set_async;
#if SDGOODS_CC_DEVICE
    if (which == 12) fn = debug_open_device_async;
#endif
#if SDGOODS_CC_LANGUAGE
    if (which == 13) fn = debug_open_lang_async;
#endif
    sdgoods_lvgl_post(fn, NULL);
}

void sdgoods_cc_open_wifi(void)
{
    /* 与调试键 'n'（which=5）**共用同一条实现**：cc_close → cc_open → open_set → open_wifi。
     * 抄一份"只开网络页"的写法看着更直接，但那样以后改页面栈（例如网络页不再挂在设置页
     * 下面、或者一级页多一层）就会出现两条不一致的路径，而且只在其中一条上现形。
     * ⚠️ 之所以要 `open_set()`：网络页的返回（wifi_back）是回到设置页，
     *    不先把设置页建出来，用户从网络页返回会看到**一级页**（层级跳空）。 */
    sdgoods_lvgl_post(debug_open_wifi_async, NULL);
}

static void tap_data(void *ud) { (void)ud; ESP_LOGI(TAG, "tap: Data");       on_data_click(NULL); }

static void on_data_click(lv_event_t *e)
{
    (void)e;
    lv_async_call(open_data_async, NULL);
}

static void tap_wifi(void *ud) { (void)ud; ESP_LOGI(TAG, "tap: Network");    on_wifi_click(NULL); }

/* ---- 设置二级页 -----------------------------------------------------------
 * 2026-09-26 用户口径：控制中心一级只留「设置 / 关于 / Power」三个键，
 * 声音、亮度、数据、电池四项收进「设置」的二级页。二级页沿用控制中心原有的
 * 两行圆按钮布局（上排 3 + 下排 1），几何坐标与现有一级页完全沿用（已验证在圆内）。
 * 各项动作直接复用已有的 tap_* 适配器（它们内部都走 lv_async_call 延到下一拍执行，
 * 避免在输入事件回调里同步改对象树）。 */

static void set_back(void)
{
    /* 自证：设置页**只被左缘右滑**收掉时也留痕（`cc: page: settings` 的对应关闭事件）。
     * 见 sdgoods_cc_close() 开头那条的理由 —— 缺了「谁关的」这一半，
     * 「页面没了」就会被误读成「设置页那枚键点不中」。 */
    if (s_set) {
        ESP_LOGI(TAG, "cc: page: settings closed (back)");
    }
    if (s_set) {
        lv_obj_del(s_set);
        s_set = NULL;
    }
    /* 🔴 这里**不能**把 s_cc_icon_n 归零：一级控制中心那三个按钮没有被销毁，
     * 它们仍指着 [base, base+3) 的静态画布槽。归零只会让「下次进设置」重新从 0 分配，
     * 于是设置页的 Volume/Brightness/Data 又写回一级页的槽 —— 图标串味的老 bug。
     * 计数就停在本页末尾即可：open_set() 每次都会重新设回 base+3。 */
}

/* 设置页两排圆键的键心 y（2026-10-23：130/230 → **136/250**，节距 100 → 114）。
 * 唯一取值处 —— 六只键 + 注释里的圆内校验都按这两个宏算，别再散落成字面量。
 * 依据是 `CC_GEO_*` 三条（不是"267 天条"，那条已作废）：键块仍以 y=180 为心、
 * 下排 caption 止于 307、最远角 152.8 < 176。 */
#define SET_ROW_CY1  136
#define SET_ROW_CY2  250

static void open_set(void)
{
    if (s_set) {
        lv_obj_del(s_set);
        s_set = NULL;
    }
    lv_obj_t *scr = lv_scr_act();
    s_set = lv_obj_create(scr);
    lv_obj_set_size(s_set, 360, 360);
    lv_obj_set_pos(s_set, 0, 0);
    lv_obj_set_style_bg_color(s_set, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_set, LV_OPA_COVER, 0);   /* 不透明：独立二级页 */
    lv_obj_set_style_border_width(s_set, 0, 0);
    lv_obj_set_style_pad_all(s_set, 0, 0);
    lv_obj_clear_flag(s_set, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(s_set);

    lv_obj_t *t = lv_label_create(s_set);
    lv_label_set_text(t, SDG_T("设置", "Settings"));
    lv_obj_set_style_text_font(t, &si_yuan_black_icon_16, 0);
    lv_obj_set_style_text_color(t, lv_color_white(), 0);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 40);   /* 与其它二级页标题同高 */

    /* 图标槽从「一级页之后」重新分配，绝不回到 0 —— 一级页那 3 个按钮没被销毁、
     * 仍指着 [base, base+3) 的画布槽，回落就会把它们的图标就地改写掉（见 s_cc_icon_base 注释）。
     * 设置页 **6 键**（2026-09-27 加「网络」、2026-09-29 加「设备」、2026-10-02 删「电池」、
     * 2026-10-06 加「语言」）⇒ 用到 base+3..base+8，池子 CC_ICON_SLOTS(9) 正好用完。
     * ⚠️ 加第 7 键时必须**同时**做三件事：CC_ICON_SLOTS +1、这里的最远处核对、下排几何重算。 */
    s_cc_icon_n = s_cc_icon_base + 3;

    /* 点按守卫上下文：设置页 6 只按钮从一级页之后重新分配（不清零 ⇒ 一级页的槽仍安全）。
     * 🔴 不重设这里就会踩「第二次打开设置页，按钮全绑同一个槽」的 bug（见 CC_BTN_MAX 注释）。 */
    s_btn_ctx_n = s_btn_ctx_base + s_btn_l1_n;

    /* 两行布局（x / 直径 68 与一级页同源，圆内几何已验证）：
     *   上排：Volume / Brightness / Data（x = 84 / 180 / 276，cy = SET_ROW_CY1 = **136**）
     *   下排：Network / Device / Language（x = 84 / 180 / 276，cy = SET_ROW_CY2 = **250**）
     * 🔴 下面这两行是 2026-10-23 之前的旧值（cy 130/230、节距 100），保留作沿革记录，
     *    **不要再拿它们算几何**：当年的理由是"按钮块上下居中"，而居中的代价是两排
     *    只隔 9px —— 指尖接触面 63~79px，一次按压同时压到两排边角，用户读作"按了没反应"。
     *    现在改成"按**目标间距 ≥ 接触面**铺"：节距 114，净空 23px（见 SET_ROW_CY* 的注释）。
     *    · 旧：上排 cy 130、下排 cy 230（圆心距 100 ⇒ caption 底 187 / 下排顶 196，净空 9px）
     *    · 新：上排 cy 136、下排 cy 250（圆心距 114 ⇒ caption 底 193 / 下排顶 216，净空 23px）
     * 🔴 下排 x 沿革：
     *   2026-10-02（用户删「Battery」键）：删键后若把 Network/Device 留在 x=180/276，
     *     下排就从 x=180 起 ⇒ 整块偏右，与「靠左」口径正好相反。两键各左移一格到 84/180。
     *   🔴 **2026-10-06 撤回上面那次左移**（语言包 P6 加「Language」键）：下排重新变成三只，
     *     若仍按「左移两格」摆就是 84 / 180 / 276（第三只落在 276）—— 与上排 276 对齐，
     *     整块也重新变回**左右对称**（3+3）。这不是"退回旧写法"，而是"约束变了"：
     *     当年左移的前提是"下排只剩两只"。⇒ 判据是「下排键数」，不是「哪个键在第一格」。
     * （旧 cy 130/230 那一版曾按"半径 180 的物理圆"校验过，全部 ✓；**现行判据是
     *   R≤176 + 命中≥56 + 下缘≤326**，当年那种"贴到 163.8"的算法已经不适用，
     *   现行数值见下面 2026-10-23 那一段。）
     * 行距：上排 caption 底 = 136+34+6+17 = 193，下排按钮顶 = 216 ⇒ 净空 **23px**，不遮挡。
     * 🔴 2026-10-23 重排（`CC_GEO_*` 那三条）：两排键心 **130/230 → 136/250**，
     *    节距 100 → **114**。理由是原来上下两排只隔 9px（caption 底 187 / 下排顶 196），
     *    而指尖接触面 63~79px ⇒ 一次按压会同时压到两排的边角，用户读作"按了没反应"。
     *    这不是"恢复了 267 天条的余量"——那条已作废（面板覆盖全屏，见 `CC_GEO_*` 宏头），
     *    而是按**目标间距 ≥ 接触面**重铺：
     *      · 键块 102..284（68×2 + 节距 114），仍以 y=180 为心；
     *      · 下排 caption 底 = 250+34+6+17 = **307**，距底部横条上沿 331.5 还有 24px；
     *      · 最远角：按钮 (276,250) → √(96²+70²)+34 = **152.8** ✓ <176；
     *        caption (248,307) → √(68²+127²) = **144.1** ✓ <176。
     *  ⚠️ 68 直径的圆键有效最短边已是 68 > 56 ⇒ **不需要**再补命中区（别顺手加外扩：
     *     三只并排 68 + 缝 28，每边 +6 就会互相吃掉 8px）。 */
#if SDGOODS_CC_AUDIO
    make_round_btn(s_set, 84,  SET_ROW_CY1, 68, CC_ICON_VOL,  SDG_T("声音", "Volume"),     tap_vol,  NULL);
#endif
#if SDGOODS_CC_BRIGHTNESS
    make_round_btn(s_set, 180, SET_ROW_CY1, 68, CC_ICON_BRI,  SDG_T("亮度", "Brightness"), tap_bri,  NULL);
#endif
#if SDGOODS_CC_DATA
    make_round_btn(s_set, 276, SET_ROW_CY1, 68, CC_ICON_DATA, SDG_T("数据", "Data"),       tap_data, NULL);
#endif
    /* 2026-09-27 用户口径：设置页第 5 个键「网络」= Wi-Fi 发现 + 连接流程（见 open_wifi）。
     * 2026-10-06 起回到下排**第 1 格**（x=84）—— 与上面那次"左移"数值相同，但**理由不同**：
     * 现在是"下排三只里的第一只"，不再是"两支里靠左的那支"。
     * 圆内校验见上面 2026-10-23 那一段（下排已从 230 挪到 250，旧算式的结论不再成立：
     *   键心 (84,250) → √(96²+70²)+34 = **152.8** ✓ <176；caption (56,307) → 144.1 ✓）。
     * ⚠️ 图标槽：这里用到第 4 个槽（base+3）；网络页内部改用**文字按钮**，
     *    不占图标槽（见 open_wifi 的 s_wifi_ctx 说明）。 */
#if SDGOODS_CC_NETWORK
    make_round_btn(s_set, 84,  SET_ROW_CY2, 68, CC_ICON_WIFI, SDG_T("网络", "Network"), tap_wifi, NULL);
#endif
    /* P2：「设备」键 —— 配对码输入 / MAC / 配对状态 / 解绑 + 清空（见设备页那一节）。
     * 2026-10-06 起排在下排第 2 格（x=180）。
     * 圆内校验：(180,230) 距圆心 50 + r34 = 84 ≪ 180 ✓；caption "Device" 左下角约
     *   (152,287)，距圆心 sqrt(28²+107²) = 110.6 ✓ < 180。
     * 🔴 2026-09-29 改回**圆形图标键**（用户口径：「我们设备是一个圆形的徽章，所以在设置里的
     *    Device 改为一个圆形徽章的图标，名称是 Device」）：
     *      · 图标 = CC_ICON_DEV（实心圆盘 + 右上角斜置挂片，见 cc_icon_draw 那个 case；
     *        造型当日按用户给的参考图 PIC/dev.png 定稿，**别看旧的「圆环 + 挂绳小环」描述**）；
     *      · caption 仍是 "Device"（用户明确给了名字）；
     *      · 当年它退化成 make_text_btn 的唯一原因是「图标池 8 槽被 3+5 占满」，故当日把
     *        池子 8 → 9；2026-10-02 随「删电池键」收回 8；**2026-10-06 语言包 P6 又扩到 9**
     *        （加「Language」键）。⇒ 约束始终是「同屏图标数 ≤ CC_ICON_SLOTS」，不是槽号。
     * 沿革（别退回旧写法）：更早是 make_text_btn + 手工补 LV_RADIUS_CIRCLE（只治外观，
     *    不改命中窗口）；再往前是默认圆角的方块，摆在 5 枚圆键里像个没做完的控件。 */
#if SDGOODS_CC_DEVICE
    make_round_btn(s_set, 180, SET_ROW_CY2, 68, CC_ICON_DEV, SDG_T("设备", "Device"), tap_device, NULL);
#endif
    /* P6：「语言」键（2026-10-06，docs/LANGUAGE_PACK_PLAN.md §6 的 P6）。
     * 语义 = 一个**语言开关**，不是"语言包管理器"：两行单选（English / 简体中文），
     * 选中文时若本地没有包就当场下载，装好后提示重启生效（见 open_lang 那一整节）。
     *
     * 🔴 为什么它必须是**图标**键（而不是像网络页那样用文字按钮）：
     *    设置页 6 个键里 5 个已经是圆图标键，剩一个文字按钮会被看成两种控件混排；
     *    而加这一个图标键的代价就是 CC_ICON_SLOTS 8→9（+9216 B BSS，见上面那段的沿革）。
     * 🔴 caption 用 SDG_T：中文模式下这排按钮应该显示「设置 / 声音 / 亮度 / …」。
     *    ⚠️ 但**图标永远画得出来**（纯几何），而 caption 的中文依赖语言包 ——
     *       这正是"字库没装时界面仍然可用"的关键：文字会退化成方框提示"该装包了"，
     *       而**入口本身**（图标 + 位置）不受影响。 */
#if SDGOODS_CC_LANGUAGE
    make_round_btn(s_set, 276, SET_ROW_CY2, 68, CC_ICON_LANG, SDG_T("语言", "Language"), tap_lang, NULL);
#endif

    make_bottom_hint(s_set, HINT_CY_CC);

    /* 从底部横条处上滑 → 直接返回主页（关掉设置页 + 一级控制中心） */
    sdgoods_swipe_page_bind(s_set, set_back, sdgoods_cc_close_anim);
    /* 从最左边起手左→右滑 → 只关设置页、回到一级控制中心 */
    sdgoods_tap_normalize(s_set);

    /* 自证（真机验收靠它判「现在在哪一页」）：
     * 判据一律建在**日志**上，不建在「屏幕上应该是什么」—— 打开串口就常有幻触，
     * 一次上滑就能把 CC 关掉，截图里看到的是主页而脚本自己毫无察觉（2026-09-29 踩）。 */
    ESP_LOGI(TAG, "cc: page: settings");
}

static void open_set_async(void *p) { (void)p; open_set(); }

/* ==========================================================================
 * ---- 「语言」二级页（P6：English / 简体中文 单选 + 下载 + 重启生效）--------
 *
 * 2026-10-06 落地（方案 docs/LANGUAGE_PACK_PLAN.md 的 §4 流程图 + §6 的 P6 行）。
 *
 * 这一页解决的是**用户侧**的那一步：出厂固件默认英文、**不内嵌中文字体**
 * （省下 323.7 KB），所以"会不会中文"取决于"下没下过那 ~102 KB 的语言包"。
 * 本页就是那个开关 —— 两行单选（上下居中，2026-10-06）、按需下载、装好自动重启。
 * 🔴 ［立即重启］键已删（2026-10-06 用户口径）：下载/切换成功后 1.5s 自动重启，
 *    页面已关则只落盘、下次开机生效（见 lang_commit / lang_autorestart_arm）。
 *
 * ---------------------------------------------------------------------------
 * 🔴 本页与「网络」「设备」两页最大的不同：它会**改变后续所有页面的字体**
 * ---------------------------------------------------------------------------
 * 语言包加载（`sdg_fontpack_load_lang`）会 `lv_font_load()` 出两个堆字体对象，
 * 并把 `sdg_ui_font_14/16` 改指过去。于是"换语言"在本文件里被**刻意切成两段**：
 *   · 本页只做「把包弄到盘上 + 写 NVS 设置」——**一个字体指针都不碰**；
 *   · 真正的换字体发生在**重启之后**的开机早期（`sdg_fontpack_init()`），
 *     那时屏上还没有任何对象 ⇒ 根本没有 use-after-free 的窗口。
 * ⇒ 这就是为什么本页永远只说「重启后生效」，而不做"热切换"。
 *   热切换要满足"先把**所有**引用旧字体的界面删掉 → unload → load → 重建"，
 *   而"所有界面"包括主页、共享键盘、控制中心各页、以及**别的 app 的屏** ——
 *   在控制中心这个位置根本管不到那些（方案 §4 选"重启生效"正是这个理由）。
 *
 * ---------------------------------------------------------------------------
 * 状态机（四个状态，全在下面这几个 static 上）
 * ---------------------------------------------------------------------------
 *   IDLE      s_lang_busy=false、进度条隐藏、状态行 = 当前语言 / 包可用性
 *   DOWNLOAD  s_lang_busy=true、进度条可见、两行单选**吞掉点击**（不灰化，理由见 lang_apply）
 *   VERIFY    同上，进度条满格，状态行 = "正在校验并写入…"
 *             （落盘 ~620 ms 里百分比**不动** ⇒ 不换句话界面会像卡死）
 *   DONE/FAIL 进度条收起。成功 ⇒ 写 NVS +「重启后生效」+ **1.5s 自动重启**
 *             （［立即重启］键已删，2026-10-06 用户口径）；
 *             失败 ⇒ 状态行人话原因，**语言不变**（两行高亮原地不动）
 *
 * ---------------------------------------------------------------------------
 * 🔴 两条最容易写错的地方（都写成注释钉在代码旁边）
 * ---------------------------------------------------------------------------
 * ① **页面可能在下载飞行途中被用户关掉**（左缘右滑 / 底部上滑）。所以每个 `*_async`
 *    回调第一件事都是判 `s_lang` 还在不在：还在就更新界面，不在就只做"与界面无关"
 *    的那半（写 NVS）。少了这一步，那条 `lv_label_set_text` 就是**对已销毁对象写** ——
 *    症状是"偶尔崩"，最难查的一类。
 * ② **成功那一刻取词必须发生在 `sdg_i18n_set()` 之前**。`SDG_T()` 按**当前**语言取词，
 *    而这一刻要显示的是"接下来会变成什么语言"；先 set 再取词，切到中文时会取到中文文案，
 *    而**语言包还没加载**（要重启才加载）⇒ 用户看到的最后一行字全是方框。
 * ========================================================================== */

/* 弱符号：下载编排的实现在**应用层**（main/sdgoods_fontpack_fetch.c）。
 * 派生最小体积工程（HELLOAPP / 2046 / CALC）里没有那个文件 ⇒ 这两个符号是 NULL，
 * 本页自动降级成「本固件不支持下载」，而不是链接失败。
 * 约定与「设备」页那三只 devlink 弱符号完全一致（回调类型定义在 sdgoods_fontpack.h）。 */
extern esp_err_t sdgoods_fontpack_fetch(const char *lang,
                                        sdg_fontpack_progress_cb_t cb, void *ud)
                                        __attribute__((weak));
extern bool sdgoods_fontpack_installed(const char *lang) __attribute__((weak));

#define CC_LANG_ZH    "zh"    /* 与平台端点 `/devices/me/font-pack?lang=` / 容器 lang[8] 同口径 */

/* 页内几何（判据是 `CC_GEO_*` 那三条：角点 <176、命中 ≥56、下缘 ≤326）：
 *   标题      TOP_MID y=40（16px 行高 20 ⇒ 占 40..60）
 *   两行单选  240×**56**，cy = **120 / 200** ⇒ y 92..148 / 172..228
 *             🔴 2026-10-23：44 高 → **56**（44 = 指尖接触面 63~79 的三分之二，
 *             是那批"点不准"的目标之一）。同时把两行**拉开到 24px 净空**，
 *             原来是 8px —— 接触面比 8 大得多，一次按压会同时压到两行，
 *             用户看到的行为是"点英文却选中了中文"。
 *             组不再"居中于屏心 y=180"（现在中心 160）：居中与"≥56 + 24 净空"
 *             在 132..228 这段里放不下，只能让位给可点性。
 *             （2026-10-06 用户口径「英文和中文两个按钮上下居中显示」仍尽量保留观感：
 *               两行合成一块 92..228，块心 160，距屏心 20px。）
 *   状态行    TOP_MID y=252，宽 300（14px 行高 17 ⇒ 占 252..269，在按钮组下方 **24px**）
 *   进度条    200×8 @ (80,276)（2026-10-24 随状态行一起下移，避免与它重叠）
 *   底部横条  HINT_CY_CC = 336（make_bottom_hint 画，尺寸 36×5 ⇒ y 334..339）
 *   · 单选行 (300, 92)：  dx120 dy88 → 148.8 ✓ ；(300, 228)：dx120 dy48 → 129.2 ✓
 *   · 状态行 (330,269)：  dx150 dy59 → 161.0 ✓
 *   · 进度条 (280,284)：  dx100 dy104 → 144.3 ✓
 * ⇒ 全部 < 176。**再加一行控件就要重算这一段**（这是本页唯一容易失控的地方）。 */
#define LANG_ROW_W      240
#define LANG_ROW_H      56
#define LANG_ROW_CY1    120
#define LANG_ROW_CY2    200
/* 🔴 2026-10-24 用户口径：「最底下的当前语言的文案和上方按钮的间距，要和英文按钮和
 *    中文按钮之间的间距一致」。
 *    两行按钮的净空 = (CY2 − H/2) − (CY1 + H/2) = 172 − 148 = **24**
 *    ⇒ 状态行顶边必须落在 228 + 24 = **252**（原来是 240，只有 12）。
 *    ⚠️ 连带：状态行 14px 行高 17 ⇒ 现在占 252..269，而进度条原在 264..272 ⇒ **重叠**，
 *       进度条同步下移到 **276**（276..284，与状态行留 7px）。
 *    ⚠️ 圆内校验（新位置）：状态行 (330,269) → dx150 dy59 → 161 ✓；
 *       进度条右角 (280,284) → dx100 dy104 → 144 ✓ —— 仍全部 < 176。
 *    ⚠️ 状态行同时承担「当前语言 / 下载百分比 / 失败原因」三种文案，三种都在这一行，
 *       所以只需保证**行顶**对齐；再往下加控件必须重算这一段。 */
#define LANG_STATUS_Y   252
#define LANG_STATUS_W   300
#define LANG_PROG_X     80
#define LANG_PROG_Y     276
#define LANG_PROG_W     200
#define LANG_PROG_H     8

static lv_obj_t *s_lang          = NULL;   /* 本页根对象（挂在 lv_scr_act() 上，与其它二级页同级） */
static lv_obj_t *s_lang_row_en   = NULL;
static lv_obj_t *s_lang_row_zh   = NULL;
static lv_obj_t *s_lang_status   = NULL;   /* 状态 / 进度 / 失败原因，三态共用这一行 */
static lv_obj_t *s_lang_prog_trk = NULL;   /* 进度条轨道 */
static lv_obj_t *s_lang_prog_fil = NULL;   /* 进度条填充（宽度 = 百分比） */
/* ［立即重启］键已删（2026-10-06 用户口径）：下载/切换成功后 1.5s 自动重启，
 * 不再给手动重启入口 —— 见 lang_autorestart_arm() 与 lang_restart_now()。 */
/* 🔴 volatile：下载任务在收尾时清它（见 lang_dl_task 的说明），LVGL 线程读它。
 *    一个 bool 的跨任务读写在这里是**可接受**的：最坏情形只是"多吞/少吞一次点击"，
 *    不会导致对象树错乱。写成普通 bool 也不会出别的岔子，标 volatile 是为了让下一个人
 *    一眼看出"这是跨任务的"。 */
static volatile bool s_lang_busy = false;

/* 「下载/切换成功 → 自动重启」的一次性定时器句柄（见 lang_autorestart_arm）。
 * 🔴 关页必须撤掉它（lang_close）：用户主动返回 = 「我现在不想重启」，
 *    语言已经落盘、下次开机生效；在他已经离开的页面上继续倒计时并重启，
 *    是"我明明点了返回它却自己重启了"那种最招骂的行为。 */
static lv_timer_t *s_lang_restart_timer = NULL;
#define LANG_AUTORESTART_MS 1500   /* 留给人看清状态行的时间；想快就点「立即重启」 */

/* 本页自己的点按上下文池（两行单选 + 重启键 = 3，取 4 留余量）。
 * 🔴 **不与 s_btn_ctx 混**：那张池按「一级页 3 + 设置页 6」编号，本页是叠在它们之上的
 *    第三层；混用就会出现"几个活着的对象抢同一个槽、后绑的赢 ⇒ 点 A 触发 B"。
 *    各页各用各的池是本文件的既定约定（s_mute_ctx / s_wifi_ctx / s_dev_ctx 都这么办）。 */
#define LANG_CTX_N 3   /* 两行单选（2026-10-06 起［立即重启］键已删） */
static sdgoods_tap_ctx_t s_lang_ctx[LANG_CTX_N];

/* 下载任务入参。**静态**而不是堆：同一时刻只允许一个语言下载（s_lang_busy 守卫），
 * 所以没必要为本页引入一条 malloc 失败路径（本文件至今零动态分配）。 */
static char s_lang_job[SDG_FONTPACK_LANG_MAX];

/* 语言包下载任务的**栈大小**。
 *
 * 🔴🔴 2026-10-12 真机定案：**从语言页下中文包必崩**，根因是这条链的栈不够。
 *    事故现象（用户报「launcher 无法切换中文语言包」）：
 *        tap 简体中文 → 进度条走 → `devlink: stream done: recv=136790 status=200`
 *        → **Guru Meditation (LoadProhibited)** → 重启 → 还是英文。
 *    崩溃链（addr2line）：
 *        lang_dl_task → sdgoods_fontpack_fetch → sdg_fontpack_install → fp_dir
 *        → sdgoods_appdata_begin → esp_vfs_mkdir → f_mkdir → … → esp_partition_read
 *        → get_buffer_malloc → heap_caps_get_largest_free_block
 *        → tlsf_walk_pool → block_size  ← 崩在**遍历堆**（`EXCVADDR 0xc1d3a52c`）
 *    ⚠️ 判据是「崩在堆遍历」，**不是**「Stack overflow」：FreeRTOS 的 canary 默认只在
 *       上下文切换时查，溢出早在下一拍之前就把**相邻堆块**写坏了 ⇒ 别去等那句 panic
 *       日志（本轮就是被"没看到 stack overflow"误导，白绕了一圈）。
 *    为什么会溢出：栈走的是 `DEV_NET_TASK_STACKS = {8192, 6144}` 阶梯，而
 *       **"语言页开着"这一件事本身就把内部 DRAM 吃到只够 7680 B**（实测
 *       `HEAP[after-cmd+devlink] int_largest=7680` < 8192）⇒ 8192 档**必然失败**
 *       ⇒ 静默落到 6144 档 ⇒ 溢出。**6144 B 装不下** TLS 收尾 + cJSON + 装包 + FATFS 写。
 *    铁证（同一条 `sdgoods_fontpack_fetch()`，只差栈大小）：
 *       · `{fnd:zh!` → `fnp_fetch_task`（`xTaskCreate` 写死 **8192**）→ `fetch -> ESP_OK` ✅
 *       · 语言页 → `lang_dl_task`（落到 **6144**）→ 崩 ❌
 *    ⇒ 只能给足 8 KB，且**不能再走 `DEV_NET_TASK_STACKS` 阶梯** ——
 *      那一档的下限是"建得起"，而本任务的下限是"8 KB 跑得完"，两件事。
 *
 * 🔴🔴 为什么是 **PSRAM** 而不是"静态 8 KB"（这条弯路已走过、别重走）：
 *    先试过 `static StackType_t s_stack[8192]` + `xTaskCreateStatic`，功能上确实好了
 *    （下载/装包/切换全通），但**代价是内部 DMA 内存**：`int_free` 15279→9063、
 *    `dma_free` 7579→**1363** ⇒ LCD 的 bounce buffer 不够用 ⇒ 真机刷出
 *    `lcd: draw_bitmap NO_MEM retry (bounce alloc tight)` + `draw_bitmap FAILED`
 *    （2.1.74 两份日志共 **92** 次失败；2.1.72/2.1.73 的六份日志**零**次）
 *    ⇒ **开机动画/界面都画不出来**，比原 bug 更糟。已回退。
 *    PSRAM 栈不占内部 DRAM（PSRAM 空 4.3 MB），也不受运行期碎片影响。
 *    ⚠️ IDF 侧前提：`CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY=y` +
 *      `CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM=y`（本工程都已开；lwip 的
 *      TCP/IP 任务就是 PSRAM 栈）。删这俩开关会让本任务建不起来。
 * 🔴🔴 栈**必须**在内部 RAM，不能放 PSRAM（2026-10-12 真机第三轮，这条把方案锁死）：
 *    试过把栈放 PSRAM（`xTaskCreateWithCaps(..., MALLOC_CAP_SPIRAM)`）—— 网络那半段跑得通，
 *    但装包要**写 FATFS（= Flash 写）**，`spi_flash_write` 会关 cache，而关 cache 时
 *    **栈指针不能落在外部内存**里 ⇒ 立刻撞断言：
 *        `assert failed: spi_flash_disable_interrupts_caches_and_other_cpu`
 *        `(esp_task_stack_is_sane_cache_disabled())`   （cache_utils.c:127）
 *    ⇒ 这条路是**平台铁律**级别的封死，不是"参数没调好"。同理也不能用
 *      `xTaskCreate(..., N)` 然后指望它：那条路走 `pvPortMalloc`，
 *      内部块不够时**会静默落到 PSRAM** ⇒ 就成了上面这个断言（或更难查的形态）。
 *    ⇒ 一律用 `xTaskCreatePinnedToCoreWithCaps(..., MALLOC_CAP_INTERNAL)` 把能力**钉死**，
 *      建不起来就报错 —— 宁可说"内存不足"，也不要一个会崩的任务。
 *
 * ⚠️ 内部块很紧，所以**不常驻**：每次下载现建现删（8 KB 内部 RAM 长期占着会把
 *    LCD 的 DMA bounce buffer 饿死 —— 2026-10-12 用静态栈试过，`dma_free` 7579→1363、
 *    满屏 `draw_bitmap FAILED`，已回退）。
 *
 * 🔴🔴 内部连续块到底有多大（2026-10-12 真机实测，见 `lang: 建任务前 heap:` 那条日志）：
 *    · **语言页开着、刚点下去**：`int_largest=7680 int_free=25135 dma_largest=6656`
 *      ⇒ 8192 **要不到**（差 512 B）。这才是老代码"静默降到 6144"的物理原因 ——
 *      不是谁写错了数字，是那一档**真的只剩 7680**。
 *    · 开机早期（t≈1 s，`HEAP[after-fontpack]`）：`int_largest=15872` ⇒ 那时候够。
 *      （⇒ 常驻预建也解决不了：预建 = 长期占住 8 KB，见上面那条 LCD 代价。）
 *    · 所以这里按「**当时真拿得到多大就用多大**」逐档试，但只在 ≥7680 这两档里挑，
 *      并且**把真实栈高水位打进日志**（见 `lang_dl_task`）—— 有余量数据才敢定这一档。
 *    🔴 **绝不能再出现 6144 那一档**：它装不下这条链（实测栈溢出 → 写坏相邻堆 → 崩），
 *      低档宁可如实报「内存不足，请重启后再试」，也不要一个会崩的任务。 */
static const size_t LANG_DL_TASK_STACKS[] = { 8192, 7680 };
/* 本次实际拿到的栈大小：只给日志用（证明"这一跑走的是哪一档"）。 */
static size_t s_lang_dl_stack_bytes;

/* 下面这些函数的定义顺序互相咬合，先统一声明（都在本段内）。
 * ⚠️ `lang_back` 必须在这里：它定义在 open_lang() **之后**（因为它是"返回设置页"的
 *    处理函数，紧挨着 debug_open_lang_async），而 open_lang() 里就要
 *    `sdgoods_swipe_back_bind(s_lang, lang_back)` 取它的地址 ⇒ 漏声明会报
 *    `'lang_back' undeclared (first use in this function)`；顺带还会多一条
 *    `'lang_back' defined but not used`（因为前面那处被当成隐式外部函数，
 *    它自己那次定义就成了"没人用"）。两条一起出现就是这个漏声明。
 *    变通办法是把它的定义挪到 open_lang() 之前，但那会打断"页面实现连着它的
 *    点按/返回处理"的排版 —— 所以选择在这里声明。 */
static void lang_close(void);
static void lang_apply(sdg_lang_t want);
static void lang_commit(sdg_lang_t want);
static void lang_progress_async(void *arg);
static void lang_done_async(void *arg);
static void lang_dl_task(void *arg);
static void open_lang_async(void *p);
static void lang_back(void);

/* ============ 网络类后台任务的**栈降级阶梯**（2026-10-09 真机定案）============
 *
 * 🔴 事故（用户报「联网了，但是无法配对」）：`xTaskCreate(…, 8192, …)` **在运行期必然失败**，
 *    而配对那条路的失败分支原本一个字都不打 ⇒ 屏上只出现键盘底部那句**误导性**文案
 *    「本固件无法配对 / Pairing unavailable」（看着像"这版固件根本没做配对"）。
 *
 * 为什么 8192 必然失败：`xTaskCreate` 要一块**连续**的内部 DRAM，而本机运行期
 * **最大连续块只有 7680 B**（设备启动日志 `HEAP[after-wallpaper] … int_largest=7680`，
 * 之后 `HEAP[after-cmd+devlink] … int_largest=7680` 一路保持）⇒ 7680 < 8192。
 * 旁证：同一时刻按 4096 / 6144 创建的动态任务（wifi_scan / wifi_conn）都建得起来。
 *
 * ⚠️ **为什么这里不照 sd_cmd / devlink / push_inst 那样改静态栈**：那三家各占 8~10 KB，
 *    而 DIRAM 余量只剩 30061 B（`idf.py size`）、内部堆开机后只剩约 10 KB；再吃 8 KB 会
 *    把 wifi_conn(6144) / wifi_scan(4096) 这些**同样是动态创建**的任务一起打死
 *    —— 那是拿一个坏换一堆坏。
 * ⇒ 只能"按当前真能拿到的最大块逐级降档"，并且**每一档都记日志**（失败必须能归因）。
 *
 * 使用方：dev_pair_start() / dev_unpair_start() / 语言包下载（lang_dl）。
 * ⚠️ 三处共用这一张表，别再各写一份 —— 分叉之后必然有一处忘了改。 */
static const size_t DEV_NET_TASK_STACKS[] = { 8192, 6144 };

/* ---------------------------------------------------------------------------
 * 由「当前字体画不画得出来」决定显示哪个名字（不是由"当前语言是什么"决定）
 * ---------------------------------------------------------------------------
 * 🔴 「简体中文」是**语言自名**（autonym）：语言选项在任何语言下都显示各自的母语写法
 *    （手机 / 浏览器 / 播放器都这么干）⇒ 所以**不能**用 `SDG_T()`（那个会随当前语言变）。
 * 🔴 这个字面量**故意**写成源码里的真汉字（而不是 `\u7b80\u4f53...` 转义）：
 *    `tools/gen_fontpack.py` 的字符集扫描只认源码里的**真字符**、且只扫字符串字面量
 *    （内部 `strip_noncode()` 先把注释切掉）—— 转义序列在它眼里是纯 ASCII，
 *    那四个字**进不了包** ⇒ 用户切到中文后这一行会变成四个方框
 *    （"语言选项说中文、自己却显示方框"，最难看的一种）。写真字符则相反：
 *    它进必需表 → 进包 → 装上后画得出来。**这正是我们要的。**
 * ⚠️ 但"能不能画"仍要按**运行时**判（包可能没装 / 加载失败 / 缺字）：
 *    画不出来就退成 "Chinese (Simplified)"（纯 ASCII，montserrat 一定有字形）。
 *    宁可显示英文，也不要让用户在语言选项里看见一排方框。 */
#define CC_LANG_ZH_SELFNAME "简体中文"

static const char *lang_zh_label(void)
{
    if (sdg_fontpack_text_renderable(CC_LANG_ZH_SELFNAME)) {
        return CC_LANG_ZH_SELFNAME;
    }
    return "Chinese (Simplified)";
}

/* 本页其余文案的取词：先按**当前语言**选，再叠一道**字形闸门**兜底。
 * 🔴 2026-11-29 修：本函数原来只看 `sdg_fontpack_text_renderable(zh)`（字体画不画得出来），
 *    完全没看 `sdg_i18n_is_zh()`。派生工程把中文子集字体**内嵌**在 si_yuan_black_icon_* 里
 *    ⇒ 字形永远可渲染 ⇒ 英文默认态下也一律取中文串，于是语言页在 `cur=en` 时满屏中文
 *    （标题「语言」、状态行「当前语言：简体中文」…）。正解是两条**都**要：
 *      ① 当前不是中文 → 直接给英文（与字形无关）；
 *      ② 当前是中文但字形画不出 → 退英文（保留原来的兜底，见下面 ③）。
 * 🔴 为什么还要保留 ② 的字形闸门（2026-10-12 真机坐实的那类故障）：
 *    `sdg_fontpack_init()` 在字体装上失败时**刻意不改 NVS/运行时**（§4 纪律，
 *    sdgoods_fontpack.c:1400-1402）⇒ 可能出现「运行时 = zh、中文字形却一个都没有」。
 *    正常开机已有宿主闸门（launcher_main.c 的 `lang_gate_with_fontpack()`）收掉，
 *    这里保留最后一道防线：裸中文串配 Montserrat = 满屏方框（"点了没反应 + 一排框"）。
 *    `sdg_fontpack_text_renderable()` 为假就退英文 —— 宁可英文，也不要方框。
 * ⚠️ 只在**本页**用；别顺手推到整个 sdgoods_cc.c（那是另一次改动，见死角的修法说明）。 */
static const char *lang_pick(const char *zh, const char *en)
{
    if (!sdg_i18n_is_zh()) {
        return en;                          /* 当前英文 ⇒ 一律英文，与字形可用性无关 */
    }
    return sdg_fontpack_text_renderable(zh) ? zh : en;   /* 中文态 + 字形闸门 */
}

/* 两行单选的"当前项"标记：主题色底 + 黑字。
 * 🔴 不用 `●` / `✓` 这类符号做标记 —— 它们是 U+25CF / U+2713，**不在**产包脚本的
 *    `ICON_SYMBOLS` 里，而包里的字必须靠"扫描源码字面量"才知道要烘哪些；
 *    用一个"靠字体运气"的符号去标"当前语言"，在最该清晰的一页上最容易出方框。
 *    改成配色是零字形依赖的。
 * ⚠️ `make_text_btn()` 的唯一子对象就是那枚 label（构造处只放了一个 lv_label）。 */
static void lang_row_mark(lv_obj_t *b, bool active)
{
    if (!b) {
        return;
    }
    lv_obj_set_style_bg_color(b, lv_color_hex(active ? CC_COLOR_THEME : 0x2C2C2E), 0);
    lv_obj_t *l = lv_obj_get_child(b, 0);
    if (l) {
        lv_obj_set_style_text_color(l, lv_color_hex(active ? 0x000000 : 0xFFFFFF), 0);
    }
}

/* 状态行的**唯一写入点**。刻意不做 printf 风格的可变参数：本文件里 `%` 与
 * i18n 取词的组合正是最容易踩"译文里没有 %d 就崩"的地方 —— 需要拼数字时
 * 由调用方先 `snprintf` 成一个字面量格式的缓冲再传进来。 */
static void lang_status_text(const char *s)
{
    if (s_lang_status) {
        lv_label_set_text(s_lang_status, s ? s : "");
    }
}

static void lang_prog_visible(bool on)
{
    if (!s_lang_prog_trk) {
        return;
    }
    if (on) {
        lv_obj_clear_flag(s_lang_prog_trk, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_lang_prog_trk, LV_OBJ_FLAG_HIDDEN);
    }
}

static void lang_prog_set(int pct)
{
    if (!s_lang_prog_fil) {
        return;
    }
    if (pct < 0)   pct = 0;
    if (pct > 100) pct = 100;
    lv_obj_set_width(s_lang_prog_fil, (lv_coord_t)(LANG_PROG_W * pct / 100));
    /* ⚠️ 0% 时宽度为 0，LVGL 对零尺寸对象**不绘制** —— 这正是"还没开始"该有的样子。
     *    别在这里改成"至少 4px"：那会让"0%"与"1%"看起来一样，还会让
     *    重新进页面时的 `lang_prog_set(0)` 清不干净上一轮那截填充。 */
}

/* 错误码 → 用户看得懂的一句话。
 * 🔴 **这就是 sdgoods_fontpack_fetch() 那张错误码表存在的理由**：每个码在界面这边
 *    都有一句对应的话，且这几句的"下一步动作"各不相同（去配对 / 查 Wi-Fi / 重试 /
 *    别重试）—— 全塌成"下载失败"等于把排查成本推给用户。 */
static const char *lang_err_text(esp_err_t r)
{
    switch (r) {
    case ESP_ERR_INVALID_STATE:
        /* ⚠️ 曾写成 `SDG_T(中文, SDG_T(中文, 英文))` —— 批量替换脚本把**已经是**
         *    `SDG_T` 的行又包了一层。它"碰巧能跑"（英文态下内层再判一次），
         *    但读代码的人会以为是两种语言嵌套，而且**中文态下第二个参数永远取不到**。
         *    ⇒ 一律展平成"两个实参"的形态。2026-10-12 起本页用 `lang_pick()`：
         *      参数形态一样，但多一道**字形闸门**（画不出来就退英文），
         *      理由见 `lang_pick()` 的注释。 */
        return lang_pick("设备还没配对，请先到「设备」页配对",
                         "Not paired - pair it on the Device page first");
    case ESP_ERR_NOT_FOUND:
        /* 平台**有**这个能力，只是这个语言还没上架 ⇒ 等上架即可。 */
        return lang_pick("平台暂时还没有这个语言的字库",
                         "This language pack is not available yet");
    case ESP_ERR_INVALID_VERSION:
        /* 平台**没有**这个端点（查询回 404）⇒ 固件比平台新，重试无意义。
         * 🔴 与上面那条必须是两句不同的话：并成一句的话，平台没部署时界面会说
         *    "暂未上架"，用户/客服就去"等上架"，永远等不到（2026-10-06 真机实测：
         *    设备指向生产、P4 未部署 ⇒ 真回 404）。 */
        return lang_pick("平台尚未开放字库下载",
                         "Platform does not serve language packs yet");
    case ESP_ERR_TIMEOUT:
        return lang_pick("网络不通，请检查 Wi-Fi 后重试",
                         "Network error - check Wi-Fi and retry");
    case ESP_ERR_INVALID_CRC:
        return lang_pick("字库下载损坏，请重试", "Download corrupted - please retry");
    case ESP_ERR_NOT_SUPPORTED:
        return lang_pick("字库与本固件不匹配，请稍后再试",
                         "Pack does not match this firmware - try again later");
    case ESP_ERR_NO_MEM:
        return lang_pick("内存不足，请重启后再试", "Not enough memory - restart and retry");
    default:
        return lang_pick("下载失败，请重试", "Download failed - please retry");
    }
}

/* 空闲态那一行：当前语言 / 包可用性。**进页与失败回退都调它**，
 * 免得两处各写一半（"失败后状态行长什么样"正是最容易只改一处的地方）。 */
static void lang_status_idle(void)
{
    /* 「已选了新语言、但还没重启」—— 例如后台下载完时用户已经离开本页（那种情况
     * 刻意**不**自动重启）。此时界面仍是旧语言（这是对的，见 lang_commit），但高亮
     * 已经挪到新语言 ⇒ 必须说清"重启后生效"，否则用户会以为点了没用。
     * 🔴 这条要**排在前面**：它是对"刚刚那次操作"的反馈，比下面那两条静态描述更紧急。 */
    if (sdg_i18n_persisted() != sdg_i18n_get()) {
        lang_status_text(sdg_i18n_persisted() == SDG_LANG_ZH
                         ? lang_pick("已切换为简体中文，重启后生效", "Switched to Chinese. Restart to apply.")
                         : lang_pick("已切换为英文，重启后生效", "Switched to English. Restart to apply."));
        return;
    }

    /* 「NVS 说中文、包却不可用」= 开机兜底的那一态（缺包 / 损坏 / 缺字）。
     * 此时界面是**英文**（已回落），所以提示也必须说英文 —— 否则
     * "提示你去重下中文包"的这行字本身就是一排方框。
     * ⇒ 这一句的判据是**字体加载没加载**，不是**设置说什么语言**。 */
    if (sdg_i18n_is_zh() && !sdg_fontpack_is_loaded()) {
        lang_status_text("Chinese pack unavailable - download again");
        return;
    }
    lang_status_text(lang_pick("当前语言：简体中文", "Current language: English"));
}

/* ---------------------------------------------------------------------------
 * 跨任务投递（下载任务 → LVGL 线程）
 * --------------------------------------------------------------------------- */

/* 把 (阶段, 百分比) 打包进一个指针值。
 * 🔴 为什么不用一块静态量：`sdgoods_lvgl_post()` **不接管 arg 的生命周期**
 *    （见 sdgoods_lvgl.h 的语义段），而"下载任务写静态量 + LVGL 线程读"存在撕裂窗口。
 *    打包成一个自包含的整数就完全没有共享状态。编码：bit8 起 = 阶段，低 8 位 = pct。 */
static void *lang_prog_pack(sdg_fontpack_stage_t st, int pct)
{
    return (void *)(intptr_t)(((int)st << 8) | (pct & 0xFF));
}

/* 下载进度回调：**在下载任务的上下文里跑**（不是中断、也不是 LVGL 线程）⇒
 * 这里只做一件事：把进度打包后 post 出去，绝不碰 LVGL 对象树。 */
static void lang_progress_cb(sdg_fontpack_stage_t stage, int pct, void *ud)
{
    (void)ud;
    /* 队列满（深度 8）⇒ 丢一格进度。**不当作错误**：紧接着的 lang_done_async
     * 会把最终状态落定，中间少显示一格百分比没人看得出来。 */
    (void)sdgoods_lvgl_post(lang_progress_async, lang_prog_pack(stage, pct));
}

static void lang_progress_async(void *arg)
{
    const int v   = (int)(intptr_t)arg;
    const int st  = v >> 8;
    const int pct = (int8_t)(v & 0xFF);

    if (!s_lang) {
        return;   /* 页面关掉了：进度无处可画（下载照跑，结果由 lang_done_async 收） */
    }
    lang_prog_visible(true);
    if (st == (int)SDG_FPK_STAGE_VERIFY) {
        /* 落盘那 ~620 ms 里百分比是**不动**的（100% 已到顶）⇒ 必须换一句话，
         * 否则界面看着像卡死。这也是把阶段单独分出来的唯一理由。 */
        lang_prog_set(100);
        lang_status_text(lang_pick("正在校验并写入…", "Verifying and writing..."));
        return;
    }
    lang_prog_set(pct);
    /* ⚠️ 百分比数字**不能**把译文当格式串用（i18n 的经典坑：译文一旦不含 `%d`，
     *    参数就丢了、甚至崩）。数字单独格式化，再用字面量格式拼起来。 */
    char num[8];
    snprintf(num, sizeof(num), "%d%%", pct);
    char buf[64];
    snprintf(buf, sizeof(buf), "%s %s", lang_pick("正在下载字库…", "Downloading..."), num);
    lang_status_text(buf);
}

static void lang_done_async(void *arg)
{
    const esp_err_t r = (esp_err_t)(intptr_t)arg;
    s_lang_busy = false;
    if (r == ESP_OK) {
        lang_commit(SDG_LANG_ZH);
        return;
    }
    /* 失败：**语言保持不变**（方案 §6.1 第 2/3 条的判据就是这一条）。
     * 进度条收起、状态行说人话原因、两行高亮原地不动。 */
    if (s_lang) {
        lang_prog_visible(false);
        lang_status_text(lang_err_text(r));
        lang_row_mark(s_lang_row_en, sdg_i18n_get() == SDG_LANG_EN);
        lang_row_mark(s_lang_row_zh, sdg_i18n_get() == SDG_LANG_ZH);
    }
    ESP_LOGW(TAG, "lang: download failed: %s -> 语言不变（仍是 '%s'）",
             esp_err_to_name(r), sdg_i18n_code());
}

static void lang_dl_task(void *arg)
{
    (void)arg;
    /* 🔴🔴 2026-10-13：**下载前豁免「CC 打开 ⇒ 下载让路」**（见 sdgoods_cc.h 的长注释）。
     *   语言页本身在 CC 里 ⇒ 不豁免的话 devlink 的流式读循环会死在
     *   `while (sdgoods_cc_any_page_open())` 自旋上，一个字节都收不到：
     *   真机症状 = 进度条不动、`s_lang_busy` 永不清（再点被"已有下载在飞"忽略）。
     *   本函数是**唯一入口、唯一出口**⇒ 在这里开、在下面收尾处关，不会漏。
     *   ⚠️ 别把它挪进 `lang_apply()`：那里的失败/短路分支很多（已有包、没配对…），
     *      漏掉任何一条就是"豁免永久打开"（应用下载也会连带不再让路）。 */
    sdgoods_cc_set_dl_yield_exempt(true);
    /* 传 `lang_progress_cb`（它只 post、非阻塞）：102 KB 在弱网下要几十秒，
     * "下载中 + 百分比"是这段时间里唯一能让用户知道"它在动"的信号。 */
    const esp_err_t r = sdgoods_fontpack_fetch(s_lang_job, lang_progress_cb, NULL);
    sdgoods_cc_set_dl_yield_exempt(false);   /* 下载已返回 ⇒ 立刻恢复原让路行为 */

    /* 🔴 把**真实栈高水位**打出来。Xtensa 上 `StackType_t` 是 `uint8_t`
     *    （`portmacro.h:88 portSTACK_TYPE uint8_t`）⇒ `uxTaskGetStackHighWaterMark()`
     *    返回的单位**就是字节**，不用换算。
     *    为什么要这条：本任务的栈大小是**靠事故反推**的（6144 崩、8192 成），
     *    没有这个数字就只能继续猜"到底余多少、能不能用 7680 那一档"。留着它，
     *    下次谁想动 `LANG_DL_TASK_STACKS` 都有现场证据可查。**别删。** */
    const UBaseType_t hw = uxTaskGetStackHighWaterMark(NULL);
    ESP_LOGI(TAG, "lang: 下载任务收尾 r=%s；栈 %u B 里最少剩 %u B（即峰值用过 %u B）",
             esp_err_to_name(r), (unsigned)s_lang_dl_stack_bytes, (unsigned)hw,
             (unsigned)(s_lang_dl_stack_bytes - hw));

    /* 🔴 done 这一枪**必须送到**：它清 s_lang_busy 并给出结果。掉一格进度没人看得出，
     *    但掉 done 会让 s_lang_busy 永远为真 ⇒ 这一页从此点不动（只能重启设备）。
     *    队列深度只有 8、而下载会投上百格进度 ⇒ 真有可能被挤掉。
     *    所以：先在**这里**清 busy（兜底，即使 post 全丢也不会卡死这一页），
     *    再带重试地把 done 投出去。 */
    s_lang_busy = false;
    for (int i = 0; i < 8; i++) {
        if (sdgoods_lvgl_post(lang_done_async, (void *)(intptr_t)(int)r)) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    /* 栈/TCB 都是 `heap_caps_*` 来的 ⇒ 必须用 caps 版收尾，普通 `vTaskDelete` 不回收它们。
     * ⚠️ 自删会让 IDF 临时建一个内部 RAM 的收尸任务（`prvTaskDeleteWithCapsTask`），
     *    那一档要求 ~3 KB 内部块；此刻下载缓冲已释放（内部最大块 ~8 KB）⇒ 拿得到。
     *    （若哪天在日志里看到 `Failed to create the task to delete the current task`，
     *      说明这里的内存假设破了 —— 那就改成"由 `lang_done_async` 从别的任务删"。） */
    vTaskDeleteWithCaps(NULL);
}

/* 重启**动作本身**：与 Exit / 关机同一条纪律 —— 先停 BGM（避免硬切出声）、
 * 再把音量亮度落盘（重启即断电，不落盘就丢）。顺序：先落盘、后重启。
 * 唯一的触发路 = 「下载/切换成功后的 1.5s 自动重启」（［立即重启］键已删，
 * 2026-10-06 用户口径 —— 自动重启那条路漏掉 cc_settings_save 会静默丢设置）。 */
static void lang_restart_now(void)
{
    ESP_LOGW(TAG, "lang: 应用新语言（落盘='%s'，本次运行='%s'）-> 重启",
             sdg_i18n_persisted() == SDG_LANG_ZH ? "zh" : "en", sdg_i18n_code());
    sdgoods_audio_bgm_stop();
    cc_settings_save();
    esp_restart();   /* 不返回 */
}

static void lang_autorestart_cb(lv_timer_t *t)
{
    (void)t;
    if (s_lang_restart_timer) {
        lv_timer_del(s_lang_restart_timer);
        s_lang_restart_timer = NULL;
    }
    ESP_LOGW(TAG, "lang: 语言包就绪 -> 自动重启（用户口径：下载完直接重启体验更好）");
    lang_restart_now();
}

/* 排一次自动重启。幂等：重复调用不会叠加成多个定时器。
 * 🔴 定时器创建失败没有兜底键了（［立即重启］已删）：语言已落盘，下次开机生效，
 *    用户重进本页时 lang_status_idle() 会把"重启后生效"再说一遍。 */
static void lang_autorestart_arm(void)
{
    if (s_lang_restart_timer) {
        return;
    }
    s_lang_restart_timer = lv_timer_create(lang_autorestart_cb, LANG_AUTORESTART_MS, NULL);
    if (!s_lang_restart_timer) {
        ESP_LOGW(TAG, "lang: 自动重启定时器创建失败 -> 只落盘，重启后生效");
    }
}

static void lang_autorestart_cancel(void)
{
    if (s_lang_restart_timer) {
        lv_timer_del(s_lang_restart_timer);
        s_lang_restart_timer = NULL;
    }
}

/* ---------------------------------------------------------------------------
 * 动作
 * --------------------------------------------------------------------------- */

/* 「包已经在盘上（或根本不需要包）」之后的收尾：写设置 + 提示重启。
 *
 * 🔴 两处顺序都是硬约束：
 *    ① **文案先取词、再改语言**（见文件头 ② 的说明）；
 *    ② **先落盘、后写设置**（方案 §4）—— 走到本函数时落盘已经完成：要么包本来就在
 *       盘上（`sdgoods_fontpack_installed` 为真），要么 `sdg_fontpack_fetch()` 刚返回
 *       ESP_OK（它内部完成了 `.tmp` → `rename` → `.meta`）。本函数只做最后那步写 NVS。 */
static void lang_commit(sdg_lang_t want)
{
    const bool to_zh = (want == SDG_LANG_ZH);
    /* 🔴 纪律仍然是「文案先取词、再落盘」（见文件头 ②）。用 `sdg_i18n_set_persist()`
     *    之后取词其实也还是旧语言（它不动运行时），但保持这个顺序，后来的人就不容易
     *    把"顺手换成 sdg_i18n_set()"这种改动带进来。
     *    ⇒ 切中文时这句显示为**英文**（当前就是英文态、字体也是英文那套），这正是
     *      「画得出来」的唯一保证：宁可提示语是英文，也不要一行方框。
     * 🔴 2026-10-24 用户实测「英文切中文时，重启的英文文案中有方框」⇒ 修的是**收尾符**：
     *    原文用的是 U+2026 "…"，真机上它被画成空心方块（与 `main/ui_push_install.c` 里
     *    PICK_NAME_MAX 那段同一个坑，那边早改成 ASCII 三个点了）。这里也统一成 "..."。
     *    ⚠️ 别再为了"排版好看"改回 "…"：0x20-0x7E 之外的收尾符一律没有保证。 */
    const char *msg = to_zh
        ? lang_pick("已切换为简体中文，正在重启...", "Switched to Chinese. Restarting...")
        : lang_pick("已切换为英文，正在重启...", "Switched to English. Restarting...");

    /* 🔴🔴 **只落盘、不动运行时语言**。
     *    旧代码这里是 `sdg_i18n_set(want)`：它**当场**把取词切成中文，而字体要等重启
     *    才换 ⇒ 从这一刻起到重启为止，任何一次「返回上级 / 回主页」都会画出中文串
     *    —— 用 montserrat 画 ⇒ **满屏方框**（2026-10-06 用户实测："下载完不重启直接
     *    返回，显示会有问题"）。改成只落盘后：**只要没重启，界面就还是原来那个语言**，
     *    方框无从产生 —— 这正是用户要的"返回上级再进来应该还是之前的语言"。 */
    sdg_i18n_set_persist(want);

    if (s_lang) {
        /* 界面：状态行说结果、高亮挪到新语言那一行。
         * 高亮**可以**挪：切到中文时 zh 那一行显示的是 ASCII 兜底（"Chinese (Simplified)"，
         * 因为包还没加载 ⇒ sdg_fontpack_text_renderable() 为假）；切到英文时字体还是包里
         * 那一份（中文字形还在，直到重启）⇒ 两种情形都画得出来，不会因为挪动反而出方框。
         * ［立即重启］键已删：重启由下面的 1.5s 自动定时器负责。 */
        lang_prog_visible(false);
        lang_status_text(msg);
        lang_row_mark(s_lang_row_en, want == SDG_LANG_EN);
        lang_row_mark(s_lang_row_zh, want == SDG_LANG_ZH);
        /* 自动重启：用户口径「下载完成直接自动重启体验更好」。
         * ⚠️ 只有**页面还在**时才自动重启 —— 页面已关说明用户已经走了（下载是在后台跑的），
         *    不该在他看不见的地方把设备重启掉；那时只落盘，下次开机自然生效，
         *    而且界面从头到尾都是旧语言，不会出现方框。 */
        lang_autorestart_arm();
    } else {
        ESP_LOGW(TAG, "lang: 页面已关 -> 只落盘、不自动重启（下次开机生效）");
    }
    /* ⚠️ 这里**故意**不去碰 `sdg_fontpack_load_lang()`：见文件头那段（热切换字体是
     *    use-after-free 的高发区，"重启生效"是有意的设计而不是偷懒）。 */
    ESP_LOGI(TAG, "lang: nvs lang <- '%s'（重启后由 sdg_fontpack_init() 加载字库）",
             to_zh ? "zh" : "en");
}

static void lang_apply(sdg_lang_t want)
{
    if (s_lang_busy) {
        ESP_LOGI(TAG, "lang: 已有下载在飞 -> 本次点击忽略");
        return;
    }
    /* 🔴🔴 「NVS 说中文、字体却不是中文」的**死角自救**开关（2026-10-12 修）：
     *    置真 ⇒ 跳过下面 `sdgoods_fontpack_installed()` 那条短路，强制重下。
     *    触发条件与理由写在本函数下面那个早返回分支里。 */
    bool force_reinstall = false;
    /* 🔴 判「是不是已经选了这个语言」要看 **NVS**（`sdg_i18n_persisted()`，即下次开机
     *    生效的那个），**不能**看运行时 `sdg_i18n_get()`：语言是只落盘、重启才生效的，
     *    未重启时运行时仍是旧语言 ⇒ 用它判断会把"已经选好了、只差重启"当成"没选过"，
     *    于是**重复下一次包**（102 KB + 一次重启，纯浪费）。 */
    if (sdg_i18n_persisted() == want) {
        if (sdg_i18n_get() == want) {
            /* 🔴🔴 死角（2026-10-12 用户报障「launcher 无法切换中文语言包」的根因）：
             *    NVS 与运行时**都**已经是 zh，但**中文字体根本没换上去** —— 即
             *    「落盘=zh、语言包缺失或被自检拒用 ⇒ 开机回落英文」这一态。
             *    此时若直接回「已是当前语言」，本页就进入一个**没有任何出口的状态**：
             *      ① `sdg_fontpack_init()` 刻意**不**在回落时改 NVS（方案 §4 的纪律，
             *         见 sdgoods_fontpack.c:1400-1402）⇒ NVS 永远停在 zh；
             *      ② 本函数又因 `persisted == want` 早返回 ⇒ 永远走不到下面的下载路。
             *    用户观感 = 点「简体中文」弹出**一行方框**（运行时=zh ⇒ `SDG_T` 取中文串 ⇒
             *    用 Montserrat 画不出来），语言永远切不过去、怎么点都没反应。
             *    ⇒ 判据用 `sdg_fontpack_is_loaded()`：包真可用时它必为真（开机就装上了，
             *      且 `sdg_i18n_init()` 是把 NVS 直接读进运行时的）⇒ 为假 ⟺ 包缺/坏。
             *      为假才自救，正常态一行行为都不变。
             *    ⚠️ 自救**不能**只靠"往下走去 `lang_commit()`"：下面的存包判据
             *      `sdgoods_fontpack_installed()` **只看 `<lang>.meta` 存在**，
             *      **被拒用的坏包同样返回真** ⇒ 会变成「提交 → 1.5s 自动重启 →
             *      开机再被拒 → 再提交」的**重启死循环**。
             *      所以先 `sdg_fontpack_wipe()` 把本地包（含 meta）清掉再去下载。 */
            if (want == SDG_LANG_ZH && !sdg_fontpack_is_loaded()) {
                ESP_LOGW(TAG, "lang: NVS=zh 但中文字体不可用（包缺/被自检拒用）"
                              "-> 清掉本地包并重新下载");
                const esp_err_t w = sdg_fontpack_wipe(CC_LANG_ZH);
                if (w != ESP_OK) {
                    /* 清不掉也不是死路：下面 `force_reinstall` 会跳过 installed() 短路，
                     * 下载路的 `.tmp -> rename -> .meta` 会覆盖它（FATFS rename 不覆盖已存在
                     * 目标，见坑 T —— 但 fetch 内部已按三段式处理）。 */
                    ESP_LOGW(TAG, "lang: wipe('%s') -> %s（继续走重下）",
                             CC_LANG_ZH, esp_err_to_name(w));
                }
                force_reinstall = true;
            } else {
                lang_status_text(lang_pick("已是当前语言", "Already in use"));
                return;
            }
        } else {
            /* 选过了、但还没重启 ⇒ 界面仍是旧语言（这是**对的**，见 lang_commit），
             * 状态行就把"重启后生效"说清楚。 */
            lang_status_idle();
            return;
        }
    }

    if (want == SDG_LANG_EN) {
        /* 英文**不需要包**（界面本来就是 montserrat）⇒ 不下载，直接写设置 + 提示重启。
         * ⚠️ 这里**不做**"卸载字体"：换字体必须满足"屏上无任何对象引用旧字体"，
         *    而控制中心之外还有主页 / 共享键盘 / 别的 app 的屏。重启走开机那条正规路径
         *    更安全 —— `sdg_fontpack_load_lang("en")` 本身就是**卸载语义**。 */
        ESP_LOGI(TAG, "lang: 切英文不需要包 -> 直接写设置 + 提示重启");
        lang_commit(SDG_LANG_EN);
        return;
    }

    /* 到这儿：want == ZH，且**不是**上面那个「已选中文、字体也可用」的短路 —— 两种进入方式：
     *   ① 当前是英文（常规切中文）；
     *   ② `force_reinstall`（NVS=zh 但字体不可用的死角自救，本地包已被 wipe）。 */
    if (!sdgoods_fontpack_fetch) {
        /* 派生最小体积工程（裁掉了下载器的固件）。**说清"本固件不行"，而不是
         * "下载失败"** —— 后者会让用户一直重试一件永远不会成的事。 */
        lang_status_text(lang_pick("本固件不支持下载语言包", "Not supported in this build"));
        ESP_LOGW(TAG, "lang: 本固件未链接下载器（弱符号 sdgoods_fontpack_fetch 为 NULL）");
        return;
    }
    /* ⚠️ `force_reinstall` 时**跳过**这条短路：盘上那份是**被自检拒用的坏包**
     *    （`.meta` 在、字形不达标），走这条路只会 commit → 重启 → 再被拒。 */
    if (!force_reinstall
        && sdgoods_fontpack_installed && sdgoods_fontpack_installed(CC_LANG_ZH)) {
        /* 方案 §4 那条流程图的第一个分叉：盘上有可用包就**别再下一次**。
         * 判据是 `<lang>.meta` 存在（安装的提交点），见 sdgoods_fontpack_fetch.h。 */
        ESP_LOGI(TAG, "lang: 盘上已有 '%s' 包 -> 跳过下载", CC_LANG_ZH);
        lang_commit(SDG_LANG_ZH);
        return;
    }

    snprintf(s_lang_job, sizeof(s_lang_job), "%s", CC_LANG_ZH);
    /* 创建前的内存现场 —— **这几行是"为什么建不起来/要不要改栈"的唯一证据**，
     * 本 bug 的病灶就落在这几个数字上（详见 `LANG_DL_TASK_STACKS` 上方那段）。别删。 */
    ESP_LOGI(TAG, "lang: 建任务前 heap: int_largest=%u int_free=%u dma_largest=%u psram_free=%u",
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    /* 🔴 先立忙标志、再摆界面，最后才建任务：任务优先级 3，建好就可能立刻开跑，
     *    反过来的话它会抢在前面把 `s_lang_busy` 清成 false（这一页就不再吞点击）。 */
    s_lang_busy = true;
    lang_prog_set(0);
    lang_prog_visible(true);
    char buf[64];
    snprintf(buf, sizeof(buf), "%s 0%%", lang_pick("正在下载字库…", "Downloading..."));
    lang_status_text(buf);

    /* 🔴 栈**钉死内部 RAM**：本任务会写 FATFS（= Flash），而 Flash 操作期间 cache 是关的、
     *    栈**不能落在 PSRAM**（实测撞 `esp_task_stack_is_sane_cache_disabled()` 断言）。
     *    ⚠️ **刻意不再走 `DEV_NET_TASK_STACKS` 那张通用阶梯**：它的下限是 6144，
     *       而 6144 装不下这条链（静默降级 = 原 bug 本身）。这里只在
     *       `LANG_DL_TASK_STACKS`（≥7680）里逐档试，并**每档都记日志**。 */
    bool started = false;
    for (size_t i = 0; i < sizeof(LANG_DL_TASK_STACKS) / sizeof(LANG_DL_TASK_STACKS[0]); i++) {
        const size_t st = LANG_DL_TASK_STACKS[i];
        if (xTaskCreatePinnedToCoreWithCaps(lang_dl_task, "lang_dl", (uint32_t)st, NULL, 3,
                                            NULL, tskNO_AFFINITY,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) == pdPASS) {
            s_lang_dl_stack_bytes = st;
            started = true;
            ESP_LOGI(TAG, "lang: 下载任务已创建（内部栈 %u B；创建后最大内部块 %u B）",
                     (unsigned)st,
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
            break;
        }
        ESP_LOGW(TAG, "lang: %u B 内部栈建不起来（当前最大内部块 %u B）",
                 (unsigned)st,
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    }
    if (!started) {
        lang_prog_visible(false);
        s_lang_busy = false;
        lang_status_text(lang_pick("内存不足，请重启后再试", "Not enough memory - restart and retry"));
        ESP_LOGE(TAG, "lang: 下载任务创建失败（最小要 %u B 内部栈；当前最大内部块 %u B）",
                 (unsigned)LANG_DL_TASK_STACKS[sizeof(LANG_DL_TASK_STACKS)
                                              / sizeof(LANG_DL_TASK_STACKS[0]) - 1],
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        return;
    }
    /* 下载期间两行单选靠 `lang_apply()` 开头那个 `s_lang_busy` 判断吞掉点击。
     * **刻意不把它们置灰**：置灰要改底色与文字色，而"灰"与"当前项的主题色"
     * 是两套配色，叠起来反而看不出哪一行是当前的 —— 吞点击 + 状态行说明更清楚。 */
    ESP_LOGI(TAG, "lang: 开始下载 '%s' 语言包（页面可随时退出，下载会继续）", s_lang_job);
}

static void tap_lang_en(void *ud)      { (void)ud; ESP_LOGI(TAG, "lang: tap English");        lang_apply(SDG_LANG_EN); }
static void tap_lang_zh(void *ud)      { (void)ud; ESP_LOGI(TAG, "lang: tap 简体中文");        lang_apply(SDG_LANG_ZH); }

/* 关页：删对象 + **把全部句柄置空**（它们是 s_lang 的子对象，随父一起被销毁）。
 * ⚠️ 漏清任何一个，下载收尾时那个 `if (s_lang)` 就漏判了它的兄弟 —— 野指针写。 */
static void lang_close(void)
{
    /* 🔴 用户主动离开本页 = 「我现在不想重启」⇒ 撤掉那枪自动重启。
     *    语言已经落盘，下次开机生效；界面也一直保持旧语言，不会出方框。 */
    lang_autorestart_cancel();
    if (s_lang) {
        lv_obj_del(s_lang);
        s_lang = NULL;
    }
    s_lang_row_en   = NULL;
    s_lang_row_zh   = NULL;
    s_lang_status   = NULL;
    s_lang_prog_trk = NULL;
    s_lang_prog_fil = NULL;
}

static void open_lang(void)
{
    lang_close();          /* 幂等；也顺手把上一次那批句柄清干净 */

    /* 本页的对象全删了 ⇒ 专用点按池的槽可以从 0 重新分配（槽里存的 cb 指向已销毁的
     * 对象，留着只会在下一次 open 时被覆盖 —— 归零是为了让"第几个键用哪个槽"可预期）。 */
    int ctx_i = 0;

    lv_obj_t *scr = lv_scr_act();
    s_lang = lv_obj_create(scr);
    lv_obj_set_size(s_lang, 360, 360);
    lv_obj_set_pos(s_lang, 0, 0);
    lv_obj_set_style_bg_color(s_lang, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_lang, LV_OPA_COVER, 0);   /* 不透明：独立二级页 */
    lv_obj_set_style_border_width(s_lang, 0, 0);
    lv_obj_set_style_pad_all(s_lang, 0, 0);
    lv_obj_clear_flag(s_lang, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(s_lang);

    lv_obj_t *t = lv_label_create(s_lang);
    lv_label_set_text(t, lang_pick("语言", "Language"));
    lv_obj_set_style_text_font(t, &si_yuan_black_icon_16, 0);
    lv_obj_set_style_text_color(t, lv_color_white(), 0);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 40);   /* 与其它二级页标题同高 */

    /* 两行单选。用 make_text_btn（矩形文字键）而不是圆图标键：
     * 语言名是**不定长文本**（"Chinese (Simplified)" 20 个字符），圆键里放不下。 */
    s_lang_row_en = make_text_btn(s_lang, 180, LANG_ROW_CY1, LANG_ROW_W, LANG_ROW_H,
                                  "English", tap_lang_en, NULL, &s_lang_ctx[ctx_i++]);
    s_lang_row_zh = make_text_btn(s_lang, 180, LANG_ROW_CY2, LANG_ROW_W, LANG_ROW_H,
                                  lang_zh_label(), tap_lang_zh, NULL, &s_lang_ctx[ctx_i++]);

    /* 状态行：居中定宽 300（不定宽的话 set_text 每次都会让 label 重新按内容自适应，
     * 长句会横向铺到圆外）。 */
    s_lang_status = lv_label_create(s_lang);
    lv_label_set_text(s_lang_status, "");
    lv_obj_set_style_text_font(s_lang_status, &si_yuan_black_icon_14, 0);
    lv_obj_set_style_text_color(s_lang_status, lv_color_hex(0xC7C7CC), 0);
    lv_obj_set_width(s_lang_status, LANG_STATUS_W);
    lv_obj_set_style_text_align(s_lang_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_lang_status, LV_ALIGN_TOP_MID, 0, LANG_STATUS_Y);

    /* 进度条：轨道 + 填充两个纯 lv_obj。
     * 🔴 不用 `lv_bar`：这里只需要"一根会长、会缩到 0 的条"，而 lv_bar 会带进它自己的
     *    主题样式与值动画 —— 在 200×8 这个尺寸上反而不好控（且它的动画会与"进度回退"
     *    打架：重进页面时我们要它**立刻**回到 0）。 */
    s_lang_prog_trk = lv_obj_create(s_lang);
    lv_obj_remove_style_all(s_lang_prog_trk);
    lv_obj_set_size(s_lang_prog_trk, LANG_PROG_W, LANG_PROG_H);
    lv_obj_set_pos(s_lang_prog_trk, LANG_PROG_X, LANG_PROG_Y);
    lv_obj_set_style_bg_color(s_lang_prog_trk, lv_color_hex(0x2C2C2E), 0);
    lv_obj_set_style_bg_opa(s_lang_prog_trk, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_lang_prog_trk, LV_RADIUS_CIRCLE, 0);
    lv_obj_clear_flag(s_lang_prog_trk, LV_OBJ_FLAG_CLICKABLE);

    s_lang_prog_fil = lv_obj_create(s_lang_prog_trk);
    lv_obj_remove_style_all(s_lang_prog_fil);
    lv_obj_set_size(s_lang_prog_fil, 0, LANG_PROG_H);
    lv_obj_set_pos(s_lang_prog_fil, 0, 0);
    lv_obj_set_style_bg_color(s_lang_prog_fil, lv_color_hex(CC_COLOR_THEME), 0);
    lv_obj_set_style_bg_opa(s_lang_prog_fil, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_lang_prog_fil, LV_RADIUS_CIRCLE, 0);
    lv_obj_clear_flag(s_lang_prog_fil, LV_OBJ_FLAG_CLICKABLE);

    /* ［立即重启］键已删（2026-10-06 用户口径）：成功后 1.5s 自动重启。
     * 点按池只剩两行单选（LANG_CTX_N = 3 留 1 槽余量）。 */

    make_bottom_hint(s_lang, HINT_CY_CC);
    /* 从底部横条处上滑 → 直接返回主页（关掉整层控制中心） */
    sdgoods_swipe_page_bind(s_lang, lang_back, sdgoods_cc_close_anim);
    /* 从最左边起手左→右滑 → 只关本页、回到设置页 */
    sdgoods_tap_normalize(s_lang);

    /* ---- 进页时的初始态 ----
     * 🔴 高亮标的是「**已选择**的语言」= NVS 里那个（下次开机生效的），不是运行时那个。
     *    用运行时的话，"选了中文、还没重启"进来会看到高亮在 English —— 用户刚点的那一
     *    下像是被吞了。两者不一致时由 lang_status_idle() 补一句"重启后生效"。 */
    const sdg_lang_t sel = sdg_i18n_persisted();
    lang_row_mark(s_lang_row_en, sel == SDG_LANG_EN);
    lang_row_mark(s_lang_row_zh, sel == SDG_LANG_ZH);
    lang_prog_set(0);          /* 复用同一份对象结构时要清掉上一轮那截填充 */
    if (s_lang_busy) {
        /* 上一次的下载还在飞（用户退出去又进来了）：直接回到"下载中"的观感；
         * 后续的进度投递会落在这一份**新的**对象树上（旧对象已销毁，但回调里判 s_lang）。 */
        lang_prog_visible(true);
        lang_status_text(lang_pick("正在下载字库…", "Downloading..."));
    } else {
        lang_prog_visible(false);
        lang_status_idle();
    }

    /* 自证（真机验收靠它判"现在在哪一页"、以及"盘上到底有没有包"）：
     * 判据一律建在**日志**上 —— 打开串口就常有幻触，一次上滑就能把 CC 收掉，
     * 截图里看到的是主页而脚本自己毫无察觉（2026-09-29 踩过，见 sdgoods_cc_close 的注释）。 */
    ESP_LOGI(TAG, "cc: page: language (cur=%s busy=%d zh_pack=%d zh_label=%s)",
             sdg_i18n_code(), (int)s_lang_busy,
             (int)(sdgoods_fontpack_installed ? sdgoods_fontpack_installed(CC_LANG_ZH) : false),
             lang_zh_label());
}

static void open_lang_async(void *p) { (void)p; open_lang(); }

static void tap_lang(void *ud)
{
    (void)ud;
    ESP_LOGI(TAG, "tap: Language");
    /* 与 tap_device / tap_vol 同一条：回调里**同步**改对象树会在输入事件内部重入，
     * 统一延到下一拍（lv_async_call 在 LVGL 线程里调是安全的，见 sdgoods_lvgl.h 的对比）。 */
    lv_async_call(open_lang_async, NULL);
}

/* 左缘右滑：回**设置页**（本页是从设置进来的，不是从主页）。 */
static void lang_back(void)
{
    if (s_lang) {
        ESP_LOGI(TAG, "cc: page: language closed (back)");
    }
    lang_close();
    open_set();
}

/* 调试开页（which=13）：先按真实路径把设置页建出来，再进语言页 ——
 * 这样左缘右滑返回时落到的是**真的**设置页，不是"层级跳空"（同 which=12 的说明）。 */
static void debug_open_lang_async(void *p)
{
    (void)p;
    sdgoods_cc_close();
    sdgoods_cc_open();
    open_set();
    open_lang();
}

/* ---- 二级页确认弹窗的**共用几何**（两个消费者：网络页「断开网络」/ 设备页「解绑」）----
 * 面板 280×160 居中 ⇒ x 40..320、y 100..260；圆内校验（取四个角，最远那个）：
 *   (40,100) dx140 dy80 → 161.2 < 176 ✓   (320,260) 同 ✓
 * 面板内（pad=0、border=0 ⇒ 内容区 == 面板盒）：
 *   标题      TOP_MID y=22 起（16px 字体占 y 22..42）
 *   说明文字  TOP_MID y=48 起（14px 字体占 y 48..82，两行）
 *   按钮 116×44   两枚：x 16..132 与 x 148..264 ⇒ 中心 cx=74 / 206；cy=120（y 98..142）
 * ⚠️ 按钮坐标是**面板内容坐标**（make_text_btn 按父对象内容区摆），不是屏幕坐标。
 * 🔴 2026-10-23 按 `CC_GEO_*` 重排（原来的 32 高 / 150 面板是"267 天条"时代的压缩版）：
 *    32 高的键只有指尖接触面（63~79px）的一半 ⇒ "按中心"必然常落空，用户只能往上缘按。
 *    ⇒ 键高 **32 → 44**、面板 **150 → 160**、键心 **112 → 120**（屏幕上 198..242）；
 *      仍 <56 ⇒ 呼叫方再补 `DLG_BTN_HIT_PAD`（每边 6）。两枚之间**可见缝 16px**，
 *      各外扩 6 之后还剩 4px，不会互相抢。
 * 🔴 位置沿革：2026-09-29 从「网络页那一节」上移到**设备页之前** —— 设备页的解绑确认框
 *    也要用同一套几何。宏是同一翻译单元内的**唯一定义处**，别在下面再写一份副本
 *    （-Werror 下直接 "DLG_W" redefined）。 */
#define DLG_W        280
#define DLG_H        160
#define DLG_BTN_W    116
#define DLG_BTN_H    44    /* 2026-10-23：32 → 44（32 只有指尖接触面的一半，见上面那段） */
#define DLG_BTN_CY   120   /* 面板内 ⇒ 屏幕 198..242（面板底 260 还剩 18px） */
/* 命中区外扩（每边 +N）。44 → 补到 56（`CC_GEO_HIT_MIN`）。
 * ⚠️ 与"两枚之间的可见缝 16px"是一对：16 − 6×2 = 4 > 0，不重叠。 */
#define DLG_BTN_HIT_PAD 6
#define DLG_BTN_CX1  74
#define DLG_BTN_CX2  206
#define DLG_COLOR_BG     0x1C1C1E   /* 面板底（比页面的纯黑亮一档，才看得出是浮层） */
#define DLG_COLOR_DISC   0xFF453A   /* 危险动作按钮走红（与电量低/键盘红字提示同红） */
#define DLG_COLOR_DISC_PRESSED 0xD3342A  /* 上面那个红的按下态（压暗一档） */
#define DLG_COLOR_SAFE   0x3A3A3C   /* 非破坏性按钮（Cancel / 保留） */
/* ---- 实心主题按钮（2026-10-12 晚，用户口径：「取消按钮改为实心主题色」）------------
 * 🔴 与启动器那边的 `C_PRIMARY_BG/FG/PRESSED`（main/ui_app_menu.c）以及键盘的
 *    `KB_LET_BG/FG/PRESSED` 是**同一套值**：设备上"主题绿实心按钮"只有这一种，
 *    别另起一个绿（同 CC_COLOR_THEME 的注释）。
 * ⚠️ 三者必须**成组**使用：只设底色不设字色 ⇒ 主题绿底上压白字，对比度 ≈ 1.9:1，
 *    在圆屏上基本读不出来（用户 2026-10-01 那条「按钮不明显」的教训）。
 * ⚠️ 也要覆盖 `LV_STATE_PRESSED`：`make_text_btn()` 给按下态的默认值
 *    （先在 0x2C2C2E 上设 0x3A3A3C）会把绿块按成一团暗灰。 */
#define DLG_COLOR_PRIMARY          CC_COLOR_THEME   /* 0xA1E307 */
#define DLG_COLOR_PRIMARY_PRESSED  0x86BE06
#define DLG_COLOR_PRIMARY_FG       0x000000

/* ==========================================================================
 * ---- 「设备」二级页（P2：MAC / 配对码输入 / 配对状态 / 解绑 / 清空）--------
 *
 * 2026-09-29 用户口径（docs/PUSH_INSTALL.md §8「P2 · 打磨」第 1 条）：
 * 控制中心加「设备」页 —— 显示 MAC、配对码输入、配对状态、解绑。
 *
 * 为什么需要这一页：设备拿到「设备令牌」的既有途径只有串口注入（P0 的临时手段），
 * 普通用户做不到。而令牌本体是 48 个 hex 字符，在圆屏虚拟键盘上敲一遍不现实
 * ⇒ 网页生成 6 位配对码、设备只敲这 6 位。本页就是那个输入口。
 *
 * 🔴 2026-09-29 本页的三条修订（都来自用户当轮口径，改前请先读）：
 *   ① 「输入配对码时，使用滑动输入，和输入 wifi 密码一样」
 *      ⇒ 配对码**不再自带 12 键数字小键盘**，改为复用网络页那套**共享滑选键盘**
 *        （s_kb + KB_PAGE_PAIR）。旧实现是 make_text_btn × 12 + sdgoods_tap_normalize
 *        （纯点按、滑到别的键就丢弃动作），既没有滑选也没有拖动预览。
 *   ② 「配对码页面支持手势返回上一级」
 *      ⇒ 旧的自建键盘**一个手势都没绑**（页内注释还写着「底部上滑整页退出」，实际没接），
 *        键盘一开就只能点 OK 或 DEL 到死。改用共享键盘后，它自带的
 *        「底部上滑 → 回主页」「左缘右滑 → 返回上一级（= 本设备页）」直接生效。
 *   ③ 「配对码页面底部文案要适配圆形屏幕，现在已经超出显示区域了」
 *      ⇒ 旧键盘的状态行是 280px 定宽 + BOTTOM_MID(-34)（≈ y 309..326），而 y=326 处
 *        圆内可用宽只有 2·√(180²−146²) ≈ 210px ⇒ 文案横向冲出了圆。现在这条状态行
 *        由共享键盘承担，见 open_kb_pair() 里那段「配圆」几何。
 *   ④ 「设备取消配对，要询问是否清空设备」⇒ Unpair 不再一按就解绑，先弹确认框
 *      （见 dev_unpair_dlg_open()）。
 *      🔴 该口径随后被用户**当场修正**（同轮追加）：「设备端取消配对和网页上删除设备
 *         功能一致，都是清除设备未安装的应用列表，已经安装的应用不影响」
 *         ⇒ 原来的「只解绑 / 解绑并清空」二选一**作废**（两条路语义已相同），
 *           弹窗退化成**单动作确认框**；"清空"的含义收窄为"清未安装列表"，
 *           **不再擦槽**（已装应用与 appdata 一概不动）。
 *      🔴 连带一条（用户同句）：「如果设备没在线，网页端已经删除了设备，等设备在线时，
 *         设备检测到连接不上平台，自己要清除本地未安装应用记录」
 *         ⇒ 设备被平台删掉（任何带令牌的请求拿到 401）时走**同一个入口**自愈。
 *
 *      🔴 2026-09-30 再进一步：解绑**不再只清本地** —— 平台侧那张卡片要变成
 *         「已解绑 / MAC 删掉 / 已装应用清空 / 推送列表保留」，所以用户按 Unpair 走的是
 *         `sdgoods_devlink_unpair()`（先通知平台、失败则落盘等联网补报，再本地清理）。
 *         `sdgoods_devlink_unpair_local()` 仍在，但只剩"401 自愈"与"本地那半边"两个角色 ——
 *         本页**不要**直接调它。
 *
 * ⚠️ 本文件在**组件层**，而设备身份（令牌 / 平台地址 / HTTP 栈 / 清空设备）都在 main/ 的
 *    sdgoods_devlink.c / sdgoods_cmd.c 里。组件不能反向依赖 main（会成环），所以走弱符号解耦
 *    （与 sdgoods_console.c 引用 sdgoods_launcher_install_* 同构）：main 侧提供强实现。
 *    未接线时（例如被裁掉 devlink 的固件）本页照常能进，只是按钮报 Not supported ——
 *    判空是**必须**的，弱符号在无人提供时其值就是 NULL，直接调用等于跳空指针。
 * ========================================================================== */

extern esp_err_t   sdgoods_devlink_pair(const char *code) __attribute__((weak));
extern esp_err_t   sdgoods_devlink_set_token(const char *token) __attribute__((weak));
extern const char *sdgoods_devlink_last_error(void) __attribute__((weak));
extern const char *sdgoods_devlink_token(void) __attribute__((weak));
extern void        sdgoods_devlink_mac_str(char *out, size_t cap) __attribute__((weak));
/* 用户按「Unpair」的**唯一入口**（2026-09-30 起，本页就调它）：
 *   ① 先尽力 `POST /devices/me/unpair` 告诉平台（**必须用现在的令牌**，第 ③ 步会清掉）；
 *   ② 通知不到（离线 / 出错）⇒ 把令牌与"待补报"落盘，devlink 任务在联网时补报；
 *   ③ 本地清理（清未安装列表 + 清令牌 + 重建主页）—— 等价于下面的 unpair_local。
 * 🔴 本页**不要**直接调 unpair_local：它只是第 ③ 步，漏了第 ① 步平台那张卡就永远停在
 *    "已配对"，用户看到的和屏上发生的对不上。 */
extern esp_err_t   sdgoods_devlink_unpair(char *reason, size_t cap) __attribute__((weak));
/* 本机「取消配对」的**本地半边** —— 清未安装列表 + 清令牌 + 重建主页。
 * 🔴 **已安装的应用一概不动**（4 个槽、各 app 的 appdata、/appdata/wifi/ 凭据全部保留）。
 *    ⚠️ 别和平台下发的 `WIPE`（「清空设备」：擦槽 + 清各 app appdata）搞混 —— 那条走
 *       sdgoods_cmd.c 的 exec_wipe()，比这里重得多。
 * 🔴 main 侧的实现也被「设备发现自己被平台删了」那条 401 自愈路复用
 *    （用户：「设备没在线时网页删了设备，设备上线后检测到连不上平台，自己要清除本地
 *      未安装应用记录」）⇒ 组件层**不要再自己调 set_token(NULL)**，否则两条路会漂移。
 * 同步阻塞（落盘 + 删文件）⇒ 只能在后台任务里调，绝不上 LVGL 线程。reason 回填人话（容量 ≥ 96）。
 * 未接线的固件（被裁掉 devlink 的）里它是 NULL ⇒ **判空之后再调**。 */
extern esp_err_t   sdgoods_devlink_unpair_local(char *reason, size_t cap) __attribute__((weak));

/* ---- 「关于 → 重置」两档的执行入口（main/sdgoods_reset.c，2026-10-10）--------
 * 同样的弱符号解耦：本页只负责"问清楚 + 显示进度"，活由 main 侧那条链去做。
 *
 * 🔴 `sdgoods_reset_request()` **非阻塞**：它只把一条 op="RESET" 的本机指令投进
 *    sdgoods_cmd 的**常驻队列**，活由 cmd 任务（10 KB 静态栈）跑 —— 本页**绝不能**
 *    为了它新建任务（内部 DRAM 最大连续块只剩 7680 B，动态建必失败，见 sdgoods_cmd.c）。
 * 🔴 `cb` 在**做完之后**从 cmd 任务调用一次 ⇒ 里面**不许直接碰 LVGL 对象**，
 *    要改界面先 `sdgoods_lvgl_post()` 转过来。
 * ⚠️ 未接线的固件（没编 sdgoods_reset.c）里它是 NULL ⇒ 两个按钮一律报"本固件不支持"，
 *    而不是跳空指针。判空是必须的，与上面那批同规矩。 */
extern esp_err_t   sdgoods_reset_request(int kind, void (*cb)(bool ok)) __attribute__((weak));

/* 「重置在飞」查询（2026-10-10）：同样是**弱符号** —— 未接线的固件里它是 NULL，
 * 判空即跳过 ⇒ 行为退回没有守卫之前，绝不链接失败。
 *
 * 🔴 谁在用、为什么：
 *   ① `about_reset_done_async()`（本文件）—— 完成回调发现进度层**没了**时，
 *      必须**补建一层**再重启，绝不允许裸重启（裸重启的下一帧就是新主页，
 *      用户看到的正是"重置完跳回主页"）；
 *   ② `sdgoods_cc_open()`（本文件）—— 进度层后面那十几秒里，一次幽灵下滑手势
 *      就能把控制中心盖到进度层之上（本工程真机确有幻触：见 sdgoods_cc_close 开头
 *      那条"一次幽灵上滑就把整层 CC 收掉"的记录）。置位期间直接不打开。 */
extern bool        sdgoods_reset_in_progress(void) __attribute__((weak));

/** 置位期间返回 true（未接线固件恒 false）。集中一处，省得三处各判一次空指针。 */
static bool reset_in_flight(void)
{
    return sdgoods_reset_in_progress && sdgoods_reset_in_progress();
}

/* ⚠️ 上面那个 `int kind` 的真身是 main 侧的 `sdgoods_reset_kind_t`（0=APPS / 1=FACTORY）。
 *    组件层不能 include main 的头文件，所以这里写 int 并在**两边**都注明了同值约定
 *    （见本文件 s_about_dlg 声明处的 ABOUT_RESET_*）。改一边必须改另一边。 */

/* make_text_btn 定义在本文件靠后的 Wi-Fi 弹窗那一节（:2651），这里先声明。 */
static lv_obj_t *make_text_btn(lv_obj_t *parent, int cx, int cy, int w, int h,
                               const char *label, sdgoods_tap_cb_t cb,
                               void *ud, sdgoods_tap_ctx_t *ctx);

/* 键盘关闭：`pair_done_async`（本页内）要调它，而它的定义在更靠后的
 * dev_kb_open 那一节 ⇒ 漏声明会得到
 *   `error: implicit declaration of function 'dev_kb_close'` +
 *   `error: static declaration of 'dev_kb_close' follows non-static declaration`
 * （隐式声明先把它当 extern int()）。**别去改它的类型，把原型提前即可**。 */
static void dev_kb_close(void);

/* 平台主题色 `CC_COLOR_THEME`（0xA1E307）**已上移到文件头部**（`static const char *TAG` 之后，
 * 见 :483 一带）—— 滑块页与设备页都要先用它，宏只在最早的使用点之前出现**一次**。 */

/* 配对码位数（与平台 PAIR_CODE_LENGTH / sdgoods_devlink.h 同口径）。
 * 🔴 键位表**不再在本页**：配对码已经改用共享滑选键盘的 KB_PAGE_PAIR 页
 *    （3 列 × 4 行：1..9 / DEL 0 OK，键表见 kb_row_ptr 那一节）。
 *    旧实现（DEV_KEY_COLS/ROWS/W/H/X0/Y0/STEPX/STEPY + DEV_KEYS[12]）已整体删除 ——
 *    那套几何是给 make_text_btn 点按式小键盘算的，与滑选键盘的键表无关。 */
#define DEV_CODE_LEN   6

/* 身份两行的几何（2026-09-30 用户口径：「配对页面 第一行的 Paired、MAC 之间的间距调整一下」）。
 * 🔴 原来是一行**两段文本** `MAC  %s\n%s`：行距只能是字体行高（17px）没得调，
 *    而且一行文本里**没法只给半行换色** —— 而本轮还要「配对后 Paired 显示主题绿色」
 *    ⇒ 一并拆成**两个 label**，行距变成显式常量、半行着色也顺手解决。
 *    两个 label 都 TOP_MID 居中、宽 260（不贴圆边，与原来同一个盒宽）。 */
#define DEV_MAC_Y          88               /* 第 1 行（MAC）顶边 —— 与原实现同位，不动 */
#define DEV_FONT_LH        17               /* si_yuan_black_icon_14 的行高（见 fonts/ 的 .line_height） */
#define DEV_KV_GAP         6                /* 两行之间的**额外**间距（0 = 原来那样紧贴 17px 行距） */
#define DEV_PAIRED_Y       (DEV_MAC_Y + DEV_FONT_LH + DEV_KV_GAP)     /* = 111 */
/* Paired 用主题绿、未配对/不支持仍是原来的浅灰（0xC7C7CC，见建屏处的文字色）。 */
#define DEV_STATE_ON_COLOR CC_COLOR_THEME
#define DEV_STATE_OFF_COLOR 0xC7C7CC
/* 页内 Pair / Unpair 的几何与命中区外扩（2026-10-23，见 open_device 里那段推导）：
 * 可见 116×44 ⇒ 每边 +6 补到 128×56；两枚之间可见缝 16px ⇒ 外扩后仍留 4px。 */
#define DEV_BTN_CY         202
#define DEV_BTN_W          116
#define DEV_BTN_H           44
#define DEV_BTN_HIT_PAD      6

static lv_obj_t  *s_dev              = NULL;   /* 设备二级页 */
static lv_obj_t  *s_dev_page_status  = NULL;   /* 页内状态行（配对结果 / 不支持提示） */
static lv_obj_t  *s_dev_mac_lbl      = NULL;   /* 身份第 1 行：MAC */
static lv_obj_t  *s_dev_paired_lbl   = NULL;   /* 身份第 2 行：Paired（主题绿）/ Not paired（灰） */
static lv_obj_t  *s_dev_pair_btn     = NULL;   /* 页内 Pair 键（已配对时置灰 + 不可点） */
static lv_obj_t  *s_dev_unpair_btn   = NULL;   /* 页内 Unpair 键（**未配对**时置灰 + 不可点） */
static char       s_dev_code[DEV_CODE_LEN + 1];/* OK 那一刻从键盘缓冲区拷来的配对码 */
static char       s_dev_status[96];
static char       s_dev_unpair_msg[96];        /* 后台解绑的结果文案（任务写、LVGL 线程读） */
static bool       s_dev_busy = false;

/* 解绑确认弹窗的两个句柄（用户 2026-09-29：「设备取消配对，要询问是否清空设备」）。
 * 🔴 必须声明在 close_device() **之前**：那个函数要把它们一并置空，而它的定义在前。
 *    两者都是 s_dev 的子对象 ⇒ 页一关就随之销毁，只剩野指针要清（同页内其它句柄）。 */
static lv_obj_t  *s_dev_dlg       = NULL;   /* 面板 */
static lv_obj_t  *s_dev_dlg_scrim = NULL;   /* 全屏遮罩（点它 = 取消） */

/* 设备页自己的 tap 上下文池：页内 2 键（Pair / Unpair）+ 解绑确认弹窗 3 个可点对象
 * （遮罩 + Cancel + Unpair）。
 * 🔴 配对码键盘**不占**这里 —— 它已改用共享键盘，走 kb_bind_slide（自带 PRESS_LOCK 的
 *    三事件），**完全不使用 sdgoods_tap_ctx_t**（旧实现才有一个 s_dev_kb_ctx[12]）。
 * ⚠️ 池子按「同一时刻活着的对象数」备足：页内 2 键常驻，弹窗再叠 3 个 ⇒ 至少 5 槽，取 6。
 *    绝不能两个活着的对象共用一槽（sdgoods_tap_ctx_t 里存着 cb 指针，后绑的覆盖前者
 *    ⇒ 点 A 触发 B 的动作）；本文件已因「多按钮绑同一槽」踩过两次，别再造第三次。
 *    ⚠️ 注意「共用槽」与「共用回调」是两件事：遮罩与 Cancel 键**回调相同**（都是关弹窗），
 *       但**必须各占一槽**（槽里存的是「哪个对象 → 哪个 cb」，共用槽会让后绑的赢）。 */
#define DEV_CTX_N         6
#define DEV_CTX_PAIR      0   /* 页内：Pair */
#define DEV_CTX_UNPAIR    1   /* 页内：Unpair */
#define DEV_CTX_DLG_CANCEL 2  /* 弹窗：Cancel（与遮罩同回调，但各自占槽） */
#define DEV_CTX_DLG_REMOVE 3  /* 弹窗：Unpair（真的执行） */
#define DEV_CTX_DLG_SCRIM 4   /* 弹窗：遮罩（点弹窗外 = 取消） */
static sdgoods_tap_ctx_t s_dev_ctx[DEV_CTX_N];

/* 设备页「状态行」的唯一写入口。
 * 🔴 为什么要同时写两处：结果文案可能出现在两种时刻 ——
 *    · 配对失败时**键盘还开着**（用户要接着改码），此时看得见的那一行是共享键盘底部
 *      的 s_kb_status（由 s_kb_status_txt 驱动，每次 kb_refresh 都会重刷）；
 *    · 配对成功 / 解绑后**键盘已关**，看得见的是本页自己那行。
 *    只写本页那行 ⇒ 失败时用户看不到原因（被键盘盖住）；只写键盘那行 ⇒ 关掉键盘后
 *    结果就消失了。所以两处都写，谁在场谁显示。 */
static void dev_status_set(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void dev_status_set(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_dev_status, sizeof(s_dev_status), fmt, ap);
    va_end(ap);
    if (s_dev_page_status) {
        lv_label_set_text(s_dev_page_status, s_dev_status);
    }
    /* ⚠️ 必须走 kb_status_set（改 s_kb_status_txt 再 kb_refresh）：直接 set_text 会被
     *    下一次 kb_refresh（滑选每移动一格就刷一次）的显隐/文案判据绕过去。
     *    🔴 v2.0.102 起键盘底部那行**默认是 HIDDEN 的**，写了消息才会显出来
     *    —— 配对失败这条路径因此变得更关键（它是那行现在最主要的出场机会）。 */
    if (kb_is_pair_page()) {
        kb_status_set(s_dev_status);
    }
}

/* 把一枚 make_text_btn 置成 / 恢复「不可用」。
 * 🔴 三件事必须**一起**做（只做一半都会读成"按钮是活的"）：
 *    ① 底色压暗 + 文字转灰（视觉）；
 *    ② `LV_STATE_PRESSED` 的底色也要一起改暗 —— `make_text_btn` **无条件**装了
 *       pressed 高亮（0x2C2C2E → 0x3A3A3C），不清掉的话按钮虽然按不动，
 *       手指压上去仍会**变亮**，看起来像"点了没反应"（同源教训：web 侧
 *       `.devtoken-btn` 的 `:disabled` 必须显式写）。；
 *    ③ `lv_obj_clear_flag(CLICKABLE)` —— 这一条才是真正让它**不可点**：
 *       LVGL 的命中测试会跳过不可点对象 ⇒ 连 PRESSED 事件都不会产生
 *       （`sdgoods_tap_bind` 绑的就是 PRESSED/PRESSING/CLICKED 三件套）。
 *       ⚠️ 顺带的好处：这一片会把手势让给底下的设备页 ⇒ 上滑/左缘后滑照旧有效。 */
static void dev_btn_set_disabled(lv_obj_t *b, bool off)
{
    if (!b) {
        return;
    }
    lv_obj_t *l = lv_obj_get_child(b, 0);   /* make_text_btn 的唯一子对象就是那枚 lv_label */
    if (off) {
        lv_obj_set_style_bg_color(b, lv_color_hex(0x1C1C1E), 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(0x1C1C1E), LV_STATE_PRESSED);
        if (l) {
            lv_obj_set_style_text_color(l, lv_color_hex(0x636366), 0);
        }
        lv_obj_clear_flag(b, LV_OBJ_FLAG_CLICKABLE);
    } else {
        lv_obj_set_style_bg_color(b, lv_color_hex(0x2C2C2E), 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(0x3A3A3C), LV_STATE_PRESSED);
        if (l) {
            lv_obj_set_style_text_color(l, lv_color_white(), 0);
        }
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    }
}

/* 页内「身份」两行（MAC + 配对状态）。配对成功 / 解绑后都要重刷。
 * 🔴 2026-09-29 用户口径「配对页面把设备令牌显示删除」⇒ **令牌预览整条删除**：
 *    旧实现打的是 `Paired  %.8s...`（令牌前 8 位），用户认为不该在屏上出现令牌。
 *    ⚠️ 只删「预览」，**配对状态两态保留** —— 用户反对的是显示令牌，不是显示配没配上；
 *       「Not paired / Paired」是这块屏唯一的配对状态指示（删了两态用户就没法判断了）。
 *    ⚠️ sdgoods_devlink_token() 这个弱符号仍要留着当**能力探针**（未接线的固件里
 *       它不存在 ⇒ 报 Unsupported），所以 extern 声明不能一起删。
 * 🔴 2026-09-30 追加两条用户口径（原话：「配对后，Paired显示主题绿色」/
 *    「已经配对的时候，配对按钮变灰色，禁止点击」）：
 *    · Paired → **主题绿** CC_COLOR_THEME；Not paired / Unsupported → 原浅灰。
 *    · **已配对时 Pair 键置灰 + 不可点**（用 dev_btn_set_disabled）。
 * 🔴 2026-10-01 追加第三条（原话：「如果没有配对，设备端 Unpair 为灰色不可用按钮」）：
 *    · **未配对时 Unpair 键置灰 + 不可点**。与上一条合起来就是「两个键的可用性互为反面」——
 *      任一时刻**恰好一个**可用，这既是用户要的，也顺带把"误触"面收到最小。
 *    ⇒ 本函数是这三件事的**唯一落点**，因为「配对成功」「解绑」「进页」三条路都会经过它
 *      （解绑走 tap_dev_unpair 的收尾，见那里）。别在别处再补一份状态 —— 会出现
 *      「进页是灰的、配对后不灰」这类只在某条路径上出现的偏差。 */

/* 调试开关（2026-09-30）：把「身份第 2 行」**当成指定的配对态**来渲染。只为验收可见性。
 * 为什么需要它：这册屏的配对态不是随叫随到的 —— 要看成未配对态得先把机器真的解绑，
 * 要看成已配对态得先去网页生成一枚配对码、再在圆屏上敲 6 位数字，**两个方向都不可重复**。
 * 这个开关让屏上**走的是真实渲染路径**（同一个 dev_state_refresh()、同一个
 * dev_btn_set_disabled()），只把 `paired` 的取值换成三态覆盖，
 * 所以量到的绿色与灰色就是真货，不是另画一套。
 * 🔴 2026-10-01 起它同时是「Unpair 置灰」这条口径的**双向**验收开关（这一条天生需要两态）：
 *    `{pair0!` ⇒ Not paired + Pair 可用 + Unpair 置灰；
 *    `{pair1!` ⇒ Paired（主题绿）+ Pair 置灰 + Unpair 可用。
 *    两态各截一张图 + 各读一次 `device: state ... pair_btn=... unpair_btn=...` 就是完整证据。
 * 串口入口：`{pair1!` / `{pair0!` / `{pairr!`（与 `{srv1!` 同一形态，见 launcher_main.c mode 3）。
 * ⚠️ 只影响**显示**：一个字节都不写 flash，重启即回到真实状态。
 * ⚠️ 也影响 tap_dev_unpair 的那道防御锁（它同样读这个三态）—— 这是**有意的**：
 *    否则 `{pair1!` 下按钮画成可用、按下去却被锁拦住，验收会判成"功能坏了"。 */
/* 🔴 2026-10-01 从 bool 扩成**三态**（`{pair<0|1|r>!`）—— 直接原因是一次踩坑：
 *    本机平时**真的**是已配对（appdata 里有令牌），而旧写法
 *        paired = s_dev_force_paired || (tok && tok[0]);
 *    是**"或"**，只能把状态**加**成已配对、**减不掉** ⇒ 用 `{pair0!` 根本造不出
 *    「未配对」态。而「未配对 ⇒ Unpair 置灰」这条口径**只在未配对态才可验** ——
 *    第一版验收 15 条里 9 条假红（含 4 条像素判据）全都是这一个根因，
 *    当时的错误结论会是"功能没实现"，其实功能一直是对的、只是屏上从来没进过那一态。
 *    ⇒ 三态：+1 强制已配对 / -1 强制未配对 / 0 跟随真实令牌。 */
#define DEV_PAIR_FORCE_UNPAIRED (-1)
#define DEV_PAIR_FORCE_REAL       0
#define DEV_PAIR_FORCE_PAIRED     1
static int s_dev_pair_force = DEV_PAIR_FORCE_REAL;

/* 屏上"到底算不算已配对"的**唯一口径**：三态覆盖优先，否则看真实令牌。
 * ⚠️ 视觉（Paired 主题绿 / 两键置灰）与行为（tap_dev_unpair 的防御锁）都必须走这一个函数，
 *    否则会出现"画成可用、按下去被拦"这种自相矛盾的现场。 */
static bool dev_effective_paired(const char *tok)
{
    if (s_dev_pair_force > 0) {
        return true;
    }
    if (s_dev_pair_force < 0) {
        return false;
    }
    return tok && tok[0];
}

static void dev_state_refresh(void)
{
    if (!s_dev_mac_lbl && !s_dev_paired_lbl) {
        return;
    }
    char mac[24];
    if (sdgoods_devlink_mac_str) {
        sdgoods_devlink_mac_str(mac, sizeof(mac));
    } else {
        snprintf(mac, sizeof(mac), "n/a");
    }

    const char *st;
    bool paired = false;
    if (!sdgoods_devlink_token) {
        st = SDG_T("本固件不支持", "Unsupported in this build");
    } else {
        paired = dev_effective_paired(sdgoods_devlink_token());
        st = paired ? SDG_T("已配对", "Paired") : SDG_T("未配对", "Not paired");
    }
    if (s_dev_mac_lbl) {
        lv_label_set_text_fmt(s_dev_mac_lbl, "MAC  %s", mac);
    }
    if (s_dev_paired_lbl) {
        lv_label_set_text(s_dev_paired_lbl, st);
        lv_obj_set_style_text_color(s_dev_paired_lbl,
                                    lv_color_hex(paired ? DEV_STATE_ON_COLOR : DEV_STATE_OFF_COLOR), 0);
    }
    /* 已配对 ⇒ Pair 键置灰不可点（`sdgoods_devlink_token` 缺席时也置灰：这条路配对本来就走不通）。 */
    dev_btn_set_disabled(s_dev_pair_btn, paired || !sdgoods_devlink_token || !sdgoods_devlink_pair);
    /* 🔴 2026-10-01 用户口径：「如果没有配对，设备端 Unpair 为灰色不可用按钮」。
     *    与上一行**正好互为反面** —— 两个键永远不可能同时可点，这是有意的：
     *      未配对时"取消配对"没有任何东西可取消（令牌本来就是空的），按下去最好的结果是
     *      走一遍 sdgoods_devlink_unpair() 把空令牌再清一次，最坏是把 push 缓存一起清掉
     *      —— 用户看到的是"解除配对成功了"，但设备其实从来没配上，这就是个纯误操作陷阱。
     *      已配对时 Pair 也一样没意义（`/pair` 会用新码换掉旧令牌）。
     *    ⚠️ 只判 `paired`、**不**叠 `!sdgoods_devlink_unpair` 那类能力探针：那条路走不通时
     *       dev_unpair_start() 自己会写「Unpairing is not supported in this build」，
     *       置灰会把这句话一起藏掉（用户只看到按钮点不动，没有任何解释）。 */
    dev_btn_set_disabled(s_dev_unpair_btn, !paired);

    /* 屏上那行在日志里也留一份：验收要拿 MAC 跟平台侧记的对齐，
     * 「屏上有字」证明不了那是**这台**设备。顺带把两个键是否可点打出来当判据
     * （置灰态在截图里只有 0x636366 vs 白色的差别，串口这两行才是稳的判据）。 */
    ESP_LOGI(TAG, "device: state mac=%s state='%s' pair_btn=%s unpair_btn=%s",
             mac, st, (s_dev_pair_btn && lv_obj_has_flag(s_dev_pair_btn, LV_OBJ_FLAG_CLICKABLE))
                          ? "enabled" : "disabled(grey)",
             (s_dev_unpair_btn && lv_obj_has_flag(s_dev_unpair_btn, LV_OBJ_FLAG_CLICKABLE))
                          ? "enabled" : "disabled(grey)");
}

/* `{pair<0|1|r>!` 的落点。**必须在 LVGL 线程上调用**（改的是 LVGL 对象）；
 * 串口侧经 sdgoods_lvgl_post 转发，本函数不自建队列。
 * v = +1 强制已配对 / -1 强制未配对 / 0 跟随真实令牌（三态的由来见 s_dev_pair_force）。 */
void sdgoods_cc_debug_set_pair_force(int v)
{
    s_dev_pair_force = (v > 0) ? DEV_PAIR_FORCE_PAIRED
                     : (v < 0) ? DEV_PAIR_FORCE_UNPAIRED
                               : DEV_PAIR_FORCE_REAL;
    /* 日志里把**真实令牌**也带出来：验收时最容易搞混的就是"屏上是强制态、
     * 机器其实是另一态"，这一行能让两者一眼对上（本轮 9 条假红就是没这行）。 */
    const char *tok = sdgoods_devlink_token ? sdgoods_devlink_token() : NULL;
    ESP_LOGW(TAG, "debug: pair force -> %s (real token=%s)%s",
             s_dev_pair_force > 0 ? "PAIRED"
             : (s_dev_pair_force < 0 ? "UNPAIRED" : "REAL"),
             (tok && tok[0]) ? "yes" : "no",
             sdgoods_cc_is_open() ? "" : " (device page not open yet)");
    if (s_dev_paired_lbl) {
        dev_state_refresh();
    }
}

/* ---- 配对码输入：复用「共享滑选键盘」（KB_PAGE_PAIR 页）-------------------- */

static void pair_done_async(void *arg);

/* 后台任务：真去敲网络。绝不能放在 LVGL 线程里 —— 一次 TLS 握手 + HTTP 往返
 * 是**秒级**的，在事件回调里同步做会把输入状态机按住不放（同 uninstall_async 的理由）。 */
static void dev_pair_task(void *arg)
{
    (void)arg;
    /* 拷一份码：本任务与 LVGL 线程并发跑，不能直接读 s_dev_code（用户可能已经又改了码）。 */
    char code[DEV_CODE_LEN + 1];
    memcpy(code, s_dev_code, sizeof(code));
    const bool ok = (sdgoods_devlink_pair != NULL) && (sdgoods_devlink_pair(code) == ESP_OK);
    sdgoods_lvgl_post(pair_done_async, (void *)(intptr_t)(ok ? 1 : 0));
    /* 栈水位留一行：本任务的栈是**按当时能拿到的最大连续块降级要的**（见 dev_pair_start 的
     * 说明），手上有"实际还剩多少没用到"才能判断降档到 6144 到底够不够
     * （TLS 握手是这条链上最深的一段）。单位按 IDF 的口径（字节）。 */
    ESP_LOGI(TAG, "device: pair task done ok=%d, stack high-water free = %u",
             (int)ok, (unsigned)uxTaskGetStackHighWaterMark(NULL));
    vTaskDelete(NULL);   /* 🔴 任务末尾必须自己删掉，否则每配一次泄漏一个 TCB */
}

/* 启动一次配对。由**键盘的 OK**（KB_PAGE_PAIR 分支）在拷好 s_dev_code 之后调用。
 * 返回 false = 没启动（调用方负责给出人话原因）；true = 已起任务（或已在配，重复提交被吞）。
 * 🔴 为什么必须开独立任务：见 dev_pair_task 的头注释。
 * 栈走 `DEV_NET_TASK_STACKS` 的降级阶梯，理由与事故记录见文件上方那张表的注释。 */

static bool dev_pair_start(void)
{
    if (s_dev_busy) {
        return true;      /* 正在配：吞掉重复提交（与安装链"单会话"同一种考虑） */
    }
    if (!sdgoods_devlink_pair) {
        /* "弱符号没接上"与"栈建不起来"必须分开报 —— 否则下次又会把两个原因混成一句
         * "无法配对"，而排查方向完全不同。 */
        ESP_LOGE(TAG, "device: pair unavailable - devlink pair hook not linked");
        return false;
    }
    if (s_dev_code[0] == '\0') {
        ESP_LOGE(TAG, "device: pair not started - empty code");
        return false;
    }
    s_dev_busy = true;
    /* 逐档降级：有一档塞得下就把任务起起来，并把**当时真实的最大块**打进日志 ——
     * 以后再出这类问题可以直接从日志读出余量，不必再猜。 */
    for (size_t i = 0; i < sizeof(DEV_NET_TASK_STACKS) / sizeof(DEV_NET_TASK_STACKS[0]); i++) {
        const size_t st = DEV_NET_TASK_STACKS[i];
        if (xTaskCreate(dev_pair_task, "dev_pair", (uint32_t)st, NULL, 3, NULL) == pdPASS) {
            ESP_LOGI(TAG, "device: pair task started (stack %u B, largest internal block %u B)",
                     (unsigned)st,
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
            return true;
        }
        ESP_LOGW(TAG, "device: pair task create failed at %u B (largest internal block %u B)",
                 (unsigned)st,
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    }
    s_dev_busy = false;
    ESP_LOGE(TAG, "device: cannot create pair task at any size (largest internal block %u B)",
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return false;
}

static void pair_done_async(void *arg)
{
    const bool ok = ((int)(intptr_t)arg) != 0;
    s_dev_busy = false;
    if (ok) {
        /* 先把键盘收掉再报结果：用户看清的是**设备页那一行**，不是一块盖住全屏的键盘。
         * 顺序反了的话 dev_status_set 会写进键盘底部那行，而键盘随即被删 ⇒ 文案消失。 */
        dev_kb_close();
        dev_state_refresh();
        dev_status_set(SDG_T("已配对！正在获取应用列表…", "Paired! Fetching the app list..."));
        ESP_LOGI(TAG, "device: paired by code -> push list will follow");
    } else {
        const char *e = (sdgoods_devlink_last_error && sdgoods_devlink_last_error())
                            ? sdgoods_devlink_last_error() : SDG_T("配对失败", "pair failed");
        /* 失败时**键盘留着**（用户要接着改码）⇒ dev_status_set 会同时写到键盘底部那行。 */
        dev_status_set("%s", e);
        kb_clear_input();   /* 清空重输：留着让用户一位位删更烦 */
        ESP_LOGW(TAG, "device: pair failed: %s", e);
    }
}

/* 关掉配对码键盘（= 共享键盘）。
 * ⚠️ 这里**不能**顺手清 s_dev_page_status：配对成功刚写进去的结果文案要留在页内那一行
 *    给用户看。旧实现把「键盘内那行」和「页内那行」做成同一个句柄的两种指向，关键盘时
 *    清空一次 ⇒ 成功文案跟着键盘一起没了（屏上什么都不剩）。 */
static void dev_kb_close(void)
{
    kb_back();              /* 没开键盘时是 no-op（内部判空） */
    s_dev_code[0] = '\0';
    s_dev_busy = false;
}

/* 🔴 2026-09-29 这里原本有 dev_kb_key()（12 键的数字回调）与 dev_kb_open()（自建的全屏
 *    数字小键盘：标题 + "3 9 4 _ _ _" 已输入行 + make_text_btn × 12 + 底部状态行）。
 *    整块已删除，改用共享滑选键盘的 KB_PAGE_PAIR 页：
 *      · 开键盘 = open_kb_pair()（见「设备」页的 tap_dev_pair）；
 *      · 键的分发、DEL / OK / 位数校验全部由 kb_apply / kb_ok 的 KB_PAGE_PAIR 分支承担；
 *      · 已输入内容由键盘输入框（s_kb_field，20px）显示，不再是 "_ _ _" 占位行。
 *    删掉的三条理由（都是用户当轮口径，别再把它加回来）：
 *      ① 旧键盘是**纯点按**（make_text_btn + sdgoods_tap_normalize）：没有滑选、
 *         没有拖动预览、没有功能键红字提示 —— 用户要的是「和输入 wifi 密码一样」；
 *      ② 旧键盘**没绑任何手势**：开了就出不去（只能点 OK / 一路 DEL），
 *         用户要「配对码页面支持手势返回上一级」；
 *      ③ 旧键盘底部状态行是 280px 定宽 + BOTTOM_MID(-34)，在 y≈326 处圆内可用宽只有
 *         ~210px ⇒ 文案横向冲出圆屏（用户：「底部文案要适配圆形屏幕」）。 */

/* ---- 设备页本体 ---------------------------------------------------------- */

static void close_device(void)
{
    dev_kb_close();
    if (s_dev) {
        lv_obj_del(s_dev);
        s_dev = NULL;
    }
    /* 页内对象随父删掉了 ⇒ 句柄必须同步置空（否则下次进页前它们就是野指针）。 */
    s_dev_page_status = NULL;
    s_dev_mac_lbl     = NULL;
    s_dev_paired_lbl  = NULL;
    s_dev_pair_btn    = NULL;
    s_dev_unpair_btn  = NULL;
    /* 解绑确认弹窗也是 s_dev 的子对象，随父一起销毁 ⇒ 句柄同一个道理。 */
    s_dev_dlg         = NULL;
    s_dev_dlg_scrim   = NULL;
    s_dev_busy        = false;
}

static void device_back(void)
{
    /* 左缘右滑：回**设置页**（本页是从设置进来的，不是从主页）。 */
    close_device();
    open_set();
}

static void tap_dev_pair(void *ud)
{
    (void)ud;
    if (s_dev_busy) {
        return;   /* 正在配对 / 解绑：吞掉重复点击（与安装链"单会话"同一种考虑） */
    }
    ESP_LOGI(TAG, "device: open pair-code keypad (shared slide keyboard, pair page)");
    /* 🔴 开的是**共享滑选键盘**的配对码页（不是本页自建的小键盘）：
     *    滑选 / 拖动预览 / DEL·OK 红字提示 / 底部上滑回主页 / 左缘右滑返回本页 ——
     *    这一整套都由共享键盘自带，配对码页只要一张数字键表（KB_ROW_PAIR0..3）。
     *    开页同时会把「已输入内容」清空（open_kb_page 里据 page 选预填策略）。 */
    open_kb_pair();
}

/* ---- 解绑确认弹窗（用户 2026-09-29：「设备取消配对，要询问是否清空设备」）----
 *
 * 🔴 2026-09-29 口径修正（用户当轮原文）：
 *    「设备端取消配对和网页上删除设备功能一致，都是清除设备未安装的应用列表，
 *      已经安装的应用不影响」
 * ⇒ 原来的**二选一**（Keep apps / Erase all）作废：「清空设备」这个更重的选项不存在了，
 *    取消配对只剩**一个**动作（清未安装列表 + 解绑），所以弹窗退化成**单动作确认框**。
 *    ⚠️ 别再把它改回二选一：两个选项的语义现在完全相同，留着只会让用户以为
 *      「Keep apps」能保住未安装列表、或者以为「Erase all」会连已装应用一起删 —— 都是错的。
 *
 * 按钮：左 [Cancel]（灰、非破坏）/ 右 [Unpair]（红、执行）。点遮罩 = 取消。
 * 🔴 保留这一步确认（而不是按一下就执行）：解绑**不可逆** —— 要重新去网页生成配对码，
 *    且未安装列表会被清掉。与 wifi_dlg_open「断开网络」同一条纪律：
 *    破坏性动作前先问一次，且默认动作落在「取消」侧。
 * ⚠️ 两个面板句柄声明在**本页状态区最上方**（close_device 要用），这里不再重复定义。 */

static void dev_unpair_dlg_close(void)
{
    if (s_dev_dlg) {
        lv_obj_del(s_dev_dlg);
        s_dev_dlg = NULL;
    }
    if (s_dev_dlg_scrim) {
        lv_obj_del(s_dev_dlg_scrim);
        s_dev_dlg_scrim = NULL;
    }
}

/* ---- 后台：解绑 ---------------------------------------------------------
 * 🔴 必须开独立任务：要**发一次 HTTPS**（通知平台）+ 落盘 + 删文件（push/ 下最多
 *    `SDGOODS_PUSH_ITEM_MAX` 个 .cov，2026-10-10 起 = 10 个 ≈ 511 KB），放 LVGL 线程里
 *    会把整个 UI 按住不动。
 * 🔴 本任务**只调 main 侧那一个入口** sdgoods_devlink_unpair()，一件事都不自己干：
 *    · 通知平台、失败落盘等补报，都在里面；
 *    · 清「未安装的应用列表」也在里面（pushstore_wipe）；
 *    · 清令牌同样在里面 —— 组件层**绝不再补一刀 set_token(NULL)**：那条路（设备发现自己
 *      在平台上被删了 ⇒ 401 自愈）走的是同一个本地实现，两处各写一遍必然漂移
 *      （用户口径就是「设备端取消配对和网页上删除设备功能一致」）。
 *    · 「已安装的应用」它一概不碰 ⇒ 4 个槽与各 app 的 appdata 原样保留。
 * ⚠️ 栈 8 KB：这条链上要跑 TLS 握手（devlink 的 TASK_STACK 同值）。 */
static void dev_unpair_done_async(void *arg);

static void dev_unpair_task(void *arg)
{
    (void)arg;
    bool ok = false;
    s_dev_unpair_msg[0] = '\0';
    if (sdgoods_devlink_unpair) {
        ok = (sdgoods_devlink_unpair(s_dev_unpair_msg, sizeof(s_dev_unpair_msg)) == ESP_OK);
    } else if (sdgoods_devlink_unpair_local) {
        /* 兜底：老固件只接了本地那半边（dev_unpair_start 已优先判 unpair）。 */
        ok = (sdgoods_devlink_unpair_local(s_dev_unpair_msg, sizeof(s_dev_unpair_msg)) == ESP_OK);
    } else {
        /* 未接线的固件（被裁掉 devlink）。dev_unpair_start 已经拦过一次，这里兜底。 */
        snprintf(s_dev_unpair_msg, sizeof(s_dev_unpair_msg),
                 SDG_T("本固件不支持解绑", "This build cannot unpair"));
    }
    sdgoods_lvgl_post(dev_unpair_done_async, (void *)(intptr_t)(ok ? 1 : 0));
    vTaskDelete(NULL);   /* 🔴 任务末尾必须自己删掉，否则每解绑一次泄漏一个 TCB */
}

static void dev_unpair_done_async(void *arg)
{
    const bool ok = ((int)(intptr_t)arg) != 0;
    s_dev_busy = false;
    /* 先刷身份两行：令牌已被清掉 ⇒ 这里应当变成 "Not paired"（这是解绑成功的**可见判据**，
     * 比底部那行文案更硬 —— 那行只是文字）。 */
    dev_state_refresh();
    /* 文案直接采用 main 侧回填的那句人话（成功 / 失败都是人话，本页不再自己拼）。
     * ⚠️ 不能沿用旧的「Unpaired, but erase failed」：本轮起没有"擦设备"这一步了
     *    （用户口径：与网页「删除设备」一致 = 只清未安装列表）。 */
    dev_status_set("%s", s_dev_unpair_msg[0] ? s_dev_unpair_msg
                                              : (ok ? SDG_T("已解绑", "Unpaired.") : SDG_T("解绑失败", "Unpair failed")));
    if (ok) {
        ESP_LOGI(TAG, "device: unpaired by user (pending list + token cleared, apps kept)");
    } else {
        ESP_LOGW(TAG, "device: unpair reported a problem: %s", s_dev_unpair_msg);
    }
}

static void dev_unpair_start(void)
{
    /* 优先判 unpair（完整流程：通知平台 + 本地清理），老固件只有 unpair_local 时也能跑。 */
    if (!sdgoods_devlink_unpair && !sdgoods_devlink_unpair_local) {
        dev_status_set(SDG_T("本固件不支持解绑", "Unpairing is not supported in this build"));
        return;
    }
    s_dev_busy = true;
    dev_status_set(SDG_T("正在解绑…", "Unpairing..."));
    /* 与配对同一条降级阶梯（同一根因：运行期内部最大连续块只有 7680 B，见 dev_pair_start
     * 那段说明）。⚠️ 这里原来写死 8192 ⇒ 解绑其实**也一直起不来**，只是它的失败文案
     * 恰好是人话（"无法启动任务"），所以没被当成 bug —— 一并修掉。 */
    for (size_t i = 0; i < sizeof(DEV_NET_TASK_STACKS) / sizeof(DEV_NET_TASK_STACKS[0]); i++) {
        const size_t st = DEV_NET_TASK_STACKS[i];
        if (xTaskCreate(dev_unpair_task, "dev_unpair", (uint32_t)st, NULL, 3, NULL) == pdPASS) {
            ESP_LOGI(TAG, "device: unpair task started (stack %u B)", (unsigned)st);
            return;
        }
        ESP_LOGW(TAG, "device: unpair task create failed at %u B (largest internal block %u B)",
                 (unsigned)st,
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    }
    s_dev_busy = false;
    ESP_LOGE(TAG, "device: cannot create unpair task at any size (largest internal block %u B)",
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    dev_status_set(SDG_T("无法启动任务", "Cannot start the task"));
}

/* 取消 —— **遮罩与 Cancel 键共用这一个回调**（行为完全相同：什么都不做，只关弹窗）。
 * ⚠️ 回调可以共用，**上下文槽不能共用**：sdgoods_tap_ctx_t 里存的是「对象 → cb」的绑定，
 *    两个活着的对象共用一槽会互相覆盖 ⇒ 点遮罩却触发 Cancel、或反之（详见 DEV_CTX_* 注释）。 */
static void tap_dev_dlg_cancel(void *ud)
{
    (void)ud;
    ESP_LOGI(TAG, "device: unpair dialog dismissed (no change)");
    dev_unpair_dlg_close();
}

/* 确认执行 —— 关掉弹窗再跑后台任务（顺序不能反：dev_unpair_start 会往页内那行写
 * "Unpairing..."，弹窗还盖着的话用户先看到的是"关掉弹窗"这一帧，文案像是闪了一下）。 */
static void tap_dev_dlg_unpair_go(void *ud)
{
    (void)ud;
    dev_unpair_dlg_close();
    ESP_LOGI(TAG, "device: unpair confirmed -> tell platform, then clear pending list + token");
    dev_unpair_start();
}

static void dev_unpair_dlg_open(void)
{
    if (!s_dev || s_dev_dlg) {
        return;                 /* 页没了 / 已经开着：不重复弹 */
    }

    /* 遮罩：把下面的 Pair / Unpair 键挡在外面；点遮罩 = 取消。
     * ⚠️ 遮罩与两个按钮**必须各占一个 ctx 槽**：sdgoods_tap_ctx_t 里存着 cb，
     *    共用槽会让后绑的覆盖前者（本文件已踩过两次，见 DEV_CTX_* 注释）。 */
    s_dev_dlg_scrim = lv_obj_create(s_dev);
    lv_obj_remove_style_all(s_dev_dlg_scrim);
    lv_obj_set_size(s_dev_dlg_scrim, 360, 360);
    lv_obj_set_pos(s_dev_dlg_scrim, 0, 0);
    lv_obj_set_style_bg_color(s_dev_dlg_scrim, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_dev_dlg_scrim, LV_OPA_50, 0);   /* 压暗背景 = 明确是模态 */
    lv_obj_clear_flag(s_dev_dlg_scrim, LV_OBJ_FLAG_SCROLLABLE);
    sdgoods_tap_bind(s_dev_dlg_scrim, &s_dev_ctx[DEV_CTX_DLG_SCRIM], tap_dev_dlg_cancel, NULL);

    s_dev_dlg = lv_obj_create(s_dev);
    lv_obj_set_scrollbar_mode(s_dev_dlg, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_size(s_dev_dlg, DLG_W, DLG_H);
    lv_obj_align(s_dev_dlg, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_dev_dlg, lv_color_hex(DLG_COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_dev_dlg, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_dev_dlg, 16, 0);
    lv_obj_set_style_border_width(s_dev_dlg, 0, 0);
    lv_obj_set_style_shadow_width(s_dev_dlg, 0, 0);
    lv_obj_set_style_pad_all(s_dev_dlg, 0, 0);
    /* 面板**故意不绑回调**：它默认可点 ⇒ 点面板空白什么也不做（既不是确认也不是取消）。
     * 绑了「取消」会让用户以为随便点一下就取消了 —— 同 wifi_dlg_open 的说明。 */

    lv_obj_t *t = lv_label_create(s_dev_dlg);
    lv_label_set_text(t, SDG_T("解绑设备", "Unpair device"));       /* 16px，13 字符 ≈ 105px ≪ 面板内宽 280 */
    lv_obj_set_style_text_font(t, &si_yuan_black_icon_16, 0);
    lv_obj_set_style_text_color(t, lv_color_white(), 0);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 22);

    /* 副标题 = **说清后果**（用户口径：与网页「删除设备」一致，只清未安装列表）。
     * 🔴 用**显式 `\n`** 分两行而不是靠自动换行：面板宽 280，自动换行的断点取决于
     *    实测墨迹宽（14px 逐字符 6.8~12.3px、差近 1.8 倍），换个字就可能变成
     *    "Apps waiting to\ninstall will be removed" 这种难看的断法；显式断行是确定的。
     *    ⚠️ 两行时占 y 48..82（行高 17），按钮带从 96 起 ⇒ 不重叠（面板高 150）。
     *    ⚠️ 中文也切成两行**保持同样的垂直重心**：单行 17px 会贴着 y=48 显得偏上，
     *       而英文两行是 34px —— 同一块面板在中/英下高度不一样，肉眼能看出来。
     * 🔴 2026-10-25 用户报「解绑弹窗，中文语言时，还显示英文」：这段原来是**硬编码英文**
     *    （没走 `SDG_T`），而标题/两个按钮都走了 ⇒ 只有副标题一个人留在英文，最扎眼。
     *    改成 `SDG_T` 之后**新增的中文字必须在语言包里**，否则那几字照样是方框
     *    （判据：`gen_fontpack.py --check`；本句用到的字已确认全在 559 码点那版包里）。
     * ⚠️ 这段文案的字符会进字体子集：改中文要重跑 `gen_fontpack.py` 并重新装包，
     *    改英文则要重跑 tools/gen_fonts.py（skill `sdgoods-fonts`）。 */
    lv_obj_t *sub = lv_label_create(s_dev_dlg);
    lv_label_set_text(sub, SDG_T("未安装的应用列表\n将被清除",
                                 "Apps waiting to install\nwill be removed"));
    lv_obj_set_style_text_font(sub, &si_yuan_black_icon_14, 0);
    lv_obj_set_style_text_color(sub, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_style_text_align(sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(sub, LV_ALIGN_TOP_MID, 0, 48);

    /* 左 = Cancel（灰、非破坏），右 = Unpair（红、执行）。
     * ⚠️ 与网络页「断开网络」弹窗的左右次序**刻意相反**：那边左=断开（危险）、右=取消
     *    （因为那一页的"默认"必须是别断）；本页左=取消，与 iOS 的破坏性确认框同惯例
     *    （危险动作放右边、且上红色）。
     * ⚠️ 两个按钮都必须在**面板内**（坐标是面板内容坐标），且都要盖掉按下态那层灰，
     *    否则按下去会「变灰」而不是「变深/变亮」。 */
    lv_obj_t *cancel = make_text_btn(s_dev_dlg, DLG_BTN_CX1, DLG_BTN_CY, DLG_BTN_W, DLG_BTN_H,
                                     SDG_T("取消", "Cancel"), tap_dev_dlg_cancel, NULL,
                                     &s_dev_ctx[DEV_CTX_DLG_CANCEL]);
    lv_obj_set_style_bg_color(cancel, lv_color_hex(DLG_COLOR_SAFE), 0);
    lv_obj_set_ext_click_area(cancel, DLG_BTN_HIT_PAD);

    lv_obj_t *go = make_text_btn(s_dev_dlg, DLG_BTN_CX2, DLG_BTN_CY, DLG_BTN_W, DLG_BTN_H,
                                 SDG_T("解绑", "Unpair"), tap_dev_dlg_unpair_go, NULL,
                                 &s_dev_ctx[DEV_CTX_DLG_REMOVE]);
    lv_obj_set_style_bg_color(go, lv_color_hex(DLG_COLOR_DISC), 0);
    lv_obj_set_style_bg_color(go, lv_color_hex(DLG_COLOR_DISC_PRESSED), LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(go, DLG_BTN_HIT_PAD);

    ESP_LOGI(TAG, "device: unpair dialog open (Cancel / Unpair)");
}

static void tap_dev_unpair(void *ud)
{
    (void)ud;
    if (s_dev_busy) {
        return;   /* 正在解绑 / 清空：吞掉重复点击 */
    }
    /* 🔴 2026-10-01 用户口径「如果没有配对，设备端 Unpair 为灰色不可用按钮」的**第二道锁**。
     *    第一道在 dev_state_refresh()：未配对时 dev_btn_set_disabled() 已经把 CLICKABLE 清掉，
     *    而 LVGL 的命中测试会跳过不可点对象 ⇒ 正常路径下（含串口 ' 那条合成触摸，
     *    它走的是 indev，同样受命中测试管）这行**打不到**。
     *    留着它的理由只有一条：置灰条件将来被改错时（比如有人把它反过来写）症状会是
     *    「未配对也能点 Unpair」—— 那时用户按下去看到的是"解除配对成功"，而设备本来
     *    就没配上，属于**静默的假成功**。有这一行至少串口上会留一句 WARN 指认原因。 */
    const char *tok = sdgoods_devlink_token ? sdgoods_devlink_token() : NULL;
    if (!dev_effective_paired(tok)) {
        ESP_LOGW(TAG, "device: Unpair ignored -> not paired (nothing to unpair)");
        dev_status_set(SDG_T("尚未配对，无需解绑", "Not paired - nothing to unpair"));
        return;
    }
    /* 🔴 2026-09-29 起不再「一按就解绑」：先弹确认框问要不要连设备一起清空
     * （用户口径：「设备取消配对，要询问是否清空设备」）。 */
    dev_unpair_dlg_open();
}

static void open_device(void)
{
    close_device();
    lv_obj_t *scr = lv_scr_act();
    s_dev = lv_obj_create(scr);
    lv_obj_set_size(s_dev, 360, 360);
    lv_obj_set_pos(s_dev, 0, 0);
    lv_obj_set_style_bg_color(s_dev, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_dev, LV_OPA_COVER, 0);   /* 不透明：独立二级页 */
    lv_obj_set_style_border_width(s_dev, 0, 0);
    lv_obj_set_style_pad_all(s_dev, 0, 0);
    lv_obj_clear_flag(s_dev, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(s_dev);

    lv_obj_t *t = lv_label_create(s_dev);
    lv_label_set_text(t, SDG_T("设备", "Device"));
    lv_obj_set_style_text_font(t, &si_yuan_black_icon_16, 0);
    lv_obj_set_style_text_color(t, lv_color_white(), 0);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 40);   /* 与其它二级页标题同高 */

    /* 身份两行（MAC + 配对状态）：居中在 y≈100，宽 260 不贴圆边。
     * 🔴 2026-09-30 起拆成**两个** label（原来一行 `MAC  %s\n%s` 的两段文本）：
     *    行距由 DEV_KV_GAP 显式控制、Paired 还能单独上主题绿，理由见 DEV_MAC_Y 那一节。 */
    s_dev_mac_lbl = lv_label_create(s_dev);
    lv_obj_set_style_text_font(s_dev_mac_lbl, &si_yuan_black_icon_14, 0);
    lv_obj_set_style_text_color(s_dev_mac_lbl, lv_color_hex(DEV_STATE_OFF_COLOR), 0);
    lv_obj_set_style_text_align(s_dev_mac_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(s_dev_mac_lbl, 260);
    lv_obj_align(s_dev_mac_lbl, LV_ALIGN_TOP_MID, 0, DEV_MAC_Y);

    s_dev_paired_lbl = lv_label_create(s_dev);
    lv_obj_set_style_text_font(s_dev_paired_lbl, &si_yuan_black_icon_14, 0);
    lv_obj_set_style_text_color(s_dev_paired_lbl, lv_color_hex(DEV_STATE_OFF_COLOR), 0);   /* 真实色由 refresh 定 */
    lv_obj_set_style_text_align(s_dev_paired_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(s_dev_paired_lbl, 260);
    lv_obj_align(s_dev_paired_lbl, LV_ALIGN_TOP_MID, 0, DEV_PAIRED_Y);

    /* 两个动作键并排（cy=202，中心 ±63）：宽 116 与弹窗按钮（DLG_BTN_W）同源。
     * 🔴 2026-10-23：键高 **36 → 44**、键心 **196 → 202**（键体 180..224）。
     *    36 高的键只有指尖接触面（63~79px）的一半 ⇒ 落到"按中心必落空、只能按上缘"
     *    那一档；44 仍 <56 ⇒ 再补 `DEV_BTN_HIT_PAD`（每边 6）。
     *    圆内校验：(180±63±58, 224) 的最远点 (301,224) 距圆心 √(121²+44²)=128.8 ✓ < 176。
     *    与下方状态行（TOP_MID y=240）留 16px —— 状态行最多两行到 274，仍在 176 圆内
     *    （(310,274) → √(130²+94²)=160.4 ✓）。
     * ⚠️ ctx 槽用 DEV_CTX_* 具名常量（不再是 0 / 1 裸数字）：解绑弹窗的 3 个对象也从
     *    同一个池里取，编号必须一眼能对上是哪一个。
     * 🔴 两个键的置灰条件**互为反面**（两条用户口径：「已经配对的时候，配对按钮变灰色，
     *    禁止点击」2026-09-30 /「如果没有配对，设备端 Unpair 为灰色不可用按钮」2026-10-01）：
     *      Pair   —— **已配对**时置灰；
     *      Unpair —— **未配对**时置灰。
     *    ⇒ 两个句柄都要留住，置灰动作统一在 dev_state_refresh() 里做（「配对成功」
     *      「解绑」「进页」三条路径都经过它），别在别处再补一份状态 —— 那会出现
     *      「进页是灰的、配对后不灰」这类只在某条路径上出现的偏差。 */
    s_dev_pair_btn = make_text_btn(s_dev, 180 - 63, DEV_BTN_CY, DEV_BTN_W, DEV_BTN_H,
                                   SDG_T("配对", "Pair"),   tap_dev_pair,   NULL,
                                   &s_dev_ctx[DEV_CTX_PAIR]);
    s_dev_unpair_btn = make_text_btn(s_dev, 180 + 63, DEV_BTN_CY, DEV_BTN_W, DEV_BTN_H,
                                     SDG_T("解绑", "Unpair"), tap_dev_unpair, NULL,
                                     &s_dev_ctx[DEV_CTX_UNPAIR]);
    /* 两枚之间可见缝 = 148 − 132 = 16px；各外扩 6 后还剩 4px ⇒ 不重叠。 */
    lv_obj_set_ext_click_area(s_dev_pair_btn, DEV_BTN_HIT_PAD);
    lv_obj_set_ext_click_area(s_dev_unpair_btn, DEV_BTN_HIT_PAD);

    /* 页内状态行（配对结果 / 不支持提示）。宽 260 + 自动换行：错误文案可能较长
     * （比如 "pair: http 400"），定宽 + WRAP 好过让它横着冲出圆屏。
     * 圆内校验（这一行是**两块文本**：14px、行高 17，TOP_MID 起点 y=240）：
     *   两行时占 y 240..274，最窄处在**下沿 y=274**：半弦长 √(180²−94²)=153.5
     *   ⇒ 可用宽 307 > 260 ✓ 两行也装得下。 */
    s_dev_page_status = lv_label_create(s_dev);
    lv_obj_set_style_text_font(s_dev_page_status, &si_yuan_black_icon_14, 0);
    lv_obj_set_style_text_color(s_dev_page_status, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_style_text_align(s_dev_page_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(s_dev_page_status, 260);
    lv_label_set_long_mode(s_dev_page_status, LV_LABEL_LONG_WRAP);
    lv_obj_align(s_dev_page_status, LV_ALIGN_TOP_MID, 0, 240);

    make_bottom_hint(s_dev, HINT_CY_CC);

    sdgoods_swipe_page_bind(s_dev, device_back, sdgoods_cc_close_anim);
    sdgoods_tap_normalize(s_dev);

    dev_state_refresh();
    dev_status_set(SDG_T("配对本徽章，即可从网站安装应用",
                          "Pair this badge to install apps from the website"));
    /* 自证：见 open_set() 末尾那条的理由。MAC 由 dev_state_refresh() 自己打
     * （那两行文字只在屏上，日志里得留一份，验收时才能跟平台记的 mac 对齐）。 */
    ESP_LOGI(TAG, "cc: page: device");
}

static void open_device_async(void *p) { (void)p; open_device(); }

static void on_device_click(lv_event_t *e) { (void)e; lv_async_call(open_device_async, NULL); }

static void tap_device(void *ud) { (void)ud; ESP_LOGI(TAG, "tap: Device"); on_device_click(NULL); }

/* ---- 配对码键盘的无人手入口（P2）--------------------------------------------
 * 为什么需要：串口控制台只能送**单个字符**（见 sdgoods_console.c 的 `b >= 32 && b < 127`），
 *   而 6 位配对码要点 6 次 ⇒ 约定 `'0'..'9'` = 点该数字键、`'~'` = 点 OK 键。
 * 🔴 2026-09-29 起坐标**不再自己算**：配对码键盘已并入共享键盘，键位随键表变化
 *   （数字在 KB_ROW_PAIR0 的第 0/2/4 槽、每键 span=2），写死坐标必打空；而合成手势
 *   「打空」没有任何回执（表现为「按了没反应」，最难查的一类）。
 *   ⇒ 一律走 sdgoods_cc_debug_kb_key_center(token)，它遍历**当前这一页**建出来的键对象、
 *     取实时中心坐标（与串口 '@' 同一条路）。该函数自己会在打不到时打 WARN，这里不重复。
 * ⚠️ 认的是**键表 token**：数字键的 token 就是数字字面量、功能键是 "DEL"/"OK"。
 * ⚠️ 必须**先问** kb_is_pair_page()（= 本函数）再解释 '0'..'9'：那几个字符在
 *   launcher_main.c 里还有一套「主页图标行合成手势」的语义，无条件接管会把它静默吃掉
 *   —— 「新命令遮蔽旧命令」这个坑在本工程已踩过三次。 */
bool sdgoods_cc_debug_devkey_open(void)
{
    return kb_is_pair_page();
}

static void dev_key_tap_label(const char *label)
{
    if (!kb_is_pair_page()) {
        return;
    }
    int x = 0, y = 0;
    if (!sdgoods_cc_debug_kb_key_center(label, &x, &y)) {
        return;                 /* 打不到：callee 已打 WARN（含当前页/键数），够了 */
    }
    ESP_LOGI(TAG, "device: debug tap key '%s' at (%d,%d)", label, x, y);
    sdgoods_tap_synth(x, y, 0, 0, 4);
}

void sdgoods_cc_debug_devkey_tap(int digit)
{
    if (digit < 0 || digit > 9) {
        return;
    }
    const char label[2] = { (char)('0' + digit), '\0' };
    dev_key_tap_label(label);
}

void sdgoods_cc_debug_devkey_ok(void)
{
    dev_key_tap_label("OK");
}

void sdgoods_cc_debug_devtap(int which)
{
    /* 设备页四枚可点对象的无人手入口：
     *   which = 0 → 页内 Pair（开配对码键盘）
     *   which = 1 → 页内 Unpair（**开**解绑确认弹窗，不是直接解绑）
     *   which = 2 → 弹窗里的 Unpair（红键，真的执行）
     *   which = 3 → 弹窗里的 Cancel（灰键；与点遮罩同效）
     * ⚠️ 全部走**合成触摸**而不是直接调 tap_*()：这些键是本轮新加的控件，
     *    「点得到吗」本身就是要验的东西（命中窗口 + 坐标有没有算对），绕过去就白验了。
     * ⚠️ 合成手势打空**没有任何回执**（表现为「按了没反应」）⇒ 坐标一律**算出来**，
     *    不写死屏幕常量（见下面两段的推导）。 */
    if (s_dev == NULL) {
        return;
    }

    if (which == 0 || which == 1) {
        /* 坐标与 open_device() 里 `make_text_btn(s_dev, 180∓63, DEV_BTN_CY, …)` 同源
         * ⇒ 圆心 (117,DEV_BTN_CY) / (243,DEV_BTN_CY)。
         * 🔴 一律走宏，别再写死数字：2026-10-23 把 196 改成 202 时，写死的合成点就会
         *    **静默打空**（这类失配在真机上只表现为"点了没反应"）。 */
        const int x = (which == 0) ? (180 - 63) : (180 + 63);
        ESP_LOGI(TAG, "device: debug tap %s at (%d,%d)",
                 (which == 0) ? "Pair" : "Unpair", x, DEV_BTN_CY);
        sdgoods_tap_synth(x, DEV_BTN_CY, 0, 0, 4);
        return;
    }

    /* which = 2 / 3：解绑确认弹窗的两枚按钮。
     * 🔴 坐标**从面板的实时左上角推**（lv_obj_get_coords(s_dev_dlg) + 按钮在面板内容坐标
     *    里的偏移），不写死屏幕坐标：面板是 `LV_ALIGN_CENTER` 摆的，一旦面板尺寸 / 对齐 /
     *    按钮偏移（DLG_BTN_*）改了，写死的值就会**静默**打空 —— 这类失配在真机上只表现为
     *    「发指令没反应」，最难查。Make_text_btn 用 `lv_obj_set_pos(cx - w/2, cy - h/2)`
     *    且面板 pad_all=0 ⇒ 面板内容原点 = 面板左上角，直接相加即可。 */
    if (which == 2 || which == 3) {
        if (!s_dev_dlg) {
            ESP_LOGW(TAG, "device: devtap(%d) but the unpair dialog is not open", which);
            return;
        }
        lv_area_t a;
        lv_obj_get_coords(s_dev_dlg, &a);
        const bool go = (which == 2);
        const int x = a.x1 + (go ? DLG_BTN_CX2 : DLG_BTN_CX1);
        const int y = a.y1 + DLG_BTN_CY;
        ESP_LOGI(TAG, "device: debug tap dialog %s at (%d,%d)", go ? "Unpair" : "Cancel", x, y);
        sdgoods_tap_synth(x, y, 0, 0, 4);
    }
}

static void on_set_click(lv_event_t *e) { (void)e; lv_async_call(open_set_async, NULL); }

static void tap_set(void *ud) { (void)ud; ESP_LOGI(TAG, "tap: Settings"); on_set_click(NULL); }

/* ==========================================================================
 * ---- 网络（Wi-Fi）二级页 + 圆屏虚拟键盘 -----------------------------------
 * 2026-09-27 用户口径：控制中心「设置」里新增「网络」键 → Wi-Fi 发现 + 连接流程；
 * 同一轮追加要求「launcher 不开源，键盘要适配圆形屏幕」⇒ 键盘布局全部按 360²
 * 圆内验算过（贴着半径 180 算，不靠肉眼）。
 *
 * 页面布局（x / y 均为屏幕绝对坐标，圆心 (180,180)、半径 180）：
 *   网络页：标题 16px @ y=40 · 状态行 14px @ **y=65**（2026-09-28 第八次口径，配平推导见
 *           WIFI_STATUS_Y）· 列表 y 90..230（`WIFI_LIST_Y` 90 + `WIFI_LIST_H` 141；
 *           行高 56 / 节距 62 ⇒ 行顶 90/152/214、行心 118/180/242、行宽 260 / x 50..310；
 *           第 3 行只露 214..230 = 17px 作「下面还有」的暗示）
 *           · 底部 Wi-Fi 开关 72×30 cx=180 cy=**250 开 / 180 关**（x 144..215）
 *           · IP 行 14px `LV_ALIGN_TOP_MID` y=284（盒 284..300）· 底部横条 y=336
 *   ⚠️ 上面这套是历次口径累积的结果（最近一次是第八次：状态行 70→65），**每一条的推导
 *      都在各自宏头/`WIFI_STATUS_Y` 那段**，改任一处前先看那段，别凭手感挪常数。
 *      本段只是索引，**不是**几何的第二真相源 —— 与宏冲突时以宏为准。
 *   键盘页：标题 y=40 ·（密码页）目标 SSID y=58 · 输入框 y=66 或 72（200×30）
 *           · 键位 5 行 cy=119+i*30（10 列 × 节距 25）· 状态行 y=300
 *
 * ⚠️ 阻塞调用：esp_wifi_scan_start(..., true)（1~2s）与 sdgoods_wifi_connect()
 *    （最多 8s 等 IP）**都必须**在派生任务里走；结果用 sdgoods_lvgl_post() 送回
 *    LVGL 线程重建界面。在 LVGL 线程里直呼会卡住渲染、并可能踩 indev 状态。
 * ========================================================================== */

/* ---- 共用的静态状态 ------------------------------------------------------ */

static lv_obj_t *s_wifi = NULL;          /* 网络二级页 */
static lv_obj_t *s_wifi_status_obj = NULL;/* 页内状态行（连接结果 / 扫描中） */
static lv_obj_t *s_wifi_body = NULL;     /* 页内动态区（列表 + 底部按钮），刷新时整体重建 */
static lv_obj_t *s_wifi_list_msg = NULL; /* 列表区内的**空态文案**（居中；非 NULL 时顶部状态行让位） */
static char      s_wifi_status[64];
static bool      s_wifi_busy = false;    /* 扫描 / 连接进行中：屏蔽重复触发 */
/* ⚠️ 2026-09-28 删掉了 `s_cred_pw_rejected`（原语义：盘上那份密码刚被拒 ⇒ 下次点该 ssid
 *    放行到密码键盘，好让用户能改密码）。第 15 条之后**点任何加密网络都进密码页、并把库里
 *    该 ssid 的密码预填进去** ⇒ 「改密码的入口」天然存在，这个标志不再是任何分支的条件。
 *    留着它就成了「只写不读」的假状态，正是本项目最忌讳的一类东西，所以整块删除。 */

static sdgoods_wifi_ap_t s_aps[SDGOODS_WIFI_SCAN_N];
static int               s_ap_n = 0;
/* 本次进页的扫描**是否已经出过结果**。用途：空闲态文案的唯一产地 wifi_status_set_idle()
 * 需要「扫描完了吗」这个语义（没扫完 ⇒ "Not connected"；扫完了 ⇒ "Pick a network" /
 * "No network found"）。🔴 为什么不看 s_ap_n > 0 近似：真扫到 0 个网络时也必须显示
 * "No network found"，用 s_ap_n 判会退化成 "Not connected"。
 * ⚠️ 状态变化通知（sdgoods_wifi_set_state_cb 那条链）里刷新页面时**必须**用它 —— 见
 *    wifi_state_changed_async 的说明：那里要重新判定文案，不能只重画缓存字符串。 */
static bool s_wifi_scanned = false;
/* 「盘上存过密码」的 ssid 清单（多 SSID 密码库，最多 SDGOODS_WIFI_NET_MAX 条）。
 * 🔴 为什么要缓存：网络页要对**每一行**判「有没有存过密码」—— 存过的在锁头前面多画一把
 *    钥匙（用户 2026-09-28 第 17 条）。一屏 10 行，若逐行调 sdgoods_appdata_wifi_net_load()
 *    就是 fopen 10 次；改成**每轮列表重建前读一次**（wifi_saved_ssids_refresh()），
 *    行内只在内存里比。 */
static char s_saved_ssid[SDGOODS_WIFI_NET_MAX][SDGOODS_WIFI_NAME_MAX + 1];
static int  s_saved_n = 0;
static char              s_wifi_target[SDGOODS_WIFI_NAME_MAX + 1];  /* 正在连接 / 待连接的 SSID */
static bool              s_wifi_conn_ok = false;   /* 上一次连接结果（供收起键盘用） */

/* ---- Wi-Fi 总开关（2026-09-27 用户口径「网络还要增加一个 Wi-Fi 开关」）---------
 * 语义 = 手机上的 Wi-Fi 总开关：关掉就断开当前连接、不再扫描、**开机也不自动重连**。
 * 🔴 状态只落 /appdata/wifi/on.cfg（开发底线：应用数据绝不写 NVS），
 *    开机自动重连由 app_sdk.c 的 sdgoods_wifi_cred_cb() 读**同一个文件**门控 ——
 *    这样开关对自动重连生效**不必**改平台层 sdgoods_wifi.c（那个层不决定存哪）。
 * 🔴 **默认「关」**（用户 2026-09-27 口径：「默认 wifi 是关闭的」）：on.cfg 不存在 /
 *    内容坏 / appdata 挂不上 ⇒ 一律按关处理（判定在 sdgoods_appdata_wifi_enabled_load()）。
 *    配套界面口径（同日第 13 条）：关着的时候本页只有一枚**屏内正中**的 OFF 开关、
 *    不显示任何文案 ⇒ 首次开机看到的就是那个干净画面。
 * ⚠️ 下面这个**初值必须是 false**：它只代表「进页读盘之前的初值」，进页那一刻
 *    （open_wifi）一定会被 `sdgoods_appdata_wifi_enabled_load()` 覆盖；
 *    与默认口径保持一致，免得任何漏读路径退化成「默认开」。
 * 🔴 只做「软开关」：不动 esp_wifi_stop()。射频仍由 sdgoods_wifi_init() 常驻，
 *    关的意思是不连、不扫 —— 对本设备（不联网也能用）足够，且没有重灌 WiFi 驱动的风险。 */
static bool      s_wifi_on = false;
static lv_obj_t *s_wifi_sw_btn  = NULL;  /* 底部开关：track 本体（点按目标） */
static lv_obj_t *s_wifi_sw_knob = NULL;  /* 滑块圆点 */
static lv_obj_t *s_wifi_sw_txt  = NULL;  /* 开关内文字 ON / OFF */
/* 开关**下方**那行灰色 IP（用户 2026-09-28 第 15 条：「连接成功后，wifi 开关下方显示
 * 灰色 IP 地址」）。几何 / 颜色见 WIFI_IP_* 宏；显隐与文本由 wifi_ip_refresh() 统一管。 */
static lv_obj_t *s_wifi_ip_obj  = NULL;

/* ---- 点「当前已连接的那一行」→ 弹窗给「断开网络」（2026-09-27 用户口径）-------
 * 原话：「点击已经连接的网络，弹窗可以选择断开网络」。
 * 🔴 只有**已连上的那一行**弹窗；其它行照旧走「点 ssid = 输入密码」。
 * 为什么不再放一枚常驻 Disconnect 按钮：9-27 已按用户口径把它删掉（换连自动断旧的），
 *    现在这个「详情/管理」动作归到「点那一行」上，底部那一行就只留一枚 Wi-Fi 开关
 *    （Scan 按钮已于 2026-09-27 按用户口径删除，重扫改为「返回再进本页」）。
 * 弹窗 = 遮罩（点遮罩 = 取消，同时把列表挡在外面）+ 面板（ssid / 提示 / 两枚按钮）。 */
static lv_obj_t *s_wifi_dlg       = NULL;  /* 面板 */
static lv_obj_t *s_wifi_dlg_scrim = NULL;  /* 全屏遮罩 */
static lv_obj_t *s_wifi_dlg_title = NULL;  /* 面板里的 ssid */
/* 弹窗自己的点按池（不与 s_wifi_ctx 混：那个池按「列表行 + 底部控件」编号，
 * 弹窗是**临时**层，页关了弹窗也没了 —— 混在一起会让编号含义随页面状态变）。
 * 三个槽 = 三个**各自独立**的对象：0 = Cancel 按钮、1 = 遮罩（点外面取消）、
 * 2 = Disconnect 按钮。
 * 🔴 **绝不能两个活着的对象共用同一槽**：sdgoods_tap_ctx_t 里存着 `cb` 指针
 *    （sdgoods_tap.c:94），后绑的那次会把动作覆盖掉 ⇒ 点 A 触发 B 的动作。
 *    本文件已经因「多个按钮绑同一槽」踩过一次（控制中心二级页四个按钮全开电池页），
 *    这里是同一个坑的翻版：遮罩与 Disconnect 若共用一槽，**点弹窗外会直接断开**。 */
#define WIFI_DLG_CTX_CANCEL  0
#define WIFI_DLG_CTX_SCRIM   1
#define WIFI_DLG_CTX_DISC    2
static sdgoods_tap_ctx_t s_wifi_dlg_ctx[3];

/* 🔴 平台主题色（与 ui_launcher.c 的 COLOR_THEME 同源：开放平台固件市场搜索按钮
 *    #A1E307）。网络页里「当前连上的那个 ssid」用它标注，和主页选中图标同一个色。
 * ⚠️ 宏本体已于 2026-09-29 上移到「设备」页一节之前（约 :856）—— 设备页排在网络页
 *    之前却要用它。**这里不要留副本**，重复定义在 -Werror 下直接报错。 */

/* ---- 网络页列表的几何 ----------------------------------------------------
 * 列表区做成**可垂直滚动**（2026-09-27 用户口径「默认显示最强信号的 10 个 ssid」，
 * 一屏放不下 ⇒ 必须滚）。行坐标是**列表内容坐标系**，不是屏幕坐标。
 *   列表视口  y **90..230（h 141）** —— 第十次口径：一屏 2 **整行** + 第 3 行的
 *             上沿（行顶 214、露到 230 = **17px**，用来暗示「下面还有」；
 *             口径沿革见 WIFI_ROW_H 那一段的第五/七/十次说明）
 *             ⇒ 行心 118/180（第 3 行 242，被裁在视口外）
 *   行        h 56、节距 62（**行间留白仍是 6** —— 用户口径「列表间距加大」的那 6px 不变）
 *             ⇒ 第 i 行顶边内容 y = i*62 ⇒ 屏幕 y = 90 + i*62，占 56 高
 *             ⇒ 10 行内容高 9*62+56 = 614 ≫ 141 ⇒ 上下滑看其余 8 个 ssid
 *   空态      **一行都没有时**，视口正中（≈ (180,160)）显示状态文案（`Wi-Fi off` /
 *             `Scanning...` / `No network found` …），顶部状态行同时隐藏；实现与理由
 *             见 wifi_body_rebuild() 里那段（用户 2026-09-27「要在列表居中显示」）
 *   底部一行   Wi-Fi 开关 cy 258、h 30 ⇒ **243..272**、x 144..215（见下）
 * ⚠️ 圆内二次校验（行最宽 260、x 50..309；判据 r ≤ CC_GEO_SAFE_R 176）：
 *      行 0 外角 (309, 90)：dx129 dy 90 → 157 ✓
 *      行 1 外角 (309,207)：dx129 dy 27 → 132 ✓
 *      行 2 露头 (309,230)：dx129 dy 50 → 138 ✓（行高 56 后仍远在上限内）
 *      开关外角 (215,272)：dx35 dy92 → 98 ✓（第九次口径下移后重算）
 *
 * ---- 🔴 整页为什么在 2026-09-27 又上移 + 压缩（第三次口径，别再往回挪）--------
 *  用户原话：「Wi-Fi页面开关和扫描按钮很难按到」。
 *  病根与上滑手势是同一条：**面板的有效上报区比屏面小**（有效圆 R≈137、下方硬边界
 *  y≈269；真机反推过程见本文件稍后 KB_H / KB_W 那两张事故表）。旧版把底部这行放在
 *  cy=300（y 286..314）—— 只有按钮**上半截的中心**勉强碰到可报区边缘，下半截完全
 *  不上报，用户必须「往按钮上方按」才偶尔生效。⇒ 这一行必须整体进到硬边界附近。
 *    ⚠️ 第六次口径曾把开关**又往下挪 6px**（cy 250 → 256 ⇒ y 241..270），底边 270 越过
 *       硬边界 1px；**第七次口径真机反馈「很难点中」⇒ 已回到 cy 250（y 235..264）**。
 *       教训：底边一旦贴到/越过上报下沿，理论命中区（LVGL 走完整 30px）与实际手感是
 *       两回事 —— 别只按「中心仍在可报区内」就认为没问题，**保持整条控件离开下沿**。
 *    · 横向 72 宽 ⇒ x 144..215；外角 (144,264) 91.4 / (215,264) 91.0，
 *      比旧版（58,264 → 148.1）**离圆心更近** ⇒ 边角更好按
 *  腾空间的办法是**整页上移 + 压缩**：状态行 78→70、列表顶 113→96、行高 34→28、
 *  节距 40→34（行间留白仍是 6）⇒ 列表 h 154→130。三处间隙变成 60→70 / 87→96 /
 *  225→235，即 **10 / 9 / 10px**，观感与原来一致。
 *
 * ---- 🔴 2026-09-27 第五次口径：一屏 4 行 → **3 行**（行放大）---------------------
 *  用户原话「wifi 一屏显示 3 个，按钮变一点」；AskUserQuestion 澄清：改法是
 *  **「行放大、填满列表区」**，底部开关「不变」⇒ 只动行高与节距，不动 SW_*。
 *    行高 28 → **40**（+43%）、节距 34 → **46**（行间留白仍是 6 ⇒ 视觉节奏与原来一致）、
 *    列表 h 130 → **132**（= 2*46+40）⇒ 一屏正好 3 行、上下不留空档。
 *  连带的两个数字：列表下沿 226 → 228（与开关 235 的间隙由 9px 变 7px，仍不相碰）；
 *  行心 110/144/178/212 → **116/162/208**。行高只出现在 `WIFI_ROW_H` 里，
 *  加密锁的垂直居中写成 `(WIFI_ROW_H - WIFI_LOCK_H + 1)/2` ⇒ 无需再改别处。
 *  ⚠️ **行高 40 已被第十次口径（2026-10-23）改成 56**，本节只是沿革记录：
 *     40 是"**面板上报区只有 R≈137 / 下边 y≈269**"这个误判下的产物（那一轮整页都在
 *     为"挤进上报区"让地），267 天条作废后按真实判据（命中 ≥56）重算 ⇒ 见 WIFI_ROW_H。
 *
 * ---- 🔴 2026-09-27 第六次口径：开关**变窄 + 离列表更远**（用户追加反馈）----------
 *  用户原话：「wifi 开关按钮长度太宽，要窄一点；Wi-Fi 开关上边距要和连接文案上下边距
 *  一样大」。改前先量了屏（net3.jpg 实测）：
 *    · 标题 `Wi-Fi` 墨迹 y 42..54 · 状态文案 `Pick a network` 墨迹 y 72..82
 *    · 列表 y 96..227 · 开关带 y 235..264
 *    ⇒ 状态文案的上边距 **17px**、下边距 **13px**；而开关上边距只有 **7px**（列表底 228 → 235）。
 *  ⚠️ 上面这三个数是**当时（列表顶 = 96）**的实测值，只作沿革证据，**不是当前几何**：
 *     第七次口径把列表顶提到 90 ⇒ 状态文案的下边距被吃成 7px（17 / 7，偏下）；
 *     2026-09-28 第八次口径又把状态行 70 → 65 重新配平成 **12 / 12**（推导见 WIFI_STATUS_Y）。
 *  两个数由用户拍板（AskUserQuestion）：
 *    · 宽度 **92 → 72**（-22%）⇒ x 134..225 变 **144..215**（仍以 180 居中）；
 *    · 上边距 **7 → 13**（对齐状态文案的**下**边距）⇒ cy 250 → **256**、y 241..270。
 *  ⚠️ 往下挪的代价（已告知用户并获选）：底边 270 越过面板上报下沿（≈269）1px。
 *    中心 255.5 仍在可报区深处 ⇒ 按压正常；**不要再拿「必须 ≤266」当理由挪回去**。
 *  ⚠️ 高度 30、圆点 24、SW_PAD 3、文字偏移 ±12 都**不变**（文字偏移只跟 SW_W 有关，
 *    公式算出来仍是 ±12；`SW_TXT_DX_*` 两个宏不用改，但注释里的「空区中心」数变了）。
 *  ⚠️ 别再为了「上下边距更大」把这一行推回 286..314：那是死区，按不动。
 *  ⚠️ 上滑捕获区（sdgoods_swipe_up.c）现在铺满 y 232..360，本行整条都在它里面；
 *     两者能共存靠的是**层级**（按钮后建、捕获层被 move_background 压到最底），不是错开坐标。
 *     提示小横条也已回到屏幕最底部（HINT_CY_CC = 336）—— 用户 2026-09-27 明确要求。 */
/* ---- 🔴 2026-09-27 第七次口径：列表**露出第 4 行一小条** + 开关**再上移 6px** -------
 *  两条用户反馈（同一条消息里的两问，抢的是同一段竖向空间 ⇒ 一起定）：
 *    ① 「wifi 列表页一屏幕要显示 3 个多一点点 ssid 空间，不然无法知道还可以上下滑动」
 *    ② 「开关按钮还要往上再挪动一点，不然点击很难点中」
 *  ① 的成因：第六次口径把列表 h 做成 2*46+40 = 132 —— **一屏正好 3 行、上下不留空档**，
 *     而本列表 `SCROLLBAR_MODE_OFF`（不画把手）⇒ 屏上**没有任何「下面还有」的线索**。
 *     标准做法 = 让视口比整行多出一点点，第 4 行被裁掉上半截 ⇒ 边框/底色露出一条
 *     「还有内容」的暗示（这是原生列表的通用招，不新增任何控件）。
 *  ② 的成因：第六次口径把 cy 从 250 挪到 **256**（y 241..270），底边越过了面板上报下沿
 *     （≈269）—— 当时把代价说清、用户仍选了那一档；**真机按下来确实偏难**，故回调。
 *  两者空间冲突：列表下沿与开关上沿之间只剩几像素，**往上挪多少就要从「露头」里扣多少**。
 *  给了三档（AskUserQuestion），用户选「开关上移 6px、列表露 3px」⇒
 *    · 列表 **WIFI_LIST_Y 96 → 90**、**WIFI_LIST_H 132 → 141** ⇒ 视口 y **90..230**
 *      （行顶 90/136/182/228：前 3 行完整、第 4 行只露 228..230 = **3px**）
 *    · 开关 **SW_CY 256 → 250** ⇒ y **235..264**（底边离上报下沿 269 还有 5px，
 *      整条稳稳落在可报区内；与列表下沿 230 留 **4px** 缝）
 *      ⚠️ **已被第九次口径覆盖**：2026-10-05 用户要求"和列表增加间距"⇒ cy 改 **258**
 *         （y 243..272），代价由 `SW_HIT_PAD` 命中区外扩兜住。以 `SW_CY_ON` 定义处为准。
 *  ⚠️ 别再「为了多露一行」把 h 加回去：h 每 +1px 就会顶到开关那 12px 缝（第九次口径后的缝）。
 *  ⚠️ 列表顶从 96 提到 90 是为了给「露头」腾空间（当时状态文案墨迹止于 82 ⇒ 还剩 8px 缝；
 *     ⚠️ 第八次口径已把状态行上移到 y=65 ⇒ 现状是墨迹 67..77、与列表顶 90 留 **12px**）；
 *     行 0 中心随之从 116 变 **110**，调试键 'o' 已同步（`main/launcher_main.c`）。
 *  ⚠️ **本节描述的是"行高 40 / 露 3px"的旧几何，已被第十次口径（2026-10-23）取代**：
 *     现在是行高 56 / 节距 62、露 17px、行 0 中心 **118**（'o' 键同步）。本节只作沿革。 */
#define WIFI_LIST_Y      90
#define WIFI_LIST_H      141       /* 第十一次口径：**2 行完整 + 第 3 行露 29px**（理由见上） */
/* ---- 🔴 2026-10-24 第十一次口径：行高 56 → **50**（用户「每个 ssid 按钮高度减小一点」）--
 *  只动**可见高度**，行间留白保持 6（自第一版起未变）⇒ 节距 62 → **56**、行 0 中心 118 → **115**。
 *  视口仍 141（y 90..231）⇒ 露头从 17px 变成 **29px**（「下面还有」的暗示更明显了）。
 *
 *  🔴 为什么**不能**直接把 50 当命中面积：第十次口径把 40 提到 56 的原因还成立 ——
 *     指尖接触面 63~79px，行只有 50 高时想点第 2 行仍会偏到邻行。所以按开关那套
 *     （`SW_HIT_PAD`）做：**视觉 50 + `WIFI_ROW_HIT_PAD` 3×2 = 有效 56 = CC_GEO_HIT_MIN**。
 *     · 外扩 3 是上限：节距 56 − 视觉 50 = 6 ⇒ 每边最多吃 3，否则相邻两行的
 *       命中区会**重叠**（命中按子对象倒序，重叠区恒归下面那行 ⇒ 上一行点不中）。
 *     · 体检器 `{geo!` 的 56 判据统计的就是含外扩后的有效命中（见文件头 ②）⇒ 不会假红。
 *  ⚠️ 行高只出现在本宏里；加密锁垂直居中写的是 `(WIFI_ROW_H - WIFI_LOCK_H + 1)/2`
 *     ⇒ 50 时自动变 19，锁中线 25 = 行中线，无需再改别处。
 *  ⚠️ `main/launcher_main.c` 的 'o' 键（点第 1 行中心）已同步 118 → **115**。 */
#define WIFI_ROW_H       50        /* 2026-10-24 第十一次口径 56 → 50（用户：按钮高度减小一点） */
#define WIFI_ROW_HIT_PAD 3         /* 视觉 50 + 3*2 = 56 = CC_GEO_HIT_MIN（见上，3 是上限） */
#define WIFI_ROW_PITCH   56        /* 50 + 行间留白 6（留白口径自第一版起未变） */
#define WIFI_LOCK_H      13       /* 加密锁整体高 = 锁身 8 + 锁梁 5，用于行内垂直居中 */

/* ---- 底部一行：**只剩一枚 Wi-Fi 开关**（2026-09-27 用户口径：删掉 Scan 按钮）------
 * 用户原话：「scan按钮删除，返回再进wifi页重新扫描」⇒
 *   · 摘掉 Scan 按钮（连它在点按池里的槽位一起删，见 WIFI_CTX_N）；
 *   · 重扫改由**返回再进本页**承担 —— 这条机制本来就有：
 *     open_wifi() 末尾 `if (s_wifi_on) tap_wifi_scan_btn_impl();`（进页即扫），
 *     所以本次只摘入口，不动扫描逻辑（tap_wifi_scan_btn_impl 仍被进页路径调用）。
 * 只剩一枚 ⇒ 横向**居中**：**72×30**、cx=180 ⇒ x 144..215。
 *   （旧的「开关 104 + Scan 256」双列布局连同 SW_SCAN_* 两个宏一起删除。）
 *   宽度 2026-09-27 第六次口径由 92 收到 72（用户「长度太宽，要窄一点」）——
 *   72 是「24px 圆点 + 两侧 3px 边距」之后文字区还剩 42px 的下限附近，
 *   `OFF` 在 14px 下约 22px，居中后离圆点还有 ~9px 余量；**别再往 64 收**
 *   （那档文字区只剩 34px，`OFF` 会顶到圆点）。
 * ⚠️ **开关纵向位置随开关状态走（两档，不是一档）** —— 用户 2026-09-27 第 13 条口径
 *    「wifi 关闭的时候，把 wifi 开关放在屏幕中间，上下左右居中显示，wifi off 文案删除」：
 *      · **开**：`SW_CY_ON = 258`（y 243..272）—— 列表下面那枚，理由见上一段；
 *      · **关**：`SW_CY_OFF = 180`（y 165..194）—— **屏内正中**（列表区空着，没有别的控件，
 *        开关居中就是整页视觉重心；且 (180,180) 离面板上报下沿 269 远得很，好按）。
 *    ⇒ 位置由 `wifi_switch_refresh()` 按 `s_wifi_on` 统一摆（那是**开关唯一的取值处**），
 *      建开关时也用它，别在 `make_wifi_switch()` 里另算一份（会漂）。
 *    ⚠️ 「关」这一档**不再显示任何文案**（`Wi-Fi off` 全删）：列表区不建空态文案（见
 *      `wifi_body_rebuild()` 的 `rows == 0 && s_wifi_on`），顶部状态行本来就靠
 *      `wifi_status_row_show(rows > 0)` 自动隐藏 ⇒ 关掉时整页只剩一枚居中的 OFF 开关。
 *    第六次口径曾按「上边距 = 状态文案下边距」把开关挪到 256（y 241..270），真机按下来偏难
 *    ⇒ **第七次口径回到 250**，**第九次口径又下移到 258**（2026-10-05 用户要"和列表增加间距"；
 *    这次的前提是同时加了 `SW_HIT_PAD` 命中区外扩，否则会重犯第七次那次的"偏难"）。
 *    连带的「列表露出第 4 行」怎么分空间，见上面 WIFI_LIST_* 宏头的第七次口径那一段。
 * ⚠️ 开关的圆点与文字都是 track 的**子对象**，必须自己 clear(CLICKABLE)：
 *    sdgoods_tap_normalize() 只把 lv_label / lv_canvas 当装饰物穿透，普通 lv_obj
 *    会把点按吃掉 ⇒ 点在圆点上的那一下不开不关（见建开关处的说明）。 */
/* ---- 🔴 2026-10-05 第九次口径：开关**再下移 8px** + **命中区向外扩 18px** ----------
 *  两条用户反馈同时落在这一行上（同一条消息里的两问）：
 *    ① 「wifi 列表中 ON 和 off 按钮，要点偏上才能点中，请修复」
 *    ② 「wifi 的 on 按钮和 ip 整体往下挪一点，和列表增加间距，现在有点挤」
 *
 *  ① 的定性（**不是**面板覆盖不到 —— 那条已被 2026-10-04 标定证伪）：
 *     2026-10-04 的标定（tools/verify_shots/touch_calib_2026-10-04/README.md）已经证明
 *       · raw 能顶到量程两端（0/359）⇒ 面板有效区**至少覆盖整块圆屏**；
 *       · `map_raw_to_lvgl()` 的纯旋转+镜像**是对的**，增益必须保持 1000。
 *     也就是说：**不是"坐标被放大/被压扁"，而是这一枚控件只有 30px 高、余量太小。**
 *     同一份标定的另一条结论给出了真正的量级：**指尖接触面 ≈ 8~10mm ≈ 63~79px**，
 *     手指瞄准噪声 ±10~35px —— 与 30px 高的小胶囊同一个量级。
 *     再加上 30px 的目标要留给"手指落下时质心略偏"的那十几 px，**中心那一按必然常常落空**，
 *     只有往**上缘**按（少走那十几 px）才中 ⇒ 用户看到的正是「要点偏上」。
 *     ⇒ 修法**不是**改坐标（改坐标会把键盘、锁屏、所有别的地方一起带偏，且标定已否掉），
 *       而是**把命中区做大**：`lv_obj_set_ext_click_area()`（LVGL 原生扩边区，每边 +N px）。
 *       见 `make_wifi_switch()` 里的 `SW_HIT_PAD`。
 *
 *  ② 的空间账：列表下沿 231 → 原开关顶 235，只剩 **4px**（用户：「有点挤」）。
 *     整组（开关 + 它下面那行 IP）**一起**下移 8px：
 *       · 开关 `SW_CY_ON` 250 → **258** ⇒ y 243..272（与列表的缝 4px → **12px**）
 *       · IP   `WIFI_IP_CY` 284 → **292** ⇒ y 292..308（与开关的相对间距不变）
 *     ⚠️ 下移的代价与上一轮口径的取舍（必须知道，别再回退）：
 *       第六次口径曾把 cy 摆到 256（y 241..270）并被真机反馈「很难点中」而回退到 250。
 *       这次**敢再下移**，前提是同时做了 `SW_HIT_PAD` —— 开关底边 272 已经越过历史口径
 *       里的"上报下沿≈269"，但（a）中心 258 仍稳稳在可靠区内，（b）命中区向上扩了 18px
 *       ⇒ 即使手指落在偏上的位置、或下半截不上报，**上缘那一带照样能点中**。
 *       ⚠️ 所以：**`SW_CY_ON` 与 `SW_HIT_PAD` 是一对，谁也别单独往回改。**
 *       真要再往下挪，先真机量「开关下缘到哪一 px 为止还能点中」，再动。
 *     ⚠️ 圆内校验（新位置）：开关外角 (144,272)/(215,272) → dx36 dy92 → r 98.8 < 180 ✓
 *       IP 行最长 "192.168.100.100"（半宽 57）外角 (237,308) → dx57 dy128 → r 140 < 180 ✓
 *       底部提示小横条仍在 HINT_CY_CC = 336，与 IP 底 308 留 25px ✓ */
#define SW_W             72      /* 2026-09-27 第六次口径 92 → 72（用户「长度太宽」） */
#define SW_H             30
#define SW_CX            180     /* 唯一一枚 ⇒ 两种状态都横向居中（双列布局已废） */
#define SW_CY_ON         258     /* 开：第七次 250 → **第九次 258**（与列表拉开间距，见上） */
#define SW_CY_OFF        180     /* 关：**屏内正中**（用户 2026-09-27 第 13 条口径），见宏头说明 */
#define SW_KN_D          24      /* 滑块圆点直径（= SW_H - 2*SW_PAD：跟着轨道高一起长） */
#define SW_PAD           3       /* 圆点与 track 边缘的间距（上下左右同值） */
/* 命中区外扩量（每边 +N px，`lv_obj_set_ext_click_area` 的实参）。
 * 🔴 18 的来历：30px 高的胶囊 + 指尖质心噪声（±10~35px，见 2026-10-04 标定）
 *    ⇒ 命中区做到 **66px 高**（30 + 18*2）才盖得住"手指按在按钮上"这件事的分布。
 *    对外仍是 72×30 的胶囊，**外观一个像素都不变**。
 * ⚠️ 外扩是**四边对称**的（LVGL 只给一个标量），所以顺带把上方 225..242 那段"缝"、
 *    下方 273..290 那段也纳入了。占位冲突已逐条核过（以"开"档为例，
 *    开关 coords y 243..272 ⇒ 命中区 **x 126..233 / y 225..290**）：
 *      · 上方 225..230 落在列表视口里 ⇒ 但列表容器 `s_wifi_body` 是**后建**的
 *        （z 序在开关之上）且行自己是可点的 ⇒ **那些 px 仍归列表行**，开关抢不走；
 *        （视口底 = 231，所以只有 225..230 这一小段有交集，且只与第 2/3 行的边角重叠）
 *      · 下方 273..290 只有上滑捕获层（它被 `move_background()` 压在最底）⇒ 开关赢；
 *      · 横向 126..143 / 216..233 两侧在 y 243..272 内无其它可点对象 ⇒ 全归开关。
 * ⚠️ 别把外扩量调到 ≥30：那样命中区上沿会顶到 213 以下，开始明显吃掉列表露头那几 px。
 * ⚠️ 这个 API 只影响**命中测试**，不影响绘制与布局（lv_obj_pos.c:934-951）。 */
#define SW_HIT_PAD       18
/* 文字中心相对 track 中心的偏移：把字放进「圆点不在的那半边」的正中。
 *   开：圆点占右侧 [SW_W-SW_PAD-SW_KN_D, SW_W-SW_PAD] = [45,69] ⇒ 空区 [3,45] 中心 24 ⇒ -12
 *   关：圆点占左侧 [SW_PAD, SW_PAD+SW_KN_D]           = [3,27] ⇒ 空区 [27,69] 中心 48 ⇒ +12
 *   ⚠️ SW_W 从 92 收到 72 后这两个偏移**仍是 ∓12**（空区随宽度等量缩小）⇒ 下面两个宏
 *      不用改；但这段注释里的「空区中心」数字必须跟着 SW_W 走，换宽度时一起改。
 * ⚠️ 用 lv_obj_align(CENTER, dx) 而不是 LEFT：标签会**按自身文字宽**居中，
 *    不需要提前知道 "ON"/"OFF" 量出来多宽（那要调 lv_txt_get_width，改字号就漂）。 */
#define SW_TXT_DX_ON     ((SW_PAD + (SW_W - SW_KN_D - SW_PAD)) / 2 - SW_W / 2)
#define SW_TXT_DX_OFF    (((SW_PAD + SW_KN_D) + (SW_W - SW_PAD)) / 2 - SW_W / 2)
#define SW_COLOR_OFF_BG  0x3A3A3C   /* 关：与 make_text_btn 的按压态同色 */
#define SW_COLOR_OFF_KN  0x8E8E93
#define SW_COLOR_ON_TXT  0x000000   /* 主题绿底上用黑字（与主页选中圆环 COLOR_THEME 同源） */

/* ---- 开关下方那行 IP 地址（用户 2026-09-28 第 15 条）------------------------
 * 原话：「连接成功后，wifi 开关下方显示灰色 IP 地址」。
 *  · 位置：**只有连着的时候才显示**，而连着 ⇒ 开关是开的 ⇒ 开关必在 SW_CY_ON=258
 *    （y 243..272）⇒ IP 就摆在它正下方、整屏水平居中。
 *    🔴 `WIFI_IP_CY` 是 `LV_ALIGN_TOP_MID` 的 **y = 顶边**（不是中心！这个对齐只按顶边算）：
 *    盒高取字体 line_height 16 ⇒ 盒子占 **y 292..308**、中心 300。
 *    （v1.0.82 真机量化：`wifi ip: '10.247.217.66' x 134..225 center=179 y 284..300` ✓ ——
 *     那是第九次口径下移前的值；判据一律以**真机当次打印**的 y 为准。）
 *    （早先这里把 284 写成「中心」，于是那些「y 应为 276..292」的推算全是错的 —— 判据
 *      一律以真机打印的 y 为准，别再按「中心」推。）
 *  · 上下留白：与开关底 272 隔 **20px**、与底部提示小横条（36×5 @ y 334..338）隔 **25px**。
 *    （2026-10-05 第九次口径：整组随开关一起下移 8px —— 284 → **292**。
 *     用户口径「wifi 的 on 按钮和 ip **整体**往下挪一点」⇒ 两处**必须同量**下移，
 *     否则开关与 IP 的相对间距会变（那是同一条消息里明确要保住的）。）
 *  · 圆内校验（14px 字体，最长 "192.168.100.100" 15 字符 ≈ 113px ⇒ 半宽 57，
 *    盒高 16 ⇒ y 292..308）：最远角点 (237, 308)
 *      ⇒ dx 57、dy(相对圆心 179.5) 128.5 ⇒ r = **140.6 < 180** ✓ 仍在圆内。
 *  · 颜色：**灰 0x8E8E93**（用户口径「灰色」）—— 与状态行、加密锁提示同一档灰，
 *    一眼就能读出这是「辅助信息」而不是可点的东西。
 *  ⚠️ 历史口径里的「面板上报下沿 ≈269 ⇒ y 284 以下手指按不到」**已作废**：
 *    2026-10-04 标定证明 raw 能顶到量程两端（按到屏底报 y=358）⇒ 面板覆盖整块圆屏。
 *    本行本就纯显示、不参与点按（make_wifi_ip_label 里 sdgoods_tap_transparent），
 *    有没有那条限制都不影响它。 */
#define WIFI_IP_CY     292       /* LV_ALIGN_TOP_MID 的 y ⇒ **顶边**：盒子占 y 292..308 */
#define WIFI_IP_COLOR  0x8E8E93

/* ---- 「断开网络」确认弹窗（几何见文件上方那段**共用** DLG_* 宏）------------ */

/* 网络页自己的点按守卫池：SDGOODS_WIFI_SCAN_N 个列表行 + 1 个底部控件（Wi-Fi 开关）。
 * 🔴 刻意**不**用全局的 s_btn_ctx（那个池只服务 make_round_btn 的圆形图标按钮）：
 *    网络页一次要绑 10 个守卫，塞进去会把 CC_BTN_MAX 顶到 16 以上；而每多一个
 *    s_cc_icon_buf 槽就是 9KB BSS（48×48×4）。列表行与文字按钮本来也不要图标，
 *    各页各用各的池，谁也不踩谁。
 * 🔴 2026-09-27 删了 Disconnect 按钮（用户口径）+ 自动断旧连接；
 *    同日加了 Wi-Fi 开关 ⇒ 曾经是「开关 + Scan」两枚（+2）；
 *    同日稍后用户又要「scan按钮删除，返回再进wifi页重新扫描」⇒ 只剩开关，改回 +1。
 * 槽位约定：`[0 .. SDGOODS_WIFI_SCAN_N-1]` = 列表行，
 *           `[SDGOODS_WIFI_SCAN_N]` = Wi-Fi 开关。 */
#define WIFI_CTX_N    (SDGOODS_WIFI_SCAN_N + 1)
static sdgoods_tap_ctx_t s_wifi_ctx[WIFI_CTX_N];

typedef struct { int idx; } wifi_row_ud_t;
static wifi_row_ud_t     s_wifi_row_ud[SDGOODS_WIFI_SCAN_N];

/* 前向声明（这几处存在互相调用：列表行 → 键盘 → 连接任务 → 刷新两页）
 * ⚠️ open_wifi / open_kb 已上移到文件前面的「点按守卫适配器」声明块 —— 它们要供
 *    debug_open_* 在文件中部引用，留在这一块反而会造成隐式声明。 */
static void kb_refresh(void);
static void wifi_refresh_post(void *arg);      /* 扫描 / 连接任务回 LVGL 线程后的统一刷新 */
static void wifi_back(void);
static void kb_apply_kb_tap(int row, int col); /* 键盘键的落点（wifi_tap_deferred 转调） */
/* wifi_status_* / wifi_switch_refresh / wifi_dlg_* 的原型已提到文件顶部
 * 「点按守卫的适配器」那一块（那里是 debug_open_wifi_dlg_async 能看见它们的位置），
 * 这里不再重复声明 —— 同一原型写两处，改签名时极易只改一处。 */
/* 这三个点按回调在建控件时就要取地址（建开关 / 建弹窗都在本文件更靠后），
 * 定义本体在下面「点按回调」那一节 ⇒ 必须先声明。 */
static void tap_wifi_sw_btn(void *ud);
static void tap_wifi_dlg_disc(void *ud);
static void tap_wifi_dlg_cancel(void *ud);

/* 🔴 网络页 / 键盘页的所有点击都**不能**在 LVGL 输入事件回调里同步干活。
 *    sdgoods_tap_bind() 是把 on_tap 直接挂在 LV_EVENT_CLICKED 上的（sdgoods_tap.c:100），
 *    即它跑在 `lv_indev_proc()` 的事件分发过程中；此时同步建 / 删整棵对象树
 *    （本页的点击可能删掉自己所在的页、或重建所在的容器）极易让 LVGL 的 indev /
 *    act_obj 状态错乱。平台层其它 tap 处理一律用 lv_async_call 挪到下一拍，这里照做：
 *    点击回调只记下动作并投递，真正的实现由本文件后面那一份 wifi_tap_deferred() 执行。 */
typedef enum {
    WACT_NONE = 0, WACT_ROW, WACT_SCAN, WACT_KB,
    WACT_SW,            /* 底部 Wi-Fi 开关：开/关 */
    WACT_DLG_DISC,      /* 「断开网络」确认弹窗里按了 Disconnect */
    WACT_DLG_CANCEL     /* 弹窗取消：Cancel 按钮 / 点弹窗外 */
} wifi_act_t;
static wifi_act_t s_wifi_act     = WACT_NONE;
static int        s_wifi_act_arg = 0;           /* WACT_KB 时编码为 row*100+col */

static void wifi_tap_deferred(void *p);
#define WIFI_DEFER(_a, _arg) do { s_wifi_act = (_a); s_wifi_act_arg = (_arg); \
                                  lv_async_call(wifi_tap_deferred, NULL); } while (0)

/* ---- 圆屏虚拟键盘的形状参数 --------------------------------------------- */
#define KB_BUF_MAX    65
#define KB_COLS       11        /* 🔴 10→11（2026-09-28 第五次重排：行 0 多一颗 Sym 键）。
                                 * ⚠️ 这个值同时是**键表数组长度**：
                                 *    kb_key_at() 用「起始槽号」当数组下标（不是键序号），
                                 *    所以每张行表都必须**显式写满 11 项**（末尾补 {1,""} 空槽）。
                                 *    写短了 = 越界读，span 读成 0 还可能死循环。 */
/* 🔴🔴 2026-10-04 v2.0.104：**KB_COLS 仍保持 11**（哪怕现在最宽只用到 10 槽）。
 *    为什么不跟着降成 10：这个宏同时是**所有行表的数组长度**，改成 10 要同步改十几张表
 *    与两处循环上界，而收益只是每张表省一个空槽 ⇒ 保留 11，多一格富余无害。
 *    ⚠️ 但它**已不再是"槽位总数"的语义** —— 实际上限现在是 **10**
 *      （字母页行 0 = 10 槽；符号页行 0/1/2 与数字页的整行空格 = 10 槽；
 *        功能行 = 8 槽；配对码页三行数字 = 6 槽）。
 *      上面那句"槽位总数"请按本条修正来读。
 *    ⚠️ 紧接下面那段"行 0 扩到 11 键（末尾补 Sym）"的历史从 v2.0.103 起就**作废**了
 *      （Sym 那时已下移到行 4）；v2.0.104 又把整张数字行搬去数字页 ⇒ 行 0 恒为 10 键。 */
/* 🔴 2026-09-27 第四次真机反馈（用户：「滑动选择挺好用的，数字可以不用单独切换了，和字母一起显示」）
 *    ⇒ **删掉「123 / Aa」模式键、数字排常驻**，四行固定为：
 *       行 0  数字 1..0            （常驻，不再与 qwerty 复用同一行）
 *       行 1  q w e r t y u i o p
 *       行 2  Aa a s d f g h j k l （Aa 放家行最左，与底部 DEL 同列）
 *       行 3  DEL z x c v b n m OK （9 键自身居中，比上行窄 27px ⇒ 天然内收）
 *    共 10+10+10+9 = 39 键（26 字母 + 10 数字 + DEL/Aa/OK）。
 *    ✅ 为什么这次能塞下 10 个数字而键不变小：删掉模式键后不再需要「一排专门放切换」
 *       的槽位，把数字排**顶到行 0** 即可 —— 键宽/键高/横向节距一个都没动。
 *
 * 🔴 2026-09-28 第五次重排（用户：「键盘中增加特殊字符的按钮切换，如 @ ！. - 空格等」）
 *    ⇒ ① 行 0 **扩到 11 键**：`1..0` 之后补一颗 `Sym`（点它切符号页）——**一个字母都没删**。
 *       ② 新增**符号页**（运行期开关 s_kb_sym）：四行整体换表，行 0 最右那颗变 `ABC`
 *          （点它切回字母页）。符号页的 40 个槽里放了两行半符号 + **一颗宽空格键**。
 *       ③ 符号页行 3 = `DEL` + `Space`(span 7) + `OK`，与字母页行 3 的 DEL/OK **完全同位**
 *          ⇒ 调试键 ';'（点 OK）在两页都打得中，不区分当前是哪一页。
 *    ⚠️ 为了塞进第 11 列**没有**缩小键宽（当时 KB_W 25，被判成"可触半径算出的硬上限"，
 *       🔴 2026-10-04 已证伪，见下面那块）：动的是 **KB_GAP 2→1**（节距 27→26）。
 *       （行心当时是 156/188/220/252，本轮已随新的 KB_H/KB_VGAP 改成 154/190/226/262。）
 *    ⚠️ 键表长度必须 = KB_COLS：kb_key_at() 用「起始槽号」收下标（不是键序号）。 */
#define KB_ROWS       4         /* 🔴🔴 v2.0.104 **回到 4 行**（用户原话：「DEL和Sym位置互换，再在
                                 *    第五行增加123的按键，然后把第一行删除，点123按键单独出现
                                 *    数字页，再重新优化布局」）—— 字母页的**数字行整行删除**，
                                 *    挪进独立的**数字页**（点行 2 最左那颗 `123` 进）。四行固定为：
                                 *      行 0  q w e r t y u i o p       （10 键）
                                 *      行 1  a s d f g h j k l         （ 9 键）
                                 *      行 2  123 | z x c v b n m         （ 8 键，123 在最左）
                                 *      行 3  DEL | Aa | 123 | Sym | OK （ 4 颗：各宽 61）
                                 *    ⚠️ 上面两行是 **v2.0.104 的快照，已过时**：v2.0.106 把行 2 槽 0 与
                                 *      功能行第 2 颗**对调**（⇒ `Aa` 在行 2 槽 0、`123` 在功能行），
                                 *      v2.0.107 又**删掉符号页/数字页的 `Aa`**。现行键表见下面
                                 *      KB_ROW_ZX / KB_ROW_FN_LET / KB_ROW_SYM3 三张表。
                                 *    ⇒ 行数 5→4 让出来的整行**一半给键高**（37→**48**）、**一半给
                                 *      输入框**（36→**40**，且整体上移 4px）—— 用户 AskUserQuestion
                                 *      拍板的分法（"一半给键高、一半给输入框"）。
                                 *    ⚠️ 这个宏同时是 cy 表长度（kb_row_cy）与 s_kb_meta 的行数。
                                 *    ⚠️ 配对码页（KB_PAGE_PAIR）也只有 4 行：`1 2 3` / `4 5 6` /
                                 *      `7 8 9` 各一行 + 末行 **DEL|0|OK**（原来 0 独占一行 + DEL|OK
                                 *      再占一行，五行化才有那个余量；回到 4 行必须合并）。
                                 *    ⚠️ 五行化（v2.0.103）那版的行结构已作废，别再照抄：
                                 *      「行 0 数字 / 行 4 Sym|Aa|DEL|OK」是上一版的。 */
/* 🔴🔴 2026-10-04：**旧布局的立论（面板可触半径 R≈137 / 下方硬边界 y≈269）已证伪。**
 *
 * 当年的推理链（现在看是错的，但必须先知道它才能理解下面这些数字为什么长这样）：
 *   2026-09-27 用户报「靠屏幕的字母按不动」⇒ 把键宽 30 收回 25，「变好了一点」
 *   ⇒ 反推「面板有效半径只有 R≈137、且 y≳269 一带不上报」，此后所有布局都在
 *   「面板比屏小」这个前提下做小、做挤（键宽一路 30→25、键高 36→28）。
 *
 * 🔴 为什么这个前提是错的（证据在 sdgoods_input.h 与
 *    tools/verify_shots/touch_calib_2026-10-04/README.md，都是真机可复核的）：
 *   · **9 靶心实测 raw 顶到量程两端**（display_x 到 359、display_y 到 358）
 *     ⇒ 芯片有效区**覆盖到圆屏最外沿**，不存在 R≈137 的小面板。
 *   · 「靠边按不动 / DEL 要往按钮上方按」的真因是另外两条，都与"面板小"无关：
 *     ① **上报坐标绕圆心被放大**（实测约 10~15%）⇒ 越靠边偏得越多，要靠里按才中；
 *     ② **兜底垫只铺到 y=266，而最后一排键体下沿是 265** ⇒ 只有 **1px** 余量：
 *        手指稍偏低、上报值跌出垫子，那一下**什么都不会发生**（不是"按到隔壁"，
 *        是"完全没反应"）。历史注释里的"键盘下方硬边界 y≈269"**就是这条垫子边**，
 *        不是面板的边界。⇒ 已把垫子铺到屏底（KB_PAD_BOT=360），这条约束**解除**。
 *   · 当年"改小了一点就好"其实是被同时修掉的另外两个 bug（2026-10-01 的
 *     I2C 卡死 / 松手复用 (0,0)）干扰出来的错觉 —— **别再把"小了就好"当成"上限"**。
 *
 * ⇒ 本轮起，键宽/键高/行距**可以按"手指好不好按"来定**，只需要满足两条硬约束：
 *    ① 每行外角仍在显示圆 R=180 内（否则被切出圆外看不见，见下面「两套边界」）；
 *    ② 行 0 最左键的左沿 > KB_PAD_LEFT(24)（那条让给平台左缘返回手势）。
 * ⚠️ 先别指望"放大到手指尺寸"：圆屏只有 360px、一行要放 10~11 颗 ⇒ 单键物理尺寸
 *    上限就是 ~3.4×4.4mm，而指尖接触面 8~10mm。**精确输入的正解永远是"滑选"
 *    （按下→滑到目标→抬手选中），放大只是把误差容忍度从 1 颗键提到 1.2 颗键。** */
#define KB_W          30        /* 键宽（25→26→27→**30**：v2.0.103 行 0 只剩 10 列，见下面算式） */
/* ── 历史：三次真机事故（都是「用面积换可用性」换来的结论，别再走回头路）────────
 * 【2】「q、a 可以点，**DEL 要往按钮上方**才能点中」—— 2026-10-04 查明那**不是**
 *     面板边界，而是**兜底垫自己的下沿**：当时 KB_PAD_BOT=266、最后一排键体下沿 265，
 *     只有 1px 余量 ⇒ 上报值稍低就从"按到 DEL"变成"按到没有回调的空白"。
 *     修法 = 把垫子铺满下方（KB_PAD_BOT=360，本轮不变）。
 * 【3】「zxc 那一行容易误触到 del 那一行」⇒ 当年 H 30→28。
 *     真根因是**纵向节距没留缝**（命中区严丝合缝、零缓冲），缩键高只是把总高压下来。
 *     正解是显式行缝 KB_VGAP（【4】引入）。v2.0.102 键高放大到 45 ⇒ 行缝保持 **5 不变**，
 *     纵向节距 = 45+5 = 50（仍 > KB_H ⇒ 相邻行命中区不重叠）。缝**不为 0** 是底线。
 * 【4】2026-09-27 第四次重排：引入 KB_VGAP，把纵向节距与横向**解耦**。 */
#define KB_H          48        /* 🔴🔴 v2.0.104：键高 37 → **48（+29.7%）**。
                                 *    4 行要塞进 201px 的带子（102..302）⇒ 节距 = 201/4 ≈ 50.25；
                                 *    取 **节距 51（48 + 缝 3）** ⇒ 4*48 + 3*3 = **201** 正好铺满。
                                 *    历史：28→30→35→45(v2.0.102)→37(v2.0.103 五行化)→**48**。
                                 *    ⚠️ 48 是**偶数**：键体占 cy−24 .. cy+23（旧版 37 是奇数、对称）。
                                 *      行心 126/177/228/279 ⇒ 键体 102..149 / 153..200 / 204..251 /
                                 *      255..302。 ⚠️ 别为了"对称"改成 49：那样 4 行要 205px，
                                 *      下沿会顶到 306（圆内只剩 0.8px，见 KB_VGAP 那段的算式）。 */
/* 🔴🔴 2026-10-04 v2.0.104（用户：「DEL和Sym位置互换，再在第五行增加123的按键，然后把
 *    第一行删除，点123按键单独出现数字页，再重新优化布局」）—— **数字行整行搬去数字页**，
 *    字母页回到 4 行（qwerty / asdf / zxcv / 功能行）：
 *      · 行数 5 → 4 ⇒ 让出一整行的纵向空间。用户 AskUserQuestion 拍板**一半给键高、
 *        一半给输入框**，于是：键高 37 → **48**（纵向节距 40 → 51，+27.5%）、
 *        输入框 36 → **40** 且整体上移 4px（fy 64 → 60，标题带跟着 40 → 36）。
 *        （🔴 v2.0.107 又整体上移 10px：fy 60 → **50**、标题带 36 → **28** —— 键盘
 *          一个像素没动，纯粹是把"框与键盘之间那 2px"撑成 **12px**。见 open_kb_page
 *          里输入框那块注释的完整账。）
 *      · 横向**一个像素都没动**：行 0 仍是 10 键（宽 309、键宽 30、节距 31）——
 *        删掉的是**整行**（不是列），所以横向节距本轮既没松也没紧。
 *        想再宽只能减少列数（例如把 qwerty 拆成 9+9+8），那是另一场重排。
 *      · 🔴 **横向判定的分界线仍是"两键心中垂线"**（见 kb_hit_index），只由 KB_PITCH 定
 *        ⇒ 本轮横向手感与 v2.0.103 **完全一致**；纵向从 40 涨到 **51**，
 *        误触容忍度两个方向都不再是短板（这是删除数字行换来的）。
 *    ⚠️ 五行化（v2.0.103）那版的取舍已作废，别再照抄它那套「−20% 纵向」的账。 */
#define KB_GAP        1         /* 横向列间距（键宽 30 + 1 = 节距 31） */
#define KB_PITCH      (KB_W + KB_GAP)   /* 31 横向节距 */
/* 输入框宽度 —— **只在这里定义一次**。
 * 🔴 v2.0.106 从文件后段（「输入框几何」那块）**上移到这里**：kb_row_band() 要拿它当
 *    **配对码页整页的排带宽度**（用户口径「配对码键盘的宽度要和输入框的宽度一致」），
 *    而 kb_row_band() 在文件前段 ⇒ 定义放后面就是 `undeclared`，与 kb_row_cy() 踩过的
 *    `KB_PAD_TOP` 是同一类坑。
 * 详细来历（为什么是 208、右上角红字提示怎么把它钉死的）见后段那块注释。 */
#define KB_FIELD_W    208
/* 🔴 纵向与横向**解耦**：行缝显式给 KB_VGAP，纵向节距 = KB_H + KB_VGAP = **51**。
 *    🔴🔴 2026-10-04 v2.0.104：缝**保持 3 不变**（v2.0.103 也是 3）—— 删掉数字行让出的
 *       一整行**全部给键高**，没有再从缝里抠。用户分给输入框的那一半走的是
 *       "框加高 + 上移"，与这条缝无关。
 *    🔴 上下两条边界的出处（都与横向无关，别互相套用）：
 *       · 上沿 **102**：上方**输入框**（208×**40** @ y**60**..99）钉死 —— 留 **2px** 呼吸
 *         （框底 99 ⇒ 只剩 100/101 两行）。⚠️ 想再往上顶只能**动输入框**（上移或压缩
 *         标题带），不能直接改 KB_H 或 KB_PAD_TOP。
 *       · 下沿 **302**：**显示圆**给出 —— 末排（功能行）行左沿 x0=57、右沿 303，
 *         dx=123 ⇒ 允许 dy ≤ √(176²−123²) = **125.8** ⇒ 下沿 ≤ 305.8；取 **302**，留 3.8px。
 *         🔴🔴 这正是**功能行只敢做 8 槽（247px）**的原因：v2.0.105 起四颗各 span 2
 *            ⇒ 正好 8 槽。一旦整行加宽到 309（x0=26、dx=154）⇒ dy ≤ √(176²−154²) = **85.2**
 *            ⇒ 该行下沿最多 y≈265，4 行就只能塞进 102..265 = **163px** ⇒ 键高被压回 40、
 *            输入框也扩不了 —— 用户要的"一半给键高、一半给输入框"当场落空。
 *            **别把这一行改宽**，也别再往功能行塞第 5 颗。
 *       （v2.0.104 那版是 5 颗宽窄混排、同样是 8 槽 247；v2.0.105 去掉 123 后改成四颗
 *         等宽，**槽数与总宽一字未变** ⇒ 圆内校验沿用 173.2 / 余 2.8px。）
 *    ✅ 缝 3/3/3 均匀（行距 51 = 48 + 3），底线仍在：
 *      「纵向节距 51 > KB_H(48) + 2*KB_CLICK_PAD(0) = 48」⇒ 相邻行命中区**不重叠**。
 *    ⚠️ 整张键盘**最贴显示圆**的两处（都在 R=176 的 3px 余量内，改布局必须重算）：
 *         行 0 上角 左 (26,102) dx=154 dy=78  → r = **172.6**   余量 3.4px  ← 与 v2.0.103 同值
 *         行 0 上角 右 (334,102)               → r = **172.6**   余量 3.4px
 *         末排下角 左 (57,302) dx=123 dy=122  → r = **173.2**   余量 2.8px  ← 本轮新最坏
 *         末排下角 右 (303,302)                → r = **173.2**   余量 2.8px
 *       ⇒ 这两处是本布局的**极限**：想再高只能先把输入框整体上移。 */
#define KB_VGAP       3
/* 🔴🔴 第 0 行**键体上沿**的 y —— 所有纵向几何的**唯一基准**。
 *    kb_row_cy() 以它做相对计算，所以它**必须定义在 kb_row_cy() 之前**：
 *    KB_PAD_TOP 定义在 ~6000 行之后，那个位置**引用不到**（v2.0.104 编译报
 *    `'KB_PAD_TOP' undeclared` 就是因为行心算式直接写了 KB_PAD_TOP）。
 *    ⚠️ 关系：KB_PAD_TOP = KB_TOP_Y − 1（垫子上沿压在键体上沿上方 1px）。 */
#define KB_TOP_Y      102       /* = 101(KB_PAD_TOP) + 1；见上面 kb_row_cy 的圆内校验表 */
/* 🔴 扩展点击区（LVGL 8.3 原生 ext_click_pad，lv_obj_pos.c:934）。
 *    必须 < 半个列缝，否则相邻键命中区重叠、后建的那颗会偷走前一颗的边缘（【3】同源）。
 *    列缝只有 1px ⇒ 只能取 0：键**显示** 30×48、**命中**也是 30×48（不扩边）。
 *    横向缝 1px、纵向缝 3px 全归兜底垫按「最近键心」判 ⇒ 不会出现"按了没反应"。 */
#define KB_CLICK_PAD  0

/* 🔴🔴 2026-10-04 v2.0.101：用户报「1 / 0 / a / m 不好按」⇒ 三个"点按容错"旋钮。
 * 真机四键专项采样（tools/verify_shots/touch_calib_2026-10-04/kb_focus_probe.py）给出两条根因：
 *   ① **1 / a 是"完全没反应"**（用户原话）：
 *      · `1` 是行 0 首键 → 键体左沿 x=26，而兜底垫左沿 KB_PAD_LEFT=24 ⇒ **只差 2px**；
 *        手指落点再偏左（实测 v2.0.99 的 `1` 就已经系统性偏左 9~14px）就掉出垫子、
 *        落进 sdgoods_swipe_back 的捕获带 ⇒ **一点回调都没有**。
 *      · `a` 是抬手时抖到左边那颗 **Aa** —— 它改变上下文（切大小写），屏幕上**不出字符**
 *        ⇒ 用户同样读作"没反应"。
 *   ② **0 / m 是"蹦出隔壁"**：抬手点偏左 16~21px ⇒ 命中 9 / n。
 *      `m` 尤其糟：落点 y 偏低 30~44px，已经在本排键体**下方**，判定 100% 靠"最近键心"，
 *      此时 x 上 1px 就决定命中哪颗（实测 12 次里 8 次落到 n）。
 * ⇒ 三个旋钮分别对治：左边界余量 / 功能键误命中 / 抬手抖动。 */

/* ① 行 0 首键（`q`）的点击区左扩（px）。ext_click_area 是四边均匀的，但右扩(57→65)
 *    与后建的 `w` 键体重叠、`w` 在上层 ⇒ 等于**只扩了左侧**，无副作用。
 *    只有行 0 需要：它是**最宽的行**（10 颗、总宽 309、x0=26），首键左沿离
 *    KB_PAD_LEFT(24) 只有 2px。扩 8 ⇒ 有效左沿 18，把"偏左 9~16px"整段吃回来。
 *    （⛔ v2.0.103 及以前这颗是数字键 `1`：那时行 0 = 数字排。v2.0.104 数字排搬去
 *      数字页，行 0 变成 qwerty ⇒ **同一个旋钮、换了一颗键**，坐标与理由都没变。）
 *    ⚠️ 代价：x∈[18,24) × y∈[102,149] 那 6×48px 从返回手势带里拿走（键在捕获层之上）。
 *      （v2.0.103：x0 27→26 ⇒ 抢走的那条带从 5px 宽变成 **6px**；v2.0.104 键高 37→48
 *        ⇒ 那条带的**高度**变大，宽度不变。这是**已知并接受**的 —— 用户口径
 *       「返回手势区域只在中间那部分，所以可以无视边距问题」。）
 *    ⚠️ 绝不能把这个值给所有键（相邻键会互相偷边，见 KB_CLICK_PAD 的推导）。 */
#define KB_EDGE_PAD_L   8

/* ② 「轻点粘性」：按下→抬起的位移 ≤ 这个半径时，判**按下时**那颗键，而不是抬手位置那颗。
 *    手指轻点时按下与抬起之间本来就有 10~20px 质心抖动，而键半格只有 **15.5~18.9px**
 *    （🔴 v2.0.106 起**每排节距不同**：行 0 = 31/2 = 15.5、行 1 ≈ 34.4/2 = 17.2、
 *      行 2 ≈ 37.8/2 = 18.9；最窄的仍是行 0）⇒ 抖动本身就足以让抬手点跨到隔壁
 *    （0→9 / m→n / a→Aa 全是这么来的）。
 *    滑选完全不受影响：要选隔壁那颗，位移必然 ≥ 一个横向节距(**最小 31px**) > 20px。
 *    取 20px ⇒ 平方 400（比较用平方距离，省一次开方）。 */
#define KB_TAP_STICKY_R2 400

/* ③ 「改变上下文的」功能键在"最近键心"搜索里的距离惩罚（平方域，≈14.1²）。
 *    只惩罚 Aa / Sym / **123** / abc / OK —— **故意不含 DEL**：DEL 是纯输入（删一个字符），
 *    误命中它的代价与误命中字母同级，而缩小它的判定区反而让人删不掉字。
 *    效果：这几颗的判定区从"半节距 **15.5px**"收缩到约"键体半宽 15px"，抬手抖到它们
 *    边缘不再命中；而**按它们自己的键心**（距离 0）依旧稳赢。
 *    ⚠️ 滑选仍可选它们 —— 滑到键体中心即命中。
 *    ⚠️ v2.0.105 起这几颗**全是 61px 宽键**（功能行四颗等宽），所以在功能行上惩罚后判定区
 *      仍有 ~30px，够按；**只有 Aa 例外** —— v2.0.106 把它换到**字母页行 2 槽 0**，
 *      那是个 **37px 窄键**（span 1），惩罚后判定区只剩约半颗字母键。这是刻意的：
 *      Aa 改的是"输入上下文"，误命中它比少按一次更坑（下一拍敲出来的全是大写）。
 *      ⚠️ 与 KB_EDGE_PAD_L 同处一排：Aa 既在**行 2 最左**（贴左缘、已扩 8px 左边），
 *         又带模式惩罚 —— 两者方向相反但**不冲突**：扩边管"落点偏左掉出垫子"，
 *         惩罚管"抬手抖到隔壁"。 */
#define KB_FN_MODE_PEN  200

/* ★ v2.0.108：**OK 键的「主题色描边」**（用户口径「ok键宽度不变，ok键加个主题色描边」）。
 *   🔴 沿革（一轮之内翻了两次，别只读到一半）：
 *      ① 最初做的是"把字母页 OK 的右边加宽到圆内极限 312"（原话「字母页面的右下角的OK键
 *         右边增加宽度到和m对齐」）—— 与 m 的右沿 **334** 对齐**几何上做不到**：本排是末排、
 *         键体下沿 y = KB_BAND_BOT(**302**)，该高度上物理屏圆 R=180 只允许 |x−180| ≤
 *         √(180²−122²) = 132.3 ⇒ **x ≤ 312**；取 334 时右下角 (334,302) 离圆心
 *         √(154²+122²) = 196.5px，远超半径 180，那个角会被圆切掉。
 *         ⇒ 当时取了 312（右下角 r = 179.74，R=180 只余 0.26px，且越出 176 安全圈 3.7px）。
 *      ② **用户随后否掉了加宽**（原话「ok键宽度不变，ok键加个主题色描边」）⇒ ①**整体回退**：
 *         键宽仍 **61**、键心仍 **273**、右沿仍 **303**，四颗等宽一字未动；
 *         宏 `KB_FN_LET_OK_RIGHT(312)` 与 kb_build_keys 里的 `let_fn_last` 覆盖分支
 *         **已全部删除 —— 别再按旧名找，也别再把 312 当键位**。
 *   ❓ 为什么用**描边**而不是加宽 / 换底 / 换字号：加宽已被否；换底会与 `abc`（主题底 + 黑字）
 *      撞语义；换字号会打破"整个键盘只剩一个字号"（见 KB_FN_FONT）⇒
 *      描边是**零尺寸代价**的第四种做法：LVGL 的 border 画在键**内**，不撑大 bounding box，
 *      命中区 / 键心 / 排带全不变（验证脚本按像素量键宽时要把描边算进键体，别量少 2px）。
 *   ⚠️ 适用面 = **token == "OK" 的所有键**（字母页行 3 第 4 颗 + 配对码页行 3 第 3 颗）：
 *      两页的 OK 是同一个语义（提交），按"同类入口要逐字照抄"原则**同步加描边**。
 *      符号页 / 数字页**已无 OK**（v2.0.108 删了）⇒ 自然不涉及。 */
#define KB_OK_BORDER_W      2                        /* OK 键描边宽度（**画在键内**，不改尺寸） */
#define KB_OK_BORDER_COLOR  CC_COLOR_THEME           /* OK 键描边 = 主题色 #A1E307（同功能键字色） */

/* 🔴 每行按**自身排带宽度**居中：x0 = 180 − band/2。「排带宽度」的唯一定义处 = kb_row_band()。
 *   ⚠️ band **≠**「槽数×节距」（v2.0.106 起两者不再相等）：字母页三排都取**本页最宽的那条**
 *      （行 0 的 10 槽），以兑现用户「第三排，第二排的宽度要和第一排宽度一致」。
 *   ⚠️ 键数不同的三排要同宽 ⇒ **键宽必然不同**（余数由 kb_extra_at 对称摊给两端）。
 *   ✅ v2.0.106 实测（键宽/键心都能由 verify 脚本从键对象回读复核）：
 *      · 字母页（KB_SUB_LET）
 *          行 0（q..p，10 键）      键宽 **30**     band **309** ⇒ x0=**26**，键心 41/72/…/320
 *          行 1（a..l， 9 键）      键宽 **33~34**  band **309** ⇒ x0=**26**，键心 43/78/112/146/180/214/248/283/318
 *          行 2（Aa + z..m，8 键）  键宽 **37~38**  band **309** ⇒ x0=**26**，键心 45/84/123/161/199/238/277/316
 *          行 3（DEL|123|Sym|OK）   键宽 **61/61/61/61** band **247** ⇒ x0=**57**，
 *                                  键心 87/149/211/273（OK 的 v2.0.108 加宽**已回退** ——
 *                                  改由 `KB_OK_BORDER_*` 主题色描边标识，尺寸一字未动）
 *      · 符号页（KB_SUB_SYM）：行 0/1/2 各 10 键 ×30 ⇒ band 309、x0=26；
 *          行 3 = **DEL | abc | space**（3 颗，61/123/61）⇒ 247、x0=57、键心 87/180/273
 *      · 数字页（KB_SUB_NUM，**v2.0.108 整页重排**）：
 *          **四行各 3 颗 × 68~69 ⇒ band 208、x0=76**、键心 **110 / 180 / 249**
 *          （1 2 3 / 4 5 6 / 7 8 9 / DEL 0 abc —— 与配对码页**逐像素相同**）
 *      · 配对码页（KB_PAGE_PAIR）：**四行都 = 输入框宽 KB_FIELD_W(208)** ⇒ x0=**76**
 *          （用户口径「配对码键盘的宽度要和输入框的宽度一致」）；
 *          三颗键各 **68~69px**（余 2px 对称摊给两端）⇒ 键心 **110 / 180 / 249**（`0` 仍正中）
 *    🔴 **功能行 4 颗的宽度分配**（**字母页**；v2.0.105 起四颗等宽；v2.0.106 起第 2 颗由 `Aa`
 *       换成 `123`；**v2.0.108 第 4 颗 OK 仍等宽、改加主题色描边**）：
 *       DEL / 123 / Sym / OK **各 span 2**（槽 0-1 / 2-3 / 4-5 / 6-7）
 *       ⇒ 2+2+2+2 = **8 槽 = 247px**（从 v2.0.104 的"5 颗宽窄混排 247"一路到现在的"4 颗"，
 *          总宽一字未变）。
 *       键心 x = **87 / 149 / 211 / 273**（**四颗一律 61px 宽键**；
 *       DEL 槽 0-1 @ 57..117、**123** 槽 2-3 @ 119..179、Sym 槽 4-5 @ 181..241、
 *       OK 槽 6-7 @ 243..303）。
 *       🔴 v2.0.108：OK 右沿延到 312 的那一版**已被用户否掉**（「ok键宽度不变，ok键加个主题色
 *          描边」）⇒ 本轮 OK **一寸未动**，视觉区分改走 `KB_OK_BORDER_W / KB_OK_BORDER_COLOR`。
 *          排带 / x0 / 四颗宽度**全部不变** ⇒ 手感不用重学、`s_kb_tap_seq` 也不用改 x。
 *    🔴🔴 v2.0.107 **符号页 / 数字页的功能行只有 3 颗**（用户口径「把Aa按键删除，abc按键宽度增加」）：
 *       DEL / abc / OK，span = **2 / 4 / 2**（槽 0-1 / 2-5 / 6-7）⇒ 仍是 **8 槽 = 247px**、
 *       x0 仍是 **57**（换页时整排不"变宽变窄"）。
 *       键宽 = **61 / 123 / 61**、键心 = **87 / 180 / 273** —— **DEL 与 OK 的键心与字母页
 *       逐像素相同**（删 `Aa` 是"并给 abc"、不是三颗重新均分），`abc` 正好压在屏幕中轴 **180**。
 *       ⚠️ 这是全固件**唯一**的 span 混排行 ⇒ 键宽走"按 span 加权"（kb_row_widths）；
 *          均分路径（kb_extra_at）只服务同 span 的行，**两套路不许互相污染**
 *          （均分路径的字节输出就是 v2.0.106 的实测表）。
 *       ⚠️ 字母页的功能行**不变**：仍是 DEL|123|Sym|OK 四颗（用户只点了那两页）。
 *       ⚠️ 键心口径 = 对象左沿 + 键宽/2（`lv_obj_get_x() + w/2`，命中探测报的就是它）。
 *       ⚠️ 为什么不做 4 颗 span 3 / 5 颗 span 2：见 KB_VGAP 那段（末排行宽 309 ⇒ 下沿只
 *          能到 265 ⇒ 键高被压回 40，删行换来的空间白让）。
 *       实现口径 =「**数组下标是槽号**」：宽键后面必须跟一个 {1,""} 占位（否则该槽
 *         被读到时会拿到 span=0 / label=NULL）。数字页的 5 颗 span 2 同理（隔一补一）。
 *    🔴🔴 **v2.0.106 起"每行宽度不一样"这条只对功能行成立**（用户口径「第三排，第二排的
 *       宽度要和第一排宽度一致」）：
 *         行 0（10 键）= 行 1（9 键）= 行 2（8 键）= **309**（x0 全 = **26**）
 *         行 3（功能行，4 颗）= **247**（x0 = 57）← **唯一的例外**
 *       ⇒ 键宽因此**互不相同**（30 / 33~34 / 37~38 / 61）—— "排宽一致 + 键数不同"的算术必然。
 *       🔴 功能行为什么不能也做 309：它是**末排**，贴在屏底、圆弦最窄，宽到 309 就必须把
 *          键高压回 40（算式见 KB_VGAP 那段）。这不是没做，是**做不到**。
 *    ⚠️ 别把 KB_X0 写成常量宏 —— kb_build_keys 用 kb_row_x0()。
 *    ⚠️ 主战场是 kb_build_keys()（每排的排带宽度 + 键宽 + kb_row_x0()）。
 *       「排带宽度」的唯一定义处是 **kb_row_band()**，改布局就改它 + 这里的实测表。 */

/* 🔴 两套边界，别混（键高 **48** / 行心 **126,177,228,279** / 键体
 *    102..149, 153..200, 204..251, 255..302）。
 *    🔴 2026-10-04 v2.0.104 按**节距 31 / 行距 51** 重算（R≈137、y≈269 两套旧值早已作废）：
 *  ① **显示圆** R=180 @(180,180)：键的**外角**必须 < 180，否则键被切出圆外看不见。
 *     判据用 R=**176**（留 4px 给屏边框），下面给"到圆心的距离 / 相对 176 的余量"：
 *      行 0 外角 ( 26,102) dx154 dy78 → **172.6**  余量 **3.4px** ← 最坏（顶排最左键的左上角）
 *      行 0 外角 (334,102) dx154 dy78 → **172.6**  余量 **3.4px** ← 同上（右上角）
 *      行 1 外角 ( 26,153) dx154 dy27 → **156.3**  余量 19.7px ✅
 *                 (334,153) 对称
 *      行 2 外角 ( 26,204) dx154 dy24 → **155.9**  余量 20.1px ✅
 *      行 2 外角 ( 26,251) dx154 dy71 → **169.6**  余量 **6.4px** ← **本轮新增的次坏点**
 *                 (334,251) 对称（用户要"第二/三排与第一排同宽 309"换来的：x0 57→26）
 *      行 3 外角 ( 57,302) dx123 dy122→ **173.2**  余量 **2.8px** ← **全键盘最坏**（末排左下角）
 *      行 3 外角 (303,302) dx123 dy122→ **173.2**  余量 2.8px（OK 右沿；与上面同值）
 *                    🔴 v2.0.108 中途那版把 OK 右沿延到 312 ⇒ (312,302) 达 **179.7**、
 *                       按物理屏圆 R=180 只余 0.26px，且越出 176 安全圈 3.7px。
 *                       **该版已被用户否掉**（「ok键宽度不变」）⇒ OK 右沿回到 303，
 *                       本表最坏点也回到 173.2。别再照抄 312 那行。
 *      🔴 v2.0.106 的教训：**"排宽一致"是横向的事，但代价记在纵向** —— 行 2 因为变宽，
 *         它的**下**角（y=251）成了仅次于末排的贴圆点。以后再加宽任何一排都要重算这一列。
 *      （v2.0.108 起数字页整页收成 **208 / x0=76** ⇒ 它不再有"整行宽行"：
 *        最外角 (76,102) dx104 dy78 → 130.1 ✅、末排下角 (283,302) dx103 dy122 → 159.6 ✅。）
 *    ⚠️ 最坏点是**顶排上角 3.4px** 与**末排左下角 2.8px** —— 上下两头都只剩 3px 上下，
 *       **再想放大必须先动输入框（上移或缩小），不能直接改 KB_H 或加行高。**
 *  ② **兜底垫边界**（KB_PAD_TOP..KB_PAD_BOT）：只有"键心在垫子内"才谈得上兜底。
 *      垫子已铺到屏底 ⇒ 纵向**不再有**可用性上限（只剩①那条显示圆）。
 *    ⚠️ 若将来又出现「靠边按不动」，先怀疑 ① 的外角余量，再看是不是又被人收窄了垫子；
 *       但注意**滑选是第二道保险**：手指滑到能报的最外点仍会按「最近键心」选中最外的键。 */

typedef struct { int span; const char *label; } kb_key_t;

/* 🔴 大小写切换键的**逻辑 token**（点按分发靠 strcmp 识别），界面上画的是文字 "Aa"。
 * 🔴 v2.0.106 位置（用户口径「123和Aa换位置」⇒ 与 `123` **对调**）：
 *    · **字母页 = 行 2 槽 0**（最左，span 1 ⇒ 37px 窄键；就是 iOS 那个位置）。
 * 🔴🔴 v2.0.107（用户口径「数字页面和特殊字符页面：把Aa按键删除，abc按键宽度增加」）：
 *    那两页**整颗删掉**，槽位并给 `abc`。理由不只是"腾地方"——那两页全是数字 / 符号，
 *    切大小写**没有任何可切的东西**（kb_apply 的 Shift 分支在那儿是死代码）。
 *    ⇒ `sdgoods_cc_debug_kb_key_center("Shift")` 在那两页**取不到**（返回 false、
 *      调试键 'a' 打一条 WARN），只剩字母页能取到坐标。
 *    ⚠️ v2.0.106 那条"同一个键换页跳位"的现象因此在两页**消失**（键都不存在了）。
 * ⚠️ 必须是完整词、不能用单字母 —— 'a' 是合法字母输入，会被 kb_apply 误判成切换。
 * ⚠️ 也**不能**改成 "Aa" 当 token：那样就和「模式键」时代留下的字面量撞车（本轮已把
 *    模式键整个删掉，但仍统一用 Shift 作 token，保持「显示字面量 ≠ 逻辑标记」这条约定）。
 * ⚠️ 定义必须早于下面的键表 —— 表里直接用它当 label。 */
#define KB_SHIFT_KEY  "Shift"

/* 🔴 2026-09-28 第五次重排新增、2026-10-04 v2.0.104 扩到**三个页面 token**
 *    （沿用同一条约定：**显示字面量 ≠ 逻辑标记**）：
 *    · KB_SYM_KEY   —— **字母页功能行第 3 颗**（槽 4-5）那颗「切到符号页」，屏上就画 "Sym"。
 *    · KB_LET_KEY   —— 「切回字母页」，屏上画 "abc"（**小写**：token 是 "ABC"，
 *      绘制特判才画小写，见 kb_build_keys。当年理由是"3 个大写在 12px 下要 26.5px >
 *      窄键内宽 25px 会被两头裁"，**v2.0.106 起该理由作废**（功能键 16px / 键面 61px，
 *      "ABC" 35.4px 绰绰有余）；保留小写只为延续口径⑤那颗"主题色底 + 黑字"的观感）。
 *      🔴 它只在**符号页 / 数字页**出现：
 *        符号页 = **功能行第 3 颗**（槽 4-5，与字母页那颗 `Sym` 占同一格，宽 123）；
 *        **数字页（v2.0.108）= 末排第 3 颗**（槽 4-5，与配对码那颗 `OK` 占同一格，宽 69）
 *        —— 数字页改成 4×3 数字盘后，`abc` 是它切回字母页的**唯一**入口。
 *    · KB_NUM_KEY   —— **字母页功能行第 2 颗**（槽 2-3）那颗「切到数字页」，屏上就画 "123"
 *      （token 与字面量**同形**，因为它不是"插入内容"的键：kb_apply 里按完整词 strcmp
 *      拦下，永远不会插成 '1'）。
 *      🔴 位置沿革：v2.0.105 = **行 2 槽 0**（最左）；**v2.0.106 = 功能行槽 2-3**。
 *         用户口径「123和Aa换位置」⇒ `123` 与 `Aa` **对调**：`Aa` 去行 2 槽 0、
 *         `123` 回到功能行第 2 颗。⚠️ 两处的**宽度不同**（行 2 槽 0 是 span 1，功能行是
 *         span 2）—— 换位顺手把 `123` 从 37px 键换到了 61px 键上（正好接着"字体变大"）。
 *      ⚠️ 数字页里那些单字符 '1'..'0' **不是**这个 token，是普通输入键。
 *    · KB_SPACE_KEY —— 空格键：**token 是 "Space"、屏上画 "space"**。label 若真塞一个
 *      空格字符，键面会是一片空白（用户根本看不出那是空格）。
 *      🔴 位置沿革（**三迁**，别再按旧位置找）：
 *        v2.0.103 = **符号页行 3 第 1 颗**（整行宽 span 10）
 *        v2.0.104 = **数字页行 2**（整行宽 span 10；符号页让位给功能行）
 *        **v2.0.108 = 回到符号页行 3 第 3 颗**（= 原来 `OK` 那一格，span 2 ⇒ 键宽 61px）
 *      ⇒ 数字页自 v2.0.108 起**没有空格键**（它已整页改成配对码那种 4×3 数字盘）。
 *    ⚠️ 四个都必须写成**完整词**：kb_apply() 靠 strcmp 认它们，而 'S'/'A'/'s'/'1' 都是合法输入字符。
 *    ⚠️ 空格**不能**指望 kb_apply 末尾的 `kb_ins(label[0])` 兜底 —— 那条路只插首字符，
 *       会把 "Space" 插成 'S'。必须在 kb_apply 里显式分支（见那里的 🔴）。 */
#define KB_SYM_KEY    "Sym"
#define KB_LET_KEY    "ABC"
#define KB_NUM_KEY    "123"
#define KB_SPACE_KEY  "Space"

/* 🔴🔴 2026-10-04 v2.0.104 **字母页回到四行**（用户原话：「DEL和Sym位置互换，再在第五行
 *    增加123的按键，然后把第一行删除，点123按键单独出现数字页，再重新优化布局」）：
 *      行 0（10 键）q w e r t y u i o p
 *      行 1（ 9 键）a s d f g h j k l
 *      行 2（ 8 键）**Aa** | z x c v b n m
 *      行 3（ 4 键）**DEL | 123 | Sym | OK**
 *    ⇒ **数字排（1..0）整行删除**，搬进独立的**数字页**（点字母页功能行第 2 颗 `123`
 *      进，见下面的 KB_ROW_NUM* 与 KB_SUB_NUM）。
 *  🔴🔴 v2.0.106（用户原话「123和Aa换位置」）：`Aa` 与 `123` **对调** —— `Aa` 去**行 2 槽 0**
 *      （最左，iOS 位置）、`123` 回**功能行第 2 颗**。详见下面对应两张表各自的注释。
 *    ⚠️ v2.0.103 五行化的那版（行 0 = 数字、行 4 = Sym|Aa|DEL|OK）**已作废**，别照抄。
 *    ⚠️ v2.0.104 / v2.0.105 那两版（功能行含 `Aa`、行 2 槽 0 是 `123`）**同样已作废**。
 *    ⚠️ 每张表**写满 KB_COLS(11) 项**（末尾补 {1,""} 空槽）—— kb_key_at() 用「起始槽号」
 *       收下标，数组短了就是越界读。字母页行 0/1/2 三排**同宽 309**（按最宽的行 0 的 10 槽
 *       算），功能行 8 槽 247 —— **键数不同却同宽**，靠 kb_row_band 均分（见那里的算式）。 */
static const kb_key_t KB_ROW_QW[KB_COLS] = {
    {1,"q"},{1,"w"},{1,"e"},{1,"r"},{1,"t"},{1,"y"},{1,"u"},{1,"i"},{1,"o"},{1,"p"},
    {1,""}              /* 第 11 槽留空：10 键 ⇒ 实心宽 309、整行自己居中（x0=26） */
};
/* 行 1 = 家行字母（9 键）。**没有前置功能键**（Aa 自 v2.0.106 起在**行 2 槽 0**；
 *  v2.0.105 及以前它在功能行）⇒ 本行从 a 起。
 *  🔴 v2.0.106 本行 band 由 278 拉到 **309**（= 行 0）⇒ 键宽 30 → **33~34**、x0 41 → **26**。 */
static const kb_key_t KB_ROW_AS[KB_COLS] = {
    {1,"a"},{1,"s"},{1,"d"},{1,"f"},{1,"g"},{1,"h"},{1,"j"},{1,"k"},{1,"l"},
    {1,""},{1,""}       /* 第 10/11 槽留空：9 键 ⇒ band 309（与行 0 同宽）、x0=26 */
};
/* 行 2 = **Aa + z x c v b n m**（8 键，band 309、x0=26、键宽 37~38）。
 * 🔴🔴 v2.0.106（用户原话「123和Aa换位置」）：本行槽 0 由 `123` 换成 **`Aa`**，
 *    退位的那颗 `123` 去**功能行第 2 颗**（见 KB_ROW_FN_LET）。
 *    · 从"数字页入口"变成"大小写开关"，但**仍用 span 1**（本行 8 颗一律 span 1）
 *      ⇒ 键宽 37~38（比 v2.0.105 的 30 宽），"Aa" 两个字符放得下、字样也更大。
 *    · 位置选在**最左**正是 iOS 的做法：左手拇指够得着，且不与右手的 DEL/OK 抢位置。
 * 历史（v2.0.105，同一天上午）：`123` 曾按用户「把123放在第三行的左边」搬到本行最左
 *    （AskUserQuestion 拍板"字母第三行最左"）⇒ 当时行 2 键数 7→8、与功能行同宽 247。
 *    ⚠️ 那条"与功能行左右对齐"的性质在 v2.0.106 **已失效**：本行现在 band 309（与行 0/1
 *       对齐），功能行仍是 247（末排受圆屏限制，见 kb_row_band 的说明）。
 *    ⚠️ 「数字页入口」**在字母页只剩功能行第 2 颗的 `123`**；切到符号页/数字页后回字母页
 *       靠功能行第 3 颗的 `abc`（见 KB_ROW_SYM3）。
 * ⚠️ 表名 KB_ROW_ZX 是 v2.0.104 改的：旧名 KB_ROW_FN 是"功能键行"时代的遗留
 *    （那时这一行是 DEL+z..m+OK），而它从 v2.0.103 起就只剩字母了 —— 别按名字猜内容。 */
static const kb_key_t KB_ROW_ZX[KB_COLS] = {
    {1,KB_SHIFT_KEY},
    {1,"z"},{1,"x"},{1,"c"},{1,"v"},{1,"b"},{1,"n"},{1,"m"},
    {1,""},{1,""},{1,""}     /* 第 9..11 槽留空：8 键 ⇒ band 309（与行 0/1 同宽）、x0=26 */
};
/* 🔴🔴 **行 3 = 功能行**（v2.0.103 新增；v2.0.104 曾扩到 5 颗，v2.0.105 收成 4 颗）。
 *    🔴 v2.0.106（用户原话「123和Aa换位置」）：第 2 颗由 `Aa`(Shift) 换成 **`123`**
 *    —— `Aa` 去行 2 槽 0、`123` 回本行第 2 颗（= 槽 2-3）。于是本行 = **DEL | 123 | Sym | OK**：
 *      DEL  span 2（槽 0-1，x 57..117，键心 **87**）
 *      123  span 2（槽 2-3，x 119..179，键心 **149**）  ← v2.0.106 由 `Aa` 让位
 *      Sym  span 2（槽 4-5，x 181..241，键心 **211**）  ← v2.0.105 由"窄键 30px"加宽成 61px
 *      OK   span 2（槽 6-7，x 243..303，键心 **273**）  ← ★ v2.0.108 加宽已回退 + 加主题色描边
 *    ⇒ 2+2+2+2 = **8 槽 = 247px**、x0=**57**（第 1/3/5/7 槽是占位空槽）。
 *    🔴🔴 **v2.0.108（用户两条口径，第二条把第一条整个推翻 —— 别只看前半段）**：
 *       ① 先提「字母页面的右下角的OK键右边增加宽度到和m对齐」⇒ 与 m 右沿 334 对齐
 *          **几何上做不到**（末排下沿 302 处物理屏圆只允许 x ≤ 312），当时取了 312。
 *       ② 随后改口「**ok键宽度不变，ok键加个主题色描边**」⇒ **①整体回退**：
 *          OK 键宽仍 **61**、键心仍 **273**、右沿仍 **303**（四颗等宽一字未动）；
 *          区分手段改为 `KB_OK_BORDER_W / KB_OK_BORDER_COLOR`（主题色描边，**画在键内**）。
 *       ⚠️ 排带 / x0 / 四颗宽度**一个像素没动** ⇒ 手感不用重学。
 *       ⚠️ `s_kb_tap_seq` 的**末项必须仍是 (273,279)** —— 若看到 (278,279)，
 *          说明"加宽那版"没回退干净（那是已作废的坐标，点下去会落在 OK 与 Sym 的中垂线附近）。
 *       ⚠️ 描边不改 bounding box ⇒ **所有按像素量键宽的判据都要把描边算进键体**。
 *    ⚠️ v2.0.105 那条"与行 2 左右完全对齐"的性质 **v2.0.106 已失效**：行 2 现 band 309 /
 *       x0=26（用户口径"第三排第二排要和第一排同宽"）⇒ **本行是本页唯一窄排**，
 *       这是"末排受显示圆限制"的物理代价（见 kb_row_band 的例外说明）。
 *    圆内校验（R=176）：最外角 (57,302) ⇒ dx=123、dy=122 ⇒ r = **173.2** ✓（余 2.8px）。
 *      （OK 右沿回到 303 后，右下角 (303,302) 的 dx 也是 123 ⇒ **同值 173.2** ✓，
 *        不再有独立的右侧最坏点 —— v2.0.108 中途那版 312 的 179.7 已随回退作废。）
 *    🔴 **为什么是 8 槽 247 而不是更宽**：本行是**末排**，宽度一到 309（x0=26、dx=154）
 *       ⇒ 下沿只能到 y≈265 ⇒ 4 行塞不进 201px 的带子 ⇒ 键高被压回 40、输入框也扩不了，
 *       用户要的"一半给键高、一半给输入框"当场落空。详见 KB_VGAP 那段的算式。
 *       ⚠️ 也就是说"三排同宽 309"这条口径**只覆盖行 0/1/2**，行 3 必须例外。
 *  ⚠️ **与大小写无关**：四颗全是功能 token（DEL / 123 / Sym / OK），不是字母
 *    ⇒ 切大小写时标签一字不变 ⇒ 字母页只此一张表。
 *    （不再有 Aa 了 —— 它 v2.0.106 起在行 2 槽 0，那张表才受 s_kb_shift 影响。）
 *  ⚠️ span 键后面**必须**跟 {1,""} 占位（**数组下标 = 槽号**）：index 1/3/5/7 是"被覆盖的
 *    死格"。不能省 —— 省了就是隐式 0：span=0 让取槽循环原地打转、label=NULL 空指针崩。
 *  ⚠️ 符号页用**另一张表**（`KB_ROW_SYM3`）：本文 **4 颗**（DEL|123|Sym|OK），
 *    符号页 **3 颗**（DEL|**abc**|**space**）—— 详见那张表的注释。
 *    🔴 本行的沿革（**每版都在动**，别照抄旧注释）：
 *       v2.0.106：符号页/数字页 = "DEL | `Aa` | `abc` | OK"（切页不跳位、只换内容）；
 *       v2.0.107：「把Aa按键删除，abc按键宽度增加」⇒ `Aa` 整颗删掉、槽位并给 `abc`；
 *       **v2.0.108**：符号页删 `OK`、把空格放到那一格；数字页整页改成配对码 4×3 数字盘
 *                  ⇒ 那页的末排**不再用本表所属的这一套**（见 KB_ROW_NUM3）。
 *    ⚠️ 本文与 KB_ROW_SYM3 的 **DEL 恒是最左一颗**（键心 **87**）⇒ 调试键 ';'（点 OK）
 *       只在**字母页 / 配对码页**打得中：符号页已无 OK、数字页第三格是 `abc`。 */
static const kb_key_t KB_ROW_FN_LET[KB_COLS] = {
    {2,"DEL"},{1,""},{2,KB_NUM_KEY},{1,""},{2,KB_SYM_KEY},{1,""},{2,"OK"},
    {1,""},{1,""},{1,""},{1,""}
};
/* 大写排：列位与小写排一一对应（只有字母分大小写；功能行三页各自一张、与大小写无关）。 */
static const kb_key_t KB_ROW_QWU[KB_COLS] = {
    {1,"Q"},{1,"W"},{1,"E"},{1,"R"},{1,"T"},{1,"Y"},{1,"U"},{1,"I"},{1,"O"},{1,"P"},
    {1,""}
};
static const kb_key_t KB_ROW_ASU[KB_COLS] = {
    {1,"A"},{1,"S"},{1,"D"},{1,"F"},{1,"G"},{1,"H"},{1,"J"},{1,"K"},{1,"L"},
    {1,""},{1,""}       /* 与 KB_ROW_AS 同列：9 键 ⇒ band 309（与行 0/2 同宽）、x0=26 */
};
static const kb_key_t KB_ROW_ZXU[KB_COLS] = {
    {1,KB_SHIFT_KEY},
    {1,"Z"},{1,"X"},{1,"C"},{1,"V"},{1,"B"},{1,"N"},{1,"M"},
    {1,""},{1,""},{1,""}      /* 与 KB_ROW_ZX 同列：8 键 ⇒ band 309、x0=26（Aa 与大小写无关，恒在最左） */
};

/* ── 配对码页（第三张键盘，2026-09-29 新增 / 2026-10-04 v2.0.104 收成 4 行）───────
 * 消费者只有一个：设备页的「配对码输入」（用户口径「输入配对码时，使用滑动输入，
 * 和输入 wifi 密码一样」）。数字排布沿用旧的自建数字小键盘：3 列，**四行**
 *   行 0: 1 2 3     行 1: 4 5 6     行 2: 7 8 9     行 3: **DEL | 0 | OK**
 *
 * 🔴🔴 v2.0.106（用户原话「配对码键盘的宽度要和输入框的宽度一致」）：**本页四行统一铺满
 *    输入框宽度 `KB_FIELD_W = 208`**（x0 = (360−208)/2 = **76**），整页与上方输入框左右齐平。
 *    · 实现不靠"每颗键多宽"，而是 `kb_row_band()` 对 KB_PAGE_PAIR **直接返回 208**，
 *      再由 `kb_build_keys` 把 208 按**键数(3)** 均分、余数对称摊两端 ⇒ 键宽 **69 / 68 / 69**、
 *      键心 x = **110 / 180 / 249**（`0` 仍在正中：键心 180 = 屏幕中心）✓。
 *    · 圆内校验（R=176）：行 0 上角 (76,102) ⇒ dx=104、dy=78 ⇒ r=130.1 ✓（余 46px）。
 *  ⚠️ 键表里仍写着 **span=2**，但 v2.0.106 起 **span 在本页已不决定键宽**（排带强制 208、
 *     宽度按键数均分）—— 保留 span=2 只是沿袭旧表、不改动「槽号」语义。真正决定宽度的是
 *     kb_row_band / kb_row_nkeys，**别再按"span×30"心算**。
 *  ⚠️ 历史理由「span=1 会让整页缩成屏幕正中一小块」「span=3 会让左下角距圆心 144 > 137
 *     ⇒ 收不到事件」**两条都已作废**：R≈137 那个"小面板"结论 2026-10-04 已被证伪（见
 *     KB_W 上方那段，芯片有效区覆盖到圆屏最外沿），而宽度现在由排带决定。
 * ✅ 键心仍落在 wifi 页同一张纵向行心表上（kb_row_cy）⇒ 纵向手感与 wifi 页一致。
 *
 * 🔴 v2.0.104：**KB_ROWS 回到 4** ⇒ 原来的「0 独占一行 + DEL|OK 再占一行」两行
 *    必须合成一行（v2.0.103 五行化时才有那个余量）。合成方式 = **DEL | 0 | OK**：
 *      · `0` 落在**正中**（槽 2-3 ⇒ x 150..210 ⇒ 键心 x=**180**，与屏幕中心重合）；
 *      · DEL / OK 分别落在**左下 / 右下** —— 与字母页功能行的顺序**方向一致**
 *        （DEL 在左、OK 在右），只是这里中间多了个 0。
 *      · 三颗实心宽 **208**、x0=**76**、键心 **110 / 180 / 249**（由排带 208 均分，见上）。
 *    ⚠️ 别再退回「0 独占一行」：那需要 5 行，而字母页只用 4 行 —— 两页行数不一致会让
 *       kb_row_cy 的同一张表失去意义（配对码页的键会整体挤在上半屏）。
 *
 * ⚠️ 数组**长度必须是 KB_COLS(11)**，且键只能写在**起始槽号**上（array[0] / [2] / [4]）：
 *    kb_key_at() 是「按槽号取数组元素」（kb_row_band / kb_build_keys 都按 span 累加列号），
 *    写在 array[1] 之类的位置永远不会被读到。
 * ⚠️ 别在这里加字母/符号键：配对码是 6 位**数字**，键盘上出现字母只会让用户迷惑
 *    （而 kb_ins 也没有额外的字符过滤 —— 这一页的输入合法性**靠键表保证**）。
 * ⚠️ 不设大小写键、不设页面切换键 ⇒ 本页永不触发 kb_rebuild()，SPAN 语义下无额外风险。
 *    （行 3 的 DEL/OK 是"就地动作"，不改变本页键表。） */
static const kb_key_t KB_ROW_PAIR0[KB_COLS] = {
    {2,"1"},{1,""},{2,"2"},{1,""},{2,"3"},{1,""},{1,""},{1,""},{1,""},{1,""},{1,""}
};
static const kb_key_t KB_ROW_PAIR1[KB_COLS] = {
    {2,"4"},{1,""},{2,"5"},{1,""},{2,"6"},{1,""},{1,""},{1,""},{1,""},{1,""},{1,""}
};
static const kb_key_t KB_ROW_PAIR2[KB_COLS] = {
    {2,"7"},{1,""},{2,"8"},{1,""},{2,"9"},{1,""},{1,""},{1,""},{1,""},{1,""},{1,""}
};
/* 行 3：**DEL | 0 | OK**（三颗由排带 208 均分 ⇒ 键宽 69/68/69、x0=76，
 * 键心 x = 110 / 180 / 249）。`0` 居中（键心正好 x=180 = 屏幕中心）。
 * ⚠️ 顺序是 **DEL 在左、OK 在右** —— 与字母页 / 符号页 / 数字页的功能行同向
 *    （DEL 恒在左端、OK 恒在右端）⇒ 用户的手感不用按页重学；调试键 ';'（点 OK）三页通用。 */
static const kb_key_t KB_ROW_PAIR3[KB_COLS] = {
    {2,"DEL"},{1,""},{2,"0"},{1,""},{2,"OK"},{1,""},{1,""},{1,""},{1,""},{1,""},{1,""}
};

/* ── 数字页（第四张键盘，v2.0.104 新增 / v2.0.108 整页重排）────────────────────
 * 🔴🔴 **v2.0.108 用户口径（原话）**：「数字界面删除OK键和空格键，然后布局改为和
 *    配对码的键盘一致」⇒ 本页从「两行 5 颗大键 + 整行空格 + 功能行」**整页换成
 *    配对码那种 3 列 × 4 行数字盘**：
 *      行 0: **1 2 3**    行 1: **4 5 6**    行 2: **7 8 9**    行 3: **DEL | 0 | abc**
 *    · 键集 = 0..9（10 颗）+ `DEL` + `abc` = **12 颗**，正好 4×3 填满（OK / 空格整颗删除）。
 *    · **整页铺满输入框宽度 `KB_FIELD_W = 208`**（x0 = (360−208)/2 = **76**）⇒ 键宽
 *      **69 / 68 / 69**、键心 x = **110 / 180 / 249**（`0` 居中，键心 180 = 屏幕中心）。
 *      实现 = `kb_row_band()` 把本页也纳入"直接返回 `KB_FIELD_W`"那条支路
 *      （与配对码页**同一行代码**）⇒ 两页**逐像素相同**，这是"布局一致"的字面兑现。
 *    · ⚠️ 四行**一律 span 2**（同配对码页）⇒ `kb_row_spans_mixed()` 为假 ⇒ 走**均分**路径：
 *      `avail = 208 − 2·KB_GAP = 206`；`wbase = 68`、`extra = 2` ⇒ 余数**对称摊两端**
 *      ⇒ 69/68/69。**千万别把某一行写成 span 混排**：那会切到"按 span 加权"分支，
 *      宽度立刻变成 51/103/51 之类，与配对码页对不上。
 *    · ⚠️ `abc` **必须在末排第 3 格**：它是本页切回字母页的**唯一**入口（本页已无 OK、
 *      也无 Sym 键）。放在配对码页 `OK` 的同一格（槽 4-5）。
 *    · 圆内校验（R=176）：行 0 上角 (76,102) ⇒ dx=104、dy=78 ⇒ r=130.1 ✓（余 46px）；
 *      末排下角 (283,302) ⇒ dx=103、dy=122 ⇒ r=159.6 ✓（余 16px）——
 *      比 v2.0.107 的 309/26 那版**宽松得多**（那版末排下角 173.2 是整张键盘最坏点）。
 *
 *  🔴 **v2.0.104 ~ v2.0.107 的旧版（已作废，别照抄）**：
 *      行 0（5 颗 span 2）1 2 3 4 5 ／ 行 1（5 颗 span 2）6 7 8 9 0 ／
 *      行 2（1 颗 span 10）整行宽 space ／ 行 3 = DEL | abc(宽123) | OK。
 *    那一版里空格**从符号页搬到了本页**（"符号页 30 个符号一个不丢"的取舍）；
 *    v2.0.108 起空格**搬回符号页末排第 3 格**，本页不再有空格。
 *    ⚠️ 调试键 '/'（点空格）的**前置操作**因此从"先切到数字页"变成"先切到符号页"——
 *       见 launcher_main.c 的同名注释（坐标仍是实时取，不写死）。
 *  ⚠️ 数组写法同字母页：**下标 = 槽号** ⇒ 每颗 span 2 后面跟一个 {1,""} 占位。 */
static const kb_key_t KB_ROW_NUM0[KB_COLS] = {
    {2,"1"},{1,""},{2,"2"},{1,""},{2,"3"},{1,""},{1,""},{1,""},{1,""},{1,""},{1,""}
};
static const kb_key_t KB_ROW_NUM1[KB_COLS] = {
    {2,"4"},{1,""},{2,"5"},{1,""},{2,"6"},{1,""},{1,""},{1,""},{1,""},{1,""},{1,""}
};
static const kb_key_t KB_ROW_NUM2[KB_COLS] = {
    {2,"7"},{1,""},{2,"8"},{1,""},{2,"9"},{1,""},{1,""},{1,""},{1,""},{1,""},{1,""}
};
/* 行 3：**DEL | 0 | abc**（三颗由排带 208 均分 ⇒ 键宽 69/68/69、x0=76，键心 110/180/249）。
 * `0` 居中（键心正好 x=180 = 屏幕中心）—— 与配对码页 `KB_ROW_PAIR3`（DEL|0|OK）
 * **同槽同宽同位**，只有第 3 格的 token 不同：那边是 `OK`（提交 6 位配对码），
 * 这边是 `KB_LET_KEY`（切回字母页，本页唯一出口）。
 * 🔴 三颗**一律 span 2**（与配对码行 3 逐字同构）⇒ 本排 span **不混排** ⇒ 走均分路径。
 *    若把 `abc` 改成 span 4（v2.0.107 符号页那样的"独占 2 格"），本排会变成混排行、
 *    切到"按 span 加权"分支 ⇒ 宽度变成 51/103/51，与配对码页**不再逐像素一致**。
 * ⚠️ span 键的老规矩不变：宽键后面必须补 {1,""} 占位（**数组下标 = 槽号**）。 */
static const kb_key_t KB_ROW_NUM3[KB_COLS] = {
    {2,"DEL"},{1,""},{2,"0"},{1,""},{2,KB_LET_KEY},{1,""},{1,""},{1,""},{1,""},{1,""},{1,""}
};
/* 🔴 **符号页的功能行**（v2.0.108 起**只有符号页**用它 —— 数字页换成了 KB_ROW_NUM3）
 *      KB_ROW_FN_LET = DEL | **123** | **Sym** | OK   （字母页，4 颗 × 61）
 *      本表          = DEL | **abc**（回字母页，**独占 2 格**） | **space**
 *                                                      （符号页，3 颗，61 / 123 / 61）
 *  🔴🔴 v2.0.107（用户原话「数字页面和特殊字符页面：把Aa按键删除，abc按键宽度增加」）：
 *    · `Aa`（KB_SHIFT_KEY）**整颗删除** —— 这两页全是数字 / 符号，切大小写无事可做。
 *    · 让出的那一格**并给 `abc`**（不是三颗重新均分）：span 2 → **4** ⇒ 键宽 61 → **123**，
 *      且正好**居中在屏幕中轴**（键心 x = **180**）。
 *    · 实现代价：这是全固件**唯一一行 span 混排**（2/4/2）⇒ kb_build_keys 多了一条
 *      「按 span 加权」分支（kb_row_widths）；同 span 的行**仍走原来的均分路径**。
 *  🔴🔴 **v2.0.108（用户原话「特殊字符界面，删除ok键把空格键放到这里」）**：
 *    · 第 3 颗 `OK` → **`KB_SPACE_KEY`**（空格从数字页搬回来，沿用 `OK` 那一格）。
 *    · **本排几何一个像素没动**：span 仍 2/4/2 ⇒ 排带仍 **8 槽 247**、x0 仍 **57**、
 *      右沿仍 **303**、键宽仍 **61 / 123 / 61**、键心仍 **87 / 180 / 273**。
 *      ⇒ 用户"把空格键放到这里"是**纯换标签**，不需要重新学手感。
 *    · ⚠️ 代价（已知并接受）：符号页从此**没有 OK** ⇒ 在这一页要提交，得先点 `abc`
 *      回字母页再点 OK（或直接点输入框右侧红字提示那条路）。这是用户明确要求的口径。
 *    · ✅ 这也是"分离功能"的一步：v2.0.107 让这两页**都**丢 `Aa`，
 *      v2.0.108 让符号页丢 `OK`、数字页丢 `OK`+空格 —— 三页的功能键从此**各不相同**，
 *      别再假设"三页功能行同位"（`';'` 调试键的适用面见 launcher_main.c）。
 *  ⚠️ span 键的老规矩不变：宽键后面**必须**补 {1,""} 占位（**数组下标 = 槽号**）。
 *     本表的取槽序列是 index **0 → 2 → 6 → 8 → 9 → 10**；index **1 / 3 / 4 / 5 / 7**
 *     是"被覆盖、永不被读到"的死格（但必须存在，写成隐式 0 会让取槽循环原地打转 + 崩）。
 *  ⚠️ 代价（已知并接受）：符号页 ⇄ 数字页要经字母页中转（2 步）——
 *     在这两页里"回字母页"是高频动作，比"跨页直达"更值这颗**唯一**的切页槽。
 *     （旧名 KB_ROW_SYM_FN / KB_ROW_NUM_FN / **KB_ROW_FN_ABC** 全部作废，别再按旧名找。） */
static const kb_key_t KB_ROW_SYM3[KB_COLS] = {
    {2,"DEL"},{1,""},{4,KB_LET_KEY},{1,""},{1,""},{1,""},{2,KB_SPACE_KEY},
    {1,""},{1,""},{1,""},{1,""}
};

/* ── 符号页（第二页）── 2026-09-28 第五次重排新增 / 2026-10-04 v2.0.104 收成 4 行 ──
 * 🔴 2026-09-28 用户口径（原话）：「键盘中增加特殊字符的按钮切换，如 @ ！. - 空格等」。
 * 内容取向：**先满足 Wi-Fi 密码/SSID 实际会出现的字符** —— 密码里最常见的是 `@ . - _ ! #`
 * 这类，所以它们放**行 0（最先够得着的那一行）**，生僻的括号/竖线放行 2。
 *   行 0（10 键）: @ ! # $ % & * - + =
 *   行 1（10 键）: . , ? ' " : ; / _ ~
 *   行 2（10 键）: ( ) [ ] { } < > ^ |
 *   行 3（ 3 键）: **DEL | abc（独占 2 格、宽 123）| space**（功能行，见 KB_ROW_SYM3）
 * 🔴 v2.0.108（用户原话「特殊字符界面，删除ok键把空格键放到这里」）：本页**在行 3
 *    第 3 格重新拿到空格键**（v2.0.104 曾把它让给数字页），代价是本页**没有 OK 了**。
 *    ⚠️ 空格占的是原来 `OK` 那一格（span 2）⇒ 本排键宽 / 键心**一个像素没动**。
 *    ⚠️ 别再在这里加 `OK`：三颗槽位已满（DEL | abc | space），加回去就要动 span 分配。
 * ⚠️ 本页四张表的长度同样是 KB_COLS(11)，末尾不足部分补 {1,""}。
 * ⚠️ 与字母页的**同位约定**（**v2.0.108 起只剩行 0/1/2**）：行 0/1/2 两页都是 10 键同列
 *    （v2.0.106 起同宽 309 / x0=26，见 kb_row_band）。
 *    🔴 **行 3 已不再"同位"**：本页 = DEL | abc | space（键心 87 / 180 / 273），
 *       字母页 = DEL | 123 | Sym | OK（键心 87 / 149 / 211 / **273**；OK 加主题色描边）。
 *       · 共同点只剩 **DEL 一颗**（键心 87，两页逐像素相同）；
 *       · 符号页**没有 OK** 了（v2.0.108 删掉、那格给了空格），
 *         所以 `';'`（点 OK）在**本页打不中** —— 它是按字母页末项的坐标合成的。
 *       · 本页中间是 1 颗 `abc`（宽 123），字母页是 `123` + `Sym` 两颗（各 61）。 */
static const kb_key_t KB_ROW_SYM0[KB_COLS] = {
    {1,"@"},{1,"!"},{1,"#"},{1,"$"},{1,"%"},{1,"&"},{1,"*"},{1,"-"},{1,"+"},{1,"="},
    {1,""}
};
static const kb_key_t KB_ROW_SYM1[KB_COLS] = {
    {1,"."},{1,","},{1,"?"},{1,"'"},{1,"\""},{1,":"},{1,";"},{1,"/"},{1,"_"},{1,"~"},
    {1,""}
};
static const kb_key_t KB_ROW_SYM2[KB_COLS] = {
    {1,"("},{1,")"},{1,"["},{1,"]"},{1,"{"},{1,"}"},{1,"<"},{1,">"},{1,"^"},{1,"|"},
    {1,""}
};


/* ⚠️ 三张 wifi 键盘页里，**只有两张功能行、数字页的数字键、配对码页的数字键**用了 span>1
 *    （字母页功能行 = 4 颗各占 2 槽；符号页功能行 = 2/4/2；
 *     **数字页（v2.0.108）= 四行各 3 颗、一律 span 2**；配对码页 = 3 颗各占 2 槽）。
 *    🔴 v2.0.107：符号页 / 数字页的功能行变成 **span 2 / 4 / 2**（删 `Aa`、`abc` 独占 2 格）
 *       —— 这是全固件**唯一**的"同一排 span 不一致" ⇒ 那一行的键宽改走"按 span 加权"
 *       （kb_row_widths），**不再是均分**。同 span 的行一律继续走均分。
 *    🔴 但 **v2.0.106 起 span 只是"占槽"、不再等于键宽** —— 键宽由 `kb_row_band()` 按
 *      **排带宽度 ÷ 键数**均分（余数对称摊两端）。字母页三排**同宽 309 却键数 10/9/8**
 *      就是靠这个：span 决定"这一排有多宽"，键宽再摊开。别再按 "span×30" 心算键宽。
 *    🔴 **v2.0.108 起全固件已无「跨列合并」**（数字页那唯一的整行空格 span 10 随本次重排删除）
 *       —— 现在最宽的键是 span 4（符号页的 `abc`）。
 *    不要再引入 span 10 那种整行键：列号语义一变，kb_build_keys / kb_row_band /
 *    s_kb_tap_seq（launcher_main.c）三处都要跟着算。 */

/* ===== 功能键（非输入键）的统一外观 ============================================
 * 🔴 用户 2026-09-28 五条口径，**最终形态 = ③ + ④ + ⑤**：
 *    ①「把 Sym、Aa、DEL 和 OK，按键文字改小一点，底色改为主题色」
 *    ②「按键文字太大，已经超出按键显示范围，优化一下」
 *    ③「按键底色还是恢复原来的颜色，文字改为主题色；Aa 选中后 Aa 按键底色是主题色、文字为黑色」
 *    ④「DEL按键 文字颜色改为红色」                    ← 覆盖 ③ 里 DEL 的**文字色**
 *    ⑤「abc按键 底色改为主题色，文字颜色改为黑色」      ← 覆盖 ③ 里 abc 的**底与字**
 *    ⇒ 常态：底 = 深灰 0x2C2C2E（与普通输入键**同一个底**）、字 = 主题色 #A1E307；
 *      例外三颗：**DEL 字 = 红**（KB_FN_DEL_FG）、**abc 底 = 主题色 + 字 = 黑**（KB_LET_*）、
 *      Aa 选中（大写锁定）= 底主题色 + 字黑（KB_FN_SEL_*）。
 *
 *    · **字号 16px**（`si_yuan_black_icon_16` = LVGL `montserrat_16` 的别名层）
 *      🔴 v2.0.106（用户原话「123，DEL，Aa，Sym和OK字体变大一点」）：**12px → 16px**。
 *      12px 是当年为 **25px 宽**的键烘的（那时 "DEL" 在 14px 下要 27.6px、会两头被裁）；
 *      v2.0.105 起功能行四颗已是 **61px** 宽键 ⇒ 12px 显得又小又空。
 *      16px 实测字宽：DEL 31.5px / ABC 35.4px / Aa 21.5px / Sym 20.4px / OK 18.1px /
 *      **123 ≈ 21px** ⇒ 全部落在**最窄的 61px 键**里（内宽 ~57px）绰绰有余。
 *      🔴 唯一"变窄"的是 `Aa`（v2.0.106 起在**行 2 槽 0**，键宽 37~38 ⇒ 内宽 ~33px）：
 *         16px 的 "Aa" 21.5px ⇒ 仍留余量 ✓（这也是选 16 而非 20 的一个原因）。
 *      ⚠️ 与字母键 / 空格键**同一套字体** ⇒ 全键盘只剩一个字号，不用再烘新字体；
 *        `si_yuan_black_fn_12` 因此退休（声明与源文件都已移除）。
 *      ⚠️ 不能用 transform_zoom 缩 14px 的位图字（LVGL 8.3 走最近邻采样，笔画会糊）；
 *      ⚠️ 也别跑 `gen_fonts.py --sizes 16`（会**连带**生成 cn_font_16 全量 CJK，+~100KB flash）
 *         —— `si_yuan_black_icon_16` 是现成的字符集封闭字体，直接引用即可。
 *
 *    · **三个切页键**：`123`（**字母页功能行第 2 颗** → 数字页；v2.0.106 由行 2 槽 0 回到此处）、
 *      `Sym`（**字母页功能行第 3 颗** → 符号页）、`abc`（**符号页/数字页功能行第 3 颗**
 *      → 回字母页）。切页**槽位不跳**（功能行四颗三页同位），但第 2/3 颗**内容会换**（见上）。
 *      口径 ⑤ 只点名了 abc ⇒ **只有 abc 是"主题色底 + 黑字"**；Sym / 123 仍是
 *      「深灰底 + 主题色字」，于是切页来回时那两格会从深灰变主题绿。若要去掉这个跳色，
 *      把它们也改成同款即可 —— 一句口径的事，代码改动就在下面同一段。
 *    · 空格键**不算功能键**：它是真的输入键（往缓冲区插 ' '），保持 16px 白字。
 *    · 按下态：常态功能键与普通键一样走 0x55555C；主题色底的两颗（abc / Aa 选中）
 *      按下走主题色压暗一档 0x86BE06。
 *    ⚠️ 这里只影响**外观**：token（KB_SHIFT_KEY / KB_SYM_KEY / KB_LET_KEY / KB_NUM_KEY /
 *       "DEL" / "OK"）是 kb_apply 的分派依据，一个字都不能动，
 *       否则这些键会退化成「插入字面量为文本」（例如 `123` 变成插入 '1'）。 */
#define KB_FN_FONT         (&si_yuan_black_icon_16)  /* 功能键字号（**16px**，与字母键同号）
                                                      * 🔴 v2.0.106：12px(`fn_12`) → **16px**。
                                                      *    用户口径「123，DEL，Aa，Sym和OK字体变大一点」。
                                                      *    ⚠️ 12px 是当年为 **25px 宽**的键烘的（"DEL" 在 14px 下
                                                      *       要 27.6px、两头被裁）；现在键面是 **61px**（Aa 在行 2
                                                      *       也有 37px）⇒ 12px 显得又小又空。
                                                      *    ⚠️ 走 `si_yuan_black_icon_16`（= LVGL montserrat_16 的
                                                      *       别名层），与字母键 / 空格键**同一套字体** ⇒ 键盘上
                                                      *       只剩一个字号，不用再烘新字体。`fn_12` 从此无人引用
                                                      *       （留着不编译也行，见 sdgoods_board/CMakeLists.txt）。 */
#define KB_KEY_BG          0x2C2C2E                  /* 键的常态底（普通键与功能键**同一个**） */
#define KB_KEY_BG_PRESSED  0x55555C                  /* 键的按下态底 */
#define KB_FN_FG           CC_COLOR_THEME            /* 功能键文字 = 主题色 #A1E307 */
#define KB_FN_DEL_FG       0xFF453A                  /* DEL 键文字 = **红**（口径 ④）：
                                                      * 与输入框右侧红字提示 KB_COLOR_HINT 同一个红，
                                                      * 让「删除」在两处保持同一套语义色。 */
#define KB_LET_BG          CC_COLOR_THEME            /* abc 键（口径 ⑤）：底 = 主题色 */
#define KB_LET_FG          0x000000                  /*   … 字 = 黑 */
#define KB_LET_PRESSED     0x86BE06                  /*   … 按下 = 主题色压暗一档（同 Aa 选中） */
#define KB_FN_SEL_BG       CC_COLOR_THEME            /* Aa 选中（大写锁定）：底 = 主题色 */
#define KB_FN_SEL_FG       0x000000                  /*   … 字 = 黑 */
#define KB_FN_SEL_PRESSED  0x86BE06                  /*   … 按下 = 主题色压暗一档 */

/* 键表里的 token → 「是不是功能键」。一定要拿 **token** 判（不是屏上画的字面量）：
 * 大小写键屏上画 "Aa"、token 却是 "Shift"，空格键屏上画 "space"、token 是 "Space"。 */
static bool kb_label_is_fn(const char *label)
{
    return strcmp(label, KB_SHIFT_KEY) == 0 || strcmp(label, KB_SYM_KEY) == 0 ||
           strcmp(label, KB_LET_KEY) == 0 || strcmp(label, KB_NUM_KEY) == 0 ||
           strcmp(label, "DEL") == 0 ||
           strcmp(label, "OK") == 0;
}

/* 🔴 2026-10-04 v2.0.101：kb_label_is_fn 的**严格子集** —— 只圈「会改变输入的上下文」的那几颗：
 *    Aa 切大小写 / Sym·abc·**123** 切页 / OK 提交。
 *    为什么必须与 kb_label_is_fn 分开：**DEL 不在内**。DEL 是纯输入键（删一个字符），
 *    误命中它的代价和误命中字母一样小；把它一并惩罚（缩小判定区）只会让用户删不掉字。
 *    用途：kb_hit_index 的"最近键心"兜底搜索里给这几颗加距离惩罚（KB_FN_MODE_PEN）——
 *    抬手抖到它们的边缘时不再被误命中，而按它们自己的键心照旧稳赢。
 *    ⚠️ v2.0.104 起 `123` 也在这份名单里（它是切页键，误命中会把整张键盘换掉）。 */
static bool kb_label_is_mode_fn(const char *label)
{
    return strcmp(label, KB_SHIFT_KEY) == 0 || strcmp(label, KB_SYM_KEY) == 0 ||
           strcmp(label, KB_LET_KEY) == 0 || strcmp(label, KB_NUM_KEY) == 0 ||
           strcmp(label, "OK") == 0;
}

/* 🔴 键盘页的运行时状态必须定义在 kb_row_ptr() **之前**：它读 s_kb_shift 决定返回
 *    小写还是大写键表，而 kb_row_ptr 又必须早于其它建键代码。
 *    放在后面会报 's_kb_shift' undeclared (first use in this function) +
 *    control reaches end of non-void function（GCC 认为可能走不到 return）。 */
static lv_obj_t *s_kb = NULL;            /* 键盘页 */
static lv_obj_t *s_kb_field = NULL;      /* 输入框文字（cursor 已拼进去） */
static lv_obj_t *s_kb_status = NULL;     /* 末排下方的状态行：**默认 HIDDEN**，只在 kb_status_set 有消息时出现（v2.0.102） */
/* 🔴 2026-09-27 用户口径（第 6 次真机反馈）：「底部选中信息删除，默认显示灰色文案
 *    Slide to select，连接信息就替换这句话」。原来这里有第二行 `s_kb_echo`
 *    （主题色、显示「键名 @ 上报坐标」的按键回显），**已整体删除** ——
 *    它的排障价值改由串口日志承担（`kb slide: (x,y) -> key#N rR cC 'X'` 每次点按/滑选都打）。
 *    ⚠️ 别再把它加回来当「屏幕上看得见的证据」：底部两行在 360² 圆屏上是重复信息，
 *    而且回显行会误导用户以为那是输入内容。 */
/* 左右死带兜底层（键之下、s_kb 的子对象）。🔴 声明必须放在 s_kb 旁边：
 *    kb_back() 等三处销毁 s_kb 时要把它一并置空（子对象随父销毁，只剩野指针），
 *    而 kb_back() 在文件里比建垫代码更早。 */
static lv_obj_t *s_kb_pad[2] = { NULL, NULL };
/* 🔴 2026-09-27 第 8 次真机反馈（用户）：「在键盘上滑到 DEL、Aa、OK 这三个键时，
 *    要在输入框右边显示红色的 DEL、Aa、OK 按键，划过显示，滑走消失」。
 *    （2026-09-28 又追加一轮：这几个字的字号要放大 —— 见 KB_HINT_FONT 那组宏。）
 *
 * 为什么放在**输入框右边**而不是别处：手指压在键区上时键本身被挡死，只有键盘上方
 * 那一片是空的（输入框在 x 76..284，两页都是 y 64..100），右侧 x≥288 到圆边（该高度
 * 半弦长 ≈144 ⇒ 右边界 x≈324）正好空着一条 ~36px 宽的竖带。
 * ⚠️ 净宽只有 ~36.5px（16px 字号 + 8px 间距），**不是所有文案都塞得下**：
 *    六段文案里只有 "space"（墨迹 43.6px）超宽 ⇒ 它回落 14px，详见 KB_HINT_FONT 那组宏。
 * ⚠️ 内容是**提示**不是输入：只反映「此刻手指压着哪个功能键」，因此不进 s_kb_buf、
 *    不参与 kb_field_text 的预览（那三个键一个改模式、一个删字符、一个提交，
 *    都不是「往光标处插一个字符」）。
 * ⚠️ 显隐由 kb_refresh() 统一执行（读 s_kb_hint_txt），别在别处直接动它的 HIDDEN 标志。 */
static lv_obj_t *s_kb_hint = NULL;       /* 输入框右侧的红字提示（DEL / Aa / OK） */
static const char *s_kb_hint_txt = NULL; /* 非 NULL = 显示这段文字；NULL = 隐藏 */
static const char *s_kb_hint_logged = (const char *)1;  /* 上一次打日志的值；初值 ≠ NULL
                                          * 且 ≠ 任何真实取值 ⇒ 首帧一定打一次，
                                          * 让「开局没有红字」也有对应的串口证据。 */
static char      s_kb_status_txt[48];
static char      s_kb_buf[KB_BUF_MAX];
static char      s_kb_shown[SDGOODS_WIFI_NAME_MAX + 1];  /* 密码模式下只用于标题显示 */
static int       s_kb_len = 0;
static int       s_kb_cur = 0;
static bool      s_kb_shift = false;
/* 🔴🔴 2026-10-04 v2.0.104：**wifi 三页键盘的"子页"状态**。
 *    v2.0.103 及以前这里是一个布尔 `s_kb_sym`（false = 字母页 / true = 符号页）；
 *    本轮新增数字页 ⇒ 布尔不够用（三态），改成一个枚举。**唯一真相源**仍是它一个变量。
 *    ⚠️ 必须与 s_kb_shift 一样声明在 kb_row_ptr() **之前**：那个函数按它选整张键表。
 *    ⚠️ 生命周期：open_kb_page() 每次进键盘都复位成 **KB_SUB_LET**（永远从字母页开始）；
 *       kb_rebuild() 之后它保持不变（切页/切大小写都不重置）。
 *    ⚠️ 它**只对 wifi 两页（SSID / PW）有意义**：配对码页（KB_PAGE_PAIR）在 kb_row_ptr
 *       里优先级最高、直接返回自己的三张表，根本不看这个值。
 *    ⚠️ 三态与"键表分派"一一对应（见 kb_row_ptr）：LET = 大小写两张字母表、
 *       SYM = 符号页三张、NUM = 数字页两张 + 整行空格。 */
typedef enum {
    KB_SUB_LET = 0,     /* 字母页：qwerty / asdf / zxcv / 功能行 */
    KB_SUB_SYM,         /* 符号页：@!#… / .,?… / ()[]… / 功能行 */
    KB_SUB_NUM,         /* 数字页：1-5 / 6-0 / 整行空格 / 功能行（v2.0.104 新增） */
} kb_sub_t;
static kb_sub_t  s_kb_sub = KB_SUB_LET;
static bool      s_kb_pw = false;        /* false = 填网络名；true = 填密码 */

/* 🔴 v2.0.103：这里原有提示卡的两个全局 —— `s_kb_tip`（卡对象句柄）与
 *    `s_kb_tip_ctx[2]`（遮罩 / OK 各占一个 ctx 槽）。随「前置提示卡」一起删除。
 *    删除清单与原因见文件末尾那一节墓碑注释。 */

/* 🔴 2026-09-29 新增：当前键盘是**哪一页**。共享键盘现在服务三个消费者：
 *   KB_PAGE_SSID —— 网络页：填 Wi-Fi 名称          （open_kb(false, 预填, NULL)）
 *   KB_PAGE_PW   —— 网络页：填 Wi-Fi 密码          （open_kb(true, ssid, 预填密码)）
 *   KB_PAGE_PAIR —— 设备页：填 6 位配对码          （open_kb_pair()）
 *   三者在**键表**（kb_row_ptr）、**提交动作**（kb_ok）、**顶部标题**、**底部状态行的几何**
 *   （open_kb_page 里）、**输入位数上限**（kb_ins）五处各不相同，全按这一个状态分派 ——
 *   不要另立 flag，否则「谁是当前页」会出现两个真相源。
 *   （🔴 v2.0.102 删掉了"默认底部文案"那一项：kb_default_status() 已随用户口径移除。）
 * ⚠️ 必须和 s_kb_shift / s_kb_sub 一样定义在 kb_row_ptr() **之前**：那个函数按它选整张键表。
 * ⚠️ 生命周期：open_kb_page() 每次进键盘都按入参重设（**没有跨次记忆**）；
 *    kb_rebuild()（只有 SSID/PW 页会调到）之后保持不变。
 * ⚠️ 关键盘（kb_back）**刻意不复位**它：kb_is_pair_page() 还要回答「刚才那页是不是配对码」，
 *    而它内部以 `s_kb != NULL` 为前提 ⇒ 键盘关了自然返回 false，不会误判。
 * ⚠️ s_kb_pw 仍然保留（kb_ok / open_kb_page 里读它区分 SSID ⇄ 密码两页）；
 *    它与本枚举是**派生关系**（KB_PAGE_PW ⇔ s_kb_pw == true），改一处必须同步另一处。 */
typedef enum {
    KB_PAGE_SSID = 0,
    KB_PAGE_PW,
    KB_PAGE_PAIR,
} kb_page_t;
static kb_page_t s_kb_page = KB_PAGE_SSID;

/* 空排：全空标签 ⇒ kb_build_keys 直接不建对象。现在只给 kb_row_ptr 的越界分支兜底
 * （四行都已有实表；保留它是为了「行号算错」时不崩、并让 kb_row_band 返回 0）。 */
/* ⚠️ 必须**写满 KB_COLS(11) 项**：少写的那几项会被编译器补成 {0, NULL}
 *    ⇒ span=0（取槽循环原地打转）+ label=NULL（kk.label[0] 直接空指针崩）。 */
static const kb_key_t KB_ROW_EMPTY[KB_COLS] = {
    {1,""},{1,""},{1,""},{1,""},{1,""},{1,""},{1,""},{1,""},{1,""},{1,""},{1,""}
};

static const kb_key_t *kb_row_ptr(int row, bool shift)
{
    /* 🔴 键表与行一一对应（模式键时代早已过去，没有"数字/字母共用一行"那套）：
     *    wifi 页（SSID / PW）按 **s_kb_sub** 三态分派：字母 / 符号 / 数字；
     *    配对码页（KB_PAGE_PAIR）优先级最高，永远用自己那三张 + 末行。
     *    字母页里只有**行 0/1/2** 分大小写（各配一张大写表）；**功能行与大小写无关**
     *    ⇒ 字母页的行 3 只有一张表（KB_ROW_FN_LET）。
     * ⚠️ 行 0/1/2 的大写表必须与小写表**列位一一对应** —— 切大小写会整页重建，
     *    位置错开就会「按 k 变成按 j」（见 KB_ROW_ASU / KB_ROW_ZXU 的注释）。 */
    /* 🔴 2026-09-29：**配对码页优先级最高** —— 它是另一整张键盘（只有数字 + DEL/0/OK），
     *    既不看 shift 也不看 s_kb_sub。⚠️ 必须放在 s_kb_sub 判断**之前**，否则
     *    （理论上）子页状态残留时会给配对码页返回字母表。 */
    if (s_kb_page == KB_PAGE_PAIR) {
        switch (row) {
        case 0: return KB_ROW_PAIR0;    /* 1 2 3 */
        case 1: return KB_ROW_PAIR1;    /* 4 5 6 */
        case 2: return KB_ROW_PAIR2;    /* 7 8 9 */
        case 3: return KB_ROW_PAIR3;    /* v2.0.104：DEL | 0 | OK（原来 0 与 DEL/OK 各占一行） */
        default: return KB_ROW_EMPTY;
        }
    }
    /* 🔴 2026-09-28 新增符号页 / 2026-10-04 v2.0.104 新增数字页 —— 两者都是**另一张完整的
     *    键盘**，不看 shift。⚠️ 放在最后那个 switch 之前而不是塞进每个 case：
     *    这两页各只有一套表（没有大小写之分）。 */
    if (s_kb_sub == KB_SUB_SYM) {
        switch (row) {
        case 0: return KB_ROW_SYM0;     /* @ ! # $ % & * - + = */
        case 1: return KB_ROW_SYM1;     /* . , ? ' " : ; / _ ~ */
        case 2: return KB_ROW_SYM2;     /* ( ) [ ] { } < > ^ | */
        case 3: return KB_ROW_SYM3;      /* ★ v2.0.108：DEL | abc(宽123) | space */
        default: return KB_ROW_EMPTY;
        }
    }
    if (s_kb_sub == KB_SUB_NUM) {
        switch (row) {
        case 0: return KB_ROW_NUM0;     /* ★ v2.0.108：1 2 3 */
        case 1: return KB_ROW_NUM1;     /* 4 5 6 */
        case 2: return KB_ROW_NUM2;     /* 7 8 9 */
        case 3: return KB_ROW_NUM3;     /* DEL | 0 | abc（与配对码行 3 同槽同宽同位） */
        default: return KB_ROW_EMPTY;
        }
    }
    /* 字母页（KB_SUB_LET 以及任何越界的 s_kb_sub 值都落到这里） */
    switch (row) {
    case 0: return shift ? KB_ROW_QWU : KB_ROW_QW;
    case 1: return shift ? KB_ROW_ASU : KB_ROW_AS;
    case 2: return shift ? KB_ROW_ZXU : KB_ROW_ZX;
    case 3: return KB_ROW_FN_LET;   /* 🔴 功能行：与大小写无关 ⇒ 不配大写表 */
    default: return KB_ROW_EMPTY;
    }
}

/* 各行的键心 y —— **唯一定义处**。
 * 🔴🔴 2026-10-04 v2.0.104（删掉数字行、回到 4 行）：**126 / 177 / 228 / 279**，
 *    键体依次 **102..149 / 153..200 / 204..251 / 255..302**，
 *    纵向节距 **51**（= KB_H 48 + KB_VGAP 3），缝 3/3/3 均匀。
 *    （上一版五行化 120/160/200/240/280、节距 40、键高 37 —— 随"删数字行"一起作废。）
 *    ⚠️ 行 2 的 228 与旧版行 2 的 200/226 **都不是**同一个数，别按旧印象找行。
 * 🔴 纵向带子**上沿没变（102）**、**下沿从 298 放到 302**：
 *    上沿仍被**输入框**钉死（框底 99 ⇒ 留 2px，框本轮加高到 40 并上移到 y60）；
 *    下沿被**显示圆**钉死（末排下角 r=173.2，算式见 KB_VGAP 那段）。
 * 🔴 **只有节距那一项真的减误触** —— 判定分界线在"两键心中垂线"上（见 kb_hit_index），
 *    键体画大只改善"看得准"。本轮纵向节距 40 → **51（+27.5%）**、横向节距 31 不变
 *    ⇒ 纵向的误触容忍度是**净改善**（用户报的"两个方向都有"里，纵向此前是弱项）。
 * 历史（三次真机事故的结论，别再走回头路）：
 *   · 「DEL 要往按钮**上方**才点中」⇒ 当年的解释是"键体下沿不能超过 y≈269"。
 *     🔴 2026-10-04 查明**那是兜底垫自己的下沿**（当时 KB_PAD_BOT=266），不是面板边界；
 *     垫子现已铺到屏底 ⇒ 这条纵向限制**解除**（现在的下沿只受显示圆约束）。
 *   · 「zxc 那一行容易误触到 del 那一行」⇒ 缝不能窄：命中区不覆盖缝，缝归垫子按
 *     「最近键心」判、分界线落在缝中点。现在纵向 **3px**、横向 1px
 *     （横向 1px 由 KB_CLICK_PAD=0 配套；纵向 5 → 3 是五行化那轮定的，v2.0.104 保持 3）。
 *   · 「靠屏幕的字母按不动」⇒ 行 0 最外键心 (41,126)/(320,126) 到圆心 r≈**156**，
 *     显示圆 R=180 余量 **≈24px** ⇒「面板够不着」早已不成立。
 * ⚠️ 改这张表必须同时改 KB_PAD_TOP / KB_BAND_BOT，以及 launcher_main.c 里
 *    s_kb_tap_seq 与 'f'/'a'/'h'/'T'/'K'/'/' 这些**写死坐标**的调试键。
 * ⚠️ 纵向节距必须 > KB_H + 2*KB_CLICK_PAD（现 = 48 + 0 = 48；节距 51 满足，余 3px），
 *    否则相邻行命中区重叠、误触复现。
 * ⚠️ **横向节距**同样在「必须同步」清单里（现 KB_GAP 1 ⇒ 节距 **31**）：
 *    它一改，kb_row_x0() 与每颗键的键心 x 全变 ⇒ s_kb_tap_seq 必须按新节距重算。
 *    🔴 **v2.0.108 的键心 x**（本轮变的是**数字页整页**与**符号页换标签** ⇒
 *       按此表核对 launcher_main.c 的 s_kb_tap_seq）：
 *      字母页 行 0 band 309 / x0=26 / 10 键 ×30   （**41 72 103 134 165 196 227 258 289 320**）
 *             行 1 band 309 / x0=26 /  9 键 ×33~34（**43 78 112 146 180 214 248 283 318**）
 *             行 2 band 309 / x0=26 /  8 键 ×37~38（**45 84 123 161 199 238 277 316**；
 *                                   第 1 颗槽 0 = `Aa`，其后 z x c v b n m）
 *             行 3 band 247 / x0=57 / 4 颗 **61/61/61/61**（**87 149 211 273** = DEL/123/Sym/OK；
 *                                   OK 加主题色描边，尺寸不变）
 *      符号页 行 0/1/2 与字母页同（三排全 309 / x0=26）；行 3 = **DEL | abc | space**
 *             （3 颗 61/123/61）⇒ 键心 **87 / 180 / 273**
 *      数字页 行 0/1/2/3 全 = **3 颗 × 68~69 / band 208 / x0=76**（键心 **110 / 180 / 249**）
 *             内容 = 1 2 3 / 4 5 6 / 7 8 9 / DEL 0 abc（v2.0.108 整页重排）
 *      配对码 行 0/1/2/3 同上几何（宽 208 / x0=76 / 键心 110 / 180 / 249）；
 *             行 3 = DEL|0|**OK**（与数字页只差第 3 格的 token） */
static int kb_row_cy(int row)
{
    if (row < 0 || row >= KB_ROWS) {
        return 0;                       /* 越界兜底：不加会越界读这张表 */
    }
    /* 🔴🔴 相对算式：改 KB_H / KB_VGAP / KB_TOP_Y 时**不需要**手改这张表。
     *    第 0 行行心 = 键体上沿(KB_TOP_Y) + KB_H/2（偶数键高取整 ⇒ 102+24=126）。
     *    ⚠️ 这里**只能**用 KB_TOP_Y，不能写 KB_PAD_TOP（后者定义在本函数之后，
     *       编译期看不到 —— v2.0.104 就是这么踩的）。 */
    return KB_TOP_Y + KB_H / 2 + row * (KB_H + KB_VGAP);
}

typedef struct { int row; int col; lv_obj_t *obj; } kb_meta_t;
static kb_meta_t         s_kb_meta[KB_ROWS * KB_COLS];
static int               s_kb_n = 0;     /* kb_build_keys 实际建出的键数（命中判定用） */
/* ⚠️ 这里**没有** sdgoods_tap_ctx_t 数组：键盘不走 sdgoods_tap_bind（它是「点按」
 *    语义，滑动 >24px 就丢弃），而是 kb_bind_slide() 自己绑三事件 —— 见「滑选」。 */

/* 取某行某列的键。🔴 本轮起四行**全部**由键表定义（模式键与跨列功能键都没了），
 *    所以这里退化成一行转发 —— 但**保留这个函数**：kb_row_band / kb_build_keys /
 *    kb_apply_kb_tap / kb_preview_from 都靠它取值，直接写 kb_row_ptr 会漏掉
 *    「span 累加」的列语义（列号是**按 span 走**的，不是下标）。 */
static kb_key_t kb_key_at(int row, int col)
{
    return kb_row_ptr(row, s_kb_shift)[col];
}

/* 行的**槽数** = 最后一颗有标签键的右边界。⚠️ 槽 ≠ 键数：
 *   槽是**横向网格单位**（span 1 = 30px 键 + 1px 缝 ⇒ 节距 31），
 *   于是「4 颗 span 2」= 8 槽、「5 颗 span 2」= 10 槽、「9 颗 span 1」= 9 槽。
 *   ⚠️ v2.0.108：全固件最宽只到 **span 4**（符号页的 `abc`）—— 原来那颗 span 10 的
 *      "整行宽空格"随数字页重排已删除。
 *   ⚠️ 必须调 kb_key_at()（不是 kb_row_ptr 直接下标）：列号是**按 span 累加**的语义。
 *   🔴 两个循环条件缺一不可：span>1 时槽号会「跳」，只看 i 会在列走完 KB_COLS 后继续
 *      取值 ⇒ 越界读（符号页的 `abc` 一跳 **4 格**，col 立刻到 4）。
 *   ⚠️ 这个函数必须**排在 kb_key_at 之后**：它是 static，放前面调用会 implicit declaration。 */
static int kb_row_cols(int row)
{
    int cols = 0;
    int col = 0;
    for (int i = 0; i < KB_COLS && col < KB_COLS; i++) {
        const kb_key_t kk = kb_key_at(row, col);
        col += kk.span;
        if (kk.label[0] == '\0') {
            continue;          /* 空槽不建对象、也不参与宽度 */
        }
        cols = col;            /* 记住最后一颗实心键的右边界 */
    }
    return cols;
}

/* 行的**实际键数**（只有有标签的槽才建对象）。kb_build_keys 用它均分排带宽度。
 * ⚠️ 与 kb_row_cols 的区别正是 v2.0.106 的看点：功能行 **8 槽但只有 4 颗键**。 */
static int kb_row_nkeys(int row)
{
    int n = 0;
    int col = 0;
    for (int i = 0; i < KB_COLS && col < KB_COLS; i++) {
        const kb_key_t kk = kb_key_at(row, col);
        col += kk.span;
        if (kk.label[0] != '\0') {
            n++;
        }
    }
    return n;
}

/* 这里曾经是 kb_row_width()（= 槽数*30 + (槽数−1)*1：字母页 309 / 278 / 247，配对码 185）。
 * 🔴🔴 2026-10-05 v2.0.106 拆成「槽数」+「排带宽度」两个概念，因为**两者不再相等**：
 *    用户口径两连 ——
 *      「第三排，第二排的宽度要和第一排宽度一致」⇒ 字母页三排**同宽 309**、x0 全变 **26**；
 *      「配对码键盘的宽度要和输入框的宽度一致」  ⇒ 配对码页**整页 208**、x0 = **76**。
 *    旧的「槽数×节距」算不出这两件事：9 槽永远 278，而 309 要 9 颗键均分 34.44px。
 *
 * 每排的**排带宽度** = 居中基准（x0 = 180 − band/2）+ 这一排要铺满的目标宽度。
 *   规则（kb_row_band）：
 *     · 配对码页（KB_PAGE_PAIR）        → **KB_FIELD_W(208)**：四行都与输入框左右齐平。
 *     · **数字页（子态 `s_kb_sub == KB_SUB_NUM`，v2.0.108 起）** → 同上，**KB_FIELD_W(208)**：
 *         用户口径「布局改为和配对码的键盘一致」。⚠️ 从此这两页共用同一条支路，
 *         "配对码页"这个名字已不足以概括它 —— 它其实是"**窄盘页**"（4×3、与输入框齐平）。
 *     · 行 0..2（字母 / 符号页）       → **本页这三排里最宽的那条**（槽数最多者）。
 *         字母页 = 行 0 的 10 槽 ⇒ **309**；符号页本来就是 10 槽 ⇒ 309 不变。
 *     · 行 3（功能行）                  → **自己一条带**（8 槽 ⇒ **247**、x0=**57**）。
 *         🔴 唯一例外，且**必须**例外：末排贴在屏底、圆弦在那儿最窄，宽到 309 就得把键高
 *            压回 40（算式见 KB_VGAP 那段）—— 用户要的"键高"当场落空。
 *   ⚠️ 三排**键数不同**（10/9/8）却要**同宽** ⇒ **键宽必然不同**。这是"排宽一致"的算术
 *      必然，不是妥协：9 颗键凑 309 只能均分 34.44px ⇒ 用 kb_extra_at 把余数摊到两端。
 *   ⚠️ 「末格 label="" 不建对象、不参与居中」这条依然生效 —— 配对码行 3 就是靠它把
 *      单颗 `0` 摆到正中间的（不是靠手写 x）。
 *   ✅ 实测值（v2.0.106，可由 verify 脚本从键对象回读复核）：
 *       字母页 行 0  10 键 × 30      ⇒ 309、x0=26、键心 41/72/103/…/320
 *              行 1   9 键 × 33~34   ⇒ 309、x0=26、键心 43/78/112/146/180/214/248/283/318
 *              行 2   8 键 × 37~38   ⇒ 309、x0=26、键心 45/84/123/161/199/238/277/316
 *              行 3   4 颗 **61/61/61/61** ⇒ 247、x0=57、键心 87/149/211/273
 *                     （🔴 v2.0.108 中途给 OK 加宽到 312 的那版**已回退**；OK 现在靠
 *                       `KB_OK_BORDER_*` 主题色描边标识，**尺寸一字未动** ⇒
 *                       "排带 = 最后一颗右沿 + 1"这条关系重新成立。）
 *       符号页 行 0/1/2 各 10 键 × 30 ⇒ 309、x0=26
 *              行 3   3 颗 61/123/61 ⇒ 247、x0=57、键心 **87 / 180 / 273**
 *                     🔴 v2.0.107：删 `Aa`、`abc` 独占 2 格 ⇒ **全固件唯一 span 混排行**，
 *                        键宽改走「按 span 加权」（kb_row_widths）；排带与 x0 **一点没变**。
 *                     🔴 v2.0.108：第 3 颗由 `OK` 换 `KB_SPACE_KEY` ⇒ **换标签不换几何**
 *                        （span 仍 2/4/2 ⇒ 上面每一个数字都不变）。
 *       **数字页（v2.0.108 起）四行各 3 颗 × 68~69 ⇒ 208、x0=76、键心 110/180/249**
 *                     ⇒ 与配对码页**逐像素相同**（这是用户"布局一致"的字面兑现）。
 *       配对码 四行各 3 颗 × 68~69    ⇒ **208**、x0=**76**、键心 110/180/249 */
static int kb_row_band(int row)
{
    if (s_kb_page == KB_PAGE_PAIR || s_kb_sub == KB_SUB_NUM) {
        /* ★ v2.0.108：数字页也走这条 —— 用户原话「数字界面删除OK键和空格键，然后布局改为
         *   和配对码的键盘一致」⇒ 本页四行**全部**铺满输入框宽度 208（x0 = 76）、
         *   按键数(3) 均分 ⇒ 键宽 **69/68/69**、键心 **110/180/249**，与配对码页**逐像素相同**。
         *   ⚠️ 数字页是**子态**（`s_kb_sub == KB_SUB_NUM`）而不是独立页 —— 枚举 `kb_page_t`
         *      只有 SSID / PW / PAIR 三个值，别再臆造 KB_PAGE_DIGITS。
         *   ⚠️ 必须排在 `row == KB_ROWS-1` 那条之前：末排也要 208（配对码页同理）。 */
        return KB_FIELD_W;                              /* 208：与输入框同宽（x0 = 76） */
    }
    if (row == KB_ROWS - 1) {
        return kb_row_cols(row) * KB_PITCH - KB_GAP;    /* 功能行自带一条带（247） */
    }
    int cols = 0;
    for (int r = 0; r < KB_ROWS - 1; r++) {
        const int c = kb_row_cols(r);
        if (c > cols) {
            cols = c;
        }
    }
    return cols * KB_PITCH - KB_GAP;                    /* 309 */
}

/* 把"铺满排带"剩下的余数（0..n−1 个 +1px）**对称**摊到两端：
 *   前半 extra/2 颗、后半 extra−extra/2 颗各 +1px。
 * 为什么对称而不是"前 extra 颗都 +1"：后者让整排重心偏一头 —— 虽然只差 1px，
 * 但"最后两颗比别的宽 1px"比"两头宽"更没道理。
 * 实测（v2.0.106）：行 1（9 键，余 4）⇒ 34/34/33/33/33/33/33/34/34
 *                  行 2（8 键，余 6）⇒ 38/38/38/37/37/38/38/38 */
static int kb_extra_at(int n, int extra, int ord)
{
    if (extra <= 0 || n <= 0) {
        return 0;
    }
    const int h = extra / 2;
    if (ord < h) {
        return 1;
    }
    if (ord >= n - (extra - h)) {
        return 1;
    }
    return 0;
}

/* 每行的左缘 —— 整行**自身居中**，不再共用一个 KB_X0。见 kb_row_band 的说明。 */
static int kb_row_x0(int row)
{
    return 180 - kb_row_band(row) / 2;
}

/* ---- 网络页：扫描 / 列表 / 连接 ----------------------------------------- */

static void wifi_ctx_reset(void)
{
    memset(s_wifi_ctx, 0, sizeof(s_wifi_ctx));
    memset(s_wifi_row_ud, 0, sizeof(s_wifi_row_ud));
}

/* 刷新「已存密码」清单（见 s_saved_ssid 的说明）。**只读盘、只改内存**，LVGL 线程调。
 * 「一条都没有」是常态（从没连过任何网络），不是错误。 */
static void wifi_saved_ssids_refresh(void)
{
    s_saved_n = sdgoods_appdata_wifi_net_list(s_saved_ssid, SDGOODS_WIFI_NET_MAX);
    ESP_LOGI(TAG, "wifi page: %d ssid(s) with a saved password", s_saved_n);
}

/* 这个 ssid 在密码库里吗？**纯内存查**（行渲染时每行都会问一次，绝不能读盘）。 */
static bool wifi_ssid_is_saved(const char *ssid)
{
    if (!ssid || !*ssid) {
        return false;
    }
    for (int i = 0; i < s_saved_n; i++) {
        if (strcmp(s_saved_ssid[i], ssid) == 0) {
            return true;
        }
    }
    return false;
}

/* ⚠️ 这组声明必须在 wifi_make_row() **之前**：那一行要绑 tap_wifi_row，而回调本体
 *    在文件更后面（约 1700 行）。5 个 tap 回调本体都只是「记动作 + 投递」
 *    （见上面 wifi_tap_deferred 那段的说明），真正干活的在 *_impl；
 *    open_wifi() 里「进页即扫」那处例外，**直调 impl**。 */
static void tap_wifi_row(void *ud);
static void tap_wifi_row_impl(int idx);
static void tap_wifi_scan_btn_impl(void);      /* 只剩「进页即扫」与重连任务两条调用路径 */
static void tap_wifi_sw_impl(void);            /* 底部 Wi-Fi 开关：翻转 + 落盘 + 断/扫 */
static void tap_wifi_dlg_disc_impl(void);      /* 弹窗里的 Disconnect */

/* 一行网络：圆角条 + SSID（居中、连上的染主题色）+ 右侧加密锁。
 * 行几何（**列表内容坐标**）：x 50..310、h 56，第 idx 行顶边 y = idx * 62。 */
static void wifi_make_row(lv_obj_t *parent, int idx)
{
    /* 行坐标是**列表内容坐标系**（不是屏幕坐标）：第 idx 行的顶边 y = idx*WIFI_ROW_PITCH。
     * ⚠️ 下面所有子对象也都用行内相对 y —— 旧实现直接拿屏幕 `cy` 当下子的 y，
     *    结果信号格（cy+15-h）与加密锁（cy+6）整体落到了**下一行**的位置上，
     *    一眼看过去每个 ssid 右下角都顶着别人的图标。2026-09-27 一并修掉。 */
    const int ry = idx * WIFI_ROW_PITCH;
    const sdgoods_wifi_ap_t *ap = &s_aps[idx];

    /* 当前连上的那个 ssid ⇒ 文字染主题色（用户 2026-09-27 口径）。
     * sdgoods_wifi_conn_ssid() 在 STA 没拿到 IP 时返回空串，天然不会误命中。 */
    const char *cur = sdgoods_wifi_conn_ssid();
    const bool  is_cur = (cur && *cur && strcmp(cur, ap->ssid) == 0);
    const lv_color_t fg = is_cur ? lv_color_hex(CC_COLOR_THEME) : lv_color_white();
    if (is_cur) {
        ESP_LOGI(TAG, "wifi row '%s' is the live connection => theme color", ap->ssid);
    }

    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_scrollbar_mode(row, LV_SCROLLBAR_MODE_OFF);   /* 隐藏底部/右侧滑动把手 */
    lv_obj_set_size(row, 260, WIFI_ROW_H);
    lv_obj_set_pos(row, 50, ry);
    lv_obj_set_style_radius(row, 8, 0);
    /* 🔴 2026-09-27 真机量化抓到的坑：LVGL 默认主题给所有裸 lv_obj 挂 **card 样式**
     *    （lv_theme_default.c:750 → pad_all = PAD_DEF，360 屏上 ≈ 15px）。行内子对象的
     *    set_pos / align 都从「内容区原点」起算 ⇒ SSID 整体右移 15px（中心 158.5≠143）、
     *    信号格与加密锁被推出 30px 高的行外直接裁没。**pad 必须清零**，本行所有
     *    手算坐标才成立。 */
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x1F1F22), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_shadow_width(row, 0, 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x33333A), LV_STATE_PRESSED);
    /* 有效命中 56（视觉 50 + 每边 3）：与开关的 `SW_HIT_PAD` 同一套做法。
     * ⚠️ 外扩量**不能**超过行间留白的一半（3），否则相邻两行的命中区重叠，
     *    重叠区恒归"后建的那一行" ⇒ 上一行会出现"点中间偏下没反应"（见宏头）。 */
    lv_obj_set_ext_click_area(row, WIFI_ROW_HIT_PAD);

    /* ⚠️ 手工截断而不是靠 LVGL 的 LONG_DOT：'…' 未必在这套子集字体里，缺字会显示成方框。
     *   14px ASCII 约 7.5px/字，maxc 取 24 ≈ 180px：居中后占 x 90..270，
     *   既放得下，也不会顶到行尾（右侧还留着加密锁的位置）。超长的用 ".." 提示被截断。 */
    char txt[36];
    const size_t maxc = 24;
    size_t len = strlen(ap->ssid);
    if (len > maxc) {
        memcpy(txt, ap->ssid, maxc - 2);
        txt[maxc - 2] = '.';
        txt[maxc - 1] = '.';
        txt[maxc] = '\0';
    } else {
        memcpy(txt, ap->ssid, len);
        txt[len] = '\0';
    }
    /* 🔴 左右居中（用户 2026-09-27 口径「ssid 屏幕左右居中显示」）—— 但**不能用**
     *    LVGL 的文本对齐：① `lv_label_set_align()` 在 8.3 已删，只剩
     *    `lv_obj_set_style_text_align()`；② 后者实测**不按预期居中**（真机量化：文字中心
     *    落在 155.5，不是 180）。⇒ 改成**自己算**：先设字体/文本，量出文本宽度，再算 x 偏移。
     *    居中目标 = **整屏中心 x=180**，不是行可用区中心：
     *      信号格删掉后行内已无右侧占位，行本身 lv_obj_set_pos(row, 50, …)、宽 260
     *      ⇒ 行几何中心 = 50 + 260/2 = 180，与屏幕中心重合，直接用屏幕中心即可。
     *    x 偏移相对父(row)左缘 ⇒ x = 180 - 50 - tw/2 = 130 - tw/2。
     *    边界：tw 满 180（maxc=24）时文字占 x 90..270，仍在圆屏安全区内。
     *    ⚠️ 早先的版本按「信号格左缘 236」当作右边界、把中心定在 143，那是因为当时
     *        右边被信号格占着；信号格删掉后必须回到 180，否则看着就是偏左。 */
    lv_obj_t *l = lv_label_create(row);
    lv_obj_set_style_text_font(l, &si_yuan_black_icon_14, 0);
    lv_obj_set_style_text_color(l, fg, 0);        /* 连上的行 = 主题色 */
    lv_label_set_text(l, txt);
    /* 🔴 8.3 里 lv_label_get_text_width() 不存在 ⇒ 用纯函数 lv_txt_get_width() 量。
     *    签名（lv_txt.h:112）是 5 参： (txt, length, font, letter_space, flag)，
     *    没有 force_calc 这回事 —— 多传参数会 `too many arguments`。
     *    flag 传 LV_TEXT_FLAG_NONE 即可，letter_space 0。 */
    const lv_coord_t tw = lv_txt_get_width(txt, strlen(txt), &si_yuan_black_icon_14, 0, LV_TEXT_FLAG_NONE);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 130 - tw / 2, 0);

    /* 信号格已于 2026-09-27 按用户口径**整块删除**（「信号强度不用显示」）。
     *    rssi 现在只用于**排序**（强的排前面，见 sdgoods_wifi_scan），不再画出来。
     *    原来给信号格留出的 [236, 283) 因此空出来了 ⇒ SSID 改成整屏左右居中（见上）。 */

    /* 加密锁：锁身 9×8 + 锁梁 5×5 两枚白块（不画 canvas，省一个槽位）。
     * 🔴 2026-09-27 第二次口径跟着信号格一起**上下居中**：整体高 13（WIFI_LOCK_H），
     *    顶边 (WIFI_ROW_H - 13 + 1)/2 ⇒ 行高 **50**（第十一次口径）时为 **19** ⇒ 锁梁占
     *    y 19..23、锁身 y 24..31，中线 25 = 行中线，与 SSID 同一水平线。
     *    （公式跟着 WIFI_ROW_H 走 ⇒ 行高再改这里不用动数。）
     * 🔴 2026-09-27 **x 从 274/276 改到 240/242** —— 原来那两枚白块**根本看不见**：
     *    行盒是 `set_pos(row, 50, …)` + 宽 260 ⇒ 行内坐标只到 259，274 已经在盒外，
     *    而 LVGL 默认把子对象裁到父对象边界内（lv_refr.c:167，本行没开 OVERFLOW_VISIBLE）
     *    ⇒ 真机截图在加密网络那一行 x 324..332 扫不到任何亮像素（已量化确认）。
     *    现在的 240..248 落在行右段、与居中的 SSID（中心 180）之间还留 ~50px 空当。 */
    if (ap->secure) {
        const int ly = (WIFI_ROW_H - WIFI_LOCK_H + 1) / 2;   /* 56 行高 ⇒ 22 */

        /* ---- 钥匙：**存过密码**的网络才画（用户 2026-09-28 第 17 条：「如果有密码保存，
         *      那么就在现在有锁头图标前面增加一把钥匙的图标」）--------------------------
         * 🔑 **这把钥匙的语义 = 「点这一行进去，密码已经填好了，点 OK 就能连回来」**
         *    （用户同日补充口径：「有密码保存，意味着点击这个 ssid 进去会看到保存的密码，
         *      点击 ok 可以再次连接」）—— 它正是 tap_wifi_row_impl 那条分支的**视觉标记**：
         *      点行 ⇒ open_kb(true, ssid, 库里的密码) ⇒ 密码预填 ⇒ OK 即连。
         *      两者必须同时成立：画了钥匙却查不到密码（或反之）都是 bug。
         * 位置 = 锁头**前面**（左侧）：锁占 x 240..248 ⇒ 钥匙占 **x 226..232**，与锁留 7px 缝。
         * 🔴 形状 = **竖着**的一把（用户 2026-09-28 追加口径：「钥匙图标我要竖着的」）——
         *    上一版是横的（圆头在左、柄向右、齿朝下），这里整体转 90°：
         *      · 柄 3×8 @ (229, ly)    ⇒ x 229..231，y 14..21
         *      · 圆头 6×6 @ (227, ly+7) ⇒ x 227..232，y 21..26（**在下方**：像一把立在桌上的钥匙）
         *      · 齿 3×2 @ (226, ly+2)   ⇒ x 226..228，y 16..17，从柄向**左**突出
         * 🔴 三件全部用 `ly` 定位（不写死 14），整块高度 = **13 = WIFI_LOCK_H 同一个数**
         *    ⇒ 钥匙与锁**上下沿齐平、竖向中线同在 y=20**，看着就是「一套」；
         *    行高 WIFI_ROW_H 再改时也只会一起动。
         * ⚠️ 齿朝**左**（不朝右）：朝右会贴到锁（锁左缘 240），留白只剩 5px 显得挤；
         *    朝左则整把钥匙落在 x 226..232，与锁隔 7px，一眼分得开。行内坐标只到 259 ⇒ 远没顶到行尾。
         * ⚠️ 三件都要 clear(CLICKABLE)：sdgoods_tap_normalize() 只让 lv_label / lv_canvas
         *    穿透，普通 lv_obj 会把点按吃掉 ⇒ 不清的话「点在钥匙上」那一下不切页（与锁同款坑）。
         * ⚠️ 判定走 wifi_ssid_is_saved()（内存查缓存清单），**绝不在这里读盘** —— 见 s_saved_ssid。 */
        if (wifi_ssid_is_saved(ap->ssid)) {
            lv_obj_t *kh = lv_obj_create(row);
            lv_obj_set_size(kh, 6, 6);
            lv_obj_set_pos(kh, 227, ly + 7);            /* 钥匙圆头（最下方） */
            lv_obj_set_style_radius(kh, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(kh, lv_color_white(), 0);
            lv_obj_set_style_bg_opa(kh, LV_OPA_COVER, 0);
            lv_obj_clear_flag(kh, LV_OBJ_FLAG_CLICKABLE);

            lv_obj_t *ks = lv_obj_create(row);
            lv_obj_set_size(ks, 3, 8);
            lv_obj_set_pos(ks, 229, ly);                /* 钥匙柄（竖：圆头往上 8px） */
            lv_obj_set_style_radius(ks, 0, 0);
            lv_obj_set_style_bg_color(ks, lv_color_white(), 0);
            lv_obj_set_style_bg_opa(ks, LV_OPA_COVER, 0);
            lv_obj_clear_flag(ks, LV_OBJ_FLAG_CLICKABLE);

            lv_obj_t *kt = lv_obj_create(row);
            lv_obj_set_size(kt, 3, 2);
            lv_obj_set_pos(kt, 226, ly + 2);            /* 钥匙齿（从柄向左侧突出） */
            lv_obj_set_style_radius(kt, 0, 0);
            lv_obj_set_style_bg_color(kt, lv_color_white(), 0);
            lv_obj_set_style_bg_opa(kt, LV_OPA_COVER, 0);
            lv_obj_clear_flag(kt, LV_OBJ_FLAG_CLICKABLE);
        }

        lv_obj_t *sh = lv_obj_create(row);
        lv_obj_set_size(sh, 9, 8);
        lv_obj_set_pos(sh, 240, ly + 5);        /* 锁身：9×8，占 y 19..26（行内 x 240..248） */
        lv_obj_set_style_radius(sh, 2, 0);
        lv_obj_set_style_bg_color(sh, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(sh, LV_OPA_COVER, 0);
        lv_obj_clear_flag(sh, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *bk = lv_obj_create(row);
        lv_obj_set_size(bk, 5, 5);
        lv_obj_set_pos(bk, 242, ly);            /* 锁梁：5×5，压在锁身上沿，占 y 14..18 */
        lv_obj_set_style_radius(bk, 2, 0);
        lv_obj_set_style_bg_color(bk, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(bk, LV_OPA_COVER, 0);
        lv_obj_clear_flag(bk, LV_OBJ_FLAG_CLICKABLE);
    }

    s_wifi_row_ud[idx].idx = idx;
    sdgoods_tap_bind(row, &s_wifi_ctx[idx], tap_wifi_row, &s_wifi_row_ud[idx]);
}

/* 弹窗按钮用（Scan 按钮 2026-09-27 已删；保留本构造函数给弹窗的 Disconnect / Cancel）。
 * 不用 make_round_btn：那会吃掉图标槽，见 s_wifi_ctx 说明。 */
static lv_obj_t *make_text_btn(lv_obj_t *parent, int cx, int cy, int w, int h,
                               const char *label, sdgoods_tap_cb_t cb,
                               void *ud, sdgoods_tap_ctx_t *ctx)
{
    lv_obj_t *b = lv_obj_create(parent);
    /* 🔴 关掉滑动条（用户 2026-09-27 口径「按钮里面的底部和右边滑动把手隐藏」）：
     *    lv_obj 默认带 SCROLLABLE，LVGL 的 default/basic theme 会再给它挂
     *    LV_PART_SCROLLBAR 样式（lv_theme_default.c:704），不关就会在右/下缘冒把手。 */
    lv_obj_set_scrollbar_mode(b, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_size(b, w, h);
    lv_obj_set_pos(b, cx - w / 2, cy - h / 2);
    lv_obj_set_style_radius(b, 8, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x2C2C2E), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(b, 0, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x3A3A3C), LV_STATE_PRESSED);

    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, label);
    lv_obj_set_style_text_font(l, &si_yuan_black_icon_14, 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_obj_center(l);

    if (cb && ctx) {
        sdgoods_tap_bind(b, ctx, cb, ud);
    }
    return b;
}

/* 实心主题按钮 = `make_text_btn()` 的「主题绿实心块」外装（2026-10-12 晚，用户口径
 * 「取消按钮要用实心主题色 / 取消按钮改为实心主题色」）。
 *
 * 为什么必须在外头改样式、而不是给 make_text_btn 加个开关：
 *   `make_text_btn` 还有两个老调用方（设备页解绑确认 / 网络页断开确认），它们的配色口径
 *   本轮**一个字都没动** —— 加开关就得让那两处多传一个参数，改的正是没人要求改的地方。
 * 只覆盖三处：常态底 / 按下底 / 字色（几何、圆角、命中区、label 居中一律沿用）。
 * ⚠️ 标签是 `make_text_btn` 建的**第 0 个子对象**，取它用 `lv_obj_get_child(b, 0)`；
 *    取不到就只改底色不改字色 —— 那种形态（绿底白字）读不出来，所以打一条 WARN，
 *    别让它静默退化。 */
static lv_obj_t *make_primary_btn(lv_obj_t *parent, int cx, int cy, int w, int h,
                                 const char *label, sdgoods_tap_cb_t cb,
                                 void *ud, sdgoods_tap_ctx_t *ctx)
{
    lv_obj_t *b = make_text_btn(parent, cx, cy, w, h, label, cb, ud, ctx);
    lv_obj_set_style_bg_color(b, lv_color_hex(DLG_COLOR_PRIMARY), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(DLG_COLOR_PRIMARY_PRESSED), LV_STATE_PRESSED);

    lv_obj_t *l = lv_obj_get_child(b, 0);
    if (l) {
        lv_obj_set_style_text_color(l, lv_color_hex(DLG_COLOR_PRIMARY_FG), 0);
    } else {
        ESP_LOGW(TAG, "primary btn: label child missing -> text stays white on green (unreadable)");
    }
    return b;
}

/* ============================================================================
 * 状态行文案 / Wi-Fi 开关 / 「断开网络」弹窗
 * ========================================================================== */

/* 状态行「空闲态」文案的**唯一产地**（连接状态优先于扫描结果）。
 * 🔴 2026-09-27 真机反馈（用户）：「已经连接上某个网络后，回到主页再进这个 wifi 页面，
 *    又显示『选择网络』的文案了，应该显示已连接了某个网络才对」。
 *    根因：open_wifi() 进页时写的状态是对的（按连接状态），但紧接着的「进页即扫」
 *    先把状态行改成 "Scanning..."，扫描任务跑完又**无条件**写成 "Pick a network" ——
 *    把「扫描出了候选网络」错当成了「还没连上」。这两个是**正交**的状态：
 *    列表 = 附近有哪些网络，状态行 = 我连上了谁。⇒ 所有空闲态文案统一走本函数，
 *    别再在别处各写各的 snprintf。
 * ⚠️ 扫描**失败**仍是独立文案（"Scan failed"，由调用方置好再进来），不在这里判断。 */
static void wifi_status_set_idle(bool scan_done)
{
    if (!s_wifi_on) {
        snprintf(s_wifi_status, sizeof(s_wifi_status), SDG_T("Wi-Fi 已关闭", "Wi-Fi off"));
    } else if (sdgoods_wifi_is_connected()) {
        const char *cur = sdgoods_wifi_conn_ssid();
        snprintf(s_wifi_status, sizeof(s_wifi_status), SDG_T("已连接 %s", "Connected %s"), cur ? cur : "");
    } else if (scan_done && s_ap_n > 0) {
        snprintf(s_wifi_status, sizeof(s_wifi_status), SDG_T("请选择一个网络", "Pick a network"));
    } else if (scan_done) {
        snprintf(s_wifi_status, sizeof(s_wifi_status), SDG_T("未发现网络", "No network found"));
    } else {
        snprintf(s_wifi_status, sizeof(s_wifi_status), SDG_T("未连接", "Not connected"));
    }
    /* 🔴 这行日志是「连上后再进页面却显示选择网络」那条反馈的**判读依据**：
     *    串口里能直接看到每次空闲态到底写了哪句 —— 已连接必须出现 "Connected <ssid>"，
     *    绝不该退化成 "Pick a network"。频次极低（进页 / 扫描结束 / 开关翻转各一次），
     *    留着不影响日志可读性。 */
    ESP_LOGI(TAG, "wifi status: %s", s_wifi_status);
}

/* 状态行 y（相对屏幕顶）：**只此一处**，建页与重排都读它，免得改一处漂一处。
 *   · 70 = 2026-09-27 第三次口径整页上移的结果（理由见 WIFI_LIST_* 宏头）。
 * 🔴 2026-09-28 第八次口径（用户：「Wi-Fi 列表上方提示文案要在列表和标题之间上下居中」）
 *    70 → **65**（上移 5px）。这不是手感，是按**真机墨迹**配平出来的 ——
 *      · 标题 `Wi-Fi`：16px `si_yuan_black_icon_16` @ TOP_MID y=40 ⇒ 盒 40..59；
 *        真机墨迹 **42..54**（v1.0.100 截图 wifi_page_list.jpg 逐行量得）。
 *      · 状态行：14px `si_yuan_black_icon_14` ⇒ 盒高 17、墨迹相对盒顶 +2 起算 ⇒
 *        墨迹 = **(y+2) .. (y+12)**（y=70 时真机实测就是 72..82 ✓）。
 *      · 列表顶 = `WIFI_LIST_Y` = **90**（同一张图逐行量：y=89 纯黑、y=90 起出现列表底色）。
 *    ⇒ y=70 时：上边距 = 72-55 = **17px**（行 55..71）、下边距 = 89-82 = **7px**（行 83..89）
 *      —— 明显偏下。**成因**：第七次口径把列表顶从 96 提到 90，正好从下面偷走了 6px
 *      （在那之前是 17 / 13，基本配平，这才是当时敢提的理由）。
 *    ⇒ 解 `y-53 == 77-y` ⇒ **y = 65** ⇒ 墨迹 **67..77** ⇒ 上 12px / 下 12px，配平。
 *    ⚠️ 为什么按**墨迹**配平而不是按 LVGL 的**盒**：眼睛看到的是字和列表边框，不是盒。
 *      按盒算（标题盒底 59 的下一个像素 60 / 列表顶 90，可用 30px、盒高 17）会得
 *      y ≈ 66.5 ⇒ 比上面再低 1.5px。两种算法的差来自**标题在它自己 20px 行高里并不居中**
 *      （上 2 / 下 5）—— 判据一律用墨迹，与「同图自校准」那一套量法保持同源。
 *    ⚠️ 往上挪是**安全方向**：只增大与列表的缝，不会压到列表；不要再往 70 以下试。
 *    ⚠️ 别用「把列表顶挪回 96」来配平 —— 那 6px 是给「第 3 行露头」用的
 *      （第十次口径后露 17px，`WIFI_LIST_H` 的滑动暗示），挪回去就丢掉了
 *      「下面还有内容」的线索。
 *    ⚠️ 本常量**只影响「有网络时」的那一行**：列表 0 行时本行被
 *      `wifi_status_row_show(rows > 0)` 隐藏，屏上只有列表区正中的 `s_wifi_list_msg`
 *      （`LV_ALIGN_CENTER` ⇒ y 恒 152..168，与这里无关）⇒ 两个态不冲突、不需要一起动。 */
#define WIFI_STATUS_Y  65

/* 🔴 **对齐前必须先把尺寸落实、对齐后必须让位置立刻落盘**（真机两轮验收各抓到一半）：
 *  ① 新建的自适应宽度标签（LV_SIZE_CONTENT）在**本次刷新周期内** coords 还是 `0..-1`
 *     （宽高都没算出来）⇒ 此时 `lv_obj_align()` 会按「0 宽」算偏移，标签摆歪。
 *     串口铁证 v1.0.73：`wifi list msg 'Wi-Fi off' x 0..-1 center=0 y 0..-1`。
 *     ⇒ 先 `lv_obj_update_layout()` 逼 LVGL 把尺寸算出来（它只在 `scr_layout_inv`
 *       置位时才干活，lv_obj_pos.c:313 的 while ⇒ 没置位就自量兜底，见下）。
 *  ② `lv_obj_align()` 写的是**样式**（`lv_obj_set_style_align` + `lv_obj_set_pos` ⇒
 *     `lv_obj_set_style_x/y`，见 lv_obj_pos.c:216/218），而 X/Y **不在**
 *     `LV_STYLE_PROP_LAYOUT_REFR` 里 ⇒ 不会标脏布局；真正把样式翻译成 coords 的是
 *     `lv_obj_refr_pos()`（只在 layout_update_core 里跑，lv_obj_pos.c:1140）。
 *     ⇒ 不进这一步，位置就停在 `(0,0)`，要等**下一次** set_text 撞上 SIZE_CHANGED 才补上
 *     （真机症状 v1.0.74：`label x 0..96 center=48 y 0..16` —— 稳态文案会一直歪在左上角）。
 *  ⇒ 本函数 = 「定尺寸 → 对齐 → 立刻落盘」，**两处状态文案都必须走这里**。 */
static void wifi_label_place_now(lv_obj_t *lbl, const lv_font_t *font,
                                 lv_align_t align, lv_coord_t x, lv_coord_t y)
{
    if (!lbl) {
        return;
    }

    lv_obj_update_layout(lbl);                     /* ① 先让尺寸成为真值 */
    if (lv_obj_get_width(lbl) <= 0 || lv_obj_get_height(lbl) <= 0) {
        /* 兜底：`lv_obj_update_layout()` 依赖 `scr_layout_inv`，没置位时它原地返回
         * （lv_obj_pos.c:313 的 while）⇒ 自己按文本量（与 wifi_make_row 里 SSID
         * 的居中同一套手法；高度取字体表的 line_height，不写魔数）。 */
        const char *txt = lv_label_get_text(lbl);
        const lv_coord_t tw = lv_txt_get_width(txt, strlen(txt), font, 0, LV_TEXT_FLAG_NONE);
        lv_obj_set_size(lbl, tw, font->line_height);
        ESP_LOGW(TAG, "label size fallback: '%s' -> %dx%d (update_layout 没置位)",
                 txt, (int)tw, (int)font->line_height);
    }

    lv_obj_align(lbl, align, x, y);

    lv_obj_mark_layout_as_dirty(lbl);              /* ② 让上面的样式位置立刻生效 */
    lv_obj_update_layout(lbl);
}

/* 🔴 为什么「每次改完文案都得重排一次」——用户 2026-09-27 反馈：
 *    「wifi搜索的文案居中显示，wifi关闭的文案也居中显示」（即 "Scanning..." / "Wi-Fi off" 不居中）。
 *    状态行是**自适应宽度**的标签（宽 = LV_SIZE_CONTENT），建页时用 LV_ALIGN_TOP_MID 居中过
 *    **一次就再也不会自动重算**：LVGL 8.3 的 lv_obj_refr_size() 在尺寸变化时只改 x2、
 *    **不动 x1**（core/lv_obj_pos.c:186-193），而 8.x 已删掉「尺寸变了就重跑对齐」的机制
 *    （本仓 core/ 里搜不到任何 realign）⇒ 文本一变长/变短，锚点仍停在**上一段文本**的左缘：
 *      · 宽的 "Connected S26U" → 窄的 "Wi-Fi off"（开关一关）⇒ 看着明显偏左；
 *      · 窄的 "Not connected" → 宽的 "Scanning..."（进页即扫）⇒ 同样不居中。
 *    ⇒ 真正的居中 = 每次 set_text 之后**重新 LV_ALIGN_TOP_MID 一次**（此刻标签已被
 *      set_text 同步撑到新宽度，align 拿到的就是新宽度）。
 *    ⚠️ 别再试 lv_obj_set_style_text_align()：真机量化过它不生效（文字中心落 155.5，
 *       见 wifi_make_row 里 SSID 那段）。SSID 之所以要「自己量宽 + LV_ALIGN_LEFT_MID」，
 *       是因为它要额外定右边界；这里宽度自适应，只要重新对齐就够，**不用量宽**。 */
static void wifi_status_relayout(void)
{
    if (!s_wifi_status_obj) {
        return;
    }
    /* 🔴 走 wifi_label_place_now()：定尺寸 → 对齐 → 让位置立刻落盘（三步缺一不可，见其说明）。 */
    wifi_label_place_now(s_wifi_status_obj, &si_yuan_black_icon_14,
                         LV_ALIGN_TOP_MID, 0, WIFI_STATUS_Y);
    /* 🔴 自证居中的**权威数据**（不靠看图）：标签盒几何中心必须 = 179.5
     *    （LVGL 用**包含式**像素下标：屏 0..359 ⇒ 正中在 179 与 180 之间）。
     *    ⇒ 偶宽文本 center 打印 179、奇宽文本打印 180，**两个都算对**；
     *      若某句文案跑出 179/180 之外（例如 0 或 228），说明它没被判到居中的路径上。 */
    lv_area_t a;
    lv_obj_get_coords(s_wifi_status_obj, &a);
    ESP_LOGI(TAG, "wifi status: '%s' label x %d..%d center=%d y %d..%d",
             s_wifi_status, a.x1, a.x2, (a.x1 + a.x2) / 2, a.y1, a.y2);
}

/* 开关下方那行 IP 的**文本 + 显隐**（用户 2026-09-28 第 15 条：「连接成功后，wifi 开关
 * 下方显示灰色 IP 地址」）。几何 / 颜色的推导见 WIFI_IP_* 宏。
 * 显示条件（三条全成立）：开关开着 && STA 已拿到 IP && 地址串非空。
 *   · 关开关 / 断开 / 还没连上 ⇒ **隐藏**（用 LV_OBJ_FLAG_HIDDEN，不是写空串 ——
 *     空串会留下一条 16px 高的空白占位，看不见却参与布局，也让「到底有没有 IP」不可判读）。
 * 🔴 必须走 wifi_label_place_now()（定尺寸 → 对齐 → 当帧落盘），**不能只 set_text**：
 *    LVGL 8.3 里文本变长/变短不会自动重居中（lv_obj_refr_size 只改 x2、不动 x1，
 *    详见 wifi_status_relayout 的说明）⇒ IP 从 "192.168.1.9" 变成 "192.168.100.100"
 *    时锚点会停在旧宽度上，看着明显偏左。 */
static void wifi_ip_refresh(void)
{
    if (!s_wifi_ip_obj) {
        return;
    }
    const char *ip = sdgoods_wifi_ip_str();
    const bool show = s_wifi_on && sdgoods_wifi_is_connected() && ip && ip[0];
    if (show) {
        lv_label_set_text(s_wifi_ip_obj, ip);
        lv_obj_clear_flag(s_wifi_ip_obj, LV_OBJ_FLAG_HIDDEN);
        wifi_label_place_now(s_wifi_ip_obj, &si_yuan_black_icon_14,
                             LV_ALIGN_TOP_MID, 0, WIFI_IP_CY);
        /* 自证（不靠看图）：x 中心必须是 179/180、y 必须是 **292..308**
         * （WIFI_IP_CY 是 LV_ALIGN_TOP_MID 的**顶边** ⇒ 盒高 16 时占 292..308；
         *   ⚠️ 2026-10-05 第九次口径随开关下移 8px：284..300 → **292..308**）。 */
        lv_area_t a;
        lv_obj_get_coords(s_wifi_ip_obj, &a);
        ESP_LOGI(TAG, "wifi ip: '%s' x %d..%d center=%d y %d..%d",
                 ip, a.x1, a.x2, (a.x1 + a.x2) / 2, a.y1, a.y2);
    } else {
        lv_obj_add_flag(s_wifi_ip_obj, LV_OBJ_FLAG_HIDDEN);
        ESP_LOGI(TAG, "wifi ip: hidden (switch=%d connected=%d)",
                 (int)s_wifi_on, (int)sdgoods_wifi_is_connected());
    }
}

/* 把状态行刷到屏上（页/行都在才动）。
 * 🔴 必须 set_text + relayout **成对**：只 set_text 会留成「不居中的旧锚点」（见上）。
 * 🔴 IP 行也挂在这里刷新：本函数是**所有**状态变化的必经之路（进页 / 扫描完 / 连上 /
 *    连失败 / 开关翻转 / 弹窗断开都调它）⇒ 放在这里一处就覆盖全部时机，
 *    不会出现「连上了但 IP 还藏着」或「断开了 IP 还赖在屏上」。 */
static void wifi_status_flush(void)
{
    if (s_wifi && s_wifi_status_obj) {
        lv_label_set_text(s_wifi_status_obj, s_wifi_status);
        wifi_status_relayout();
    }
    /* 🔴 列表区正显示同一句话时也要跟着变（否则「Scanning...」扫完仍是「Scanning...」）。
     *    ⚠️ 同样必须重新 align：LV_ALIGN_CENTER 只在调用那一刻按**当时的**宽度算偏移，
     *       文本一变长/变短，中心就偏了（与顶部状态行是同一个 8.3 的坑）。 */
    wifi_list_msg_align();
    wifi_ip_refresh();
}

/* 空态文案摆到列表正中 + **自证坐标**（不靠看图：中心必须 = 180，y 必须落在列表带内）。 */
static void wifi_list_msg_align(void)
{
    if (!s_wifi_list_msg) {
        return;
    }
    /* 🔴 与状态行同款路径：定尺寸 → 居中 → 让位置立刻落盘（不这么做会停在左上角，
     *    真机抓到过 `x 0..-1 center=0` 与 `x 0..96 y 0..16` 两种形态）。 */
    wifi_label_place_now(s_wifi_list_msg, &si_yuan_black_icon_14, LV_ALIGN_CENTER, 0, 0);
    lv_area_t a;
    lv_obj_get_coords(s_wifi_list_msg, &a);
    ESP_LOGI(TAG, "wifi list msg '%s' x %d..%d center=%d y %d..%d",
             s_wifi_status, a.x1, a.x2, (a.x1 + a.x2) / 2, a.y1, a.y2);
}

/* 顶部状态行的**显隐**：列表区里已经在写同一句话时把它藏起来，避免同一句文案
 * 在屏上出现两次（相隔 40px、同字号，看着就是 bug）。
 * ⚠️ 只切 HIDDEN 标志，不动几何 —— 列表顶（WIFI_LIST_Y）与开关位置都不受影响。 */
static void wifi_status_row_show(bool show)
{
    if (!s_wifi_status_obj) {
        return;
    }
    if (show) {
        lv_obj_clear_flag(s_wifi_status_obj, LV_OBJ_FLAG_HIDDEN);
        wifi_status_relayout();
    } else {
        lv_obj_add_flag(s_wifi_status_obj, LV_OBJ_FLAG_HIDDEN);
    }
}

/* 开关外观：颜色、**位置**、圆点、ON/OFF 字。**开关唯一的取值处**（建好后每次状态
 * 变化都调它；建开关时也调一次，见 make_wifi_switch 的调用点）。
 * 🔴 位置随开关状态走两档（用户 2026-09-27 第 13 条）：开 ⇒ 靠底 SW_CY_ON=258；
 *    关 ⇒ **屏内正中** SW_CY_OFF=180。必须在这里摆、不要在 make_wifi_switch() 里另算一份：
 *    那是「建一次」的路径，状态一翻转就漂了。 */
static void wifi_switch_refresh(void)
{
    if (!s_wifi_sw_btn) {
        return;
    }
    lv_obj_set_pos(s_wifi_sw_btn, SW_CX - SW_W / 2,
                   (s_wifi_on ? SW_CY_ON : SW_CY_OFF) - SW_H / 2);
    lv_obj_set_style_bg_color(s_wifi_sw_btn,
                              lv_color_hex(s_wifi_on ? CC_COLOR_THEME : SW_COLOR_OFF_BG), 0);
    if (s_wifi_sw_knob) {
        lv_obj_set_style_bg_color(s_wifi_sw_knob,
                                  lv_color_hex(s_wifi_on ? 0xFFFFFF : SW_COLOR_OFF_KN), 0);
        /* 位置是 track 的**内容坐标**（track 已置 pad=0、border=0 ⇒ 等于盒坐标） */
        lv_obj_set_pos(s_wifi_sw_knob,
                       s_wifi_on ? (SW_W - SW_PAD - SW_KN_D) : SW_PAD, SW_PAD);
    }
    if (s_wifi_sw_txt) {
        lv_label_set_text(s_wifi_sw_txt, s_wifi_on ? "ON" : "OFF");
        lv_obj_set_style_text_color(s_wifi_sw_txt,
                                    lv_color_hex(s_wifi_on ? SW_COLOR_ON_TXT : 0xFFFFFF), 0);
        lv_obj_align(s_wifi_sw_txt, LV_ALIGN_CENTER,
                     s_wifi_on ? SW_TXT_DX_ON : SW_TXT_DX_OFF, 0);
    }
    /* 🔴 让上面的位置**当帧生效**并自证坐标（与 wifi_label_place_now 同一个坑：
     *    `lv_obj_set_pos`/`lv_obj_align` 写的是样式，X/Y 不在 LV_STYLE_PROP_LAYOUT_REFR 里
     *    ⇒ 不一定当帧被翻译成 coords ⇒ 状态一翻，开关可能停在上一档位置上）。
     *    真机验收只需读这行：**关 ⇒ y 165..194 / 开 ⇒ y 243..272**，x 恒 144..215。
     * 🔴 2026-10-05 起**同时打印"命中区"**（`lv_obj_get_click_area` 的返回值）：
     *    「点不点得中」由命中区决定，不由 coords 决定 —— 空有 coords 对不上实测时，
     *    一眼能区分是"位置拧了"还是"扩边没生效"（验收脚本读 hit 那两个数）。 */
    lv_obj_mark_layout_as_dirty(s_wifi_sw_btn);
    lv_obj_update_layout(s_wifi_sw_btn);
    lv_area_t a;
    lv_obj_get_coords(s_wifi_sw_btn, &a);
    lv_area_t ha;
    lv_obj_get_click_area(s_wifi_sw_btn, &ha);
    ESP_LOGI(TAG, "wifi switch: %s x %d..%d y %d..%d hit x %d..%d y %d..%d",
             s_wifi_on ? "ON" : "OFF", a.x1, a.x2, a.y1, a.y2,
             ha.x1, ha.x2, ha.y1, ha.y2);
}

/* 建底部 Wi-Fi 开关（track + 圆点 + ON/OFF 字）。
 * 🔴 圆点与文字都必须**自己** clear(CLICKABLE)：sdgoods_tap_normalize() 只把
 *    lv_label / lv_canvas 当装饰物穿透（sdgoods_tap.c:124），普通 lv_obj 会被当成
 *    「有意交互」而吃掉点按 —— 不清的话**点在圆点上的那一下不开也不关**，
 *    而且没有任何日志，是最难查的一类（同一坑在主页电池那一组也踩过）。 */
static lv_obj_t *make_wifi_switch(lv_obj_t *parent)
{
    lv_obj_t *sw = lv_obj_create(parent);
    lv_obj_set_scrollbar_mode(sw, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_size(sw, SW_W, SW_H);
    /* 初始位置按当前状态摆：开 ⇒ 258、关 ⇒ 180（两档的出处见 wifi_switch_refresh()，
     * 句柄赋值后由调用点的 wifi_switch_refresh() 再刷一次 —— 这里给对值是为了不闪一帧）。 */
    lv_obj_set_pos(sw, SW_CX - SW_W / 2, (s_wifi_on ? SW_CY_ON : SW_CY_OFF) - SW_H / 2);
    /* 🔴 2026-10-05：把**命中区**每边外扩 SW_HIT_PAD px（外观不变、只改命中测试）。
     * 修的是用户报的「ON / OFF 按钮要点偏上才能点中」—— 30px 高的胶囊对"指尖质心
     * 噪声 ±10~35px"（2026-10-04 标定数字）余量太小 ⇒ 扩到 66px 高才点得准。
     * 完整推导与冲突核查见 SW_HIT_PAD 那段宏注释，这里只落调用。
     * ⚠️ 必须在 `sdgoods_tap_bind` **之前**调（虽然两者互不依赖，但挨着写，
     *    读的人一眼能看到"这枚控件的命中区是特调过的"）。
     * ⚠️ 别顺手把它加到 wifi_make_row 的行上：行本来就 40px 高、且上下都有兄弟行，
     *    外扩会和相邻行抢触摸。这条只给"孤零零一枚、周围有空白"的按钮用。 */
    lv_obj_set_ext_click_area(sw, SW_HIT_PAD);
    lv_obj_set_style_radius(sw, SW_H / 2, 0);      /* 全圆角 = 胶囊 */
    lv_obj_set_style_border_width(sw, 0, 0);
    lv_obj_set_style_shadow_width(sw, 0, 0);
    lv_obj_set_style_pad_all(sw, 0, 0);
    lv_obj_set_style_bg_opa(sw, LV_OPA_COVER, 0);

    s_wifi_sw_knob = lv_obj_create(sw);
    lv_obj_remove_style_all(s_wifi_sw_knob);       /* 只要一个实心圆，别的样式一律不要 */
    lv_obj_set_size(s_wifi_sw_knob, SW_KN_D, SW_KN_D);
    lv_obj_set_style_radius(s_wifi_sw_knob, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_wifi_sw_knob, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_wifi_sw_knob, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    s_wifi_sw_txt = lv_label_create(sw);
    lv_obj_set_style_text_font(s_wifi_sw_txt, &si_yuan_black_icon_14, 0);

    sdgoods_tap_bind(sw, &s_wifi_ctx[SDGOODS_WIFI_SCAN_N], tap_wifi_sw_btn, NULL);
    return sw;
}

/* 建开关**下方**那行灰色 IP（用户 2026-09-28 第 15 条）。几何 / 颜色推导见 WIFI_IP_* 宏。
 * ⚠️ 与开关一样**只建一次**（调用点见 open_wifi）；位置与显隐全部交给 wifi_ip_refresh()，
 *    这里只负责字体 / 颜色 / 初始隐藏态 —— 免得两处各摆一份（会漂）。 */
static lv_obj_t *make_wifi_ip_label(lv_obj_t *parent)
{
    lv_obj_t *l = lv_label_create(parent);
    /* ⚠️ 顺序要紧：先定字体 / 颜色、**最后**写文本。字体一变标签会重算宽度
     *    （lv_label.c 收 LV_EVENT_STYLE_CHANGED ⇒ lv_label_refr_text），
     *    文本先写、字后设，量出来的宽是按默认字体算的（见 open_wifi 里的同款提醒）。 */
    lv_obj_set_style_text_font(l, &si_yuan_black_icon_14, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(WIFI_IP_COLOR), 0);
    lv_label_set_text(l, "");
    lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);      /* 默认藏；连上后由 wifi_ip_refresh() 放出 */
    /* 纯显示：不能吃掉点按 / 滑动 —— 它整条落在上滑捕获带（y 232..360）里面。 */
    sdgoods_tap_transparent(l);
    return l;
}

/* ---- 「断开网络」确认弹窗 -------------------------------------------------
 * 由「点当前已连接的那一行」触发（见 tap_wifi_row_impl）。遮罩负责两件事：
 *   ① 把列表挡在外面（避免弹窗开着又点到别的行）② 点空白处 = 取消。
 * ⚠️ 遮罩与面板都要 border=0 / pad=0：面板里的按钮坐标是**内容坐标**，
 *    而内容区 = 盒 - border - padding，留着主题默认的 border 会让按钮整体偏 2px。
 * ⚠️ 都是 s_wifi 的子对象 ⇒ 页关（wifi_back）时随之销毁，只需把句柄置空。 */
static void wifi_dlg_close(void)
{
    if (s_wifi_dlg) {
        lv_obj_del(s_wifi_dlg);
    }
    if (s_wifi_dlg_scrim) {
        lv_obj_del(s_wifi_dlg_scrim);
    }
    s_wifi_dlg        = NULL;
    s_wifi_dlg_scrim  = NULL;
    s_wifi_dlg_title  = NULL;
    memset(s_wifi_dlg_ctx, 0, sizeof(s_wifi_dlg_ctx));
}

static void wifi_dlg_open(const char *ssid)
{
    if (!s_wifi || s_wifi_dlg) {
        return;                     /* 页没了 / 已经开着：不重复弹 */
    }

    s_wifi_dlg_scrim = lv_obj_create(s_wifi);
    lv_obj_remove_style_all(s_wifi_dlg_scrim);
    lv_obj_set_size(s_wifi_dlg_scrim, 360, 360);
    lv_obj_set_pos(s_wifi_dlg_scrim, 0, 0);
    lv_obj_set_style_bg_color(s_wifi_dlg_scrim, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_wifi_dlg_scrim, LV_OPA_50, 0);   /* 压暗背景 = 明确是模态 */
    lv_obj_clear_flag(s_wifi_dlg_scrim, LV_OBJ_FLAG_SCROLLABLE);
    /* 点弹窗**外**（含遮罩）= 取消。断开是「不可逆」的一步（要重新输密码），
     * 所以默认动作必须落在取消侧，不能像别处那样点外面就当确认。 */
    sdgoods_tap_bind(s_wifi_dlg_scrim, &s_wifi_dlg_ctx[WIFI_DLG_CTX_SCRIM],
                     tap_wifi_dlg_cancel, NULL);

    s_wifi_dlg = lv_obj_create(s_wifi);
    lv_obj_set_scrollbar_mode(s_wifi_dlg, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_size(s_wifi_dlg, DLG_W, DLG_H);
    lv_obj_align(s_wifi_dlg, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_wifi_dlg, lv_color_hex(DLG_COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_wifi_dlg, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_wifi_dlg, 16, 0);
    lv_obj_set_style_border_width(s_wifi_dlg, 0, 0);
    lv_obj_set_style_shadow_width(s_wifi_dlg, 0, 0);
    lv_obj_set_style_pad_all(s_wifi_dlg, 0, 0);

    /* 🔴 面板**故意不绑任何回调**：它默认 CLICKABLE ⇒ 点按被它吃掉、什么也不做，
     *    正是想要的（点空白处不是确认也不是取消）。而它压在遮罩之上，所以点面板
     *    也不会穿透到遮罩去 —— 不需要额外写一个空回调。
     * ⚠️ 不要给面板绑「取消」：面板内的按钮都不冒泡到面板（LVGL 8 默认不冒泡），
     *    但**面板一大片都是空白**，绑了会让用户以为「随便点一下就取消了」而误关。 */

    s_wifi_dlg_title = lv_label_create(s_wifi_dlg);
    lv_label_set_text(s_wifi_dlg_title, (ssid && *ssid) ? ssid : "Wi-Fi");
    lv_obj_set_style_text_font(s_wifi_dlg_title, &si_yuan_black_icon_16, 0);
    lv_obj_set_style_text_color(s_wifi_dlg_title, lv_color_white(), 0);
    /* ⚠️ ssid 最长 32 字符，16px 字体约 256px ⇒ 面板内宽 280 已接近上限；
     *    超宽由面板裁掉（不换行），不会顶出圆外。 */
    lv_obj_align(s_wifi_dlg_title, LV_ALIGN_TOP_MID, 0, 22);

    lv_obj_t *sub = lv_label_create(s_wifi_dlg);
    lv_label_set_text(sub, SDG_T("要断开这个网络吗？", "Disconnect this network?"));
    lv_obj_set_style_text_font(sub, &si_yuan_black_icon_14, 0);
    lv_obj_set_style_text_color(sub, lv_color_hex(0x8E8E93), 0);
    lv_obj_align(sub, LV_ALIGN_TOP_MID, 0, 48);

    lv_obj_t *disc = make_text_btn(s_wifi_dlg, DLG_BTN_CX1, DLG_BTN_CY, DLG_BTN_W, DLG_BTN_H,
                                   SDG_T("断开", "Disconnect"), tap_wifi_dlg_disc, NULL,
                                   &s_wifi_dlg_ctx[WIFI_DLG_CTX_DISC]);
    lv_obj_set_style_bg_color(disc, lv_color_hex(DLG_COLOR_DISC), 0);
    /* ⚠️ 按压态也要盖掉 make_text_btn 里那层灰（0x3A3A3C），否则按下去会「变灰」。 */
    lv_obj_set_style_bg_color(disc, lv_color_hex(0xD3342A), LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(disc, DLG_BTN_HIT_PAD);

    lv_obj_t *cancel = make_text_btn(s_wifi_dlg, DLG_BTN_CX2, DLG_BTN_CY, DLG_BTN_W, DLG_BTN_H,
                                     SDG_T("取消", "Cancel"), tap_wifi_dlg_cancel, NULL,
                                     &s_wifi_dlg_ctx[WIFI_DLG_CTX_CANCEL]);
    lv_obj_set_style_bg_color(cancel, lv_color_hex(0x3A3A3C), 0);
    lv_obj_set_ext_click_area(cancel, DLG_BTN_HIT_PAD);

    ESP_LOGI(TAG, "wifi dlg: open for '%s' (Disconnect / Cancel)", (ssid && *ssid) ? ssid : "");
}

/* 重建页内动态区（扫描结果列表）。**只能在 LVGL 线程调用**。
 * ⚠️ 只重建列表，不含底部那枚 Wi-Fi 开关（它在 open_wifi 里建一次就够，见下）。 */
static void wifi_body_rebuild(void)
{
    if (!s_wifi) {
        s_wifi_body = NULL;                    /* 页已关：把悬空句柄一并清掉 */
        s_wifi_list_msg = NULL;                /* 空态文案是 body 的子对象，随之销毁 */
        return;
    }
    /* 🔴 2026-09-27 改造后 open_wifi **不再**预建 s_wifi_body（由本函数负责建）——
     *    旧守卫 `if (!s_wifi_body) return;` 会把「第一次 rebuild」整个弹回去，
     *    真机症状：网络页开了、扫描也报了 N 个网络，**列表区却空空如也**。 */
    if (s_wifi_body) {
        lv_obj_del(s_wifi_body);
    }
    s_wifi_body = NULL;
    s_wifi_list_msg = NULL;      /* 上面 del 已经把空态文案一起删了，句柄必须跟着清 */

    /* 可滚动的列表视口（几何见 WIFI_LIST_* 那一组注释）。
     * 🔴 2026-09-27 改造：为了放得下「最强的 10 个 ssid」，列表区独立成一个纵向滚动容器，
     *    **底部那枚 Wi-Fi 开关挪到它外面**（跟 s_wifi 同级），否则控件会跟着列表一起滚走。
     *    ⚠️ 只开 LV_DIR_VER：横向留给 sdgoods_swipe_back_bind 的「左缘右滑返回设置页」，
     *       一旦允许横向滚动，那个手势就会被吃掉。
     *    ⚠️ 子对象排布用的是**内容坐标**（第 i 行 y = i*WIFI_ROW_PITCH），滚动由视口裁剪，
     *       不是靠平移。 */
    s_wifi_body = lv_obj_create(s_wifi);
    lv_obj_remove_style_all(s_wifi_body);
    lv_obj_set_size(s_wifi_body, 360, WIFI_LIST_H);
    lv_obj_set_pos(s_wifi_body, 0, WIFI_LIST_Y);
    lv_obj_add_flag(s_wifi_body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_wifi_body, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_wifi_body, LV_SCROLLBAR_MODE_OFF);  /* 不画滚动把手 */
    lv_obj_clear_flag(s_wifi_body, LV_OBJ_FLAG_CLICKABLE);   /* 纯容器，点击穿透到页 */
    lv_obj_set_style_bg_opa(s_wifi_body, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(s_wifi_body, 0, 0);
    /* 🔴 2026-10-24：上内边距 = `WIFI_ROW_HIT_PAD`，**不是 0**。
     *    行 0 贴在视口顶（y=90）时，它向外扩的那 3px 会被视口裁掉 ⇒ 有效命中只有 53，
     *    体检器 `{geo!` 报 `eff=266x53 SMALL`（真机 2026-10-24 实拍值）。
     *    给内容加 3px 顶内边距后，行 0 的命中区完整落在 90..145（56）⇒ 判据真绿，
     *    而不是靠放松判据。代价：视口顶部露 3px 页底色（黑 vs 行底 0x1F1F22，看不出来），
     *    露头从 29px 变 26px。
     *    ⚠️ 只加上边距：左右下都是 0，横向几何（行 x=50、宽 260）一个像素都不动。 */
    lv_obj_set_style_pad_top(s_wifi_body, WIFI_ROW_HIT_PAD, 0);

    /* 忙碌（扫描中 / 连接中）时留空，等任务回帖再补列表；
     * 开关关掉时也不列（否则「关掉之后又冒出一堆网络」）。 */
    int rows = 0;
    if (!s_wifi_busy && s_wifi_on) {
        for (int i = 0; i < s_ap_n && i < SDGOODS_WIFI_SCAN_N; i++) {
            wifi_make_row(s_wifi_body, i);
            rows++;
        }
    }

    /* ---- 列表区**空态文案**（用户 2026-09-27 口径，第七次口径同日追加）------------
     * 用户原话：「wifi off 和 Scanning 文案要在列表居中显示」。
     *   · 改前：这两句只出现在标题下面那一小行（y 70..82），而列表区 90..230 是一大片
     *     纯黑 ⇒ 屏上看着像「列表没渲染出来」，而且文案紧贴标题、完全不在视觉重心上。
     *   · 改后：**列表里没有行可显示时**，把这句状态文案摆到列表区**正中**
     *     （父 = s_wifi_body ⇒ LV_ALIGN_CENTER 落在 (180, WIFI_LIST_Y + H/2) ≈ (180,160)），
     *     顶部那行同时隐藏（同一句话不重复出现两遍）。
     *   · 覆盖范围不只是这两句：**凡是「列表为空」的状态**都走这里 —— `Wi-Fi off` /
     *     `Scanning...` / `No network found` / `Scan failed` / `Connect failed`，
     *     因为文案统一来自 `s_wifi_status`（唯一产地 wifi_status_set_idle 等），
     *     不需要、也不允许在这里按状态名分支写死字符串。
     *   · 有行可显示时（正常扫描出结果）本控件不存在，顶部状态行照旧显示
     *     `Connected <ssid>` / `Pick a network` —— 那是「我连上了谁」，与列表正交。
     * 🔴 2026-09-27 第 13 条（用户）：「wifi 关闭的时候，把 wifi 开关放在屏幕中间，
     *    上下左右居中显示，**wifi off 文案删除**」⇒ 上面的覆盖范围**再砍掉一种**：
     *    `s_wifi_on == false` 时**一句文案都不显示**（连这句 `Wi-Fi off` 一起删）。
     *    关掉时整页只剩一枚居中的 OFF 开关（开关位置见 SW_CY_OFF）；顶部状态行本来就靠
     *    下面的 `wifi_status_row_show(rows > 0)` 自动隐藏（关掉时 rows 恒 0）⇒ 两处都空。
     *    ⚠️ 条件是 `s_wifi_on`，**不是**「文案内容」：所以 `Scanning...` /
     *       `No network found` / `Scan failed` 这些「开着但列表为空」的状态照旧居中显示，
     *       第 11 条口径不受影响。 */
    if (rows == 0 && s_wifi_on) {
        s_wifi_list_msg = lv_label_create(s_wifi_body);
        /* ⚠️ 先定字体/颜色再写文本（字体变化会让标签重算宽度，见 open_wifi 里的同款提醒）。 */
        lv_obj_set_style_text_font(s_wifi_list_msg, &si_yuan_black_icon_14, 0);
        lv_obj_set_style_text_color(s_wifi_list_msg, lv_color_hex(0x8E8E93), 0);
        lv_label_set_text(s_wifi_list_msg, s_wifi_status);
        wifi_list_msg_align();
        /* 纯文案：不能吃掉点按 / 滑动（本列表还要能上下滑）。 */
        sdgoods_tap_transparent(s_wifi_list_msg);
        ESP_LOGI(TAG, "wifi list empty -> centered message '%s'", s_wifi_status);
    }
    wifi_status_row_show(rows > 0);

    /* 🔴 2026-09-27：底部那枚 Wi-Fi 开关（Scan 已删）**改由 open_wifi() 建、只建一次**。
     *    它们曾经写在本函数末尾，而本函数在每次扫描 / 连接回来后都会被调用一次
     *    ⇒ 每轮刷新都往 s_wifi 上再叠一枚同坐标、同 ctx 槽的按钮（视觉上看不出来，
     *      实际是对象泄漏 + ctx 复用）。现在这里只负责列表容器。
     *    放 open_wifi 会不会变「僵尸控件」？不会：父对象是 s_wifi，页关了整棵都没。
     * ⚠️ 但新 body 是**后建的**，会盖在弹窗之上 ⇒ 弹窗开着时要把弹窗抬回来。 */
    if (s_wifi_dlg_scrim) {
        lv_obj_move_foreground(s_wifi_dlg_scrim);
    }
    if (s_wifi_dlg) {
        lv_obj_move_foreground(s_wifi_dlg);
    }
}

/* 扫描任务（阻塞，必须派生）→ 结果送回 LVGL 线程重建 */
static void wifi_scan_task(void *p)
{
    (void)p;
    s_ap_n = sdgoods_wifi_scan(s_aps, SDGOODS_WIFI_SCAN_N);
    if (s_ap_n < 0) {
        s_ap_n = 0;
        snprintf(s_wifi_status, sizeof(s_wifi_status), SDG_T("扫描失败", "Scan failed"));
    } else {
        /* 🔴 走统一产地：**已连上就继续显示 Connected <ssid>**，别退化成 "Pick a network"
         *    （用户 2026-09-27 报的正是这个：连上后再进页面又显示「选择网络」）。 */
        wifi_status_set_idle(true);
    }
    s_wifi_busy = false;
    s_wifi_scanned = true;      /* 扫完了（哪怕 0 条）：供状态变化通知里重新判定空闲态文案 */
    ESP_LOGI(TAG, "wifi page: %d network(s) listed", s_ap_n);
    sdgoods_lvgl_post(wifi_refresh_post, NULL);
    /* 🔴 必须自杀，不能掉出函数体：FreeRTOS 的任务函数自然返回会触发
     *    `FreeRTOS Task "wifi_scan" should not return, Aborting now!` ⇒ abort() ⇒ 复位。
     *    （2026-09-27 真机抓到：扫描任务跑完立刻重启，日志停在
     *      "wifi page: N network(s) listed" 之后那一瞬。） */
    vTaskDelete(NULL);
}

/* 「这次为什么没连上」的**唯一产地**（网络页状态行 + 键盘页底部行共用）。
 *
 * 🔴 分档依据是平台层 `sdgoods_wifi_fail_reason()`（= 断开事件的**真实 reason**），
 *    **不是**"这次是不是从键盘页发起的"。后者正是 2026-10-13 报障的原文症状：
 *      旧代码 `if (s_kb_pw) 写"密码错误"` —— 只要用户从密码键盘点了 OK，失败就一律
 *      报"密码错误"，于是「扫不到这个网(201)」「AP 拒绝认证(202)」「收不到信号(200)」
 *      「已经回滚回旧网」全被说成"密码错了"。用户只会反复改密码，最后靠关 Wi-Fi 开关自救。
 *
 * ⚠️ 文案长度两处都要放得下：
 *    · 键盘页底部那行是**定宽 160px + `LV_LABEL_LONG_DOT` 恒单行**（见 open_kb_page，
 *      v2.0.111 就是为它把 `"Bad password / not in range"`(182.7px) 缩成 `"Bad password"`）
 *      ⇒ 这里每一档都必须 ≤160px；
 *    · 网络页状态行是**单行、自适应宽、每次重新居中**（`wifi_status_relayout`），
 *      屏宽 360 ⇒ 中英混排别超过约 20 个中文字宽。
 * 传 0（没有 reason 记录：超时 / 瞬态错误，压根没收到断开事件）⇒ 兜底"连接失败"。
 *
 * 为什么不用 `wifi_reason_txt()`（sdgoods_wifi.c 那张表）：那张是**给串口日志看的**，
 * 带括号解释、全中文、长度不设限；这里是给**屏上**看的，两套目标不同，强行共用会
 * 让某一边变差（要么日志丢信息，要么屏上溢出）。 */
static const char *wifi_fail_verdict(int reason)
{
    switch (reason) {
        case 15:                                   /* 4WAY_HANDSHAKE_TIMEOUT */
        case 23:                                   /* 802_1X_AUTH_FAILED */
            return SDG_T("密码错误", "Bad password");          /* 56 / 84 px */
        case 202:                                  /* AUTH_FAIL：AP 拒绝认证 */
            return SDG_T("认证被拒", "Auth rejected");          /* 56 / 91 px */
        case 18:                                   /* INVALID_GROUP_CIPHER */
        case 19:                                   /* INVALID_PAIRWISE_CIPHER */
            return SDG_T("加密方式不符", "Security type");      /* 84 / 91 px */
        case 200:                                  /* BEACON_TIMEOUT */
        case 201:                                  /* NO_AP_FOUND */
        case 204:                                  /* HANDSHAKE_TIMEOUT */
        case 205:                                  /* CONNECTION_FAIL */
            return SDG_T("找不到该网络", "Not found");          /* 84 / 63 px */
        case 2:                                    /* AUTH_EXPIRE */
        case 4:                                    /* DISASSOC_INACTIVITY */
        case 8:                                    /* DISASSOC_LEAVE */
        case 207:                                  /* ROAMING */
            return SDG_T("网络已断开", "Disconnected");         /* 70 / 84 px */
        default:
            return SDG_T("连接失败", "Failed");                 /* 56 / 42 px */
    }
}

/* 连接任务（阻塞，必须派生）→ 结果送回 LVGL 线程刷新两页 */
static void wifi_connect_task(void *p)
{
    (void)p;
    char pass[SDGOODS_WIFI_PASS_MAX + 1];
    pass[0] = '\0';
    if (s_kb_pw) {
        strlcpy(pass, s_kb_buf, sizeof(pass));
    }
    /* 🔴 换网的「自动断开旧网」**全部交给 sdgoods_wifi_connect()**（2026-10-01）。
     *    这里原来自己先 sdgoods_wifi_disconnect() 一次 —— 看着稳妥，实际**有害**：
     *    它给守望挂上 s_user_off 封条，而 connect() 一进来就把封条解掉，紧接着那次
     *    DISCONNECTED 事件到达时快跳已经处于"可以出手"状态 ⇒ 拿旧网把 STA 抢回去
     *    （正是「连着 A 时连不上 B」的根因，见 sdgoods_wifi.c 的 on_wifi_event）。
     *    平台层现在在 s_connecting 这面旗子的保护下做同一件事，而且失败会**自动回滚**
     *    到旧网 ⇒ 这一整段删掉，别再各自实现一遍。 */
    const char *old = sdgoods_wifi_conn_ssid();
    if (old && *old && strcmp(old, s_wifi_target) != 0) {
        ESP_LOGI(TAG, "wifi: switching '%s' -> '%s' (platform handles disconnect + rollback)",
                 old, s_wifi_target);
    } else if (old && *old) {
        ESP_LOGI(TAG, "wifi: reconnecting same ssid '%s'", old);
    }

    /* 开放网络传 NULL：sdgoods_wifi_connect 里 pass 为空即按开放网络处理。 */
    const esp_err_t r = sdgoods_wifi_connect(s_wifi_target, s_kb_pw ? pass : NULL);
    s_wifi_conn_ok = (r == ESP_OK);

    if (r == ESP_OK) {
        /* 🔴 开发底线：凭据只落高 16M 的 appdata，**绝不写 NVS**（见 docs/RED_LINE.md）。
         *    这一步顺带把 (ssid, pass) 并入多 SSID 密码库（nets.cfg）⇒ 以后点这个网络，
         *    密码框里就能看到这次输入的密码（用户 2026-09-28 第 15 条）。 */
        sdgoods_appdata_wifi_cred_save(s_wifi_target, s_kb_pw ? pass : "");
        snprintf(s_wifi_status, sizeof(s_wifi_status), "Connected %s", s_wifi_target);
        if (s_kb_pw) {
            snprintf(s_kb_status_txt, sizeof(s_kb_status_txt), SDG_T("已连接", "Connected"));
        }
    } else {
        /* 🔴 2026-10-01：平台层在换网失败时**当场回滚**到旧网 ⇒ "失败"有两种，
         *    文案必须分开，否则用户看到 "Connect failed" 而屏上明明有网（还显示着
         *    旧网的名字和高亮），会当成 bug 报过来。
         * 🔴 2026-10-13 再补一层：**把"为什么没连上"也说准**（原因来自平台层在回滚
         *    之前快照下来的真实 reason，见 sdgoods_wifi.c 的 sdgoods_wifi_fail_reason）。
         *    分档表在 wifi_fail_verdict()，两处文案共用同一份，不会一个说"密码错误"、
         *    另一个说"找不到该网络"。 */
        const char *fr_ssid = NULL;
        const int   fr      = sdgoods_wifi_fail_reason(&fr_ssid);
        const char *now     = sdgoods_wifi_conn_ssid();
        const bool  back    = sdgoods_wifi_is_connected() && now && *now &&
                              strcmp(now, s_wifi_target) != 0;
        if (back) {
            /* 回滚成功 ⇒ 状态行先说"现在在哪"，原因前置（两段都短，屏宽 360 放得下：
             * 最长一档 `加密方式不符，已回到 <8 字符 SSID>` ≈ 190 px）。 */
            snprintf(s_wifi_status, sizeof(s_wifi_status),
                     SDG_T("%s，已回到 %s", "%s, back to %s"),
                     wifi_fail_verdict(fr), now);
        } else {
            /* 真的离线了 ⇒ 状态行就是那句"为什么"。 */
            snprintf(s_wifi_status, sizeof(s_wifi_status), "%s", wifi_fail_verdict(fr));
        }
        /* 取证行：reason 的**数字**要留着 —— 文案会随语言/口径改，数字不会。
         * 判据：换网失败时这一行的 reason 必须等于日志里那条 `disconnected (reason=N)`。 */
        ESP_LOGW(TAG, "wifi connect '%s' failed (%s): reason=%d verdict='%s', back_to='%s'",
                 s_wifi_target, esp_err_to_name(r), fr, wifi_fail_verdict(fr),
                 back ? now : "-");
        (void)fr_ssid;   /* 只用于自证：失败的那个 SSID 就是 s_wifi_target（见上面日志） */
        if (s_kb_pw) {
            /* 🔴🔴 v2.0.111：`"Bad password / not in range"`（**182.7px**）→ **`"Bad password"`**（92.4px）。
             *    原因：键盘底部那行现在是**恒单行**（`LV_LABEL_LONG_DOT`，定宽 160）——见
             *    open_kb_page 里 s_kb_status 那段。182.7 > 160 ⇒ 旧文案会折成两行、压住末排键
             *    (255..302) 6px（用户 2026-10-04 报障「下方提示词要被键盘压住了」）。
             *    🔴 2026-10-13：这里**不再**无条件写"密码错误" —— 改成按真实 reason 分档
             *    （每一档都 ≤160px，逐个核过，见 wifi_fail_verdict 的表）。
             *    网络页那行 `s_wifi_status` 同时给出"现在在哪个网"，两行不重复也不冲突。 */
            snprintf(s_kb_status_txt, sizeof(s_kb_status_txt), "%s", wifi_fail_verdict(fr));
        }
    }
    s_wifi_busy = false;
    sdgoods_lvgl_post(wifi_refresh_post, NULL);
    vTaskDelete(NULL);          /* 同上：任务函数必须自杀，见 wifi_scan_task */
}

/* 两页共用的刷新：键盘页开着且刚连上 ⇒ 收起键盘回到网络页看结果。 */
static void wifi_refresh_post(void *p)
{
    (void)p;
    /* 🔴 **先**刷新「已存密码」清单：下面的 wifi_body_rebuild() 要按它决定每行画不画钥匙。
     *    连成功时 cred_save 已经把这条并入库 ⇒ 这里能立刻反映最新状态（钥匙当轮出现）。 */
    wifi_saved_ssids_refresh();
    if (s_kb && s_wifi_conn_ok) {
        s_wifi_conn_ok = false;
        lv_obj_del(s_kb);
        s_kb = NULL;
        s_kb_field = NULL;
        s_kb_status = NULL;
        s_kb_hint = NULL;
        s_kb_pad[0] = s_kb_pad[1] = NULL;
    }
    /* 🔴 走 wifi_status_flush()（= set_text + 重居中），**不**在这里裸调 set_text：
     *    连上后文案从 "Scanning..."/"Not connected" 变成宽的 "Connected <ssid>"，
     *    只写文本会让标签停在旧锚点上、看着偏左（用户 2026-09-27 反馈的那条）。 */
    if (s_wifi) {
        wifi_status_flush();
    }
    if (s_wifi) {
        wifi_body_rebuild();
    }
    kb_refresh();
}

/* ============================================================================
 * 验收专用：把「换网失败」这条**真实 UI 路径**搬到串口上来（`{wff:<ssid>!`）
 * ==========================================================================*/
/* 🔴 为什么需要它：用户 2026-10-13 报的原话是「会**显示密码错误**」—— 要证伪它，
 *    光有 `sdgoods_wifi.c` 记下 `reason=201` 是不够的（那只证明"输入侧"对了），
 *    必须拿到**屏上那一句**的逐字证据。
 *    而键盘那条路（点网络行 → 输密码 → OK）没有顺手的无人手入口：密码页的合成点按
 *    要逐键敲，还得先把一个"扫不到的 ssid"整个敲进去。
 *    这里换一条**等价**的路 —— 原样复刻 `kb_ok()` 的后半段：
 *        s_wifi_target ← ssid → s_kb_status_txt 置"正在连接…" → xTaskCreate(wifi_connect_task)
 *    ⇒ `wifi_connect_task` 的失败分支**一字不改地**真跑一遍，于是
 *    ① 它自己打的那行
 *          wifi connect '<ssid>' failed (…): reason=N verdict='<屏上那句话>', back_to='…'
 *       就是屏上文案的**逐字**证据（`verdict` 与两处 snprintf 用的是同一个
 *       `wifi_fail_verdict(fr)` 返回值，不是"照着抄一份"）；
 *    ② 网络页状态行也被**真实**写了一遍 ⇒ 截图看到的就是用户会看到的那一屏。
 * ⚠️ 延时 4s 再起连接任务：`open_wifi()` 的"进页即扫"跑完会走 `wifi_status_set_idle()`
 *    **无条件重写**状态行（见那个函数头的血泪说明）⇒ 抢在它前面写失败文案会被盖掉。
 *    实测扫描 2~4s，等 4s 稳妥。
 * ⚠️ 参数 ssid 里**不能有** BSP 控制台保留字（`? s S X R`，见 sdgoods_console.c）：
 *    本机那个真网就叫 `S26U`，写进命令行会被吃掉两个字符。假网用 `NOPEAP` 这类安全串。
 * ⚠️ `s_kb_pw` 置 true 只是为了让键盘那行也走真实分支；键盘没开时 kb_refresh() 自身
 *    no-op（不会凭空弹页）。
 * 纯验收钩子：不改任何正常路径，重启即失效。 */
static char s_dbg_fail_ssid[SDGOODS_WIFI_NAME_MAX + 1];

static void dbg_fail_connect_task(void *p)
{
    (void)p;
    /* ⚠️ 等"进页即扫"**真的收工**再起连接：`s_wifi_busy` 是扫描/连接共用的互斥旗，
     *    扫描实测 5~6s ⇒ 固定 4s 延时必然撞上它。2026-10-13 第一版就是这么哑的，
     *    设备原话：`W cc: dbg fail connect: wifi busy -> skip`（然后整段没动静，
     *    脚本那边表现成"失败判定行没出现"，很容易被误读成实现坏了）。
     *    轮询等空还顺带保证顺序对：「扫描结束写的空闲文案」排在「失败文案」**之前**。 */
    for (int i = 0; i < 100 && s_wifi_busy; i++) {      /* 最多 20s */
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (s_wifi_busy) {
        ESP_LOGW(TAG, "dbg fail connect: wifi still busy after 20s -> skip");
        vTaskDelete(NULL);
        return;
    }
    s_wifi_busy = true;
    s_wifi_conn_ok = false;
    snprintf(s_kb_status_txt, sizeof(s_kb_status_txt), SDG_T("正在连接…", "Connecting..."));
    if (xTaskCreate(wifi_connect_task, "wifi_conn", 6144, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "dbg fail connect: wifi_conn task create FAILED");
        s_wifi_busy = false;
    }
    vTaskDelete(NULL);
}

static void dbg_fail_open_async(void *p)
{
    (void)p;
    sdgoods_cc_close();
    sdgoods_cc_open();
    open_set();
    open_wifi();                          /* 进页即扫 */
    strlcpy(s_wifi_target, s_dbg_fail_ssid, sizeof(s_wifi_target));
    s_kb_pw = true;
    ESP_LOGW(TAG, "dbg fail connect: target='%s' (starts in 4s, after the entry scan settles)",
             s_wifi_target);
    if (xTaskCreate(dbg_fail_connect_task, "dbg_fail", 3072, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "dbg fail connect: task create FAILED");
    }
}

void sdgoods_cc_debug_connect_fail(const char *ssid)
{
    if (!ssid || !*ssid) {
        return;
    }
    strlcpy(s_dbg_fail_ssid, ssid, sizeof(s_dbg_fail_ssid));
    sdgoods_lvgl_post(dbg_fail_open_async, NULL);
}

/* ---- 平台层的「连接状态变化」通知 → 刷网络页（用户 2026-09-28 口径）------------
 * 原话：「ip 要真的连接上才会显示出来，不能显示之前的 ip」。
 * 为什么单靠 wifi_status_flush() 不够：那个函数只在**页面自己的动作**里被调
 * （进页 / 扫完 / 连上 / 开关翻转 / 弹窗断开）⇒ **自发掉线**（AP 关了、走出范围、
 * 路由器重启）或**自动重连成功**时没有任何人来刷这一页，屏上就留着上一次的地址。
 * ⇒ 平台层在状态真的翻转时回调（见 sdgoods_wifi.h），这里只做两件事：重新判定文案 + 整页刷新。
 * 🔴 回调运行在 **Wi-Fi 事件任务**里（不是 LVGL 线程）⇒ 只能投递，绝不能碰 LVGL 对象。 */
static void wifi_state_changed_async(void *p)
{
    (void)p;
    if (!s_wifi) {
        return;                 /* 网络页没开 ⇒ 没有要刷的东西（主页徽标另有其路） */
    }
    /* 🔴 必须**重新判定文案**，不能只重画 s_wifi_status 里那份缓存：
     *    掉线时缓存还停在 "Connected <ssid>"，只重画就成了「IP 已藏起来、
     *    上面却还写着已连接」—— 正是用户要消掉的那种不一致。
     *    判定走唯一产地 wifi_status_set_idle()；「扫描是否已出结果」用 s_wifi_scanned
     *    （不能用 s_ap_n > 0 近似：真扫到 0 个网络时也该显示 "No network found"）。 */
    wifi_status_set_idle(s_wifi_scanned);
    wifi_refresh_post(NULL);
}

/* ---- #284（2026-10-08）：autoconnect 连上也要把「上一次连上的网」落盘 --------------
 * 缺口：`cred.cfg` 全工程**只有「控制中心手动连成功」那一条路会写**（wifi_connect_task）。
 *   开机 autoconnect 连上了却不落盘 ⇒ cred.cfg 停在**更早**那个网。
 *   而两个消费方都直接读它的第 0 条（`sdgoods_wifi_creds_cb()` 的兜底候选 / 平台层的
 *   守望轮转起点）⇒ 隐藏 SSID、或扫描不可见的场景下**永远试不到真正在用的那个网**。
 *   `known_promote()`（#283）已经把**本次开机内**的顺序修对了，但它明确只动内存 ⇒
 *   跨重启仍是错的，那正是本函数要补的另一半。
 *
 * 🔴 为什么必须"投递"、不能当场写：
 *   本回调跑在 **Wi-Fi 事件任务**里，其栈只有 `CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE`
 *   = 2304 B，而落盘要 mount FAT + `fopen/fprintf` + 重写 `nets.cfg` ⇒ 只能投递。
 *   ⇒ 走 `sdgoods_lvgl_post()`（本工程跨任务投递到 LVGL 线程的**唯一**入口），与上面那条
 *     刷新共用同一个机制、同一条线程：**不新建任务、不占 `.bss`**（栈不够那条红线见
 *     MEMORY：内部 RAM 碎片化，静态栈数组互相挤 ⇒ 控制台全哑）。
 *
 * 🔴 两条「别把它变成 flash 磨损源」的护栏：
 *   ① **只在与 cred.cfg 现存首项不同时才写** —— 无条件写的话，掉线重连抖动会把擦写次数
 *      白白烧掉，而绝大多数时候它本来就是对的；
 *   ② **拿不到密码就不写** —— 宁可不写，也不要把一条空密码的网扶成"上次连上的"。 */
static void wifi_cred_commit_async(void *p)
{
    (void)p;
    const char *cur = sdgoods_wifi_conn_ssid();
    if (!cur || !*cur) {
        return;                     /* 已经掉线了 —— 此刻它不算"上次连上的网" */
    }

    /* ① 与盘上现存那条比：一样就什么都不做（护栏 ①） */
    char old[SDGOODS_WIFI_NAME_MAX + 1];
    char old_pass[SDGOODS_WIFI_PASS_MAX + 1];
    if (sdgoods_appdata_wifi_cred_load(old, sizeof(old), old_pass, sizeof(old_pass)) &&
        strcmp(old, cur) == 0) {
        return;
    }

    /* ② 密码从多网库（nets.cfg）取 —— autoconnect 用的就是它，正常必然取得到 */
    char pass[SDGOODS_WIFI_PASS_MAX + 1];
    pass[0] = '\0';
    if (!sdgoods_appdata_wifi_net_load(cur, pass, sizeof(pass))) {
        ESP_LOGW(TAG, "cred commit skipped: no password for '%s' in the net store "
                      "(cred.cfg stays '%s')", cur, old[0] ? old : "(empty)");
        return;
    }

    if (sdgoods_appdata_wifi_cred_save(cur, pass)) {
        /* 🎯 这条日志**自己就是本修复的判据**：`was '<旧>'` 与 `'<新>'` 不同 ⇒ 确实发生了
         *    纠正。验收要求出现它，且随后 cred.cfg 首项 == 当前连上的网（任务 #284 判据）。 */
        ESP_LOGI(TAG, "cred.cfg promoted to the live network: '%s' (was '%s')",
                 cur, old[0] ? old : "(empty)");
    } else {
        /* 写失败**必须留痕**（appdata 拿不到 / 空间满）—— 静默会让"没落盘"看起来
         * 与"没触发"一模一样，而这正是本工程反复栽的那类失效。 */
        ESP_LOGW(TAG, "cred.cfg NOT promoted: save('%s') failed (was '%s')",
                 cur, old[0] ? old : "(empty)");
    }
}

static void on_wifi_state_change(bool connected)
{
    /* 事件任务上下文：只打日志 + 投递（日志里带上当前地址，便于串口判读究竟有没有地址）。 */
    ESP_LOGI(TAG, "wifi state -> %s (ssid='%s', ip='%s')",
             connected ? "connected" : "down",
             sdgoods_wifi_conn_ssid(), sdgoods_wifi_ip_str());
    sdgoods_lvgl_post(wifi_state_changed_async, NULL);
    /* 🔴 #284：连上就把「上一个连上的网」落盘（只投递，理由见 wifi_cred_commit_async）。
     *    掉线那一次**不投** —— 此刻根本没有"连上的网"可言。 */
    if (connected) {
        sdgoods_lvgl_post(wifi_cred_commit_async, NULL);
    }
}

/* ---- 调试：用**盘上已存的凭据**重连一次（复现「连 A 再连 B」）------------------
 * 用户 2026-09-27 反馈：连上 A 之后又连 B，列表里 B 不变绿、上面也不显示 B。
 * 根因是平台层的事件竞态（见 sdgoods_wifi.c 的 on_ip_event）；修好之后**必须有能在
 * 真机上跑出「第二次连接」的入口**，否则这条修复无法验收：
 *   · 开机自动连是**第一次**连接 ⇒ 不产生 DISCONNECTED 事件 ⇒ 旧 bug 不复现；
 *   · 本入口用盘上凭据再连一次，而 sdgoods_wifi_connect() 内部**总是**先
 *     esp_wifi_disconnect() ⇒ 必然产生一次 DISCONNECTED，正是触发条件。
 * 期望串口日志：
 *   `cc: wifi reconnect: '<ssid>' (forced DISCONNECTED -> GOT_IP)`
 *   `sdgoods_wifi: disconnected (reason=...)`      ← 旧的那条被甩掉
 *   `sdgoods_wifi: got ip, ap='<ssid>'`            ← ⚠️ 这里必须**有名字**（旧版是空串）
 *   `cc: wifi status: Connected <ssid>`
 * 屏上：该行 ssid 染主题色 + 状态行 "Connected <ssid>"。
 * 盘上没凭据（从没连过任何网络）时只打一行 warn，什么都不动。 */
static void wifi_reconnect_task(void *p)
{
    (void)p;
    /* 先等「进页即扫」那个扫描任务收工：同一个 wifi 驱动不能同时 scan + connect。 */
    for (int i = 0; i < 60 && s_wifi_busy; i++) {
        vTaskDelay(pdMS_TO_TICKS(200));
    }

    char ssid[SDGOODS_WIFI_NAME_MAX + 1];
    char pass[SDGOODS_WIFI_PASS_MAX + 1];
    ssid[0] = '\0';
    pass[0] = '\0';
    if (!sdgoods_appdata_wifi_cred_load(ssid, sizeof(ssid), pass, sizeof(pass)) || !ssid[0]) {
        ESP_LOGW(TAG, "reconnect: no saved credential -> nothing to do (connect once first)");
    } else {
        ESP_LOGI(TAG, "wifi reconnect: '%s' (forced DISCONNECTED -> GOT_IP)", ssid);
        s_wifi_busy = true;
        const esp_err_t r = sdgoods_wifi_connect(ssid, pass[0] ? pass : NULL);
        if (r == ESP_OK) {
            snprintf(s_wifi_status, sizeof(s_wifi_status), SDG_T("已连接 %s", "Connected %s"), ssid);
        } else {
            /* ⚠️ 静默重连失败**不再置任何标志**（原 s_cred_pw_rejected 已随第 15 条删除）：
             *    用户下次点这个网络会进密码页、并看到预填的旧密码 ⇒ 当场改掉即可。 */
            snprintf(s_wifi_status, sizeof(s_wifi_status), SDG_T("连接失败", "Connect failed"));
            ESP_LOGW(TAG, "reconnect '%s' failed: %s", ssid, esp_err_to_name(r));
        }
    }
    s_wifi_busy = false;
    sdgoods_lvgl_post(wifi_refresh_post, NULL);
    vTaskDelete(NULL);      /* 任务函数必须自杀，见 wifi_scan_task */
}

/* 由 LVGL 线程调用（见 debug_open_wifi_reconnect_async）。 */
static void wifi_reconnect_start(void)
{
    if (!s_wifi_on) {
        ESP_LOGW(TAG, "reconnect: Wi-Fi switch is OFF -> skip");
        return;
    }
    if (xTaskCreate(wifi_reconnect_task, "wifi_reconn", 4096, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "wifi_reconn task create FAILED (internal free=%u)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    }
}

/* 点按回调只投递动作（见 WIFI_DEFER 的说明），真正的实现在下面的 *_impl。 */
static void tap_wifi_row(void *ud)
{
    if (!ud) {
        return;
    }
    WIFI_DEFER(WACT_ROW, ((const wifi_row_ud_t *)ud)->idx);
}

/* 🔴 2026-09-27 已删除 `tap_wifi_scan_btn`（Scan 按钮的点按回调）——
 *    用户口径「scan按钮删除，返回再进wifi页重新扫描」⇒ 该按钮不存在了，
 *    重扫只由 open_wifi() 的「进页即扫」触发（那次直调 *_impl，不经过点按守卫）。
 *    ⚠️ `tap_wifi_scan_btn_impl` 与 `WACT_SCAN` 都要保留：前者仍被进页路径调用，
 *       后者是重连任务（'W' / which=9）走的那条异步路径。
 *    教训：当年的 `tap: Scan button (callback reached)` 日志是为了分辨「没点到」与
 *       「点到了被判成滑动」——**按钮没了，这类日志也就没有存在意义**，
 *       但别顺手把 `scan ignored: busy` / `starting task` 也删了，
 *       它们在进页即扫这条路径上仍然是唯一的可判读事实。 */

static void tap_wifi_sw_btn(void *ud)
{
    (void)ud;
    ESP_LOGI(TAG, "tap: Wi-Fi switch (callback reached)");
    WIFI_DEFER(WACT_SW, 0);
}

static void tap_wifi_dlg_disc(void *ud)
{
    (void)ud;
    WIFI_DEFER(WACT_DLG_DISC, 0);
}

/* 取消（Cancel 按钮 / 点弹窗外）：只关窗，**不动 Wi-Fi 状态**。
 * ⚠️ 仍走 WIFI_DEFER 投递而不是直接 wifi_dlg_close()：关窗要 lv_obj_del()，
 *    在 LV_EVENT_CLICKED 回调里同步删掉「当前正在被点的对象树」会破坏 indev 状态。 */
static void tap_wifi_dlg_cancel(void *ud)
{
    (void)ud;
    WIFI_DEFER(WACT_DLG_CANCEL, 0);
}

static void tap_kb_key(void *ud)
{
    const kb_meta_t *m = (const kb_meta_t *)ud;
    if (!m) {
        return;
    }
    /* 🔴 这里在 tap 上下文里（console/LVGL 事件回调），**不能碰 LVGL 对象**：
     *    连坐标读取都不做了 —— 屏幕上那行「键名 @ 上报坐标」的回显已按用户口径删除，
     *    排障改看串口：kb_apply / kb slide 两条日志都带 (x,y) 与命中的键。 */
    WIFI_DEFER(WACT_KB, m->row * 100 + m->col);   /* 行 0..4、列 0..9 ⇒ 可无损往返 */
}

/* 上面 7 个回调的**统一落地点**：lv_async_call 会在本拍结束后、下一次 lv_task_handler
 * 里跑，此时 indev 的 act_obj / pressed 状态已经收干净，建 / 删整棵对象树都安全。
 * ⚠️ s_wifi_act 只有一格（不是队列）：同帧内连点两次只会保留最后一次，这符合直觉
 *    （同一帧里连按同一个控件没有意义），也不至于让 indev 回调里出现重入。 */
static void wifi_tap_deferred(void *p)
{
    (void)p;
    const wifi_act_t act    = s_wifi_act;
    const int        arg    = s_wifi_act_arg;
    s_wifi_act     = WACT_NONE;
    s_wifi_act_arg = 0;

    switch (act) {
    case WACT_ROW:        tap_wifi_row_impl(arg);                  break;
    case WACT_SCAN:       tap_wifi_scan_btn_impl();                break;
    case WACT_KB:         kb_apply_kb_tap(arg / 100, arg % 100);   break;
    case WACT_SW:         tap_wifi_sw_impl();                      break;
    case WACT_DLG_DISC:   tap_wifi_dlg_disc_impl();                break;
    case WACT_DLG_CANCEL: ESP_LOGI(TAG, "wifi dlg: cancel (no change)");
                          wifi_dlg_close();                        break;
    default:              break;                                   /* WACT_NONE：没有待办 */
    }
}

static void tap_wifi_row_impl(int idx)
{
    if (idx < 0 || idx >= s_ap_n) {
        return;
    }
    const sdgoods_wifi_ap_t *ap = &s_aps[idx];
    ESP_LOGI(TAG, "tap: wifi row '%s' (secure=%d, rssi=%d)", ap->ssid, ap->secure, ap->rssi);

    /* 🔴 用户 2026-09-27 口径：「点击已经连接的网络，弹窗可以选择断开网络」。
     *    ⇒ 点**当前已连上的那一行**不再走「输密码重连」，而是弹确认框给断开。
     *    判定用 sdgoods_wifi_conn_ssid()（STA 没拿到 IP 时返回空串，天然不误命中），
     *    与 wifi_make_row() 里画主题色高亮用的是**同一个判据**，两处必须一致。 */
    const char *cur = sdgoods_wifi_conn_ssid();
    if (cur && *cur && strcmp(cur, ap->ssid) == 0) {
        ESP_LOGI(TAG, "tap: wifi row '%s' is the live connection -> disconnect dialog", ap->ssid);
        wifi_dlg_open(ap->ssid);
        return;
    }

    strlcpy(s_wifi_target, ap->ssid, sizeof(s_wifi_target));

    if (ap->secure) {
        /* 🔴 用户 2026-09-28 第 15 条：「wifi 连接 ssid a，然后再连接 ssid b，然后再点击
         *    ssid a 进去应该可以看到之前输入的密码，然后点 ok 又可以连接 ssid a」
         *    ⇒ 点**任何**加密网络都进密码页，并从**多 SSID 密码库**
         *      （/appdata/wifi/nets.cfg，见 sdgoods_appdata_wifi_net_load）把该 ssid 记过的
         *      密码**预填**进输入框：
         *        · 记过 ⇒ 用户一眼看到上次用的那个密码，点 OK 即连，不用重输；
         *        · 没记过 ⇒ 空框，正常输入。
         *  ⚠️ 本版**取代**了 2026-09-27 的「记住的直接连、不弹键盘」：那条口径的本意是
         *     「不用重新输入密码」，现在密码已经填在框里、点一下 OK 就行，同样满足；
         *     而「开关打开时的静默重连」仍走 wifi_reconnect_start()（不弹键盘，见
         *     tap_wifi_sw_impl）⇒ 第 12 条的行为不受影响。
         *  ⚠️ 读盘（FAT）在 LVGL 线程里做没问题：同页的 wifi_enabled_load() 也是这么读的，
         *     这个文件不到 1KB。 */
        char cp[SDGOODS_WIFI_PASS_MAX + 1];
        cp[0] = '\0';
        const bool known = sdgoods_appdata_wifi_net_load(ap->ssid, cp, sizeof(cp));
        ESP_LOGI(TAG, "wifi row '%s': password page (saved=%d)", ap->ssid, (int)known);
        /* 🔴 加密网络：**直接进密码页**，不再先走一层「Wi-Fi Name」（用户 2026-09-27 口径：
         *    「点击 ssid 应该是进入输入密码」）。preset 只当标题下的说明文字（「给哪个网络
         *    输密码」），密码本体走第三个参数 —— 两者分开传，才不会像旧实现那样把 SSID
         *    前缀混进密码缓冲区。输完按 OK 即连接，见 kb_ok()。 */
        open_kb(true, ap->ssid, known ? cp : NULL);
        return;
    }
    /* 开放网络：不弹键盘，直接连。 */
    s_wifi_busy = true;
    wifi_body_rebuild();
    /* 同上：任务创建失败必须把 busy 放回去，否则后面的按钮全部被静默挡掉。 */
    if (/* ⚠️ 栈 4096 → 6144（2026-10-01）：换网失败要当场回滚，回滚里 known_refresh()
 *    一张 8×(33+65)≈800B 的凭据表，加上 connect_raw 的 wifi_config_t 与日志格式化，
 *    4096 只剩不到 1.5KB ⇒ 栈溢出是**随机崩溃**，直接给足（与 autoconnect 同规格）。 */
    xTaskCreate(wifi_connect_task, "wifi_conn", 6144, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "wifi_conn task create FAILED (internal free=%u) -> recover busy flag",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        s_wifi_busy = false;
        snprintf(s_wifi_status, sizeof(s_wifi_status), SDG_T("连接失败", "Connect failed"));
        wifi_status_flush();
        wifi_body_rebuild();
    }
}

static void tap_wifi_scan_btn_impl(void)
{
    /* 🔴 开关关着时不再扫描，并**明确回一条状态**（用户口径的开关语义）。 */
    if (!s_wifi_on) {
        ESP_LOGW(TAG, "scan ignored: Wi-Fi switch is OFF");
        wifi_status_set_idle(false);
        wifi_status_flush();
        return;
    }
    if (s_wifi_busy) {
        /* 🔴 这一行是为了把「进页后列表一直空着」变成可判读的事实：
         *    busy 卡住时这里是**静默** return 的，屏上什么都不变、串口也不出声
         *    ⇒ 只能靠这行日志定性（用户 2026-09-27 报「Scan 按了没反应」时就吃过这个亏；
         *      删掉 Scan 按钮后，「进页即扫」是唯一入口，更需要这条日志）。
         *    busy 的唯一来源是「上一个扫描 / 连接任务还没回来」。 */
        ESP_LOGW(TAG, "scan ignored: busy (a scan/connect task is still running)");
        return;
    }
    s_wifi_busy = true;
    snprintf(s_wifi_status, sizeof(s_wifi_status), SDG_T("正在扫描…", "Scanning..."));
    wifi_status_flush();
    wifi_body_rebuild();
    ESP_LOGI(TAG, "tap: wifi scan (starting task)");
    /* 🔴 必须查 xTaskCreate 的返回值：失败（内部 RAM 不够）时任务根本没起来，
     *    `s_wifi_busy` 就**永久停在 true** ⇒ 之后每次「进页即扫」都被 busy 挡掉、
     *    列表永远空白，屏上却看不出任何异常。
     *    （本工程内部 DMA/RAM 一向紧张，4KB 栈的任务创建失败并非不可能。） */
    if (xTaskCreate(wifi_scan_task, "wifi_scan", 4096, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "wifi_scan task create FAILED (internal free=%u) -> recover busy flag",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        s_wifi_busy = false;
        snprintf(s_wifi_status, sizeof(s_wifi_status), SDG_T("扫描失败", "Scan failed"));
        wifi_status_flush();
        wifi_body_rebuild();
        return;
    }
}

/* 底部 Wi-Fi 开关：翻转 → 落盘 → 断开/扫描。
 * 落盘走 sdgoods_appdata_wifi_enabled_save()（/appdata/wifi/on.cfg，见开发底线），
 * 开机自动重连由 app_sdk.c 的 sdgoods_wifi_cred_cb() 读同一个文件门控。 */
static void tap_wifi_sw_impl(void)
{
    s_wifi_on = !s_wifi_on;
    ESP_LOGI(TAG, "tap: wifi switch -> %s", s_wifi_on ? "ON" : "OFF");
    if (!sdgoods_appdata_wifi_enabled_save(s_wifi_on)) {
        ESP_LOGW(TAG, "wifi switch state NOT saved (appdata unavailable)");
    }
    if (!s_wifi_on) {
        /* 关：先断开，再清列表（否则旧结果留在屏上，像「还连着」）。 */
        sdgoods_wifi_disconnect();
        s_ap_n = 0;
        wifi_status_set_idle(false);
        wifi_status_flush();
        wifi_switch_refresh();
        wifi_body_rebuild();
        return;
    }
    /* 开：状态先回「未连接」，再立刻扫一次把列表填回来（体验上等价于手机上打开 Wi-Fi）。 */
    wifi_status_set_idle(false);
    wifi_status_flush();
    wifi_switch_refresh();
    wifi_body_rebuild();
    tap_wifi_scan_btn_impl();
    /* 🔴 用户 2026-09-27 反馈：「关了 wifi 再打开，之前连接的 ssid 又要重新输入密码，
     *    应该要记住上一次连接记录」⇒ 开关一打开就用**盘上记住的凭据**把上次那个网络接回来。
     *  ⚠️ 顺序：放在「进页即扫」**之后**。重连任务自己会先等 `s_wifi_busy` 落地
     *     （扫描与连接不能并行用 wifi 驱动），所以放前面也只是白等；
     *     放后面则列表先出来，用户看到的是「列表 + 正在连回来」，而不是一片空白。
     *  ⚠️ 盘上没凭据（从没连过任何网络）时它只打一行 warn 什么都不做，所以无需先判断。 */
    wifi_reconnect_start();
}

/* 弹窗里的 Disconnect：断当前连接。
 * ⚠️ **不清凭据**（/appdata/wifi/cred.cfg 保留）—— 语义是手机上「断开这个网络」，
 *    下次开机 autoconnect 仍会连回来；想彻底忘掉得再走一次别的流程。 */
static void tap_wifi_dlg_disc_impl(void)
{
    ESP_LOGI(TAG, "tap: wifi disconnect (from dialog)");
    wifi_dlg_close();
    sdgoods_wifi_disconnect();
    /* 🔴 用户 2026-09-28 第 16 条：「点击 disconnect 按钮后，Wi-Fi 文案不能显示
     *    Not connect，还是要显示**选择网络**的文案」⇒ 这里必须传 **true**（= 扫描早就做过了）。
     *    wifi_status_set_idle(true) 的分支正是：列表里有网络 ⇒ "Pick a network"；
     *    列表空 ⇒ "No network found"。传 false 会落到最后的兜底 "Not connected" ——
     *    那句只属于「开关开着、但一次都还没扫过」的瞬间，断开时列表明明就在屏上，
     *    显示它既不对、也不告诉用户下一步该点哪儿。
     *  ⚠️ s_ap_n 此时未被改动（断开不动扫描结果）⇒ 先算文案、后重建列表，顺序无所谓。 */
    wifi_status_set_idle(true);
    wifi_status_flush();
    /* 行上的主题色高亮是按「当前连上的 ssid」画的 ⇒ 必须重建列表才撤掉高亮。 */
    wifi_body_rebuild();
}

/* 🔴 2026-09-27 历史：原来底部有一枚常驻的 Disconnect 按钮，被用户口径删掉
 *    （换连新 ssid 时自动断旧的，见 wifi_connect_task）；同一天用户又要求
 *    「点击已经连接的网络，弹窗可以选择断开网络」⇒ 手动断开能力以**弹窗**形式回来，
 *    落在「点当前已连接的那一行」上（见 tap_wifi_row_impl）。 */

static void wifi_back(void)
{
    /* 弹窗是 s_wifi 的子对象，随父一起销毁 ⇒ 只需把句柄清掉（见 wifi_dlg_close 说明）。 */
    if (s_wifi_dlg || s_wifi_dlg_scrim) {
        wifi_dlg_close();          /* 页还在时先单独走一遍（同时清 ctx 池） */
    }
    if (s_wifi) {
        lv_obj_del(s_wifi);
        s_wifi = NULL;
    }
    s_wifi_body = NULL;
    s_wifi_status_obj = NULL;
    s_wifi_list_msg = NULL;        /* 空态文案也在 s_wifi 这棵树里，随父销毁 */
    s_wifi_sw_btn  = NULL;
    s_wifi_sw_knob = NULL;
    s_wifi_sw_txt  = NULL;
    s_wifi_ip_obj  = NULL;         /* IP 行也是 s_wifi 的子对象，随父一起销毁 */
    s_wifi_busy = false;
    s_ap_n = 0;
    wifi_ctx_reset();
}

static void open_wifi(void)
{
    if (s_wifi) {
        lv_obj_del(s_wifi);
        s_wifi = NULL;
    }
    /* 页被整个删掉（含弹窗）⇒ 句柄一律清空，别留野指针。 */
    s_wifi_dlg        = NULL;
    s_wifi_dlg_scrim  = NULL;
    s_wifi_dlg_title  = NULL;
    s_wifi_sw_btn     = NULL;
    s_wifi_sw_knob    = NULL;
    s_wifi_sw_txt     = NULL;
    s_wifi_ip_obj     = NULL;
    s_wifi_body       = NULL;
    s_wifi_status_obj = NULL;
    s_wifi_list_msg   = NULL;
    wifi_ctx_reset();

    /* 🔴 Wi-Fi 总开关状态：**每次进页都从 /appdata 重读**（不缓存）。
     *    这样它是「唯一真相源」，不会出现「UI 记住了、盘上没写」的不一致；
     *    **文件不存在 = 关（默认）**，见 s_wifi_on / sdgoods_appdata_wifi_enabled_load()。 */
    s_wifi_on = sdgoods_appdata_wifi_enabled_load();
    ESP_LOGI(TAG, "wifi page: switch=%s (from /appdata/wifi/on.cfg)",
             s_wifi_on ? "ON" : "OFF");

    /* 已存密码清单也**进页先读一次**（第 17 条的钥匙图标按它画）：不等「进页即扫」回来，
     * 免得那一瞬列表用的是上一轮的旧清单（换过网络时清单是可能变的）。 */
    wifi_saved_ssids_refresh();

    lv_obj_t *scr = lv_scr_act();
    s_wifi = lv_obj_create(scr);
    lv_obj_set_size(s_wifi, 360, 360);
    lv_obj_set_pos(s_wifi, 0, 0);
    lv_obj_set_style_bg_color(s_wifi, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_wifi, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_wifi, 0, 0);
    lv_obj_set_style_pad_all(s_wifi, 0, 0);
    lv_obj_clear_flag(s_wifi, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(s_wifi);

    lv_obj_t *t = lv_label_create(s_wifi);
    lv_label_set_text(t, "Wi-Fi");
    lv_obj_set_style_text_font(t, &si_yuan_black_icon_16, 0);
    lv_obj_set_style_text_color(t, lv_color_white(), 0);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 40);

    /* 状态行：当前连接情况（打开页时先给一句确定事实，不等扫描） */
    wifi_status_set_idle(false);
    s_wifi_status_obj = lv_label_create(s_wifi);
    /* ⚠️ 顺序要紧：先定字体/颜色、**最后**写文本。字体一变标签会重算宽度
     *    （lv_label.c:747 收 LV_EVENT_STYLE_CHANGED ⇒ lv_label_refr_text），
     *    若文本先写、字后设，量出来的宽是按默认字体算的。 */
    lv_obj_set_style_text_font(s_wifi_status_obj, &si_yuan_black_icon_14, 0);
    lv_obj_set_style_text_color(s_wifi_status_obj, lv_color_hex(0x8E8E93), 0);
    lv_label_set_text(s_wifi_status_obj, s_wifi_status);
    /* 🔴 状态行 y = WIFI_STATUS_Y（**65**；沿革 78 → 70（第三次口径整页上移，底部按钮行
     *    必须进到面板可报区内）→ 65（第八次口径：在「标题」与「列表顶」之间上下配平）。
     *    三次数值的推导都在 WIFI_STATUS_Y 那段，这里只落调用）。
     *    ⚠️ 往上/往下挪都会改变与列表的间距 —— 列表顶（WIFI_LIST_Y）要么一起挪、
     *       要么按 WIFI_STATUS_Y 那段的配平算式重新解一遍，别只改一处。
     *    ⚠️ 走 wifi_status_relayout() 而不是直接 lv_obj_align()：把「改完文本要重居中」
     *       收成**唯一入口**，以后加新文案（或换字号）不会再漏掉居中。 */
    wifi_status_relayout();

    /* ---- 底部那枚 Wi-Fi 开关：只在这里建**一次**（2026-09-27 重构）------------
     * 🔴 为什么从 wifi_body_rebuild() 挪到这里：那个函数每次扫描 / 连接回来都会跑一遍，
     *    把控件写在它里面 ⇒ 每刷新一轮就往 s_wifi 上再叠一枚**同坐标、同 ctx 槽**
     *    的新控件（对象泄漏；而且新的盖住旧的，看着一样、其实点数在涨）。
     *    放这里：父对象是 s_wifi，页关了整棵都没，不存在「僵尸控件」。
     * 🔴 2026-09-27 用户口径「scan按钮删除，返回再进wifi页重新扫描」：
     *    Scan 按钮已删除（连它的 ctx 槽位一起，见 WIFI_CTX_N），
     *    重扫由 open_wifi() 末尾那次进页即扫承担 —— 所以下面那几行**必须保留**。
     * ⚠️ 必须在 sdgoods_swipe_up_bind() **之前**建：上滑捕获层铺满下方那一条带
     *    （y 232..360，见 sdgoods_swipe_up.c 第四版），它自己会 move_background()，
     *    后建的控件才稳定压在上层。
     *    两者顺序反了也能用，但「后建的在上」这条要显式写出来，免得以后有人把
     *    move_background 改成 foreground 时被连带坑死。 */
    s_wifi_sw_btn = make_wifi_switch(s_wifi);
    wifi_switch_refresh();          /* 按当前开关状态上色 / 摆圆点 / **摆位置**（开 250、关 180） */

    /* 开关**下方**那行灰色 IP（第 15 条）：与开关同样是「只建一次」的常驻控件
     * （理由同上：写在 wifi_body_rebuild() 里会每轮刷新叠一个）。
     * ⚠️ 建完立刻刷一次 —— 从主页切回网络页时**可能已经连着**（连接是后台保活的），
     *    那时就该直接显示地址，而不是干等下一次状态变化。 */
    s_wifi_ip_obj = make_wifi_ip_label(s_wifi);
    wifi_ip_refresh();

    /* 注册**一次**平台层的「连接状态变化」通知：自发掉线 / 自动重连成功时本页
     * 也要跟着变（用户 2026-09-28：「ip 要真的连接上才会显示出来，不能显示之前的 ip」）。
     * ⚠️ 只注册一次（static 闩锁）：重复注册只是覆盖同一个指针，但没必要每进页都调。
     * ⚠️ 回调在 Wi-Fi 事件任务里跑，只投递 —— 见 on_wifi_state_change 的说明。 */
    static bool state_cb_registered = false;
    if (!state_cb_registered) {
        state_cb_registered = true;
        sdgoods_wifi_set_state_cb(on_wifi_state_change);
    }

    /* 「扫描是否已出结果」清零：本次进页马上要重扫（见文件尾的进页即扫）⇒
     * 在扫描回来之前，状态变化通知（若这期间掉线）必须按「还没扫过」判文案。 */
    s_wifi_scanned = false;

    /* ⚠️ 这里**不建** s_wifi_body：列表容器是可滚动的、几何与全屏不一样，
     *    由 wifi_body_rebuild() 负责（列表内容每次都变）。 */

    make_bottom_hint(s_wifi, HINT_CY_CC);
    /* 🔴 2026-10-24 用户口径「列表中的上下滑动改为全屏上下滑动，但要避免和上滑返回主页
     *    手势冲突」⇒ 用 bind_scroll 把「竖向拖动」交给列表容器。
     *    · 传 **&s_wifi_body（句柄地址）**：列表容器由 wifi_body_rebuild() 在扫描回来后才建
     *      （此刻还是 NULL），且每轮刷新会删了重建 ⇒ 存指针值等于永久 NULL。
     *    · 冲突解法（优先级见 sdgoods_swipe_page.h）：底部带 y≥232 且向上 = 回主页，
     *      这一条**先于**滚动判、且永不改判 ⇒ 上滑返回主页的手感一个像素都没变。
     *    · 行内拖动仍走 LVGL 原生滚动（行是子对象），本层只补「行间空白 / 标题 / 状态行」
     *      这些原来滚不动的地方 —— 两边是**同一条** scroll_y，不会打架。 */
    sdgoods_swipe_page_bind_scroll(s_wifi, wifi_back, sdgoods_cc_close_anim, &s_wifi_body);
    sdgoods_tap_normalize(s_wifi);

    /* 进页即扫（开关关着就不扫，见 tap_wifi_scan_btn_impl）。
     * ⚠️ 这里**直调 impl 而不是 tap 回调**：建页本身已经在 LVGL 线程里，
     *    再绕一层 lv_async_call 会多等一拍，截图时容易赶不上扫描结果。 */
    if (s_wifi_on) {
        tap_wifi_scan_btn_impl();
    } else {
        wifi_body_rebuild();       /* 仍要建列表容器（空的），否则屏上没有列表区 */
    }
}

static void open_wifi_async(void *p) { (void)p; open_wifi(); }

static void on_wifi_click(lv_event_t *e)
{
    (void)e;
    lv_async_call(open_wifi_async, NULL);
}

/* ---- 圆屏虚拟键盘 -------------------------------------------------------- */

/* 🔴🔴 2026-10-04 v2.0.102：这里原来定义 `KB_HINT_SLIDE "Slide to select"`，
 *    配合下面的 kb_default_status() 给"底部那行"提供**默认文案**。
 *    两者已**整个删除** —— 用户口径「键盘下面的文案可以删除了」，那 20px 让给第三排键
 *    （末排键体下沿从 293 顶到 **298**）。现在底部那行只在 kb_status_set() 写进真消息时出现，
 *    没有消息就整行 HIDDEN（见 kb_refresh 里那段说明）。
 *    ⚠️ 要恢复教学文案的话：别只把常量加回来，还要一起改 kb_refresh 的显隐判据。 */

/* 共享键盘的「跨页查询接口」（声明在文件上方的前向声明块，设备页要用）：
 *  · kb_is_pair_page() —— 当前开着的键盘是不是**配对码页**。设备页的调试键靠它决定
 *    要不要接管 '0'..'9'（那几个字符在 launcher_main.c 还有一套主页合成手势的语义）；
 *    dev_status_set 也靠它决定要不要把结果同时写到键盘底部那行。
 *  · kb_status_set()   —— 把文案写进键盘底部那行。**必须改 s_kb_status_txt 再 kb_refresh**：
 *    直接 lv_label_set_text 会被下一次 kb_refresh（滑选每移动一格就刷一次）的显隐判据绕过。
 *  · kb_clear_input()  —— 清空输入。**两个调用点**：
 *    ① 配对失败后让用户重输（而不是一位位 DEL）；
 *    ② **DEL 键长按**（v2.0.103 新增，见 kb_del_long_pressed 那一节）。 */
static bool kb_is_pair_page(void)
{
    return (s_kb != NULL) && (s_kb_page == KB_PAGE_PAIR);
}

static void kb_status_set(const char *s)
{
    strlcpy(s_kb_status_txt, s ? s : "", sizeof(s_kb_status_txt));
    if (s_kb) {
        kb_refresh();
    }
}

static void kb_clear_input(void)
{
    const int was = s_kb_len;
    s_kb_buf[0] = '\0';
    s_kb_len = 0;
    s_kb_cur = 0;
    /* ⚠️ 只打长度、不打明文：与"密码预填"那条日志同一个口径（串口日志常被贴进 issue）。
     *    两个调用点共用这一行：配对失败后的重输（dev_status_set 那一侧）、DEL 长按清空。 */
    ESP_LOGI(TAG, "kb: input cleared (was %d chars)", was);
    kb_refresh();
}

static void kb_back(void)
{
    if (s_kb) {
        lv_obj_del(s_kb);
        s_kb = NULL;
    }
    s_kb_field = NULL;
    s_kb_status = NULL;
    s_kb_hint = NULL;                   /* 提示也是 s_kb 的子对象 */
    s_kb_hint_txt = NULL;               /* ⚠️ 文案指针必须一起清：不清的话下次开键盘
                                         *    首帧就会照着上一次的残留值显示红字 */
    s_kb_pad[0] = s_kb_pad[1] = NULL;   /* 垫子是 s_kb 的子对象，随父一起销毁 */
    /* 🔴 v2.0.103：这里原有 `s_kb_tip = NULL;`（防提示卡句柄悬空 → double free）。
     *    提示卡整个删除了，句柄本身也不存在 ⇒ 这行一并删。 */
    memset(s_kb_meta, 0, sizeof(s_kb_meta));
    /* ⚠️ 刻意**不动 s_kb_page**：kb_is_pair_page() 靠它回答「刚才那页是不是配对码」，
     *    而那个判断以 s_kb != NULL 为前提（这里刚置空）⇒ 不会误判。反过来若在这里
     *    复位成 KB_PAGE_SSID，sdgoods_cc_debug_devkey_open() 的语义会随「键盘关没关」
     *    漂移，调试脚本更容易踩坑。 */
}

/* 输入框几何：宽高只有 open_kb 与 kb_field_relayout 两处用，收进宏免得两处漂移。
 * 🔴 2026-09-28 用户口径「键盘不变，输入框和输入文字能不能变大一点，现在有点小」：
 *    200×30 → **224×40**（面积 +49%），框内字体 16px → **20px**（`si_yuan_black_fn_20`）。
 *    · 宽度上限被**右侧红字提示**钉死：`s_kb_hint` 贴在框右 KB_HINT_GAP px、16px 字号下
 *      最宽的是 "Sym"（墨迹 31.9px）⇒ 右沿 = 框右沿 + 间距 + 31.9。
 *    · 高度 40 是**当时**这两页塞得下的最大值（上下各留 21~24px）。 */
/* 🔴🔴 2026-10-04 v2.0.102（用户：「输入框也可以变小往上挪，把空间让给键盘」）——
 *    框的高/宽/位置**三个一起动**，换纵向空间：
 *      高 40 → **36**；y 81 → **64**（fy 在 open_kb_page 里）；
 *      宽 224 → **208**（x0 68 → 76）；KB_HINT_GAP 8 → **4**。
 *    为什么宽也得让：框一上移，右侧红字提示跟着上移，而**圆弦在高处更窄** ——
 *      提示竖向占框中线 ±10px（16px 行高 20）。旧位置（框中线 101）提示上沿 y=91，
 *      半弦 sqrt(180²−89²)=156.5；新位置（中线 **82**）提示上沿 y=**72**，
 *      半弦只剩 sqrt(180²−108²)=**144.0** ⇒ 右边界从 336.5 掉到 **324**。
 *      于是 框右沿+间距+31.9 ≤ 324 ⇒ 76+208+4+31.9 = **319.9**，留 4.1px ✓。
 *      （上一版右侧余量是 4.6px —— 现在**没有变紧**，只是把"框宽"换成了"框高"。）
 *      🔴🔴 v2.0.107 框再上移 10px ⇒ **同中线**方案就不行了：框中线 70 ⇒ 提示上沿
 *        y≈60.5 ⇒ 半弦 sqrt(180²−119.5²)=**134.5** ⇒ 可用右边界只剩 **314.5**，
 *        而提示右端在 319.9 ⇒ **出圆 5.4px**。
 *        ⇒ 提示改成**与框底齐**（OUT_RIGHT_BOTTOM）：提示盒落 y **70..89**（行高 20）、
 *          墨迹 **73..84**。最窄处取**盒顶 y=70**（比墨迹顶更保守）⇒ 半弦
 *          sqrt(180²−110²)=**142.5** ⇒ 可用右边界 **322.5** ≥ 319.9 ⇒ **余 2.6px** ✓
 *          （按墨迹顶 y=73 算是 324.7 ⇒ 余 4.8px；v2.0.104 按后者算的 4.1px ⇒ 本轮更宽）。
 *        ⚠️ 提示这一项和键体一样按**物理屏圆 180** 核；若按"自留 4px"的 176 圆量点到圆心，
 *          最外角点 (319.9,73) = **176.1**（亚像素出圈 0.1px；v2.0.106 是 176.4 ⇒ 本轮反而
 *          更靠里）。这是 v2.0.102 起就存在的量级，属**已知并接受**，别再当成本轮引入的。
 *    配对关系（改一个必须一起看）：
 *      标题带 28..**47**（16px）→ 框 **50..89** → 键盘行 0 键体上沿 **102**
 *      🔴 v2.0.104：**框加高 36 → 40 并整体上移 4px**（fy 64 → 60），
 *         标题带跟着 40 → **36** —— 这是"删掉一整行数字"里分给输入框的那一半。
 *         框底仍在 99，与键顶 102 之间还是 **2px** 呼吸（与 v2.0.103 同值）。
 *      🔴🔴 v2.0.107：**框与标题再一起上移 10px**（fy 60 → **50**、标题 36 → **28**），
 *         键盘不动 ⇒ 框底 89 与键顶 102 之间的呼吸 **2px → 12px**（用户本轮口径）。
 *         代价两条：① 标题带挪高后圆弦更窄 ⇒ SSID 截断上限 216 → **192**（见 who_max_w）；
 *                   ② 红字提示**不能**再与框同中线（那里会出圆）⇒ 改成与框底齐。
 *      ⚠️ 圆内核对：(76,50)/(284,50) 距圆心 sqrt(104²+130²)=**166.5** ✓（余 9.5）；
 *                   (76,89)/(284,89) sqrt(104²+91²) =**138.2** ✓（余 37.8）。
 *    ⚠️ 40 仍受"框内 20px 字体行高（≈24px）+ 上下各 8px 呼吸"约束；再高就得动标题带。
 *    ⚠️ 208 的代价 = 可见字符数少约 8%（框内净宽 208−16=192 vs 224−16=208）。
 *       这是用户明确同意的交换（"输入框也可以变小"）。想加回去必须先把红字提示挪走。 */
/* ⚠️ KB_FIELD_W **已上移到键盘宏块**（kb_row_band 要用它当配对码页的排带宽度）——
 *    别在这里再定义一次：同一常量两处定义迟早会漂移。 */
#define KB_FIELD_H    40        /* 高：40 → 36（v2.0.102）→ **40**（v2.0.104，见上） */

/* 输入框文字的位置：放得下就**整框居中**（用户 2026-09-27 口径「密码也是居中显示」，
 * 跟 wifi 列表 SSID 的居中是同一套「自己量宽、自己摆」的做法 —— LVGL 8.3 的
 * lv_label_set_align() 已删、text_align 实测又不居中，见 wifi_make_row 里的说明）。
 * ⚠️ 放不下要退回**单边对齐**：居中布局下超长文本会从两头同时被输入框裁掉，
 *    用户看到的正好是中间一段，反而一个字符都对不上。
 * 🔴🔴 2026-10-04 v2.0.103（用户：「如果内容超过输入框的长度，应该显示最新的内容」）
 *    ⇒ 单边由**左**换成**右**：`LV_ALIGN_LEFT_MID(+pad)` → `LV_ALIGN_RIGHT_MID(−pad)`。
 *    · 靠右之后，标签**比框宽**（label 是 LV_SIZE_CONTENT），超出的一段落在**左边**，
 *      被父对象 `box` 裁掉（`lv_refr.c:167` —— 没设 OVERFLOW_VISIBLE 的子对象一律裁到
 *      父对象坐标内）⇒ 屏上留下的正好是**最新敲进去的尾巴**。
 *      不需要手工裁字符串：那样会从 recolor 命令（`#RRGGBB …#`，见 kb_field_text）
 *      中间切断，把命令字节画成字面量。
 *    · 顺带解决"敲到框外看不见"：光标竖线 `|` 和拖动预览字符都挂在**末尾**，
 *      靠右对齐后它们永远在可见区内（旧行为靠左 ⇒ 越敲越往右跑出框外）。
 * ⚠️ `x_ofs` 的符号与 LV_ALIGN_LEFT_MID 那条同源：LVGL 里 +x_ofs 一律向右 ⇒
 *    右内缩要用 **−pad**，不能用 +pad（那会把尾巴推出框右沿、又被裁掉）。 */
static void kb_field_relayout(void)
{
    if (!s_kb_field) {
        return;
    }
    const int pad = 8;
    /* ⚠️ 必须量**渲染后的文本**（含拖动预览），不能量 s_kb_buf：
     *    预览字符会让内容长一格，用原始 buf 量宽会在预览时±1 个字宽度上抖动。
     * 🔴 必须带 `LV_TEXT_FLAG_RECOLOR`：预览字符外面套着 `#RRGGBB ` + `#` 共 9 个
     *    命令字节（见 kb_field_text），不带这个 flag 会被当成 9 个可见字符算进宽度
     *    ⇒ 滑动时输入框会因「宽了 9 个字」而错判成放不下、从居中跳到左对齐（抖动）。
     *    `lv_txt_get_width` 只在带 flag 时才 `continue` 跳过命令（lv_txt.c:360）。 */
    const char *txt = lv_label_get_text(s_kb_field);
    /* 🔴 这里的字体**必须与 open_kb 给 s_kb_field 设的完全一致**（现为 20px ASCII 子集
     *    `si_yuan_black_fn_20`）：量宽用的是另一个字体 ⇒ 居中/左对齐的判据会错，
     *    真机表现是长密码在框里贴左、短内容却居中不了，改字号时最容易漏掉这一处。 */
    const lv_coord_t tw = lv_txt_get_width(txt, strlen(txt),
                                           &si_yuan_black_fn_20, 0, LV_TEXT_FLAG_RECOLOR);
    /* 🔴🔴 2026-10-04 v2.0.103：单边由**左**改**右**这件事必须留下**设备回读的真值行**。
     *    为什么不能只靠截屏：超长时两种对齐**都填满整个框**（都被父对象裁掉一截），
     *    屏上看不出差别 —— 差别只在**留下的是哪一段字符**，而脚本"读字"就等于 OCR。
     *    ⇒ 把判据收敛成一个数：`over=1` ⇒ 走右对齐分支。脚本只需断言这一行，
     *      不必去猜像素。（配合"末尾塞空格"的像素判据做**双重**证据，见验收脚本。）
     * ⚠️ 只在 (over, tw) **变化时**才打：kb_refresh() 在滑选时每移动一格就调进来一次，
     *    无条件打会把串口刷爆、也会把同一拍里的 `kb slide:` 挤掉。 */
    const bool over = (tw + pad * 2 > KB_FIELD_W);
    static bool     s_fl_log_over = false;
    static lv_coord_t s_fl_log_tw = -1;
    if (over != s_fl_log_over || tw != s_fl_log_tw) {
        s_fl_log_over = over;
        s_fl_log_tw   = tw;
        ESP_LOGI(TAG, "kb field: tw=%d limit=%d over=%d align=%s",
                 (int)tw, KB_FIELD_W - pad * 2, (int)over, over ? "RIGHT(tail)" : "CENTER");
    }
    if (!over) {
        lv_obj_align(s_kb_field, LV_ALIGN_CENTER, 0, 0);
    } else {
        /* 🔴 v2.0.103：放不下 ⇒ 靠**右**（显示最新内容）。理由与符号说明见上面那段注释。 */
        lv_obj_align(s_kb_field, LV_ALIGN_RIGHT_MID, -pad, 0);
    }
}

/* 把缓冲区渲染成「带光标竖线的字符串」。
 * 🔴 2026-09-27 起**密码明文显示**（用户口径「wifi密码不用隐藏，直接显示」）：
 *    不再 '*' 遮蔽 —— 圆屏上盲敲容易输错，看得见才能当场改。 */
/* ── 拖动预览（用户 2026-09-27 补充需求）──────────────────────────────────
 * 原话：「滑动的时候要在输入框中显示滑动过的字母，不然**手指挡住**也不知道滑到哪里，
 *         抬手后为选中」。
 * 手指压在键区上时，键上的高亮基本被挡死；而输入框在键盘**上方**、手指挡不住 ——
 * 所以真正有效的反馈是把「抬手后会变成什么」实时渲染到输入框里。
 * 🔴 预览**只影响渲染，绝不提前写 s_kb_buf**：手指来回滑过一串键时若边滑边写，
 *    内容会被污染、滑回去也退不掉。真实修改仍然只在抬手时由 kb_apply() 执行。
 * ⚠️ 这台设备的键盘只服务 WiFi 名称 / 密码（ASCII 单字符），所以预览不做
 *    「滑过轨迹凑词」那套输入法逻辑 —— 只显示**当前手指所在键**的结果。 */
static char s_kb_prev_ch  = '\0';   /* 非 0 = 会在光标处插入这个字符 */
static bool s_kb_prev_del = false;  /* true = 会删掉光标前一个字符 */

static void kb_preview_from(int idx)
{
    s_kb_prev_ch  = '\0';
    s_kb_prev_del = false;
    s_kb_hint_txt = NULL;           /* 提示默认收起：滑到别的键 / 滑出键盘都要消失 */
    if (idx < 0 || idx >= s_kb_n) {
        return;                     /* 滑出键盘：预览消失，回到真实内容 */
    }
    const kb_key_t kk = kb_key_at(s_kb_meta[idx].row, s_kb_meta[idx].col);
    if (strcmp(kk.label, "DEL") == 0) {
        s_kb_prev_del = true;       /* 预览「删掉光标前一个字符」的效果 */
        s_kb_hint_txt = "DEL";      /* 输入框右侧红字提示（见 s_kb_hint 的说明） */
    } else if (strcmp(kk.label, "OK") == 0) {
        s_kb_hint_txt = "OK";       /* OK 提交：空内容时会被 kb_ok() 拦下并提示 */
    } else if (strcmp(kk.label, KB_SHIFT_KEY) == 0) {
        /* ⚠️ 键表里的逻辑 token 是 KB_SHIFT_KEY("Shift")，但屏上画的是 "Aa"
         *    （见 kb_build_keys），提示必须跟**屏幕上的字**一致，不能写 "Shift"。 */
        s_kb_hint_txt = "Aa";
    } else if (strcmp(kk.label, KB_SYM_KEY) == 0) {
        s_kb_hint_txt = "Sym";      /* 提示照抄**屏上的字**（这条约定见上） */
    } else if (strcmp(kk.label, KB_NUM_KEY) == 0) {
        /* v2.0.104 新增的切页键。token 与屏上字面量**同形**（都是 "123"），
         * 提示自然也是 "123" —— 但**不能**靠"照抄 label"那条兜底：下面单字符分支
         * 只认 len==1 的键，而 "123" 会在 kb_apply 里被当切页键拦下、不插字符。 */
        s_kb_hint_txt = "123";
    } else if (strcmp(kk.label, KB_LET_KEY) == 0) {
        /* 🔴 屏上画的是**小写** "abc"（见 kb_build_keys 里的同款特判）：token 仍是
         *    KB_LET_KEY("ABC")，但 3 个大写在 12px 下要 ≈26.5px、窄键内宽只有 30px
         *    （v2.0.104 之前是 25px ⇒ 会被两头裁；真机放大截图可见 'A' 左竖与 'C' 右弧被削）。
         *    小写 "abc" 只要 21.9px，留白更舒服。提示文本按约定照抄屏上的字。 */
        s_kb_hint_txt = "abc";
    } else if (strcmp(kk.label, KB_SPACE_KEY) == 0) {
        /* 空格也是「往光标处插一个字符」⇒ 要预览。但 token 是 "Space"（多字符），
         * 到不了下面那条「单字符键」分支 ⇒ 必须在这里显式给 s_kb_prev_ch。
         * ⚠️ **v2.0.108 起这颗键在符号页行 3 第 3 颗**（v2.0.104~107 在数字页行 2），
         *    提示仍是 "space"（16px 下 43.6px > 可得净宽 36.0px ⇒ 回落 14px）。 */
        s_kb_prev_ch = ' ';
        s_kb_hint_txt = "space";
    } else if (kk.label[0] != '\0' && kk.label[1] == '\0') {
        s_kb_prev_ch = kk.label[0]; /* 单字符键（字母 / 数字 / 符号）⇒ 预览插入 */
    }
    /* 其余键改的是模式或提交动作，不动内容 ⇒ 无预览（提示已在上面的分支里处理） */
}

/* 把缓冲区渲染成字符串。预览在**临时缓冲**上模拟，绝不碰 s_kb_buf。
 * 🔴 2026-09-27 第 6 次真机反馈（用户：「滑动时输入框未选中的字母显示主题色，
 *    抬手后选中后显示白色」）⇒ 给**预览字符**套一段 LVGL recolor 命令让它显示主题色。
 *    抬手提交后 s_kb_prev_ch 归零 ⇒ 命令消失、该字符回到标签默认色（白）。
 * 语法（源码依据 `lv_draw_label.c:238-285`）：`#RRGGBB` + **一个空格** + 文本 + `#`；
 *    6 位十六进制**和紧跟其后的那个空格**都是命令字符、**不绘制**；结尾 `#` 之后
 *    恢复 dsc->color。⚠️ 必须 `lv_label_set_recolor(field, true)`，否则整串按字面量
 *    绘制 —— 屏上会真的出现 "#A1E307" 这几个字。
 * ⚠️ 量宽时必须带 `LV_TEXT_FLAG_RECOLOR`，否则命令字符会被算进文本宽度
 *    （见 kb_field_relayout）——`lv_txt_get_width` 只在带这个 flag 时才跳过命令。 */
static void kb_field_text(char *out, size_t n)
{
    char tmp[KB_BUF_MAX + 2];      /* +1 给预览字符，+1 给结尾 NUL */
    size_t len = (size_t)s_kb_len;
    size_t cur = (size_t)s_kb_cur;
    if (cur > len) {
        cur = len;
        s_kb_cur = (int)len;
    }
    memcpy(tmp, s_kb_buf, len);
    tmp[len] = '\0';

    /* 拖动预览：在临时缓冲上模拟「抬手后的结果」。 */
    size_t prev_at = (size_t)-1;   /* 预览字符在 tmp 里的下标；(size_t)-1 = 无预览 */
    if (s_kb_prev_del) {
        if (cur > 0) {
            memmove(&tmp[cur - 1], &tmp[cur], (size_t)(len - cur) + 1);
            len--;
            cur--;
        }
    } else if (s_kb_prev_ch != '\0' && len + 1 < sizeof(tmp)) {
        memmove(&tmp[cur + 1], &tmp[cur], (size_t)(len - cur) + 1);
        tmp[cur] = s_kb_prev_ch;
        prev_at = cur;
        len++;
        cur++;
    }

    /* 拼输出：预览字符前后各插一段 recolor 命令，把它单独染成主题色。
     * ⚠️ 输出最长 = len + 9（`#RRGGBB ` 8 字节 + `#` 1 字节）⇒ 调用方缓冲要留够。 */
    char cmd[12];
    snprintf(cmd, sizeof(cmd), "#%06X ", (unsigned)CC_COLOR_THEME);   /* 8 字节 + NUL */

    size_t w = 0;
    for (size_t i = 0; i < len; i++) {
        if (i == prev_at) {
            for (const char *q = cmd; *q != '\0' && w + 1 < n; q++) {
                out[w++] = *q;
            }
        }
        if (w + 1 < n) {
            out[w++] = tmp[i];
        }
        if (i == prev_at && w + 1 < n) {
            out[w++] = '#';        /* recolor 命令结束 ⇒ 后面恢复默认色 */
        }
    }
    out[w] = '\0';
}

/* （KB_HINT_SLIDE 的定义已上移到「圆屏虚拟键盘」那一节的开头 —— kb_default_status()
 *  要按页返回默认文案，而它在文件里更早。宏是唯一定义处，别在这里再写一份。） */

/* 输入框右侧「功能键提示」的红（用户 2026-09-27 第 8 次真机反馈：「显示红色的 DEL、Aa、OK」）。
 * 取 Apple systemRed **dark** 档 0xFF453A（而不是浅色档 0xFF3B30）：本工程全部页面都是
 * 真黑背景（见 ui_launcher.c 的 COLOR_BG），浅色档的红在纯黑上偏暗、发闷，
 * dark 档更亮更醒。⚠️ 与底部灰字 0x8E8E93 的层级关系：灰色是「说明」，红是「警告/动作」，
 * 所以这个提示不上灰、必须红。 */
#define KB_COLOR_HINT  0xFF453A

/* 🔴 输入框右侧提示的**字号与间距**（用户 2026-09-28 口径「输入框旁边显示的 Sym、Aa、
 *    DEL 和 OK 按键也要变大」—— 指的是这行**红字提示**，不是键盘上那四颗键）。
 *    · 字号 14px → **16px**。上限不是拍的，是**圆弦宽**算出来的。
 *    🔴🔴 2026-10-04 v2.0.102：输入框上移（y 81→64、宽 224→208）⇒ **这行提示跟着上移**，
 *       而圆弦在高处更窄，可用净宽被压缩。重算（框中线 101 → **82**）：
 *         · 提示竖向占 中线 ±10px（16px 行高 20）⇒ 上沿 y = **72**；
 *           最窄处就在这条上沿：半弦 sqrt(180²−108²) = **144.0** ⇒ 右边界 x ≈ **324**。
 *         · 可用净宽没有独立意义了，直接核右端：框右沿 **284** + 间距 + 墨迹 ≤ 324。
 *       ⇒ 间距必须从 8 收到 **4**：284 + 4 + 31.9（"Sym"）= 319.9 ✓ 留 4.1px。
 *         （上一版右侧余量 4.6px ⇒ 现在**没有变紧**。代价只是红字离框近了 4px。）
 *    · 六段提示文案在 16px 下的**墨迹**右端（逐字解析本字体 glyph_dsc 的 box_w/ofs_x 得到；
 *      注意不是 advance —— 那比墨迹还宽 ~1px）：
 *        Sym 31.9 / DEL 29.4 / abc 26.9 / OK 22.9 / Aa 17.8 ⇒ 右端全部 ≤ 319.9 ✓；
 *        **只有 "space" 43.6px 装不下** ⇒ 回落 14px（墨迹 38.2px ⇒ 右端 326.2，
 *        比 324 出圆约 2.2px —— 与上一版的 0.9px 同量级，只在滑到空格键时出现一瞬，接受）。
 *      ⚠️ 别想靠「把提示往左挪」救它：要装下 43.6px 且留任何可见间距，提示左沿得压到
 *        x ≤ 284，而输入框右沿就是 284 ⇒ 红字会直接压在框上。
 *      ⚠️ 也别想再缩输入框让位：那会连可见字符数一起赔进去，而这 2px 只在极端文案出现。
 *      ⚠️ 换字号会**连行高一起换**（16px→20 / 14px→17）⇒ 必须重摆一次 align_to，
 *        见 kb_refresh() 里那段（y 是上一次 align_to 按当时的行高写死的）。
 *    🔴🔴 v2.0.107 重算（框底 99 → **89**、提示由"同中线"改成"与框底齐"）：
 *      · 同中线方案已不可用：框中线 70 ⇒ 提示上沿 60.5 ⇒ 半弦 134.5 ⇒ 右边界 314.5
 *        < 319.9 ⇒ 出圆 5.4px（这就是本轮必须改对齐方式的原因）。
 *      · 与框底齐：盒 y 70..89 ⇒ 最窄处取盒顶 70 ⇒ 半弦 **142.5** ⇒ 右边界 **322.5**
 *        ≥ 319.9 ⇒ **余 2.6px**（按墨迹顶 73 算是 324.7 / 余 4.8px，均 ✓）。
 *      · "space"（回落 14px）右端 326.2 仍**出圆约 3.7px** —— 与 v2.0.102 的 2.2px 同量级，
 *        只在滑到空格键的那一瞬出现，**已知并接受**（救它要压到框上，见上面两条 ⚠️）。 */
#define KB_HINT_GAP         4
#define KB_HINT_FONT        (&si_yuan_black_icon_16)   /* 常态：Sym / Aa / DEL / OK / abc */
#define KB_HINT_FONT_LONG   (&si_yuan_black_icon_14)   /* 仅 "space" 用（唯一超宽的那段文案） */

static void kb_refresh(void)
{
    if (!s_kb) {
        return;
    }
    /* ⚠️ t 要放得下 recolor 命令（最长 +9 字节），见 kb_field_text 的说明。 */
    char t[KB_BUF_MAX + 16];
    kb_field_text(t, sizeof(t));
    if (s_kb_field) {
        lv_label_set_text(s_kb_field, t);
        kb_field_relayout();
    }
    if (s_kb_status) {
        /* 🔴🔴 2026-10-04 v2.0.102 口径变更（用户：「键盘下面的文案可以删除了」）：
         *    **"默认文案"这个概念整个取消** —— `s_kb_status_txt` 为空 ⇒ 整行 **HIDDEN**，
         *    把 y 292..309 那一条让给第三排键（末排下沿因此能从 293 顶到 **298**）。
         *    只有**真消息**才出现：Connected / Bad password / not in range / Connecting %s…
         *    / Enter a value first / 配对失败原因（都由 kb_status_set 写）。
         *    ⚠️ 别把 "Slide to select" / "Type the 6-digit code" 加回来 —— 那是给"不会用滑选"
         *       的人看的教学文案，用户已明确说可以删。
         *    ⚠️ 显隐**只在状态真的翻转时**才动标志：kb_refresh 在滑选时每移动一格就调一次，
         *       无脑 add/clear_flag 会白白产生失效区 + 重绘（LVGL 样式缓存很贵）。 */
        const bool want = (s_kb_status_txt[0] != '\0');
        const bool hidden = lv_obj_has_flag(s_kb_status, LV_OBJ_FLAG_HIDDEN);
        if (want) {
            const char *cur = lv_label_get_text(s_kb_status);
            if (!cur || strcmp(cur, s_kb_status_txt) != 0) {
                lv_label_set_text(s_kb_status, s_kb_status_txt);
            }
            if (hidden) {
                lv_obj_clear_flag(s_kb_status, LV_OBJ_FLAG_HIDDEN);
            }
        } else if (!hidden) {
            lv_obj_add_flag(s_kb_status, LV_OBJ_FLAG_HIDDEN);
        }
    }
    /* 输入框右侧的红字提示（用户 2026-09-27 第 8 次真机反馈）：滑到 DEL / Aa / OK
     * 才出现，滑走（kb_hover_set(-1) → kb_preview_from(-1) 把 s_kb_hint_txt 清空）
     * 就收起。⚠️ 只改 HIDDEN 标志、不反复 set_text：文字只有三种取值，
     *    先比一次能省下一次样式失效 + 重绘（LVGL 样式缓存很贵）。 */
    if (s_kb_hint) {
        if (s_kb_hint_txt) {
            if (strcmp(lv_label_get_text(s_kb_hint), s_kb_hint_txt) != 0) {
                lv_label_set_text(s_kb_hint, s_kb_hint_txt);
                /* 🔴 字号随文案走（用户 2026-09-28 口径「这几个也要变大」）：
                 *    常态 16px，"space" 是唯一装不下的 ⇒ 回落 14px。
                 *    两者的墨迹宽与圆弦宽算式都在 KB_HINT_FONT_LONG 那组宏里。
                 * ⚠️ 换字号会**连行高一起换**（16px→20 / 14px→17），而标签的 y 是上一次
                 *    align_to 按**当时**的行高算出并写死的 ⇒ 不重摆的话每次换字号都会偏
                 *    (20-17)/2 = 1.5px。所以这条 align_to 必须跟 font 一起改。 */
                lv_obj_set_style_text_font(s_kb_hint,
                        strcmp(s_kb_hint_txt, "space") == 0 ? KB_HINT_FONT_LONG
                                                            : KB_HINT_FONT, 0);
                if (s_kb_field) {
                    /* 输入框就是 s_kb_field 的父对象（open_kb 里 `lv_label_create(box)`），
                     * 拿它当锚点 ⇒ **不用**再存一份 box 句柄。 */
                    /* 🔴 v2.0.107：MID → **BOTTOM**（与框底齐）。框上移到 fy=50 后，
                     *    同中线(y≈70) 处圆弦只剩 314.5px 可用右边界，而提示右端在 319.9
                     *    ⇒ 同中线会出圆 5.4px；齐框底后提示落在 y≈70..89，最窄处可用
                     *    324.7 ⇒ 余 4.8px ✓。算式见 KB_FIELD_W 那块宏。 */
                    lv_obj_align_to(s_kb_hint, lv_obj_get_parent(s_kb_field),
                                    LV_ALIGN_OUT_RIGHT_BOTTOM, KB_HINT_GAP, 0);
                }
            }
            lv_obj_clear_flag(s_kb_hint, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_kb_hint, LV_OBJ_FLAG_HIDDEN);
        }
        /* 串口证据：截图只能证明「某一个功能键」的红字，这条日志能把
         * 「划到就出现 / 划走就消失」整条链路在串口上一次看全（每次**变化**打一行，
         * 不随每帧重复打印）。 */
        if (s_kb_hint_txt != s_kb_hint_logged) {
            s_kb_hint_logged = s_kb_hint_txt;
            ESP_LOGI(TAG, "kb hint: %s", s_kb_hint_txt ? s_kb_hint_txt : "(hidden)");
        }
    }
}

static void kb_ins(char c)
{
    if (s_kb_len >= KB_BUF_MAX - 1) {
        return;                                  /* 已满：静默忽略，不再撑长 */
    }
    /* 🔴 配对码页是**定长**输入（DEV_CODE_LEN 位）：敲满就不再收。
     *    不加这条的话用户能一路敲到 65 位，而 kb_ok 的位数校验会一直报「位数不对」，
     *    用户却看不出「到底几位才算对」—— 屏上那行只有 6 个字符宽，多了会被裁掉。 */
    if (s_kb_page == KB_PAGE_PAIR && s_kb_len >= DEV_CODE_LEN) {
        return;
    }
    memmove(&s_kb_buf[s_kb_cur + 1], &s_kb_buf[s_kb_cur], (size_t)(s_kb_len - s_kb_cur) + 1);
    s_kb_buf[s_kb_cur] = c;
    s_kb_len++;
    s_kb_cur++;
}

static void kb_ok(void)
{
    /* 🔴 配对码页（设备页）走**另一条提交路径**：不碰 Wi-Fi 任何状态，只把码交给设备页。
     *    ⚠️ 必须在 `s_kb_buf[0] == '\0'` 那条通用判空**之前**分派：配对码页空内容的提示
     *       文案要更具体（"Enter all 6 digits"），而通用的 "Enter a value first" 在
     *       数字页上说不清「要几位」。 */
    if (s_kb_page == KB_PAGE_PAIR) {
        if (s_kb_len != DEV_CODE_LEN) {
            char m[40];
            snprintf(m, sizeof(m), SDG_T("请输入全部 %d 位配对码", "Enter all %d digits"), DEV_CODE_LEN);
            kb_status_set(m);
            return;
        }
        /* 码此刻在键盘缓冲区里 ⇒ 先拷进设备页自己的定长缓冲（配对任务只读那份拷贝）。 */
        strlcpy(s_dev_code, s_kb_buf, sizeof(s_dev_code));
        kb_status_set(SDG_T("正在配对…", "Pairing..."));
        if (!dev_pair_start()) {
            /* 只有两种可能：固件没接上 devlink，或起任务失败（dev_pair_start 自己
             * 已经把 s_dev_busy 复原）。两种情况对用户是同一句话。 */
            kb_status_set(SDG_T("本固件无法配对", "Pairing unavailable"));   /* v2.0.111：179.1px 的旧文案会折两行 ⇒ 缩到 125.8px */
            s_dev_code[0] = '\0';
        }
        return;
    }

    if (s_kb_buf[0] == '\0') {
        snprintf(s_kb_status_txt, sizeof(s_kb_status_txt), SDG_T("请先输入内容", "Enter a value first"));
        kb_refresh();
        return;
    }
    if (!s_kb_pw) {
        /* 网络名页 → 拿当前输入当 SSID，进密码页。
         * ⚠️ 第三个参数（预填密码）传**库里查到的**：手动敲进去的 SSID 也可能早就连过，
         *    那就该把密码填上，别让用户白敲一遍。 */
        strlcpy(s_wifi_target, s_kb_buf, sizeof(s_wifi_target));
        char cp[SDGOODS_WIFI_PASS_MAX + 1];
        cp[0] = '\0';
        const bool known = sdgoods_appdata_wifi_net_load(s_wifi_target, cp, sizeof(cp));
        ESP_LOGI(TAG, "kb: ssid -> '%s'; opening password page (saved=%d)",
                 s_wifi_target, (int)known);
        open_kb(true, s_wifi_target, known ? cp : NULL);
        return;
    }
    if (s_wifi_busy) {
        return;
    }
    s_wifi_busy = true;
    s_wifi_conn_ok = false;
    /* 🔴🔴 v2.0.111：`"Connecting %s..."`（**无上界**，ssid 最长 32 字符）→ **`"Connecting..."`**。
     *    键盘底部那行是**恒单行**（见 open_kb_page 的 s_kb_status 段），塞不下 ssid；
     *    而 ssid **本来就已经显示在输入框正上方那行**（`who` label，超宽会截成 ".."）
     *    ⇒ 这里再重复一遍既撑破布局、又是同一屏内第二次出现同一个字符串。
     *    ⚠️ `s_wifi_target` 仍然有用（下面 wifi_connect_task 用它），只是不再进这句文案。 */
    snprintf(s_kb_status_txt, sizeof(s_kb_status_txt), SDG_T("正在连接…", "Connecting..."));
    kb_refresh();
    /* ⚠️ 栈 4096 → 6144（2026-10-01）：换网失败要当场回滚，回滚里 known_refresh()
 *    一张 8×(33+65)≈800B 的凭据表，加上 connect_raw 的 wifi_config_t 与日志格式化，
 *    4096 只剩不到 1.5KB ⇒ 栈溢出是**随机崩溃**，直接给足（与 autoconnect 同规格）。 */
    /* 🔴 2026-10-13：返回值**必须查**——与 tap_wifi_row_impl() 里那处同构。键盘这条路
     *    尤其要紧：任务建不起来时 `s_wifi_busy` 会永远停在 true，而键盘页是由
     *    open_kb_page() 弹出来的**覆盖层**，用户看到的是「正在连接…」永远转不完、
     *    连返回再重进都被 `if (s_wifi_busy) return;` 静默挡掉 —— 与旧版"点了没反应"
     *    是同一类故障（见 skill sdgoods-submit-feedback）。 */
    if (xTaskCreate(wifi_connect_task, "wifi_conn", 6144, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "wifi_conn task create FAILED (internal free=%u) -> recover busy flag",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        s_wifi_busy = false;
        snprintf(s_kb_status_txt, sizeof(s_kb_status_txt), SDG_T("连接失败", "Connect failed"));
        kb_refresh();
    }
}

/* 大小写一变，三行字母的**标签集合**整体换表（数字排不受影响），只能删键重来。 */
static void kb_rebuild(void);

/* 大小写 / 删除 / 提交 / 插字。🔴 本轮**删掉了「123↔Aa」模式切换分支** ——
 *    用户 2026-09-27 口径「数字可以不用单独切换了，和字母一起显示」，数字排已常驻行 0。
 *    保留那段 strcmp 也没有对象能触发它（KB_MODE_* 字面量已从键表里消失），
 *    所以整段删掉，避免留一条「看起来还能切模式」的死分支。 */
static void kb_apply(int row, const char *label)
{
    if (label[0] == '\0') {
        return;
    }
    /* 大小写切换键：标签恒为 KB_SHIFT_KEY。
     * ⚠️ 不能用 label[0] 之类的单字符判定 —— 'a' 是合法字母输入，会被误当成切换。 */
    if (strcmp(label, KB_SHIFT_KEY) == 0) {
        s_kb_shift = !s_kb_shift;
        ESP_LOGI(TAG, "kb: shift -> %s", s_kb_shift ? "on" : "off");
        kb_rebuild();        /* 字母行要换大小写，只能整排重建 */
        return;
    }
    /* 🔴 2026-09-28 第五次重排新增 / 2026-10-04 v2.0.104 扩到**三页**：
     *    **页面切换键**（`123` / `Sym` / `abc` 三颗，分别切到数字页 / 符号页 / 字母页）。
     *    ⚠️ 必须在末尾 `kb_ins(label[0])` 兜底**之前**拦下，否则 "Sym"/"ABC"/"123" 会被插成
     *       'S'/'A'/'1'（`123` 尤其隐蔽：会往输入框插一个 '1'，看起来"数字页没打开"）。
     *    ⚠️ 判定一律 strcmp 完整词：'S' 'A' 'a' '1' 都是合法输入字符，绝不能按首字母认键。
     *    ✅ 点已在的那一页 = no-op（不重建）：滑选手势经过这颗键时不会白刷一屏。
     *    🔴 三页的"当前页键"都显示 **abc** 并回到字母页（见 KB_ROW_*_FN 三张表）——
     *       所以这里不需要"记住上一页"，`abc` 的目标恒为 KB_SUB_LET。 */
    if (strcmp(label, KB_SYM_KEY) == 0 || strcmp(label, KB_LET_KEY) == 0 ||
        strcmp(label, KB_NUM_KEY) == 0) {
        const kb_sub_t to = (strcmp(label, KB_SYM_KEY) == 0) ? KB_SUB_SYM
                          : (strcmp(label, KB_NUM_KEY) == 0) ? KB_SUB_NUM
                                                            : KB_SUB_LET;
        if (s_kb_sub == to) {
            ESP_LOGI(TAG, "kb: page already %s (no-op)",
                     to == KB_SUB_SYM ? "symbols" : (to == KB_SUB_NUM ? "digits" : "letters"));
            return;
        }
        s_kb_sub = to;
        ESP_LOGI(TAG, "kb: page -> %s (all 4 rows rebuilt)",
                 to == KB_SUB_SYM ? "symbols" : (to == KB_SUB_NUM ? "digits" : "letters"));
        kb_rebuild();        /* 整表换页 ⇒ 和切大小写走同一条重建路径 */
        return;
    }
    /* 🔴 空格键：label 是 token "Space"（屏上才画 "space"）⇒ **绝不能**走末尾的
     *    `kb_ins(label[0])`，那条路只插首字符 'S'。这里显式插一个真空格 (0x20)。
     *    ✅ 空格是合法输入：SSID 允许含空格，密码也允许（kb_ins 本身不挑字符）。 */
    if (strcmp(label, KB_SPACE_KEY) == 0) {
        kb_ins(' ');
        kb_refresh();
        return;
    }
    if (strcmp(label, "DEL") == 0) {
        if (s_kb_cur > 0) {
            memmove(&s_kb_buf[s_kb_cur - 1], &s_kb_buf[s_kb_cur], (size_t)(s_kb_len - s_kb_cur) + 1);
            s_kb_cur--;
            s_kb_len--;
            if (s_kb_len < 0) {
                s_kb_len = 0;
            }
        }
    } else if (strcmp(label, "OK") == 0) {
        kb_ok();
        return;                                  /* kb_ok 可能整页重建，别再刷旧对象 */
    } else {
        kb_ins(label[0]);
    }
    kb_refresh();
}

/* 键盘键的实际处理（由 wifi_tap_deferred 转调，点按回调只投递 row*100+col）。 */
static void kb_apply_kb_tap(int row, int col)
{
    const kb_key_t kk = kb_key_at(row, col);
    ESP_LOGI(TAG, "kb: tap row=%d col=%d key='%s'", row, col, kk.label);
    kb_apply(row, kk.label);
    kb_refresh();      /* 🔴 必须：把 tap_kb_key 填好的回显字符串刷到屏幕上 */
}

/* 建键：行 → 列顺序，空标签不建对象（行 2 的末四格空 ⇒ 整行 7 键）。 */
/* ── 键盘带「兜底层」─────────────────────────────────────────────────────
 * 🔴 2026-09-27 真机定位，同一片垫子解决两个病：
 *  ①「按靠屏幕的字母就按不动」：键盘行 union 横向覆盖 **26..334**（= 行 0 那 10 颗键；
 *    数字页的行 0/1 与整行空格同宽），最左那条 **x 24..26** 与最右那条 **x>334**
 *    是**没有任何对象认领**的死带。左死带只有 2px 宽（KB_PAD_LEFT=24 是硬边界）。
 *  ② 行与行之间的 **3px 缝**（x 任意、y 150..152 / 201..203 / 252..254）：
 *    四行全部按 KB_CLICK_PAD=0 ⇒ 键命中区 = 键体本身（30×48 < 纵向节距 51）⇒ 缝**故意**
 *    没人认领，没有垫子就会变成「按了没反应」，比误触更难查。
 *    ⚠️ 缝从 v2.0.102 的 5px 缩到 **3px**（五行化那轮定的，v2.0.104 保持）—— 缝**仍不为 0**
 *       是底线：分界线落在缝中点，缝越窄、抬手抖动越容易跨到邻行。
 * ⇒ 合起来用**一片「全屏宽 × 键盘带高」的透明垫**兜底：落在任何键命中区之外的点
 *    都穿透到它，由 kb_bind_slide() / kb_slide_released() 按「最近键心」派发
 *    tap_kb_key()（与真键完全同一条动作链）。
 *    ⚠️ 垫子必须**比键先建**（kb_build_keys 第一件事就是调它）：键是后建的兄弟对象、
 *       在上层，键命中区内的点仍优先归键，垫子只吃「缝」和两侧死带。
 *    ⚠️ 上沿严格贴键盘带上沿，绝不抢上方输入框 / 标题的点按。
 *    ⚠️ 上沿跟着 kb_row_cy() 走：= 行 0 键体上边 - 1。**改行心表必须同步改 KB_PAD_TOP**。
 *    ⚠️ s_kb_pad[] 保留 2 元素数组形状（3 处销毁点都按 2 个置空），但**只建 1 片**：
 *       旧版「左右两条窄带」已被这片全宽带完全覆盖，s_kb_pad[1] 恒为 NULL。
 *
 * 🔴🔴 2026-10-04（本轮核心修复）：**下沿从 266 铺到屏底 360。**
 *   为什么：`s_kb` 是铺满 360×360 的**可点**容器 ⇒ 垫子之外的区域点下去会被 s_kb
 *   自己吃掉、**什么都不发生**。而旧下沿 266 与最后一排键体下沿 265 只差 1px：
 *     · 手指落在最后一排的视觉中心时，只要上报值比手指**低一点点**（哪怕 5px），
 *       那一下就从"按到 DEL"变成"按到一片没有回调的空白" —— 用户原话
 *       「最后一排非常难点，都要靠上才能点中」，历史注释里的"y≈269 硬边界"就是这条。
 *     · 这条边界与面板无关（面板实测能报到 y=318，见 touch_calib 的日志），
 *       它纯粹是本文件自己划出来的。
 *   铺到屏底之后：下方**任何**位置的点按都会落到「最近键心」逻辑里 ⇒
 *   底部几排的纵向容错从「1px」变成「几十 px」，且**不会再出现"按了没反应"**。
 *   ⚠️ 代价：键盘下方那片空白区点一下会输入"最近的那颗键"。可接受 ——
 *      用户的原话正是「正常触摸屏应该哪里点击都能点到」。
 *   ⚠️ 不冲突的两件事：① 左边界仍是 KB_PAD_LEFT，让给平台返回手势；
 *      ② 键盘页**本来就没有**底部上滑返回手势（2026-09-29 按用户要求取消，
 *         连小横条一起删了，见 HINT_CY_CC 块）⇒ 垫子往下铺不会吃掉任何手势。
 *   ⚠️ 内部仍用 KB_BAND_BOT 表示"键真正占用的下沿"（= **末排**键体下边），
 *      诊断用的缝扫描只扫到那里，别拿 KB_PAD_BOT 当键盘带。 */
#define KB_PAD_TOP    (KB_TOP_Y - 1)
                                /* = 行 0 键体上沿(KB_TOP_Y=102) − 1 ⇒ **101**（老口径"跟着
                                 *    kb_row_cy 走"）。🔴 v2.0.104 起改成**由 KB_TOP_Y 派生**，
                                 *    不再写字面量：行心算式与垫子上沿现在是**同一个基准**，
                                 *    改 KB_TOP_Y 时两边一起走，不会再出现"改了行心忘了垫子"。
                                 * 🔴 v2.0.104：**仍是 101**（行 0 键体上沿仍是 102 ⇒
                                 *    KB_TOP_Y + KB_H/2 那个算式给的还是 126 行心）。
                                 *    来历（v2.0.101 起，仍然成立）：垫子上沿**绝不能落在键体上沿
                                 *    之下** —— 旧值 138 vs 当时键体上沿 139 只差 1px，就让顶排
                                 *    "按得稍高一点点整下没人接"，与"下沿 266 vs 265"完全同构。
                                 * ⚠️ 改 kb_row_cy 或 KB_H / KB_TOP_Y 必须回来核对这个值：
                                 *    留出空隙 = 顶排出现死带。 */
#define KB_PAD_BOT    360       /* 🔴 铺到屏底（旧值 266 = 当时末排键体下沿 265 + 1，见上） */
#define KB_BAND_BOT   302       /* = **末排**（功能行）键体下沿（诊断/缝扫描用；≠ KB_PAD_BOT）。
                                 * 🔴 v2.0.103 是 298（当时末排 = 4 颗功能键的行 4）；
                                 *    v2.0.104 键高 37→48、4 行铺满 102..302 ⇒ **302**。
                                 *    算式：行 3 行心 279 + KB_H/2(24) − 1 = **302**
                                 *    （偶数键高：键体占 cy−24 .. cy+23）。 */
/* ⚠️ KB_PAD_TOP/KB_BAND_BOT 与 kb_row_cy() 是**派生关系**，别再各写一份：
 *    TOP = 行 0 上沿 − 1 = KB_PAD_TOP + row*(KB_H+KB_VGAP) 的上沿；
 *    BAND_BOT = 末排行心 + KB_H/2 − 1。改 KB_H / KB_VGAP 后这两个数要一起重算。 */

/* 🔴 2026-09-27 第 7 次真机反馈（用户：「返回上一级的手势必须从**屏幕最左边**滑出才会触发，
 *    不然会和键盘滑动有冲突；键盘滑动的按下必须要在**键盘区域内**开始滑才算」）：
 *  病因 = **最左边这一条被垫子抢走了**。平台层的手势口径在 `sdgoods_swipe_back.c`：
 *    `SWIPE_EDGE_X=24`（起手点必须 x≤24）+ 捕获层只铺 x 0..55（`SWIPE_STRIP_W`）。
 *    而本垫子原来从 x=0 铺到 359，且它是 s_kb 的**前层**子对象（捕获层被
 *    `lv_obj_move_background()` 压到最底）⇒ 键盘带 y141..266 之内、x≤24 的起手
 *    全被垫子吃掉，返回手势在那条带里**根本收不到事件**。用户表现就是
 *    「想从左缘滑回上一级，却变成了选字母」。
 *  修法 = 把垫子左边界收到 **x = KB_PAD_LEFT(24)**，等于把「最左边 24px」原样还给返回手势：
 *    · x ≤ 24（y 任意）→ 捕获层 ⇒ 左→右滑返回上一级 ✅ 只有最左边才触发返回
 *    · x >  24（键盘带内）→ 键 / 垫子 ⇒ 键盘滑选 ✅ 键盘滑动必须从键盘区内起手
 *  ⚠️ 没被切掉任何键（🔴 2026-10-04 v2.0.104 按新几何重算）：键宽 30、列缝 1 ⇒
 *     行 0 左沿 **x=26**、行 1 是 **41**、行 2 是 **72**、行 3（功能行）是 **57**，
 *     数字页的整行空格与 5 颗数字键都是 **26** —— 全都 > 24；
 *     而 x 24..26 这条 2px 左死带**仍由垫子兜底**（「靠边按不动」的修法保持有效）。
 *     （⛔ 这里的 32/46/59（更早一版，键宽 25）、27/41/55（v2.0.102，键宽 27）与
 *       26/41/72/57（v2.0.103，注意那一版"行 3"是 z..m、"行 4"才是功能行）都是旧值。）
 *  ⚠️ 与上滑手势同一个原则：**隔离靠层级、不靠坐标错开** —— 捕获带现在铺满
 *     y 232..360（覆盖了垫子的下沿 266），两者在 y 232..266 整段重叠，靠的是
 *     键 / 垫子层级更高（捕获层每次 bind 被 move_background 压到最底），
 *     见 sdgoods_swipe_up.c 的宏头；这次只是把「左侧」也照此切开。
 *  ⚠️ 改这个值必须同步 `sdgoods_cc_debug_hitprobe()` 的缝扫描起点与
 *     `main/launcher_main.c` 里 'P'/'g' 两个调试键的坐标。 */
#define KB_PAD_LEFT   24        /* 左侧让给平台返回手势（= sdgoods_swipe_back.c 的 SWIPE_EDGE_X） */

/* ── 滑选（glide select）─────────────────────────────────────────────────
 * 用户 2026-09-27：「按键太小，要精确按确实比较难，能不能做**滑动到字母上抬手后为
 * 选择**」。这正是「键小按不准」的正解 —— 手指不必落在目标键内：
 *   按下 → 按住期间实时高亮「手指此刻所在的那颗键」；**抬手 → 选抬手位置那颗**。
 *   轻点（不滑）等价于「按下位置 = 抬手位置」⇒ 手感与原来完全一致，零学习成本。
 *
 * 🔴 为什么 PRESSING / RELEASED 一定发得回来（lv_indev.c，别凭感觉）：
 *    键上有 PRESS_LOCK（sdgoods_tap_lock / normalize 补的），lv_indev.c:838 那次
 *    「按下期间重新命中测试」被 `PRESS_LOCK == false` 挡住 ⇒ act_obj 不会被换成
 *    手指掠过的别的键，PRESSING / RELEASED **始终发给按下时那颗对象**。
 *    ⇒ 所以回调里**只能**读 lv_indev_get_point() 的**实时坐标**；
 *      绝不能用事件对象自己的坐标（那永远是按下时那颗 ⇒ 滑选完全失效）。
 *
 * ⚠️ 为什么不复用 sdgoods_tap_bind：那个包装的是「点按」语义 —— 位移超过
 *    SDGOODS_TAP_SLOP(24) 就**丢弃**动作（防滑动误触）。键盘这里要的恰恰相反
 *    （滑动才是主路径），所以自己绑三事件 + tap_lock，不走那个包装。
 * ⚠️ 与手势层不冲突：swipe_up 的捕获带（x 74..285、y 232..360）与键盘带
 *    （y 141..266）**有重叠**，但键 / 垫子层级更高（捕获层每次 bind 都被
 *    move_background 压到最底）⇒ 键盘带内的按下永远归键，滑选不会被截走。
 *    捕获带多出来的 y 266..360 是键盘**没有**控件的那一段（也正是面板不上报的死区）
 *    ⇒ 本页行为与第三版完全一致。swipe_back 走 x<56 那条带，与本区横向不相交。
 * ⚠️「最近键心」是**兜底垫与滑选共用的唯一判定**（kb_hit_index）：改一处即改两处。 */

/* 🔴 2026-09-27 第 6 次真机反馈（用户：「滑动出键盘区域时，应该显示最近那个字母」）：
 *    旧实现有一道「纵向出带（KB_PAD_TOP/BOT ± KB_SLIDE_MARGIN）即返回 -1」的闸门 ——
 *    手指滑到键盘带以外（上方输入框一侧 / 下方状态行一侧）就 preview 清空、抬手判 none
 *    ⇒ 用户观感是「滑出去就什么都没了」。现在**取消这道闸门**：一律取「最近键心」那颗键。
 * ✅ 安全性：本函数只服务**滑选**（kb_slide_hit_now → 三个 slide 回调），而滑选三事件
 *    由 PRESS_LOCK 锁在**按下时那颗对象**上 ⇒ 手指滑到天边也不会被 swipe_up /
 *    swipe_back 手势层截走，所以「出带也取最近键」不会被误触放大。
 *    （「按下」本身仍受几何限制：落点不在带内就压不到键/垫子，压根进不来这条路径。） */

static int s_kb_hover = -1;      /* 当前高亮的键在 s_kb_meta 中的下标；-1 = 无 */

/* 屏幕坐标 → 最近键下标（无纵向闸门，见上）。只有 s_kb 不在时才返回 -1。 */
static int kb_hit_index(int x, int y)
{
    if (!s_kb || s_kb_n <= 0) {
        return -1;
    }
    /* ⚠️ lv_indev_get_point 与 lv_obj_get_coords 都是**屏幕绝对坐标**，
     *    两端必须同一空间比较，不要再减 s_kb 的偏移（否则整体平移一段）。 */
    int best = -1, bestd = 1 << 28;
    for (int i = 0; i < s_kb_n; i++) {
        lv_obj_t *o = s_kb_meta[i].obj;
        if (!o) {
            continue;
        }
        lv_area_t a;
        lv_obj_get_coords(o, &a);
        const int dx = (int)((a.x1 + a.x2) / 2) - x;
        const int dy = (int)((a.y1 + a.y2) / 2) - y;
        int d = dx * dx + dy * dy;
        /* 🔴 v2.0.101：改变上下文的功能键（Aa / Sym·abc / OK）加距离惩罚 ——
         *    抬手抖到它们的边缘时不再被误命中（真机采样：按 `a` 偏左 15px 就切了大小写，
         *    屏幕上不出字符，用户读作"按了没反应"）。DEL **不在内**，理由见 kb_label_is_mode_fn。 */
        if (kb_label_is_mode_fn(kb_key_at(s_kb_meta[i].row, s_kb_meta[i].col).label)) {
            d += KB_FN_MODE_PEN;
        }
        if (d < bestd) { bestd = d; best = i; }
    }
    return best;
}

static void kb_hover_paint(int idx, bool on)
{
    if (idx < 0 || idx >= s_kb_n) {
        return;
    }
    lv_obj_t *o = s_kb_meta[idx].obj;
    if (!o) {
        return;
    }
    /* 只动边框，不动背景 / 文字：背景下有 PRESSED 态色、Shift 键有 "Aa" 着色，
     * 都在既有逻辑里，混进来会互相覆盖（同色还会让文字看不见）。 */
    /* ⚠️ 描边默认**主题色**；但 2026-09-28 口径 ⑤ 之后**有键的底就是主题色**
     *    （符号页的 abc、以及大写锁定时的 Aa）—— 描边与底同色 = 高亮完全看不见，
     *    正是上一版给功能键加白描边要解决的那个问题。
     *    ⇒ 按**键自己当前的底色**选描边色：底≈主题色 ⇒ 白描边，其余 ⇒ 主题色描边。
     *    🔴 读的是对象自己的样式（state 0），所以切页 / 切大小写 / 将来再加同款键
     *      都自动跟着变，**不需要**再往 kb_meta_t 里加状态位（上一版加过 `fn` 又删掉了）。
     *    ⚠️ 比较用 `.full`：本工程 LV_COLOR_DEPTH=16（sdkconfig），lv_color_t 就是
     *      一个 16 位值，两次 `lv_color_hex(CC_COLOR_THEME)` 的转换结果必然逐位相同。 */
    lv_obj_set_style_border_width(o, on ? 2 : 0, 0);
    if (on) {
        const lv_color_t bg = lv_obj_get_style_bg_color(o, 0);
        const lv_color_t theme = lv_color_hex(CC_COLOR_THEME);
        lv_obj_set_style_border_color(o, (bg.full == theme.full) ? lv_color_white() : theme, 0);
    }
}

/* 🔴 只在「高亮目标变化」时才改样式：LVGL 的样式缓存经不起每帧写，
 *    每帧调 set_style_* 会让缓存反复失效、整屏重绘（首页选中环踩过同一个坑）。 */
static void kb_hover_set(int idx)
{
    if (idx == s_kb_hover) {
        return;
    }
    kb_hover_paint(s_kb_hover, false);
    s_kb_hover = idx;
    kb_hover_paint(s_kb_hover, true);
    /* 🔴 手指压着键区 ⇒ 键上的高亮只是辅助，**真正看得见的是输入框那一行**：
     *    滑到哪就把「抬手后的结果」渲染过去（见 kb_preview_from / kb_field_text）。
     *    这也顺带修掉「缓冲区为空时按 DEL / Shift / 123 没有任何可见变化」的误判。 */
    kb_preview_from(s_kb_hover);
    kb_refresh();
}

/* 取「手指此刻」的最近键 —— 绝不换成事件对象的坐标，理由见上面 🔴。 */
static int kb_slide_hit_now(int *px, int *py)
{
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) {
        return -1;
    }
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    if (px) { *px = (int)p.x; }
    if (py) { *py = (int)p.y; }
    return kb_hit_index((int)p.x, (int)p.y);
}

/* 🔴 v2.0.101：「轻点粘性」的落点真值 —— PRESSED 那一刻的坐标与命中的键。
 *    只服务 kb_slide_pressed / kb_slide_released 这一对，判据见 KB_TAP_STICKY_R2。 */
static int s_kb_press_idx = -1;
static int s_kb_press_x   = 0;
static int s_kb_press_y   = 0;

static void kb_slide_pressed(lv_event_t *e)
{
    (void)e;
    int px = 0, py = 0;
    s_kb_press_idx = kb_slide_hit_now(&px, &py);
    s_kb_press_x = px;
    s_kb_press_y = py;
    kb_hover_set(s_kb_press_idx);
}

static void kb_slide_pressing(lv_event_t *e)
{
    (void)e;
    kb_hover_set(kb_slide_hit_now(NULL, NULL));     /* 手指滑到哪，高亮就跟到哪 */
}

/* 按下→抬手算不算"没怎么动"（= 一次轻点，而不是滑选）。判据与理由见 KB_TAP_STICKY_R2。 */
static bool kb_tap_is_sticky(int x, int y)
{
    if (s_kb_press_idx < 0) {
        return false;
    }
    const int dx = s_kb_press_x - x;
    const int dy = s_kb_press_y - y;
    return (dx * dx + dy * dy) <= KB_TAP_STICKY_R2;
}

static void kb_slide_released(lv_event_t *e)
{
    (void)e;
    /* 🔴 以**抬手**位置为准（不是按下位置）—— 这一行就是「滑选」的全部。
     * ⚠️ 唯一例外 = 「轻点粘性」：位移 ≤ KB_TAP_STICKY_R2 时算轻点，改判**按下时**那颗。
     *    为什么必须例外：手指轻点时按下与抬起之间本来就有 10~20px 的质心抖动，而键半格
     *    只有 13.5px —— 这点抖动足以把抬手点推到隔壁（真机四键采样的 0→9 / m→n / a→Aa
     *    全是这么来的）。滑选不受影响：要选隔壁那颗，位移必然 ≥ 一个横向节距(28px)。 */
    int x = 0, y = 0;
    int idx = kb_slide_hit_now(&x, &y);
    const bool sticky = kb_tap_is_sticky(x, y);
    if (sticky) {
        idx = s_kb_press_idx;
    }
    kb_hover_set(-1);
    if (idx >= 0) {
        ESP_LOGI(TAG, "kb slide: (%3d,%3d) -> key#%d r%d c%d '%s'%s",
                 x, y, idx, s_kb_meta[idx].row, s_kb_meta[idx].col,
                 kb_key_at(s_kb_meta[idx].row, s_kb_meta[idx].col).label,
                 sticky ? " (tap-sticky)" : "");
        tap_kb_key(&s_kb_meta[idx]);     /* 与真键完全同一条动作链 */
    } else {
        ESP_LOGI(TAG, "kb slide: (%3d,%3d) -> none (out of band)", x, y);
    }
}

/* ── DEL **长按** = 一键清空整个输入框 ────────────────────────────────────
 * 🔴 2026-10-04 v2.0.103（用户：「长按del可以全部清除输入框里的内容」）。
 *    本文件**首次**使用 LVGL 的长按事件（此前全文件 `LV_EVENT_LONG_PRESSED` 零命中）。
 *
 * 机制（逐行读 components/lvgl/src/core/lv_indev.c 得到，不是猜的）：
 *  · 阈值 = `driver->long_press_time` = **LV_INDEV_DEF_LONG_PRESS_TIME = 400 ms**
 *    （lv_hal_indev.h:37，本工程没改过）。indev 每读一拍检查一次：
 *      `if(scroll_obj == NULL && long_pr_sent == 0 && elaps(pr_timestamp) > 400)`
 *        ⇒ 发 LV_EVENT_LONG_PRESSED（lv_indev.c:920-931）。
 *  · ⚠️ **`scroll_obj == NULL` 是硬条件**：手指按住不动 ⇒ scroll_sum 过不了
 *    `scroll_limit` ⇒ 不会被认成滚动 ⇒ 条件成立。「按住不动 400ms」必进这条分支。
 *  · ⚠️ 之后每 **long_press_repeat_time = 100 ms**（lv_hal_indev.h:41）还会发
 *    LV_EVENT_LONG_PRESSED_REPEAT。**本功能故意不注册它** —— "清空"是幂等的，
 *    重复清没有"再清一层"的含义；注册了反而要在按住期间白跑几十次 kb_refresh。
 *  · RELEASED **一定会发**（lv_indev.c:970，与 long_pr_sent 无关）⇒ 抬手后照样走
 *    kb_slide_released → tap DEL。**这里不需要额外的守卫标志**：清空后 s_kb_cur == 0，
 *    kb_apply 的 DEL 分支 `if (s_kb_cur > 0)` 自然不成立，那一次点按等于 no-op。
 *    （串口上会看到 `kb: DEL long-press -> clear all` + `kb: input cleared (was N chars)`
 *      紧跟一条 `key='DEL'` 的 tap 日志 —— 这是预期。）
 *
 * ⚠️ 事件绑在**对象**上：按下落在键体上 ⇒ act_obj 就是那颗 DEL 键
 *    （键带 PRESS_LOCK，lv_indev.c:837 不会在按住期间改判对象）。
 * ⚠️ 但按到**列缝 / 行缝 / 键区两侧死带**时 act_obj 是兜底垫 —— 不管它就会变成
 *    「长按时灵时不灵」。所以垫子绑同一个判据，用 kb_hit_index 取**最近键**，
 *    只有最近键是 DEL 才清（与点按的派发口径完全一致）。
 * ⚠️ 真正的清空动作**复用 kb_clear_input()**（本文件 **5442 行**，原先只服务「配对失败后重输」）
 *    —— 别在这里再写一份：两个定义会撞 `redefinition of 'kb_clear_input'`（本轮编译实测）。 */
static void kb_del_long_pressed(lv_event_t *e)
{
    (void)e;
    /* 事件直接来自那颗 DEL 键对象，无需再判下标。先打一行"是谁触发的"，
     * 后面紧跟 kb_clear_input 自己那行 "(was N chars)" ⇒ 串口上成对出现，便于验收。 */
    ESP_LOGI(TAG, "kb: DEL long-press -> clear all");
    kb_clear_input();
}

/* 兜底垫上的长按：只有「最近键 == DEL」才算长按 DEL（手指落在缝里也算）。 */
static void kb_pad_long_pressed(lv_event_t *e)
{
    (void)e;
    const int idx = kb_slide_hit_now(NULL, NULL);
    if (idx < 0) {
        return;                     /* 手指已滑出键盘带：无最近键 */
    }
    const kb_key_t kk = kb_key_at(s_kb_meta[idx].row, s_kb_meta[idx].col);
    if (strcmp(kk.label, "DEL") != 0) {
        return;                     /* 长按别的键没有额外语义（抬手仍照常派发最近键） */
    }
    ESP_LOGI(TAG, "kb: DEL long-press (via pad, nearest key='%s') -> clear all", kk.label);
    kb_clear_input();
}

/* 键与兜底垫绑**同一套**滑选手势（手指落在缝里 / 死带时按下的是垫子，同样要能滑选）。 */
static void kb_bind_slide(lv_obj_t *o)
{
    sdgoods_tap_lock(o);
    lv_obj_add_event_cb(o, kb_slide_pressed,  LV_EVENT_PRESSED,  NULL);
    lv_obj_add_event_cb(o, kb_slide_pressing, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(o, kb_slide_released, LV_EVENT_RELEASED, NULL);
}

static void kb_build_pads(lv_obj_t *parent)
{
    /* kb_rebuild()（切数字/字母、切大小写）会再走一遍 kb_build_keys()，
     * 旧垫子还挂在 s_kb 上 ⇒ 先删掉，否则每切一次模式就多叠一层。 */
    for (int i = 0; i < 2; i++) {
        if (s_kb_pad[i]) {
            lv_obj_del(s_kb_pad[i]);
            s_kb_pad[i] = NULL;
        }
    }

    /* 一片铺满整条键盘带：右侧死带 + 所有列缝 / 行缝都由它兜底。
     * 🔴 左边界从 0 收到 **KB_PAD_LEFT(24)**：那 24px 让给平台返回手势，
     *    理由与全部连带影响见 KB_PAD_LEFT 宏上方的说明。 */
    lv_obj_t *pad = lv_obj_create(parent);
    lv_obj_remove_style_all(pad);
    lv_obj_set_size(pad, 360 - KB_PAD_LEFT, KB_PAD_BOT - KB_PAD_TOP + 1);
    lv_obj_set_pos(pad, KB_PAD_LEFT, KB_PAD_TOP);
    lv_obj_set_style_bg_opa(pad, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(pad, 0, 0);
    lv_obj_set_style_pad_all(pad, 0, 0);
    lv_obj_set_scrollbar_mode(pad, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(pad, LV_OBJ_FLAG_SCROLLABLE);
    kb_bind_slide(pad);
    /* 🔴 垫子也要吃长按：手指落在缝里时 act_obj 是垫子 ⇒ 不绑这条，「长按 DEL」就会
     *    时灵时不灵。判据（最近键是不是 DEL）见 kb_pad_long_pressed。 */
    lv_obj_add_event_cb(pad, kb_pad_long_pressed, LV_EVENT_LONG_PRESSED, NULL);
    s_kb_pad[0] = pad;
}

/* 本排的**有标签键是否同 span** —— 决定键宽走"均分"还是"按 span 加权"（v2.0.107）。
 * ⚠️ 取槽循环必须与 kb_build_keys / kb_row_cols / kb_row_nkeys **逐字同构**
 *    （同样的双条件 + 同一个"跳空槽"规则），否则三处对"这一排几颗键"会有分歧。 */
static bool kb_row_spans_mixed(int row)
{
    int first = -1;
    int col = 0;
    for (int i = 0; i < KB_COLS && col < KB_COLS; i++) {
        const kb_key_t kk = kb_key_at(row, col);
        col += kk.span;
        if (kk.label[0] == '\0') {
            continue;
        }
        if (first < 0) {
            first = kk.span;
        } else if (kk.span != first) {
            return true;
        }
    }
    return false;
}

/* 按 **span 加权** 分配键宽（只在 kb_row_spans_mixed() 为真时调用，v2.0.107）。
 *   w_i = floor(avail × span_i / 槽数)；剩下不足的 px 逐个给"**亏得最多**"的那颗
 *   （亏空 = avail×span_i − w_i×槽数，等价于最大余数法；并列时给靠后的一颗，
 *    与 kb_extra_at "余数摊两端"的精神一致）。
 * 🔴 不变式：Σout + (nk−1)·KB_GAP == band —— 因为 Σspan == 槽数、band == 槽数×节距 − 1
 *     ⇒ 加权版和均分版算出来的**排宽完全相同**，只是分配不同。
 * 例（符号页 / 数字页功能行：avail = 247 − 2×1 = 245、槽数 8、span 2/4/2）：
 *   245×2/8 = 61.25 → 61、245×4/8 = 122.5 → 122、61.25 → 61（合计 244）
 *   ⇒ 差 1px 给亏空最大的中间那颗 ⇒ **61 / 123 / 61**。
 * ⚠️ 只被这一行用到；同 span 的行**不许**改走这里（见 kb_build_keys 里那条警告）。 */
static void kb_row_widths(int row, int nk, int avail, lv_coord_t *out)
{
    const int cols = kb_row_cols(row);
    if (cols <= 0 || nk <= 0) {
        for (int i = 0; i < nk; i++) {
            out[i] = (lv_coord_t)(nk > 0 ? avail / nk : 0);
        }
        return;
    }
    int sum = 0;
    int n = 0;
    int col = 0;
    for (int i = 0; i < KB_COLS && col < KB_COLS && n < nk; i++) {
        const kb_key_t kk = kb_key_at(row, col);
        col += kk.span;
        if (kk.label[0] == '\0') {
            continue;
        }
        out[n] = (lv_coord_t)((avail * kk.span) / cols);
        sum += (int)out[n];
        n++;
    }
    /* 余下的 px：每次给"亏空最大"的那一颗（亏空 = avail×span − out×槽数）。 */
    for (int left = avail - sum; left > 0; left--) {
        int best = -1;
        int best_gap = -1;
        int col2 = 0;
        int m = 0;
        for (int i = 0; i < KB_COLS && col2 < KB_COLS && m < nk; i++) {
            const kb_key_t kk = kb_key_at(row, col2);
            col2 += kk.span;
            if (kk.label[0] == '\0') {
                continue;
            }
            const int gap = avail * kk.span - (int)out[m] * cols;
            if (gap >= best_gap) {          /* >= ⇒ 并列时取靠后的那颗 */
                best_gap = gap;
                best = m;
            }
            m++;
        }
        if (best < 0) {
            break;
        }
        out[best] = (lv_coord_t)((int)out[best] + 1);
    }
}

static void kb_build_keys(void)
{
    memset(s_kb_meta, 0, sizeof(s_kb_meta));
    s_kb_hover = -1;            /* 🔴 旧键对象即将被删/重建，高亮下标必须先失效 */
    kb_build_pads(s_kb);        /* 🔴 必须先建垫：键后建 ⇒ 在上层，仍优先吃点按 */
    int k = 0;
    for (int r = 0; r < KB_ROWS; r++) {
        const int cy = kb_row_cy(r);
        const int band = kb_row_band(r);           /* 本排要铺满的宽度（v2.0.106） */
        const int rx   = kb_row_x0(r);             /* 整排自身居中（见 kb_row_band） */
        const int nk   = kb_row_nkeys(r);
        /* 🔴 v2.0.106：**不再共用一个 KB_PITCH** —— 每排自己算键宽，把 [rx, rx+band) 铺满，
         *    余数按"两端对称"摊给最外几颗（kb_extra_at）。见 kb_row_band 的长注释。
         *    ⚠️ 均分算法假定**同一排里所有键的 span 相同**（字母排全是 span 1、字母页功能行
         *       4 颗 span 2、数字页四行各 3 颗 span 2、配对码四行各 3 颗 span 2 —— v2.0.108）。
         *    ⚠️ v2.0.108 中途曾给字母页末排最后一颗 `OK` 加过一条 `let_fn_last` 覆盖分支
         *       （把它在圆内向后延伸到 312）—— 该分支**已随"OK 宽度不变"的口径整体删除**
         *       ⇒ 全固件**只剩两条路径**（同 span 均分 / 按 span 加权），别再找第三条。
         *       OK 现在的视觉区分是**主题色描边**（KB_OK_BORDER_*），与宽度无关。
         *    🔴🔴 v2.0.107：这条假定**第一次被打破** —— 符号页 / 数字页的功能行删掉 `Aa`
         *       之后是 **span 2/4/2** 的宽窄混排 ⇒ **那一行**走"按 span 加权"
         *       （kb_row_widths；上一版注释里预告的正是这件事）。
         *       ⚠️ **同 span 的行必须继续走均分路径**：那条路径的字节输出就是 v2.0.106 的
         *          实测表（30 / 33~34 / 37~38 / 61…），别让加权路径去碰它。 */
        const int avail = band - (nk - 1) * KB_GAP;
        const int wbase = (nk > 0) ? avail / nk : 0;
        const int extra = (nk > 0) ? avail - wbase * nk : 0;
        const bool mixed = kb_row_spans_mixed(r);      /* 本排 span 是否混排（v2.0.107） */
        lv_coord_t w_row[KB_COLS] = {0};               /* 混排时的逐颗键宽（否则不用） */
        if (mixed) {
            kb_row_widths(r, nk, avail, w_row);
        }
        int x = rx;                                /* 键左沿游标（逐颗累加，不再乘节距） */
        int ord = 0;                               /* 第几颗键（决定它有没有分到那个 +1px） */
        int col = 0;
        /* 🔴 两个条件缺一不可：span>1 时槽号会跳（现最大 span 4 = 符号页的 `abc`），
         *    只看 i 会在列走完 KB_COLS 之后继续取值 ⇒ 越界读 label=NULL ⇒ 崩。
         *    （v2.0.108 之前这里举的例子是"数字页行 2 的 Space 一跳 10 格"——
         *      那颗 span 10 的整行空格已随本轮重排删除，现在全固件最宽只到 span 4。） */
        for (int i = 0; i < KB_COLS && col < KB_COLS; i++) {
            const kb_key_t kk = kb_key_at(r, col);
            col += kk.span;
            if (kk.label[0] == '\0') {
                continue;
            }
            lv_coord_t kw = mixed
                          ? w_row[ord]                                   /* span 加权（v2.0.107） */
                          : (lv_coord_t)(wbase + kb_extra_at(nk, extra, ord));
            /* 🔴 这里曾经是 v2.0.108 的 `let_fn_last` 覆盖分支 —— 把**字母页功能行的最后一颗
             *   `OK`** 在圆内向后延伸到 312（原口径「OK键右边增加宽度到和m对齐」）。
             *   **已整体删除**：用户随后改口「ok键宽度不变，ok键加个主题色描边」⇒
             *   键宽回到均分结果（61px），区分改走 KB_OK_BORDER_*（见下面建键那段）。
             *   ⚠️ 别再把它加回来：圆内极限 312 那版按物理屏圆 R=180 只余 0.26px、
             *      且越出 176 安全圈 3.7px（算式见本文件键盘几何那段长注释）。 */
            const int key_x = x;                   /* 记下左沿：下面判"是不是贴着左缘" */
            ord++;
            lv_obj_t *key = lv_obj_create(s_kb);
            lv_obj_set_scrollbar_mode(key, LV_SCROLLBAR_MODE_OFF);   /* 键内不画滑动把手 */
            lv_obj_set_size(key, kw, KB_H);
            lv_obj_set_pos(key, key_x, cy - KB_H / 2);
            x += kw + KB_GAP;
            /* 🔴 **底只有一套**（常态 0x2C2C2E / 按下 0x55555C）：功能键与普通键同底，
             *    区别只落在**文字颜色**上 —— 用户 2026-09-28 第 ③ 条口径。
             *    ⚠️ 唯一例外是 Aa 的选中态（整键反色），在下面 shift 分支里单独刷，
             *       所以这里不再按 fn_key 分底。 */
            const bool fn_key = kb_label_is_fn(kk.label);
            lv_obj_set_style_radius(key, 6, 0);
            lv_obj_set_style_bg_color(key, lv_color_hex(KB_KEY_BG), 0);
            lv_obj_set_style_bg_opa(key, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(key, 0, 0);
            lv_obj_set_style_shadow_width(key, 0, 0);
            lv_obj_set_style_bg_color(key, lv_color_hex(KB_KEY_BG_PRESSED), LV_STATE_PRESSED);
            /* ★ v2.0.108：**OK 键加主题色描边**（用户口径「ok键宽度不变，ok键加个主题色描边」）。
             *   由来：本轮先做的是"把 OK 右边加宽到圆内极限 312"，被用户否掉 —— 原话里
             *   "宽度不变"是前提、"主题色描边"才是要的东西。**别再顺手把它加宽**。
             *   为什么描边可行：LVGL 的 border 画在对象**内部**，不撑大 bounding box ⇒
             *   键宽 / 键心 / 命中区 / 排带**一个像素都不动**（这正是"宽度不变"的字面兑现）。
             *   ⚠️ 判据必须用 **token == "OK"**（不是屏上字面量、也不是行列号、更不是页判断）：
             *      字母页行 3 第 4 颗 与 配对码页行 3 第 3 颗 都命中 —— 两页的 OK 是同一个
             *      语义（提交），按"同类入口要逐字照抄副作用"的原则**同步加**。
             *      符号页 / 数字页已无 OK（v2.0.108 删了）⇒ 自然不涉及。
             *   ⚠️ 颜色 = 主题色 #A1E307（CC_COLOR_THEME），与功能键文字同色；
             *      宽度 2px + 上面已设的 radius 6 ⇒ 描边带圆角，与键体形状一致。
             *   ⚠️ 按下态只换底（KB_KEY_BG_PRESSED）不换描边 ⇒ 按下去仍看得见主题色圈。
             *   ⚠️ **描边像素落在键体最外 2px 内** ⇒ 任何"按像素判键左右边界"的验收脚本，
             *      在 OK 这一颗上量到的亮边就是描边本身（不是键体变宽）。 */
            if (strcmp(kk.label, "OK") == 0) {
                lv_obj_set_style_border_width(key, KB_OK_BORDER_W, 0);
                lv_obj_set_style_border_color(key, lv_color_hex(KB_OK_BORDER_COLOR), 0);
            }
            /* 🔴 2026-09-27 真机踩坑：LVGL 默认主题给裸 lv_obj 挂 card 样式 pad_all≈15
             *    （lv_theme_default.c:750，同 wifi 列表行那个坑）。键只有 25×30，
             *    pad 15 会把内容区压成 0 高 ⇒ 键上的子对象（现在的大小写 "Aa" 文字、
             *    当年的 Shift 箭头）被推到键外裁没，肉眼看就是「Shift 键是空的」。
             *    必须清零 pad；文字再用 lv_obj_center 落在键心。 */
            lv_obj_set_style_pad_all(key, 0, 0);
            /* 🔴 无缝命中区（KB_CLICK_PAD=0）。**唯一例外** = 行 0 的首键 `1`：
             *    只有它贴着 KB_PAD_LEFT(24)，左扩 8px 才不至于"落点一偏左就掉出垫子"，
             *    见 KB_EDGE_PAD_L。右扩会被后建的 `2` 吃掉，所以等于纯左扩。
             *    ⚠️ 槽号必须用 `col - kk.span` —— col 在上面已被 span 累加过，不能用循环变量 i。 */
            const int slot0 = col - kk.span;
            /* 🔴 v2.0.106：左侧扩边从"**只有行 0 首键**"放宽到"**所有贴着左缘的首键**"。
             *    理由：v2.0.105 只有行 0 的 `q` 落在 x=26（垫左沿 KB_PAD_LEFT=24，只差 2px），
             *    另两排首键在 41 / 57，离得远、不需要；v2.0.106 **三排等宽化**之后，三排首键
             *    **全都**落到 x=26 ⇒ 同一风险必须在三排上同值处理（"同类入口要逐字照抄副作用"）。
             *    判据用**键左沿 ≤ KB_PAD_LEFT+2**，而不是写死行号：功能行(x0=57)与配对码页
             *    (x0=76)自然落选，将来再改行宽也不会漏。 */
            lv_obj_set_ext_click_area(key, (slot0 == 0 && key_x <= KB_PAD_LEFT + 2)
                                           ? KB_EDGE_PAD_L : KB_CLICK_PAD);

            /* 大小写键用 "Aa" 文字标识（用户 2026-09-27 口径：**去掉箭头、改用 Aa**）；
             * 大小写状态由**整键反色**表达（2026-09-28 第 ③ 条，最终口径：
             * 未选中 = 深灰底 + 主题色字；大写锁定 = 主题色底 + 黑字 —— 见 KB_FN_SEL_* 宏）；
             * 其余键照旧画文字。
             * ⚠️ 显示写 "Aa"，但**逻辑标记必须仍是 KB_SHIFT_KEY("Shift")**（见键表）：
             *    kb_apply() 靠这个 token 认「大小写切换」，别的键的 label 都是真实输入内容。
             *    若把 KB_SHIFT_KEY 也改成 "Aa" 当 token，虽已无模式键撞车，但仍会破坏
             *    「显示字面量 ≠ 逻辑标记」这条约定 —— 将来想换图标标识又会连累分派逻辑。
             * ⚠️ 文字子对象必须 lv_obj_center 且父键 pad_all=0（见上），否则被推到键外裁没。 */
            if (strcmp(kk.label, KB_SHIFT_KEY) == 0) {
                /* 🔴 大写锁定 = **整键反色**（用户 2026-09-28 第 ③ 条口径：
                 *    「Aa 选中后 Aa 按键底色是主题色、文字为黑色」）：
                 *      未选中 = 底深灰 0x2C2C2E + 字主题色（与其它功能键完全一致）；
                 *      选中   = 底主题色        + 字黑。
                 * ⚠️ 底色与按下色都必须在这里**覆盖**掉上面那套默认值 ——
                 *    上面只认「是不是功能键」，不知道大小写状态。 */
                lv_obj_set_style_bg_color(key,
                        lv_color_hex(s_kb_shift ? KB_FN_SEL_BG : KB_KEY_BG), 0);
                lv_obj_set_style_bg_color(key,
                        lv_color_hex(s_kb_shift ? KB_FN_SEL_PRESSED : KB_KEY_BG_PRESSED),
                        LV_STATE_PRESSED);
                lv_obj_t *kl = lv_label_create(key);
                lv_label_set_text(kl, "Aa");
                lv_obj_set_style_text_font(kl, KB_FN_FONT, 0);
                lv_obj_set_style_text_color(kl,
                        s_kb_shift ? lv_color_hex(KB_FN_SEL_FG) : lv_color_hex(KB_FN_FG), 0);
                lv_obj_center(kl);
            } else if (strcmp(kk.label, KB_LET_KEY) == 0) {
                /* 🔴 符号页那颗「切回字母页」：token 是 KB_LET_KEY("ABC")，屏上画**小写 "abc"**。
                 *    为什么不像其它功能键那样照抄 token：3 个大写在 12px 下仍要 26.5px
                 *    （14px 30.9 / 16px 35.4），而键内宽只有 25px ⇒ 两端被裁（真机放大截图：
                 *    'A' 左竖与 'C' 右弧被削）；小写 "abc" 只要 21.9px，留白 3px 有余。
                 * 🔴 口径 ⑤（2026-09-28）：「abc按键 底色改为主题色，文字颜色改为黑色」
                 *    ⇒ 直接落 KB_LET_* 三个宏，外观与「Aa 大写锁定」同款（主题底 + 黑字），
                 *      所以底下**必须把常态底与按下底都覆盖掉**（上面那套只认「是不是功能键」）。
                 *    ⚠️ 与空格键同理：**token ≠ 屏上字面量**，token 一个字都不能动
                 *    （kb_apply 靠它分派「切页/插入」两种语义）。 */
                lv_obj_set_style_bg_color(key, lv_color_hex(KB_LET_BG), 0);
                lv_obj_set_style_bg_color(key, lv_color_hex(KB_LET_PRESSED), LV_STATE_PRESSED);
                lv_obj_t *kl = lv_label_create(key);
                lv_label_set_text(kl, "abc");
                lv_obj_set_style_text_font(kl, KB_FN_FONT, 0);
                lv_obj_set_style_text_color(kl, lv_color_hex(KB_LET_FG), 0);
                lv_obj_center(kl);
            } else if (strcmp(kk.label, KB_SPACE_KEY) == 0) {
                /* 🔴 空格键：token 是 "Space"，屏上画 **小写 "space"**。
                 *    画 token 本身会变成全大写 "SPACE"（与系统键盘惯例不符）；
                 *    什么都不画（真塞一个空格字符）又认不出这颗是空格键。
                 * 🔴 v2.0.108：键宽从 span 10（整行 309px）缩到 **span 2（61px）**
                 *    —— 空格搬回符号页行 3 的第 3 格（原 `OK` 位）。内容区 61px，
                 *    16px 的 "space" 墨迹 ≈ 43.6px（见 KB_FIELD_W / KB_HINT_GAP 那段的实测），
                 *    左右各余 ≈ 8px ⇒ **不裁字**。⚠️ 若将来再把这一格改窄，必须先量这段墨迹。 */
                lv_obj_t *kl = lv_label_create(key);
                lv_label_set_text(kl, "space");
                lv_obj_set_style_text_font(kl, &si_yuan_black_icon_16, 0);
                lv_obj_set_style_text_color(kl, lv_color_white(), 0);
                lv_obj_center(kl);
            } else {
                lv_obj_t *kl = lv_label_create(key);
                lv_label_set_text(kl, kk.label);
                /* 键面 30×48（v2.0.104），字号：普通输入键 16px（上下各留 16px 白）/
                 * 功能键 **12px**（ASCII 子集，见 KB_FN_FONT —— 字号是按**宽度**定的，
                 * 理由见那段注释）。
                 * ⚠️ 不能换非 si_yuan 字体族：只有这套带 ASCII 子集，别的会显示成方框。 */
                /* 🔴 DEL 走**红字**（用户 2026-09-28 口径 ④「DEL按键 文字颜色改为红色」）：
                 *    「删除」是破坏性操作，给它一套独立的语义色，与输入框右侧的红字提示
                 *    KB_COLOR_HINT 同色（0xFF453A）。它是唯一被点名的输入型功能键 ——
                 *    Sym / Aa / abc / OK 仍按常态走主题色字。 */
                const bool is_del = (strcmp(kk.label, "DEL") == 0);
                lv_obj_set_style_text_font(kl, fn_key ? KB_FN_FONT : &si_yuan_black_icon_16, 0);
                lv_obj_set_style_text_color(kl,
                        is_del ? lv_color_hex(KB_FN_DEL_FG)
                               : fn_key ? lv_color_hex(KB_FN_FG) : lv_color_white(), 0);
                lv_obj_center(kl);
            }

            s_kb_meta[k].row = r;
            s_kb_meta[k].col = col - kk.span;
            s_kb_meta[k].obj = key;
            kb_bind_slide(key);      /* 滑选（不是 sdgoods_tap_bind，理由见上面 🔴） */
            /* 🔴 DEL 额外绑**长按 = 清空整个输入框**（用户 2026-10-04 口径）。
             *    ⚠️ 必须绑在**键对象**上、不能只绑垫子：按下落在键体上时 act_obj 是键，
             *    垫子根本收不到这条事件。两处都绑才能覆盖「按在键上 / 按在缝里」两种落点。
             *    ⚠️ 判据用 strcmp 完整词 —— 与 kb_apply 的分派口径一致。 */
            if (strcmp(kk.label, "DEL") == 0) {
                lv_obj_add_event_cb(key, kb_del_long_pressed, LV_EVENT_LONG_PRESSED, NULL);
            }
            k++;
        }
    }
    s_kb_n = k;      /* 🔴 兜底垫按「最近键心」派发时要遍历，必须同步 */
}

/* 「按了没反应」离线定位：把每一颗键的**键心**拿去做一次 LVGL 真实命中测试
 * （lv_indev_search_obj 就是 lv_indev_pointer_proc 用的那个函数），报告命中的是
 * 不是键自己。命中到别人 ⇒ 键永远收不到 CLICKED ⇒ 用户看到的就是「按了没反应」。
 * ⚠️ 这是**纯查询**、不改任何状态，可以在页面开着的时候随便跑。
 * 命中为 SELF 却仍然没反应时，下一步才轮到查 tap 守卫（sdgoods_tap.c 的
 * max_disp > SDGOODS_TAP_SLOP 判滑动）与 PRESS_LOCK 是否被别人抢走。 */
/* 网络页 Wi-Fi 开关的**当前**中心坐标（串口 'L' 用，见 sdgoods_cc.h 的说明）。
 * 🔴 用户 2026-09-27 第 13 条把开关做成**两档纵向位置**（关 ⇒ 屏内正中 cy=180，
 *    开 ⇒ 靠底 cy=250）⇒ 调试键再写死一个 y 就会在另一档上打空，而合成手势「打空」
 *    没有任何回执（表现为「按了没反应」）⇒ 必须从这里取实时坐标。
 * ⚠️ 不动 LVGL 状态、只读坐标：与 debug_hitprobe 同属「串口钩子」，可以直接从
 *    console 任务读（页面没开时按钮对象为 NULL，回退到「开」那一档 = 'L' 的默认用法）。 */
void sdgoods_cc_debug_wifi_switch_center(int *x, int *y)
{
    lv_coord_t cx = SW_CX;
    lv_coord_t cy = s_wifi_on ? SW_CY_ON : SW_CY_OFF;
    if (s_wifi_sw_btn) {
        lv_area_t a;
        lv_obj_get_coords(s_wifi_sw_btn, &a);
        cx = (lv_coord_t)((a.x1 + a.x2) / 2);
        cy = (lv_coord_t)((a.y1 + a.y2) / 2);
    }
    if (x) {
        *x = (int)cx;
    }
    if (y) {
        *y = (int)cy;
    }
    ESP_LOGI(TAG, "debug: wifi switch center = (%d,%d) [state=%s, obj=%s]",
             (int)cx, (int)cy, s_wifi_on ? "ON" : "OFF", s_wifi_sw_btn ? "live" : "fallback");
}

/* 键盘上「按 token 取某颗键的当前中心坐标」（串口 ' @' 用，声明与理由见 sdgoods_cc.h）。
 * 遍历的是**当前这一页**建出来的键（s_kb_meta[0..s_kb_n)），所以切页/切大小写后自动跟着变。 */
bool sdgoods_cc_debug_kb_key_center(const char *token, int *x, int *y)
{
    if (x) { *x = 0; }
    if (y) { *y = 0; }
    if (!token || !s_kb) {
        ESP_LOGW(TAG, "kb key center: %s", s_kb ? "token=NULL" : "keyboard not open");
        return false;
    }
    for (int i = 0; i < s_kb_n; i++) {
        lv_obj_t *o = s_kb_meta[i].obj;
        if (!o) {
            continue;
        }
        if (strcmp(kb_key_at(s_kb_meta[i].row, s_kb_meta[i].col).label, token) != 0) {
            continue;
        }
        lv_area_t a;
        lv_obj_get_coords(o, &a);
        const int cx = (int)((a.x1 + a.x2) / 2);
        const int cy = (int)((a.y1 + a.y2) / 2);
        if (x) { *x = cx; }
        if (y) { *y = cy; }
        ESP_LOGI(TAG, "kb key center: '%s' key#%d r%d c%d = (%d,%d) %dx%d", token, i,
                 s_kb_meta[i].row, s_kb_meta[i].col, cx, cy,
                 (int)lv_obj_get_width(o), (int)lv_obj_get_height(o));
        return true;
    }
    /* 打不到时一定要有回执：合成手势打空本身是静默的，这里不报就变成「按了没反应」。
     * ⚠️ 带上 page 与 sub：配对码页（KB_PAGE_PAIR）与 wifi 三页的键表完全不同 ——
     *    不报这两个的话「token 'OK' not on this page」在密码页 / 符号页 / 数字页
     *    看起来一模一样，白查一轮。
     *    （🔴 v2.0.104：`sym` 那一栏改报三态的 `sub`：0=字母 1=符号 2=数字。） */
    ESP_LOGW(TAG, "kb key center: token '%s' not on this page (page=%d sub=%d s_kb_n=%d, shift=%d)",
             token, (int)s_kb_page, (int)s_kb_sub, s_kb_n, (int)s_kb_shift);
    return false;
}

/* 把「记住的 ssid」那一行滚进视口。**只能由 sdgoods_lvgl_post() 投递到 LVGL 线程执行**
 * —— 跨任务直接调 lv_obj_scroll_to_view 会与 LVGL 线程并发改同一条定时器/布局链表 ⇒
 * 崩溃（见 sdgoods_lvgl.h 的红线；本组件所有跨线程动作都走这条队列）。 */
static void debug_scroll_saved_row_async(void *p)
{
    (void)p;
    if (!s_wifi_body) {
        return;
    }
    char cs[SDGOODS_WIFI_NAME_MAX + 1];
    char cp[SDGOODS_WIFI_PASS_MAX + 1];
    cs[0] = '\0';
    cp[0] = '\0';
    if (!sdgoods_appdata_wifi_cred_load(cs, sizeof(cs), cp, sizeof(cp)) || !cs[0]) {
        return;
    }
    for (int i = 0; i < s_ap_n && i < SDGOODS_WIFI_SCAN_N; i++) {
        if (strcmp(s_aps[i].ssid, cs) != 0) {
            continue;
        }
        /* ⚠️ 行是 s_wifi_body 的第 i 个（也是唯一的）子对象 —— 有行时不会建空态文案。
         *    仍要判一次子对象数，免得以后往 body 里加别的东西时越界。 */
        if ((int)lv_obj_get_child_cnt(s_wifi_body) <= i) {
            return;
        }
        lv_obj_scroll_to_view(lv_obj_get_child(s_wifi_body, i), LV_ANIM_OFF);
        ESP_LOGI(TAG, "debug: scrolled row #%d ('%s') into view (scroll_y now %d)",
                 i, cs, (int)lv_obj_get_scroll_y(s_wifi_body));
        return;
    }
}

/* 多 SSID 密码库的**造/清**两个钩子（串口 ']' / '['，见 sdgoods_cc.h 的说明）。
 * 要害：第 15 条要证明「库里有两条 ⇒ 每条各自查表」，而无人手时敲不了密码 ⇒ 测试由代码造。
 * 密码长度刻意取 15（`sdgoodstest1234`），与常见 8~12 位真实密码区分开：串口日志只打长度
 * （不打明文），长度不同才读得出来「这两行预填的确实不是同一个值」。 */
#define WIFI_NET_SEED_PASS  "sdgoodstest1234"

void sdgoods_cc_debug_wifi_net_seed(void)
{
    char cur[SDGOODS_WIFI_NAME_MAX + 1];
    char cp[SDGOODS_WIFI_PASS_MAX + 1];
    cur[0] = '\0';
    cp[0] = '\0';
    const bool have_cur = sdgoods_appdata_wifi_cred_load(cur, sizeof(cur), cp, sizeof(cp)) && cur[0];

    int pick = -1;
    for (int i = 0; i < s_ap_n && i < SDGOODS_WIFI_SCAN_N; i++) {
        if (!s_aps[i].secure) {
            continue;                 /* 开放网络不画锁/钥匙（见 wifi_make_row 的 secure 分支） */
        }
        if (have_cur && strcmp(s_aps[i].ssid, cur) == 0) {
            continue;                 /* 跳过「已记住的那个」——要造的正是**第二条** */
        }
        pick = i;
        break;
    }
    if (pick < 0) {
        ESP_LOGW(TAG, "']': no second secure network in the scan list (%d item(s))"
                      " -> open the page with 'n' and wait for the scan", s_ap_n);
        return;
    }
    ESP_LOGI(TAG, "']': seed test net '%s' (pass len=%u) into nets.cfg; press '[' to clean up",
             s_aps[pick].ssid, (unsigned)strlen(WIFI_NET_SEED_PASS));
    sdgoods_appdata_wifi_net_save(s_aps[pick].ssid, WIFI_NET_SEED_PASS);
    /* 页面开着 ⇒ 顺手把钥匙画出来（跨任务只走 sdgoods_lvgl_post，见 sdgoods_lvgl.h）。 */
    sdgoods_lvgl_post(wifi_refresh_post, NULL);
}

void sdgoods_cc_debug_wifi_net_reset(void)
{
    const bool ok = sdgoods_appdata_wifi_net_forget_all();
    ESP_LOGI(TAG, "'[': nets.cfg %s; press '=' to confirm the library content",
             ok ? "removed (cred.cfg will be migrated back on next use)" : "NOT removed");
    if (ok) {
        sdgoods_lvgl_post(wifi_refresh_post, NULL);
    }
}

/* 「盘上记住的那个 ssid」所在行的可点中心（串口 '-' 用，见 sdgoods_cc.h 的说明）。
 * 行几何的唯一出处：wifi_make_row() 里 `lv_obj_set_pos(row, 50, idx*WIFI_ROW_PITCH)`，
 * 父容器 s_wifi_body 在屏幕 y=WIFI_LIST_Y、无 pad ⇒
 *    行顶（屏幕）= WIFI_LIST_Y + idx*WIFI_ROW_PITCH - 列表滚动量
 * ⚠️ 必须减滚动量：本列表可上下滑（`LV_DIR_VER`），不减就会点到别的行上。
 * ⚠️ 行只有一部分在视口里时，取**可见部分**的中心 —— 整行中心可能落在视口外，
 *    而视口外的像素**根本不显示、也点不到**（是**视口裁剪**，不是"面板上报下沿"：
 *    后者是 2026-09-27 的误判，早已作废）。
 * 🔴 行整行都在视口外（列表只有 2 整行 + 17px 露头，记住的 ssid 排到第 3 行以后
 *    就是这种情况）
 *    时：**先把自己滚进视口再让调用方重按一次** —— 投递 LVGL 作业（跨线程不能直接滚），
 *    返回 false 并打一句 `press again`。所以本键的标准用法是「按到不再提示为止」。 */
bool sdgoods_cc_debug_saved_row_center(int *x, int *y)
{
    if (!s_wifi_body || !s_wifi_on) {
        ESP_LOGW(TAG, "debug: wifi list not up (open the network page with 'n' first)");
        return false;
    }
    char cs[SDGOODS_WIFI_NAME_MAX + 1];
    char cp[SDGOODS_WIFI_PASS_MAX + 1];
    cs[0] = '\0';
    cp[0] = '\0';
    if (!sdgoods_appdata_wifi_cred_load(cs, sizeof(cs), cp, sizeof(cp)) || !cs[0]) {
        ESP_LOGW(TAG, "debug: no saved credential -> saved-row tap not available");
        return false;
    }
    int idx = -1;
    for (int i = 0; i < s_ap_n && i < SDGOODS_WIFI_SCAN_N; i++) {
        if (strcmp(s_aps[i].ssid, cs) == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        ESP_LOGW(TAG, "debug: saved ssid '%s' not in the current scan list (%d item(s))", cs, s_ap_n);
        return false;
    }
    const int scroll = (int)lv_obj_get_scroll_y(s_wifi_body);
    const int row_top = WIFI_LIST_Y + idx * WIFI_ROW_PITCH - scroll;
    const int row_bot = row_top + WIFI_ROW_H;
    const int list_bot = WIFI_LIST_Y + WIFI_LIST_H;
    if (row_bot <= WIFI_LIST_Y || row_top >= list_bot) {
        ESP_LOGW(TAG, "debug: saved ssid '%s' is row #%d but scrolled out (top=%d scroll=%d)"
                      " -> scrolling into view, press '-' again",
                 cs, idx, row_top, scroll);
        sdgoods_lvgl_post(debug_scroll_saved_row_async, NULL);
        return false;
    }
    const int vis_top = row_top < WIFI_LIST_Y ? WIFI_LIST_Y : row_top;
    const int vis_bot = row_bot > list_bot ? list_bot : row_bot;
    if (x) {
        *x = 180;                       /* 行横向 x 50..309 ⇒ 中心 179.5 */
    }
    if (y) {
        *y = (vis_top + vis_bot) / 2;
    }
    ESP_LOGI(TAG, "debug: saved ssid '%s' is row #%d -> tap center (%d,%d) [row %d..%d, scroll=%d]",
             cs, idx, x ? *x : 180, y ? *y : 0, row_top, row_bot - 1, scroll);
    return true;
}

void sdgoods_cc_debug_hitprobe(void)
{
    if (!s_kb) {
        ESP_LOGW(TAG, "hitprobe: keyboard page not open (open it first, e.g. 't')");
        return;
    }
    ESP_LOGI(TAG, "hitprobe: child_cnt=%u", (unsigned)lv_obj_get_child_cnt(s_kb));

    /* ① 每个键：键心命中了谁 */
    for (int i = 0; i < KB_ROWS * KB_COLS; i++) {
        lv_obj_t *o = s_kb_meta[i].obj;
        if (!o) {
            continue;
        }
        lv_area_t a;
        lv_obj_get_coords(o, &a);
        lv_point_t p = { (lv_coord_t)(a.x1 + lv_obj_get_width(o)  / 2),
                         (lv_coord_t)(a.y1 + lv_obj_get_height(o) / 2) };

        lv_obj_t *hit = lv_indev_search_obj(lv_scr_act(), &p);
        ESP_LOGI(TAG, "hitprobe key[%02d] r%d c%d at (%d,%d) %dx%d -> %s%s",
                 i, s_kb_meta[i].row, s_kb_meta[i].col, (int)p.x, (int)p.y,
                 (int)lv_obj_get_width(o), (int)lv_obj_get_height(o),
                 hit == o ? "SELF  ok" : "OTHER", hit ? "" : " (no hit -> indev sees nothing)");
    }

    /* ② s_kb 下所有**还带 CLICKABLE 但不是键**的对象：它们是有可能压在键上的遮挡层。
     *    顺便报它们在兄弟链里的序号（LVGL 命中测试从后往前找 ⇒ 序号越大越靠上）。 */
    const unsigned n = lv_obj_get_child_cnt(s_kb);
    for (unsigned j = 0; j < n; j++) {
        lv_obj_t *o = lv_obj_get_child(s_kb, j);
        bool is_key = false;
        for (int i = 0; i < KB_ROWS * KB_COLS; i++) {
            if (s_kb_meta[i].obj == o) {
                is_key = true;
                break;
            }
        }
        if (is_key || !lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE)) {
            continue;
        }
        ESP_LOGI(TAG, "hitprobe overlay sib#%u (%dx%d) at (%d,%d) is_clickable",
                 j, (int)lv_obj_get_width(o), (int)lv_obj_get_height(o),
                 (int)o->coords.x1, (int)o->coords.y1);
    }

    /* ③ 缝扫描（2026-09-27）：把键盘包围盒按 1px 步长逐点做真实命中测试，
     *    数出**有多少个坐标会落空**（indev 什么都命中不到）。
     *    这就是「按了没反应」的量化证据：死点 > 0 ⇒ 手指落进缝里就真的什么都不会发生；
     *    死点 = 0 ⇒ 键盘范围内任意位置都能命中某颗键，问题不在几何。
     * 判据：KB_CLICK_PAD 扩满 pitch 时死点必须为 0。
     * 🔴 2026-09-27 起扫**全屏宽 0..359**：旧版从 x=28 起扫，把左右那两条
     *    「没有任何对象认领」的死带（GAP=2 后是 0..45 / 314..359）漏在扫描范围外，
     *    而真机手指恰恰就落在那儿（探针实测 x 最小到 12）⇒ 死点必须全屏为 0。
     * 🔴 2026-09-27 第 7 次反馈后**左起改为 KB_PAD_LEFT(24)**：x < 24 那条带已按用户口径
     *    **故意**让给平台返回手势（见 KB_PAD_LEFT 的说明），它命中的是返回捕获层、
     *    不属于「键盘范围」；把它算进死点会变成永远 > 0 的假阳性。
     *    ⇒ 键盘范围 = x ∈ [KB_PAD_LEFT, 359]；右侧死带 314..359 没有手势占用，
     *      仍必须能被垫子接住，所以右端不裁。
     *    y 范围取 KB_PAD_TOP..KB_PAD_BOT（= 垫子的纵向边界）—— 2026-10-04 起下沿已铺到
     *    屏底 360，所以这条扫描同时也证明了「键盘下方那片空白不再是死区」。
     *    ⚠️ 想只扫"键真正占用的那条带"，用 KB_BAND_BOT 当上界（诊断脚本里就是这么做的）。 */
    /* ⚠️ 上界取 min(KB_PAD_BOT, 359)：屏坐标只到 359，扫到 360 会得到一条
     *    永远命不中的**假死点**（v2.0.99 就被它报了 168 个假阳性）。 */
    const int y_end = (KB_PAD_BOT < 359) ? KB_PAD_BOT : 359;
    int dead = 0, dminx = 9999, dmaxx = -1, dminy = 9999, dmaxy = -1;
    for (int y = KB_PAD_TOP; y <= y_end; y += 2) {
        for (int x = KB_PAD_LEFT; x <= 359; x += 2) {
            lv_point_t p = { (lv_coord_t)x, (lv_coord_t)y };
            if (!lv_indev_search_obj(lv_scr_act(), &p)) {
                dead++;
                if (x < dminx) { dminx = x; }
                if (x > dmaxx) { dmaxx = x; }
                if (y < dminy) { dminy = y; }
                if (y > dmaxy) { dmaxy = y; }
            }
        }
    }
    ESP_LOGI(TAG, "gapscan: %d dead sample(s) in keyboard band (%d..359, %d..%d)",
             dead, KB_PAD_LEFT, KB_PAD_TOP, y_end);
    if (dead) {
        ESP_LOGW(TAG, "gapscan: dead pixels around x[%d..%d] y[%d..%d] -> fingers fall through",
                 dminx, dmaxx, dminy, dmaxy);
    }
}

/* 切换大小写后重建键：删掉旧键对象再走一遍 kb_build_keys()。
 * ⚠️ 不能只改标签 —— 切大小写换的是**整张键表**（小写表 ↔ 大写表），
 *    光改标签等于要在原地重写 30 个 label，还容易漏掉 DEL/OK 这类固定键。
 *    缓冲区内容不受影响（s_kb_buf / s_kb_len / s_kb_cur 都不在这里动）。 */
static void kb_rebuild(void)
{
    for (int i = 0; i < KB_ROWS * KB_COLS; i++) {
        if (s_kb_meta[i].obj) {
            lv_obj_del(s_kb_meta[i].obj);
            s_kb_meta[i].obj = NULL;
        }
    }
    kb_build_keys();
    kb_refresh();
}

/* ==================== 键盘页「滑动输入」前置提示卡（已于 v2.0.103 删除） ====================
 * 🔴🔴 2026-10-04 v2.0.103：**用户要求删除**，原话
 *    「现在可以把wifi键盘和匹配码页面的提示弹窗删除」。
 *
 * 【这里原来是什么】2026-10-02 加的一张模态说明卡：进**密码页**弹
 *    "Slide to enter the\nWi-Fi password"、进**配对码页**弹
 *    "Slide to enter the\n6-digit pairing code"，必须点遮罩或 OK 才消失，
 *    在它消失之前整屏（含键区、左缘右滑捕获带）都收不到事件。
 *    加它的原始理由是「滑选这种输入方式没人教，新人会一格一格戳」。
 *
 * 【为什么现在可以删】
 *    ① 可发现性已经由键盘自己承担：v2.0.101~102 把键体放大到看得清的量级，
 *       并且每颗功能键（Sym / Aa / DEL / OK / abc / space）滑到就有**输入框右侧的红字提示**
 *       （`kb_hint`，见 kb_refresh 里那段）。当初要靠弹卡解释的东西，现在滑一下就现字。
 *    ② 它的成本却是实打实的：**每次**进这两页都要多点一下 —— 而进密码页/配对码页
 *       恰恰是"已经知道要干嘛、只想快点敲完"的场景。
 *
 * 【被删掉的东西（完整清单，方便将来 restore）】
 *    · 函数：`kb_tip_open()` / `kb_tip_close()` / `tap_kb_tip_dismiss()`
 *    · 全局：`s_kb_tip`（卡对象句柄）、`s_kb_tip_ctx[2]`（遮罩与 OK 各占一个 ctx 槽）
 *    · 前置声明：`static void kb_tip_close(void);`
 *    · 调用点：open_kb_page() 末尾的 `if (pw_mode) ... else if (page == KB_PAGE_PAIR) ...`
 *      （那一处保留了一段"删除记录"注释，见 open_kb_page 末尾）
 *    · `kb_back()` 里的 `s_kb_tip = NULL;`（原为防"父对象 del 后句柄悬空 →
 *      下次 kb_tip_close() double free"，三个函数与句柄都没了，这行一并删）
 *
 * ⚠️ **字体子集**：这两句英文的字符从此不再被任何代码引用。按 skill `sdgoods-fonts`
 *    的规矩，**删文案不必重跑 tools/gen_fonts.py** —— 只有**新增**字符才必须跑
 *    （否则新字在屏上画成方框）。所以本轮字体文件**没动**，子集里会剩下几个没人用的
 *    字形，那只是几十字节的浪费，等下次因别的原因重跑字体时会自动清掉。
 *
 * ⚠️ **要恢复的话别只贴函数**：`kb_tip_open()` 的调用必须排在 `kb_refresh()` **之后**
 *    （提示卡要当 s_kb 的**最后一个**子对象，靠子对象顺序在命中测试里压住键区），
 *    并且要在 `kb_back()` 里补回 `s_kb_tip = NULL;`。三个函数与两个全局的原样在 git
 *    历史 v2.0.102 那一版里。 */

/* 共享键盘的**唯一开页实现** —— 三个入口都是它的薄壳，只差一个 page：
 *   open_kb(false, 预填, NULL) → SSID 页（填网络名）
 *   open_kb(true, ssid, 密码)  → 密码页
 *   open_kb_pair()             → 配对码页（设备页）
 *
 * 🔴 为什么配对码要挤进这里（2026-09-29，三条用户口径合起来只有这一条出路）：
 *    配对码输入原来自带一套 12 键**点按**小键盘（make_text_btn + sdgoods_tap_normalize），
 *    · 没有滑选、没有拖动预览（用户：「使用滑动输入，和输入 wifi 密码一样」）；
 *    · 没绑任何手势，开了就出不去（用户：「支持手势返回上一级」）；
 *    · 底部状态行定宽 280 + BOTTOM_MID(-34)，在 y≈326 处圆内可用宽只有 ~210px
 *      ⇒ 文案横向冲出圆屏（用户：「底部文案要适配圆形屏幕」）。
 *    ⇒ 让配对码页**复用本函数**，滑选 / 拖动预览 / DEL·OK 红字提示 / 底部上滑回主页 /
 *      左缘右滑返回 —— 全部白拿。
 *    代价只有按页分派五处：键表（kb_row_ptr）、提交动作（kb_ok）、位数上限（kb_ins）、
 *    默认底部文案（kb_default_status）、以及**这里**（标题 + 底部几何 + 预填策略）。
 *
 * ⚠️ `pw_mode` 与 `page` 是**派生关系**（KB_PAGE_PW ⇔ pw_mode == true）：由 page 推出来，
 *    不再让调用方各传一份 —— 两份入参迟早会漂移成"标题是密码页、提交走 SSID 分支"。
 */
static void open_kb_page(kb_page_t page, const char *preset, const char *pw_prefill)
{
    kb_back();
    /* 🔴 s_kb_page 是「这是哪一页」的**唯一真相源**。键盘自带的 s_kb_pw 从它派生，
     *    保持同步（kb_ok / kb_field_* 里读的是 s_kb_pw）。 */
    s_kb_page = page;
    const bool pw_mode = (page == KB_PAGE_PW);
    s_kb_pw = pw_mode;
    s_kb_shift = false;
    /* 🔴 每次进键盘都从**字母页**开始：符号页 / 数字页都不做跨次记忆。
     *    （网络名页 → 密码页也会再调一次本函数，同样回字母页 —— 密码里符号多，
     *     但它和 SSID 页是两次独立输入，不该继承上一次的页面状态。）
     *    ⚠️ v2.0.104：这里从布尔 s_kb_sym 改成了三态 s_kb_sub，复位目标 = KB_SUB_LET。
     *    ⚠️ 配对码页用不上 Shift / 三个切页键（一张数字键表，没有这几颗键），
     *       置初值只是让三条路径的初始状态**完全一致** —— 少一个"只有某页才有的初值"
     *       就少一类鬼问题。 */
    s_kb_sub = KB_SUB_LET;
    s_kb_status_txt[0] = '\0';    /* 空 ⇒ kb_refresh 会显示**本页**的默认提示 */
    s_kb_hint_txt = NULL;         /* 红字提示先收起（kb_back 已清一次，这里是双保险） */
    if (pw_mode) {
        /* 🔴 密码模式的两个入参**语义必须分开**（分成两个参数就是为了不再犯旧错）：
         *     · preset     —— 「给哪个网络输密码」，只当标题下那行说明文字，**绝不进缓冲区**；
         *     · pw_prefill —— 盘上记过的那个网络的密码（用户 2026-09-28 第 15 条：
         *                     连 a → 连 b → 再点 a 要**看到 a 的密码**），非空就预填进缓冲区、
         *                     光标停在末尾 ⇒ 用户可直接按 OK，也可先 DEL 再改。
         *   ⚠️ 旧实现只有一个 preset 且**从不预填**，为的是防「SSID 前缀混进密码」
         *      （当年 `open_kb(true, s_wifi_target)` 把 SSID 写进了 s_kb_buf，用户实际输的是
         *      「SSID+密码」）。现在两个信息分成两个参数，那个风险从「靠不预填来规避」变成
         *      「靠参数语义隔离」⇒ 预填能力才敢开。 */
        s_kb_buf[0] = '\0';
        s_kb_len = 0;
        if (pw_prefill && *pw_prefill) {
            strlcpy(s_kb_buf, pw_prefill, sizeof(s_kb_buf));
            s_kb_len = (int)strlen(s_kb_buf);
            /* ⚠️ 只打长度、不打明文：串口日志经常被贴进 issue / 聊天记录。 */
            ESP_LOGI(TAG, "kb: password prefilled (len=%d)", s_kb_len);
        }
        if (preset && *preset) {
            strlcpy(s_kb_shown, preset, sizeof(s_kb_shown));
        } else {
            s_kb_shown[0] = '\0';
        }
    } else if (preset && *preset) {
        strlcpy(s_kb_buf, preset, sizeof(s_kb_buf));
        s_kb_len = (int)strlen(s_kb_buf);
        s_kb_shown[0] = '\0';
    } else {
        /* SSID 页且没给预填（大多数情况）、**以及配对码页**（preset 恒为 NULL）走这里。
         * 🔴 配对码页每次开页都从空开始：配对失败重进时不该留着上一次那 6 位
         *    （重试多半就是因为码错了/过期了，留着它反而要用户先删 6 次）。 */
        s_kb_buf[0] = '\0';
        s_kb_len = 0;
        s_kb_shown[0] = '\0';
    }
    s_kb_cur = s_kb_len;

    lv_obj_t *scr = lv_scr_act();
    s_kb = lv_obj_create(scr);
    lv_obj_set_size(s_kb, 360, 360);
    lv_obj_set_pos(s_kb, 0, 0);
    lv_obj_set_style_bg_color(s_kb, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_kb, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_kb, 0, 0);
    lv_obj_set_style_pad_all(s_kb, 0, 0);
    lv_obj_clear_flag(s_kb, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(s_kb);

    if (pw_mode) {
        /* 🔴 密码页顶部（原「Password」标题位）显示**这次要给哪个网络输密码**。
         *    用户 2026-09-28 口径：「把 Password 删除，改为显示 SSID 名称，然后把 SSID
         *    的输入框移动到现在的 SSID 名字的位置，键盘位置不变」⇒ 两件事：
         *      ① 删掉 "Password" 这个标题，SSID 名称**上移到标题位**；
         *      ② 输入框上移（见下面的 fy）。
         *    ⚠️ 是「删除标题 + 名字上移」，不是「把标题文字换成名字」⇒ 字体/颜色沿用
         *       SSID 名称本来的灰色小字（14px / `#8E8E93`），**不给 16px 白字**：
         *       标题带这条线圆内可用宽度有限（算式见下），16px 白字更放不下。
         *  🔴 2026-09-27 用户口径「ssid 也像 pick a network 一样上下边距大一点」仍然成立。
         *  🔴🔴 2026-10-04 v2.0.104：标题带 **y 40 → 36**（三个标题一起上移 4px）。
         *     为什么动它：输入框要让出"一半空间给输入框"里的那一半 ⇒ 框加高到 **40**
         *     且上移到 fy=60（框占 60..99，见下面的 fy），标题必须跟着上去，
         *     否则会和框顶撞上。上移之后可用宽度从 226px 收成 **216px**（见下）。
         *  🔴🔴 2026-10-04 v2.0.107：三个标题再一起 **y 36 → 28**（又上移 8px）。
         *     同一个理由：输入框为"与键盘拉开间距"上移到 fy=50（框占 50..89），
         *     标题不上移就会与框顶撞上。可用宽度 216 → **192**（见 who_max_w 的算式）。 */
        char shown[SDGOODS_WIFI_NAME_MAX + 1];
        strlcpy(shown, s_kb_shown, sizeof(shown));
        /* 🔴 长名字收口 —— **按实测宽度截断，绝不能按字符数**：
         *    14 号字逐字符宽 6.8~12.3px（大写字母、'W' 最宽），相差近 1.8 倍 ⇒ 固定
         *    「保留前 N 个字符」对 'W'/大写打头的名字完全不可靠。实测（tools/font_metrics.py
         *    --size 14）：26 个普通字符 "TP-LINK_5G_2.4G_A1B2C3D4E5" = 206px（装得下），
         *    26 个大写字母 = 232px、26 个 'W' = 320px（都超）。
         *    上限 **192** 的来历（v2.0.107 重算）：文字带 y **28..~45**，圆内最窄处是
         *    **上沿 y=28** ⇒ 半弦长 sqrt(180²−152²)=**96.4** ⇒ 可用宽 192.8 ⇒ 取 192px。
         *    （v2.0.104 标题在 y=36 ⇒ 216px；v2.0.103 及以前 y=40 ⇒ 226px。
         *      每上移一次就窄一截 —— 这就是"把间距让给框与键盘"的代价。）
         *    ⇒ 装不下就把尾巴逐字截掉、末尾补 ".."：**不用 LVGL 的 LONG_DOT**，
         *      因为 '…' 未必在这套子集字体里、缺字会画成方框（同 wifi_make_row 的做法）。 */
        const lv_coord_t who_max_w = 192;
        size_t n = strlen(shown);
        if (lv_txt_get_width(shown, n, &si_yuan_black_icon_14, 0, LV_TEXT_FLAG_NONE) > who_max_w) {
            const size_t full = n;
            while (n > 4 &&
                   lv_txt_get_width(shown, n, &si_yuan_black_icon_14, 0,
                                    LV_TEXT_FLAG_NONE) > who_max_w) {
                shown[--n] = '\0';
            }
            shown[n - 1] = '.';
            shown[n - 2] = '.';
            /* ⚠️ 截断只影响**显示**：真正去连的是 s_wifi_target（open_kb 的 preset
             *    早已拷进去），这行文字纯提示，改它不影响连接。 */
            ESP_LOGI(TAG, "kb: ssid label truncated to %d chars (ssid len=%d)",
                     (int)n, (int)full);
        }
        lv_obj_t *who = lv_label_create(s_kb);
        lv_label_set_text(who, shown);
        lv_obj_set_style_text_font(who, &si_yuan_black_icon_14, 0);
        lv_obj_set_style_text_color(who, lv_color_hex(0x8E8E93), 0);
        /* TOP_MID 即可居中：单行 label 在 set_text 时就定了自身宽度，
         * 不需要像 wifi_make_row / kb_field_relayout 那样自己量宽算 x。
         * 🔴 v2.0.104：y 40 → **36**；🔴 v2.0.107：**36 → 28**（与另两个标题一起再上移）。 */
        lv_obj_align(who, LV_ALIGN_TOP_MID, 0, 28);
    } else if (page == KB_PAGE_PAIR) {
        /* 配对码页标题（与另两页同为 16px 白字 + TOP_MID。🔴 v2.0.104：y 40 → **36**；
         *  🔴 v2.0.107：**36 → 28**）。
         * ⚠️ 别再写 "Pairing code" / "Enter code" 之类的长串：标题带这条线圆内可用宽
         *    只有 **216px**（算式见上面密码页那段），16px 下 "Pair code" 墨迹 ≈ 78px ✓；
         *    一旦超了就会横着冲出圆屏 —— 正是用户第 5 条抱怨的那类问题。 */
        lv_obj_t *t = lv_label_create(s_kb);
        lv_label_set_text(t, SDG_T("配对码", "Pair code"));
        lv_obj_set_style_text_font(t, &si_yuan_black_icon_16, 0);
        lv_obj_set_style_text_color(t, lv_color_white(), 0);
        lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 28);
    } else {
        /* 网络名页（非密码模式）标题不变：这一页输入的就是网络名本身，没有「给哪个网络」可说。
         * 🔴 v2.0.104：y 40 → **36**；🔴 v2.0.107：**36 → 28**（同样给输入框让位）。 */
        lv_obj_t *t = lv_label_create(s_kb);
        lv_label_set_text(t, SDG_T("网络名称", "Wi-Fi Name"));
        lv_obj_set_style_text_font(t, &si_yuan_black_icon_16, 0);
        lv_obj_set_style_text_color(t, lv_color_white(), 0);
        lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 28);
    }

    /* 输入框 **208×40** 居中于 x **76..284**、**y = 50..89**（三页共用）。
     * 🔴🔴 2026-10-04 v2.0.107（用户：「wifi页面和配对码界面中键盘不变，增加输入框与
     *    键盘的间距」）：**键盘一个像素都没动**，整块输入框连标题一起**上移 10px**
     *    （fy 60 → **50**、标题 y 36 → **28**）⇒ 框底 99 → **89**，
     *    与键盘顶(102) 的呼吸从 **2px 变成 12px**（用户要的就是这一段）。
     *    ⚠️ 上移是**唯一**的方向：键盘顶 102 由**行 0 键体上沿**决定（见 kb_row_cy 的
     *       算式），靠"把键盘往下挪"腾地方不行 —— 末排键下沿(302) 会撞上状态行(313..330)。
     *    ⚠️ 标题必须跟着上移（框顶 50 ≤ 原标题墨迹下沿 50 ⇒ 不上移就撞上）。
     *    ⚠️ 红字提示由「与框同中线」改成「与框底齐」（OUT_RIGHT_BOTTOM，见 kb_refresh）：
     *       框一上移，圆弦在中线处就窄了 ⇒ 同中线的提示右端会出圆（算式见 KB_FIELD_W）。
     * 🔴🔴 2026-10-04 v2.0.104（用户：「…然后把第一行删除，点123按键单独出现数字页，
     *    再重新优化布局」+ AskUserQuestion「一半给键高、一半给输入框」）：
     *      框 **36 → 40 高（+11%）**、**y 64 → 60**（整体上移 4px，框底仍在 99）。
     *      让出来的位置来自"删掉一整行数字"—— 键盘那边拿走另一半（键高 37→48）。
     *      标题带跟着 y 40 → 36，否则会与加高后的框顶撞上。
     * 🔴 历史（每一版都是"框与键盘互相让"的账，别只看最新一行）：
     *    · v2.0.102：把呼吸让给键盘 ⇒ 框 224×40 @ y81..121 缩到 **208×36 @ y64..100**，
     *      键盘行 0 键体上沿从 139 顶到 **104**。
     *    · v2.0.103 五行化：框**一个像素都没动**，但键盘上沿又 104 → **102**
     *      （第 5 行是从"上方呼吸"里挤出来的）⇒ 框底到键顶只剩 2px。
     *    · v2.0.104：**反过来** —— 键盘行数 5 → 4，把让出来的空间还给框
     *      ⇒ 框加高 4px 并上移 4px，框底 99 与键顶 102 之间仍是 2px 呼吸。
     *    · v2.0.107（本轮）：**从标题上方借 10px**，把那段 2px 呼吸撑到 **12px**。
     * 🔴 键盘顶 102 由**行 0 键体上沿**决定（见 kb_row_cy 的算式），不是这里的常量：
     *    改 fy / KB_FIELD_H 都必须回去看那条算式（两者是"谁让谁"的关系）。
     * ⚠️ 宽 208（v2.0.102 从 224 收窄）是**被右侧红字提示逼的**：框一上移，提示跟着上移，
     *    而圆弦在高处更窄。详细算式见 KB_FIELD_W / KB_HINT_GAP 那两块宏。
     * 🔴 v2.0.104 又把框上移 4px ⇒ 提示**再上移 4px**，可用右边界从 324 收到约
     *    **322.5**（提示上沿 y=72 → 70 ⇒ 半弦 sqrt(180²−110²)=142.5）：
     *      76+208+4+31.9 = **319.9** ≤ 322.5 ✓ 余 2.6px。
     *    ⚠️ 余量只剩 2.6px ⇒ **别再右移或加宽输入框**，也别把红字提示的字号放大。
     * ⚠️ 圆内核对（360²、半径 180）：
     *    左右角点 (76,50)/(284,50) 距圆心 sqrt(104²+130²)=**166.5** ✓（余 9.5）
     *                (76,89)/(284,89)      sqrt(104²+91²) =**138.2** ✓（余 37.8）
     *    ⇒ 框顶那对角是框最贴圆的一处（v2.0.104 是 158.9 ⇒ 本轮上移后 **166.5**，
     *      仍在 176 的安全圈内）；再往上/加高都要重算这两个数。 */
    const int fy = 50;
    lv_obj_t *box = lv_obj_create(s_kb);
    lv_obj_set_scrollbar_mode(box, LV_SCROLLBAR_MODE_OFF);   /* 密码变长别冒出滚动把手 */
    lv_obj_set_size(box, KB_FIELD_W, KB_FIELD_H);
    lv_obj_set_pos(box, (360 - KB_FIELD_W) / 2, fy);   /* 居中：208 ⇒ x0 = 76 */
    lv_obj_set_style_radius(box, 6, 0);
    lv_obj_set_style_bg_color(box, lv_color_hex(0x1F1F22), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);   /* 同上：主题 card 的 pad_all 会把文字推右下 */

    s_kb_field = lv_label_create(box);
    /* 🔴 20px ASCII 子集（用户 2026-09-28：「输入文字有点小」）。它是 `fn_12` 的同门兄弟
     *    （同源 Noto Sans SC / 同 bpp），字符集同样封闭在 0x20-0x7E ⇒ 光标竖线 '|' 也在里面。
     *    ⚠️ 换这里必须同步改 kb_field_relayout 的量宽字体，否则居中断判会错（那儿有说明）。 */
    lv_obj_set_style_text_font(s_kb_field, &si_yuan_black_fn_20, 0);
    lv_obj_set_style_text_color(s_kb_field, lv_color_white(), 0);
    lv_obj_align(s_kb_field, LV_ALIGN_CENTER, 0, 0);   /* 居中/左对齐由 kb_field_relayout 定 */
    /* 🔴 必须打开 recolor：拖动预览靠 `#RRGGBB …#` 命令给预览字符单独上主题色，
     *    不开的话那几个命令字节会被当**字面量**画出来（屏上真的出现 "#A1E307"）。 */
    lv_label_set_recolor(s_kb_field, true);

    kb_build_keys();

    s_kb_status = lv_label_create(s_kb);
    /* 🔴🔴 2026-10-04 v2.0.102：这一行**默认不存在**（HIDDEN），只在 kb_status_set()
     *    写了真消息时才出现。用户口径「键盘下面的文案可以删除了」⇒ 原来的教学文案
     *    "Slide to select" / "Type the 6-digit code"（连同 kb_default_status() 与
     *    KB_HINT_SLIDE）**整个删除**，空出来的那条带让给末排键（下沿 293 → **298**）。
     * 初始给空串 + 初始 HIDDEN；kb_refresh() 末尾按 s_kb_status_txt 统一决定显隐。 */
    lv_label_set_text(s_kb_status, "");
    lv_obj_set_style_text_font(s_kb_status, &si_yuan_black_icon_14, 0);
    lv_obj_set_style_text_color(s_kb_status, lv_color_hex(0x8E8E93), 0);
    /* 🔴 定宽 + 换行 + 居中 —— 用户 2026-09-29 第 5 条：
     *    「配对码页面底部文案要适配圆形屏幕，现在已经超出显示区域了」。
     *    旧实现这行**不设宽度**（随文本自适应、永远单行）⇒ 任何一句长文案都会横着冲出圆屏。
     * 🔴 v2.0.102 重算：定宽 240 → **200**、锚点 −51 → **−38**（底边落在 y=322）。
     * 🔴🔴 v2.0.106（用户：「在配对码页面里，增加 Enter all 6 digits 上方的间距」）：
     *    那一行与末排键体下沿(302) 之间只剩 **2px**，挤在一起 ⇒ 整行**下移 8px**：
     *      锚点 −38 → **−30**（底边 322 → **330**）、定宽 200 → **180**。
     *    🔴 **下移与收窄必须一起做**：最深处（y=330）的半弦只有
     *      √(176²−150²) = **93.7** ⇒ 可用宽 187.4。若只下移不收窄，200 宽的角点会落在
     *      √(100²+150²) = **180.3 > 176** ⇒ 文字出圆被切。取 **180** 留 7.4px ⇒
     *      角点 (180±90, 330) 距圆心 √(90²+150²) = **174.9** ✓（旧值 (180±100, 322) = 173.7，
     *      即本轮**反而更靠里**了 1.2px）。
     *    位姿：底边 330、14px 行高 17 ⇒ 单行占 **314..330**，与末排键下沿(302) 留 **11px**
     *      （🔴 含端点：`top = bottom − h + 1` = 330−17+1 = **314**，不是 313；
     *        2026-10-04 用 v2.0.106 归档图 + `measure_gap.py` 实测墨迹 316..329 反证 ——
     *        box 顶 314 + 2px 字身上留 = 316 ✓）
     *      · 两行时**向上**长到 330−34 = **296** ⇒ 压住末排键(255..302) 6px —— **可接受**，
     *        而且比改前（288 ⇒ 压 14px）**更轻**。只有长消息
     *        （"Bad password / not in range"、"Connecting <ssid>…"）才两行，且都短暂
     *        （下一次按键 / 下一次 kb_refresh 就换掉了）。
     *    ⚠️ 这是**三页共用的同一行**（SSID / 密码 / 配对码都挂 s_kb_status）⇒ 这个间距是
     *       三页一起得到的，不是只改了配对码页。
     * ⚠️ 定宽必须配 WRAP：这里**显式**写出来，是防止将来有人顺手给它加 LV_LABEL_LONG_DOT ——
     *    那会画出一个 '…'，而本子集字体里未必有该字形，缺字就是方框（同 wifi_make_row 的口径）。
     * ⚠️ 锚点必须用 BOTTOM_MID（不能用 TOP_MID）：长文案换行时让第二行**往上长**；
     *    往下长会在 y>322 处撞上圆边（那里半弦长掉得极快，见上面那段旧算式）。 */
    /* 🔴🔴 2026-10-04 v2.0.111（用户口径：「wifi 键盘下方提示词要被键盘压住了，要增加间距」）
     *
     * **真因** = `WRAP` + 定宽 180 让长文案折成**两行**，而这一行是**底边锚定、向上长**的：
     *      单行 313..330 ✓（与末排键下沿 302 留 10px）
     *      两行 296..330 ✗ ⇒ **压住末排键 6px**（键带 255..302）
     * 实测会折行的是这三条（`tools/font_metrics.py` 的 14px 墨迹宽）：
     *      `Bad password / not in range` **182.7** ／ `Pairing is not available now` **179.1**
     *      ／ `Connecting <ssid>...`（**无上界**：ssid 最长 32 字符）
     * ⇒ 三条都在各自的调用点缩到 160px 以内（见那三处的注释）。
     *
     * 🔴 **为什么不是"给两行留出空间"**（这是本轮最要紧的一条账，别再来一次）：
     *    末排键下沿(302) 到圆内可用下界(≈338) 只有 **36px**，而 14px 字体的行高是 **17px**
     *    （`si_yuan_black_icon_14.line_height`）⇒ 两行 = 34px
     *    ⇒ "两行 + 还留出间距"在**圆屏上不可能**（最极限也就是 1px 缝）；
     *      而任何再多折一行（>2 行）又会重新压上去 —— 那是个**会静默失效**的设计。
     *    ⇒ 结论：这一行必须**结构上恒为单行**——改用 `LV_LABEL_LONG_DOT`（+ 上面三条文案缩窄）。
     *
     * 🔴 `LV_LABEL_LONG_DOT` 补的是**三个 ASCII 点**，不是 U+2026 '…'：
     *    `components/lvgl/src/widgets/lv_label.c:1156-1159` 直接写 `'.'`（`LV_LABEL_DOT_NUM = 3`）
     *    ⇒ 本子集字体里必然有该字形、不会画方框。
     *    ⚠️ 上面旧注释那句"会画出一个 '…'、而本子集字体里未必有该字形"是**错的**，已按源码更正。
     *
     * **新位姿**：底边 330 → **334**（`-26`）、定宽 180 → **160**。
     *    · 单行 318..334（含端点：334−17+1）⇒ 与末排键下沿(302) 的间距 **11 → 15px**
     *      （🔴 2026-10-04 真机实测**墨迹**：v2.0.106 = 316..329（间距 **13**）→
     *        v2.0.111 = 320..333（间距 **17**），逐行图案同构、整体 +4 ⇒ 与 box +4 对得上。
     *        判据脚本 `tools/verify_shots/kb_hint_gap_2026-10-04/measure_gap.py` 量的是**墨迹**，
     *        所以它的 `--expect-gap` 默认是 **17**（= box 15 + 2px 字身上留）。）
     *    · 圆内核对（R=176 安全圈）：角点 (100,334)/(260,334) 距圆心
     *      sqrt(80²+154²) = **173.5** ✓（余 2.5px）
     *    · ⚠️ **底边与定宽必须一起改**：定宽 180 + 底边 334 是 175.9（只剩 0.1px），会被圆切。
     * ⚠️ 以后**加/改这一行的任何文案**都要跑
     *    `tools/font_metrics.py --strings "<新文案>" --size 14 --limit 160`；
     *    超 160px 就会在屏上看到 "..."（DOT 截断）—— 不是崩溃，但很难看。 */
    lv_obj_set_width(s_kb_status, 160);
    lv_label_set_long_mode(s_kb_status, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_kb_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_kb_status, LV_ALIGN_BOTTOM_MID, 0, -26);
    lv_obj_add_flag(s_kb_status, LV_OBJ_FLAG_HIDDEN);   /* 默认收起，见上 */

    /* 输入框右侧的**红色功能键提示**（用户 2026-09-27 第 8 次真机反馈）。
     * 位置：贴着输入框右边 KB_HINT_GAP px、**垂直与输入框底边齐**。
     * 🔴 v2.0.107：同中线 → **与框底齐**（OUT_RIGHT_MID → OUT_RIGHT_BOTTOM）。
     *    框上移 10px 后中线落在圆弦更窄处，同中线的提示右端会出圆 5.4px；齐框底余 4.8px ✓。
     * ⚠️ 必须用 `lv_obj_align_to(..., box, LV_ALIGN_OUT_RIGHT_BOTTOM, ...)`，不要写死坐标：
     *    两页的输入框 y 相同（都是 81）但**高度/宽度改过两轮**（200×30 → 224×40），
     *    写死坐标会在下次改几何时立刻错位。
     * ⚠️ 字号/间距的来历（16px、净宽 36.5px、"space" 为什么回落 14px）见 KB_HINT_FONT
     *    那组宏 —— 这里只落值，算式不再复述。
     * 🔴 文案是**照抄屏上的字**：Shift 键画 "Aa"、ABC 键画小写 "abc"、空格键画 "space"
     *    （见 kb_preview_from）⇒ 换键面文案时必须两处同步，否则提示与键面不一致。
     * 初始隐藏（HIDDEN）：kb_refresh() 会按 s_kb_hint_txt 决定显隐。 */
    s_kb_hint = lv_label_create(s_kb);
    lv_label_set_text(s_kb_hint, "DEL");     /* 给个初始值，避免首帧空宽 */
    lv_obj_set_style_text_font(s_kb_hint, KB_HINT_FONT, 0);
    lv_obj_set_style_text_color(s_kb_hint, lv_color_hex(KB_COLOR_HINT), 0);
    /* ⚠️ v2.0.107：初摆也必须用 BOTTOM（与 kb_refresh 里那条**同值**）。
     *    两处漏一处 ⇒ 首次滑到功能键（尚未经过 set_text 分支）的那一帧会摆回错误位置。 */
    lv_obj_align_to(s_kb_hint, box, LV_ALIGN_OUT_RIGHT_BOTTOM, KB_HINT_GAP, 0);
    lv_obj_add_flag(s_kb_hint, LV_OBJ_FLAG_HIDDEN);

    /* 🔴 键盘页**刻意不挂**底部那条 home 小横条（2026-09-29 用户口径）。
     *    原先是 `make_bottom_hint(s_kb, HINT_CY_KB)`（键区下沿 266 → 横条上沿 334）。
     *    横条在各 CC 页＝"上滑回主页"的视觉提示；本页的上滑已被摘掉（见上面手势段），
     *    留着就是一条按下去什么都不发生的**假提示**。用户原话：
     *      「如果上滑返回主页手势失效，页面的下方的小横条也要同时删除」。
     *    ⇒ 若将来给键盘页恢复上滑，这里也要把横条一起恢复（两者同生共死）。
     *    ⚠️ 别顺手「为了视觉统一」再加回来：键区下方那条空白是**故意留空**的。 */

    /* 🔴 手势（SSID / 密码 / 配对码**三条路径共用这一块屏** ⇒ 一改三页同效）：
     *    ① 左缘右滑 → kb_back()，关掉键盘回**上一级**
     *       （SSID 页 → 网络列表 / 配对码页 → 设备页）。
     *       【用户 2026-09-29 口径一：「配对码页面支持手势返回上一级」】
     *    ② 底部上滑 → 回主页：**已摘掉**
     *       【用户 2026-09-29 口径二：「wifi键盘和配对键盘页取消上滑返回主页的手势」】
     *
     *    为什么不合适：上滑捕获带从 y232 一路铺到屏底（SWIPE_UP_Y=232 起、高 128），
     *    而键盘本身占到 y266 ⇒ 两条带子**重叠 34px**；键盘下方那截空白（266..360）
     *    更是整条都属于捕获层。用户敲 SSID / 密码 / 配对码时手指就在这一带活动，
     *    一次上滑就把整层 CC 收掉，**刚输入的内容全丢**（键盘页没有任何"草稿"机制），
     *    只能重新进来重敲 —— 这正是要摘掉它的原因。
     *    ⇒ 键盘页从此只有"返回上一级"（左缘右滑），不再有"一步回主页"。
     *
     *    ⚠️ 旧的自建 12 键小键盘**一个手势都没绑**（注释里写着"底部上滑整页退出"，实际没接），
     *      键盘一开就只能点 OK 或一路 DEL —— 这正是用户提上面第 ① 条的原因。
     *    ⚠️ **横条与手势同生共死**：底部那条 home 小横条也一并删了（用户 2026-09-29 追加口径
     *      「如果上滑返回主页手势失效，页面的下方的小横条也要同时删除」）。它在其余 CC 页
     *      代表"上滑回主页"，留在键盘页就成了一条**假提示**。⇒ 以后某页要取消上滑，
     *      记得同页的 make_bottom_hint 也一起摘。 */
    sdgoods_swipe_page_bind(s_kb, kb_back, NULL);   /* 上滑刻意不绑：见上方说明 */
    sdgoods_tap_normalize(s_kb);

    kb_refresh();
    /* 🔴🔴 2026-10-04 v2.0.103：**前置提示卡整个删除**（用户原话：
     *    「现在可以把wifi键盘和匹配码页面的提示弹窗删除」）。
     *
     * 删掉的是 2026-10-02 加的那张「必须先点掉才能开始滑选」的说明卡：
     *    · 密码页   → "Slide to enter the\nWi-Fi password"
     *    · 配对码页 → "Slide to enter the\n6-digit pairing code"
     *    （SSID 页本来就不弹，所以这次删除在 SSID 页上**零变化**。）
     *
     * 【为什么可以删】当初加它的理由是「滑选这种输入方式没人教」——
     *    但 v2.0.101~102 把键体放大到 30px 量级、又给每颗功能键配了输入框右侧的红字提示
     *    （`kb_hint`，滑到 Sym/Aa/DEL/OK 就现字），可发现性已经由**键盘自己**承担。
     *    这张卡从「教学」退化成「每次进密码页都要多点一下」——用户口径就是删。
     *
     * 【删除的连带面（这是本次改动最要紧的一段）】提示卡不是孤立一个函数：
     *    ① `kb_tip_open()` / `kb_tip_close()` / `tap_kb_tip_dismiss()` 三个函数删掉；
     *    ② 两个全局句柄 `s_kb_tip` / `s_kb_tip_ctx[2]` 删掉；
     *    ③ 前置声明 `static void kb_tip_close(void);` 删掉；
     *    ④ 🔴 `kb_back()` 里那句 `s_kb_tip = NULL;` 删掉 —— 它是为「父对象 s_kb 被 del 时
     *       句柄变悬空 → 下次 kb_tip_close() double free」而写的。三个函数没了、句柄没了，
     *       这行自然也没有存在意义（留着反而会被下一次读代码的人当成"还活着的东西"）。
     *    ⑤ 🔴 **字体子集**：这两句英文的字符从此不再被引用。按 skill `sdgoods-fonts`
     *       的规矩，**删文案不必重跑 tools/gen_fonts.py**（只有**新增**字符才必须跑，
     *       否则新字画成方框）。所以本轮的字体文件**不动** —— 子集里会剩下几个没人用的
     *       字形，那只是几十字节的浪费，等下次因为别的原因重跑字体时会自动清掉。
     *
     * 【要恢复怎么办】别只把这次删的代码贴回来：`kb_tip_open` 必须排在 `kb_refresh()`
     *    **之后**（提示卡要当 s_kb 的最后一个子对象才能在层级上压住键区），
     *    并且在 `kb_back()` 里补回 `s_kb_tip = NULL;`。三个函数与两个全局的原样都在
     *    git 历史里（v2.0.102 那一版）。 */
    ESP_LOGI(TAG, "kb page opened (%s, preset='%s')",
             page == KB_PAGE_PAIR ? "pair" : (pw_mode ? "password" : "ssid"),
             preset ? preset : "");
}

/* ---- 三个开页入口（都是上面那一个实现的薄壳，差别只在 page）--------------- */

/* SSID / 密码两页：网络页原有调用点一字不改（open_kb(false, 预填, NULL) / open_kb(true, ssid, pw)）。 */
static void open_kb(bool pw_mode, const char *preset, const char *pw_prefill)
{
    open_kb_page(pw_mode ? KB_PAGE_PW : KB_PAGE_SSID, preset, pw_prefill);
}

/* 配对码页：设备页点 Pair 时调（见 tap_dev_pair）。
 * ⚠️ preset / pw_prefill 恒为 NULL —— 配对码不走"预填"这条路：每次都要用户重新敲
 *    （重进键盘多半就是因为上一次的码错了或过期了，填回去只会逼他先删 6 次）。 */
static void open_kb_pair(void)
{
    open_kb_page(KB_PAGE_PAIR, NULL, NULL);
}

/* 系统浮层开 / 关状态：用于给应用外壳发 pause / resume 通知，并避免重复通知。 */
static bool s_overlay_open = false;

/* 「拖上去」动画在跑（2026-10-03 口径「控制中心整屏拖下 / 拖上」）。
 * ⚠️ 定义必须在这里（sdgoods_cc_close() 之前）：close 结尾要复位它 —— 动画途中被
 *    同步拆除时 ready_cb 永远不会来，不复位这个闸门会永久卡住后续所有动画关闭。
 * 用途与推导见下面「控制中心的开合动画」那一节。 */
static bool s_cc_closing = false;

/* 条带滑动的现场清理（定义在开合动画那一节）。前向声明：sdgoods_cc_close() 是
 * **所有**拆除路径的必经之地，它必须在末尾把"藏起来的主屏子对象"放回来 ——
 * 漏一次，屏幕就只剩一张不会再刷新的旧图（静默故障）。 */
static void slide_teardown(void);

void sdgoods_cc_close(void)
{
    /* ⚠️ 只有**真的关掉了一个开着的浮层**才落盘（2026-09-19 修）。
     *
     * 旧实现无条件 `sdgoods_cc_flush()`。但本函数还有一个「非用户动作」的调用点：
     * ui_launcher_create() 在删旧屏前必须先关浮层（否则 CC 的静态句柄成野指针），
     * 而它**每次开机都会跑**。于是每次开机都会在「开机动画期间背光本来就是 0」的
     * 时刻落盘一次 ⇒ NVS 里的亮度被写成 0 ⇒ 紧接着 `sdgoods_cc_settings_restore()`
     * 又把这个 0 读回来 apply ⇒ **背光 0、屏幕全黑**（用户可见症状：开机黑屏 /
     * 亮度在 app 之间「不同步」——因为它压根不是用户的亮度）。
     *
     * 真机日志特征（改前必现，可当作回归探针）：
     *   I (1252) cc: save: vol=70% bri=0 -> NVS ns='sdg_cc'
     *   I (1272) cc: restore: vol=70% bri=0 (from NVS ns='sdg_cc')
     *   —— 开机后约 1.2 秒、用户还没碰过任何东西。
     *
     * 语义上也本该如此：落盘的目的是「把用户在 CC 里挂起的调节先存下来」，
     * 没有开着的浮层就说明没有任何挂起调节。 */
    /* ---- 自证：CC 被关掉时留痕（真机验收用）----------------------------------
     * 🔴 为什么必须留这一行：CC 的**其余各页**都 `sdgoods_swipe_up_bind(page, sdgoods_cc_close_anim)`
     *    （键盘页 s_kb 2026-09-29 起已摘掉这条，见 open_kb_page 的手势段注释），
     *    而打开串口就常有幻触 —— 一次幽灵上滑就把整层 CC 收掉。此时脚本再发
     *    「点设置页的 Device 键」，合成点按照常投递（日志里有 `gesture: synth: ... from
     *    (276,230)`）、`cc: tap: Device` 却永远不出现 —— 看起来像「这枚键点不中」，
     *    实际上目标页面早就不在了。2026-09-29 就因为缺这一行，把一次环境噪声当成
     *    按钮几何问题排查了两轮（`cc: tap: Settings` / `cc: page: settings` 都通过、
     *    唯独后一枚键"失灵"）。
     *    有这一行就能一眼分开：**页面是被关掉的**（本行出现）还是**点按打空了**
     *    （本行不出现、`cc: page:` 自证也没重打）。
     * 层位串让「当时还剩谁」一目了然：cc|slider|data|volt|about|set|wifi|kb|dev。
     * ⚠️ 只在**真有层开着**时打：本函数还有一个「非用户动作」的调用点
     *    （ui_launcher_create() 删旧屏前先关浮层，每次开机都跑）⇒ 无条件打会在
     *    每次开机噪声一行。 */
    if (s_cc || s_slider || s_data || s_volt || s_about || s_set || s_wifi || s_kb || s_dev
        || s_lang) {
        ESP_LOGI(TAG,
                 "cc: page: closed (cc=%d slider=%d data=%d volt=%d about=%d set=%d wifi=%d kb=%d dev=%d lang=%d)",
                 s_cc ? 1 : 0, s_slider ? 1 : 0, s_data ? 1 : 0, s_volt ? 1 : 0,
                 s_about ? 1 : 0, s_set ? 1 : 0, s_wifi ? 1 : 0, s_kb ? 1 : 0, s_dev ? 1 : 0,
                 s_lang ? 1 : 0);
    }
    if (s_cc || s_slider || s_data || s_volt || s_set || s_wifi || s_dev || s_lang) {
        sdgoods_cc_flush();   /* 返回主页前落盘（避免随后立即断电丢最近调节） */
    }
    /* 语言页（P6）：先收它 —— 它是叠在设置页之上的第三层。
     * 🔴 必须走 lang_close() 而不是就地 lv_obj_del：那个函数会把**全部**句柄置空，
     *    而下载收尾回调（lang_done_async）靠 `s_lang` 判"页面还在不在"。
     *    只删对象不清句柄 ⇒ 回调会去写已释放的 label（野指针写，表现为"偶尔崩"）。 */
    if (s_lang) {
        lang_close();
    }
    /* 设备页（P2）：连它上面的配对码键盘一起收。close_device() 内部会先关键盘
     * （键盘是设备页的子对象）并同步清空那批句柄 —— 别在这里手写第二份。 */
    if (s_dev) {
        close_device();
    }
    if (s_set) {
        lv_obj_del(s_set);
        s_set = NULL;
    }
    /* 网络页与键盘页也在这里收（键盘页是网络页之上的第三层，先删键盘） */
    if (s_kb) {
        lv_obj_del(s_kb);
        s_kb = NULL;
        s_kb_field = NULL;
        s_kb_status = NULL;
        s_kb_hint = NULL;                     /* 输入框右侧的功能键提示（随父销毁） */
        s_kb_pad[0] = s_kb_pad[1] = NULL;
    }
    if (s_wifi) {
        lv_obj_del(s_wifi);
        s_wifi = NULL;
        s_wifi_body = NULL;
        s_wifi_status_obj = NULL;
        s_wifi_list_msg = NULL;
        s_wifi_busy = false;
        /* 底部开关 / 弹窗句柄都在 s_wifi 这棵树里，随父销毁 ⇒ 一起置空。
         * ⚠️ 漏清任何一个，下次进网络页建新对象前若有人碰它（如 wifi_switch_refresh
         *    被旧路径调到），就是对着已释放地址写 —— 这类野指针崩溃很难复现，别省这 3 行。 */
        s_wifi_sw_btn  = NULL;
        s_wifi_sw_knob = NULL;
        s_wifi_sw_txt  = NULL;
        s_wifi_dlg       = NULL;
        s_wifi_dlg_scrim = NULL;
        s_wifi_dlg_title = NULL;
    }
    if (s_volt) {
        lv_obj_del(s_volt);
        s_volt = NULL;
    }
    /* 数据页走唯一出口：它的定时器每秒会写 s_data_ram_lbl，必须先杀、再删对象。
     * 这里**不许**写成裸 `lv_obj_del(s_data)` —— 那样定时器会继续对着已释放的 label 写。 */
    data_page_dispose();
    if (s_slider) {
        lv_obj_del(s_slider);
        s_slider = NULL;
    }
    /* 滑块页的四个句柄一并清（同 slider_back 的说明）：这里是「关掉整层控制中心」的
     * 出口，漏掉就会留下指向已释放对象的野指针 —— 下次进亮度页时 mute_sync_icon()
     * 还会去重画那个画布。 */
    s_slider_sl   = NULL;
    s_mute_btn    = NULL;
    s_mute_cv     = NULL;
    s_slider_mute = false;
    s_val_label   = NULL;
    if (s_about) {
        /* 与 about_back() 同一条：先关 ①/② 清句柄。**不碰进度层 ③**（它活到重启）。 */
        about_dlg_close();
        lv_obj_del(s_about);
        s_about = NULL;
    }
    if (s_cc) {
        /* 🔴 先杀定时器、再删对象（顺序反了就是野指针写）：cc_bat_timer_cb 每秒会去写
         *    s_cc_bat_body / s_cc_bat_seg，而它们都是 s_cc 的子对象、跟着一起被释放。
         * 句柄全清 —— 下次 sdgoods_cc_open() 会重新建一份，留着旧的就是脏状态。 */
        if (s_cc_bat_timer) {
            lv_timer_del(s_cc_bat_timer);
            s_cc_bat_timer = NULL;
        }
        lv_obj_del(s_cc);
        s_cc = NULL;
        s_cc_bat_body = NULL;
        s_cc_bat_cap  = NULL;
        for (int i = 0; i < CC_BAT_SEG_N; i++) {
            s_cc_bat_seg[i] = NULL;
        }
        s_cc_bat_paint    = -1;
        s_cc_bat_seg_last = -1;
        s_cc_clock        = NULL;     /* 随 s_cc 一起释放，留着就是脏句柄 */
        s_cc_clock_last[0] = '\0';
        s_btn_l1_pwr = NULL;      /* 关机键句柄随 s_cc 一起失效（见其声明处的说明） */
    }
    /* 通知应用外壳：系统浮层已关闭 ⇒ app 恢复推进（游戏类继续）。 */
    if (s_overlay_open) {
        s_overlay_open = false;
        sdgoods_app_shell_notify_overlay(false);
    }
    /* 🔴 复位「拖上去」闸门（2026-10-03）：sdgoods_cc_close_anim() 起的那批动画会在
     *    本函数删对象时被一起清掉（lv_obj_del ⇒ _lv_obj_destruct ⇒ lv_anim_del(obj,NULL)），
     *    ⇒ cc_slide_out_done() 这个 ready_cb **永远不会来**。不复位的话，
     *    "动画途中被同步拆除"（最典型：ui_launcher_create() 重建主页前先关浮层）
     *    会让 s_cc_closing 永久停在 true ⇒ 之后所有手势关闭全部静默失效。 */
    s_cc_closing = false;
    /* ★ 2026-10-22：条带滑动的现场必须在这里收 —— 本函数是**所有**拆除路径的尽头。
     *   它做两件事：停动画定时器 + 把动画期间藏起来的主屏子对象放回来。
     *   ⚠️ 漏掉后者 ⇒ 主页一直藏着、屏幕停在最后一张旧图（不崩、不报错，静默）。 */
    slide_teardown();
}

/* 开 / 合的行程与（历史）时长。
 * ⚠️ `CC_SLIDE_MS` **已不驱动任何东西**：它属于 2026-10-03 晚删掉的"逐层 translate 动画"，
 *    现在只占 `cc_slide_set()` 的参数位。条带路线的速度 = `CC_SLIDE_STEP_PX` ÷ 每帧 TE 节拍
 *    （见下面那条 2026-10-22 的说明）——想调快慢**改步长**，改这个毫秒数没有任何效果。 */
#define CC_SLIDE_MS   180
#define CC_SLIDE_PX   360   /* = 屏高：起点时整层完全在屏外上方 */

/* 前向声明：条带滑动的每条路径都要"把当前所有开着的层一起显/隐"，
 * 而那个遍历器定义在下面（老路那一节）。类型也一并前移，避免两处各写一份。 */
typedef void (*cc_layer_visit_t)(lv_obj_t *L, void *ud);
static void cc_slide_walk(cc_layer_visit_t cb, void *ud);

/* ---- 开合动画的「条带滑动」（2026-10-22 从 Boogoo 工程移植）------------------
 *
 * 【为什么换掉老路】用户口径：「控制中心上滑和下滑都要拖拉效果，且非常流畅」。
 *   老路（逐层设 translate_y + LVGL 动画）每帧的失效区是**旧位置 ∪ 新位置 = 全屏**
 *   ⇒ 整屏重绘，真机实测 42~71ms/帧 ⇒ 180ms 只出 4~5 帧，观感是一顿一顿。
 *   根因是 PSRAM 带宽（一张全屏 RGB565 读+写 ≈ 24ms），与对象树复杂度无关。
 *
 * 【本条路线】滑动的本质是"每帧只有 d 行在变"（cc 的边缘推进/退回 d 行）⇒ 绕过 LVGL，
 *   用 sdgoods_lcd_anim_strip() 把那**一条带**直接写进面板：
 *     · 每步 ~2ms 渲染 + ~1ms 送屏（对比 48ms）⇒ 60fps
 *     · 每步强制从帧首起手（内部等一次 TE）⇒ 扫描永远追不上写指针 ⇒ 撕裂真消失
 *
 * 【坐标推导（关键，别改）】设 cov = cc 当前**占据**的屏幕行数（0..360）：
 *   · 开：cov 0→360。屏上 [0,cov) = **cc 图的底部 cov 行**（cc 整块往下插）。
 *   · 关：cov 360→0。屏上 [0,cov) = **cc 图的底部 cov 行**（cc 整块**往上滑出**），
 *     [cov,360) = **主屏图的同号行**（主页原地不动，只是被 cc 让出来）。
 *   🔴 关闭 = **控制中心上滑，不是主页上滑**：主页那一侧必须取同号行（r ← home[r]），
 *      取成"主屏顶端 (360-cov) 行贴屏底"就变成"主页从下往上顶"，观感完全是另一件事。
 *   🔴 每帧必须重写**整个** [0,cov) / [cov,360)，不能只写新露出的那 d 行：
 *      只写新带 ⇒ 先写的行停在旧偏移 ⇒ 屏上是"一段段出现"，不是"整块滑动"。
 *
 * 【现场纪律】动画期间 LVGL 只要刷一次屏就会把条带冲掉 ⇒ 真层和主屏子对象全部藏起来，
 *   并且**丢掉**积压的失效区（不是刷掉！）—— 见 discard_pending_invalidations()。
 * ⚠️ 全部操作都在 LVGL 线程里做（手势/定时器回调）⇒ 与 LVGL 无竞态。 */
/* 🆕🔴 2026-10-24 用户口径：「上下拉控制中心，帧率不够」⇒ 步长 48 → **32**（8 步 → 12 步）。
 *
 * 【先量，再改 —— 探针实测（`slide perf` 那行，2.3.0 真机）】
 *   open : steps=8 total=130ms per_ms=[3 17 18 17 15 21 13 17] max=21ms
 *   close: steps=8 total=122ms per_ms=[11 12 18 13 15 15 15 14] max=18ms
 *   ⇒ 每步已经贴着 TE 的 16.7ms，**没有掉帧**（掉帧会是 33ms）。
 *   ⇒ 用户看到的"卡"不是帧率低，而是**帧数只有 8**：每帧位移 48px = 屏高 13.3%，
 *     超过运动连贯的感知阈值 ⇒ 看着像"跳"而不是"滑"。
 *   ⇒ 所以这次**不是提速**，是**加帧**：32px × 12 步 ⇒ 每帧 8.9%，位移细一半。
 *
 * 【为什么加帧必然加时长 —— 这是硬账，别再想办法"又快又顺"】
 *   每步都要在 `sdgoods_lcd_anim_*()` 里等一次 TE（60Hz ⇒ 16.7ms），而面板一帧只能
 *   显示一次 ⇒ **总时长 = 步数 × 16.7ms**，与单步写多少行无关。
 *   12 步 ⇒ ≈200ms（现在 134ms）。想更快只能回大步长，想更顺只能再加步数，二者互斥。
 *   60fps 是面板上限，任何"更高帧率"的方案（不等 TE / 拆分写入）都以撕裂为代价，不做。
 *
 * 📏 口径沿革：24（≈250ms，2026-10-21 首版）→ 48（2026-10-22「再快一点」，≈134ms）
 *   → **32**（2026-10-24「帧率不够」，≈200ms）。
 *   ⚠️ 想再调就动这一个数：36 ⇒ 10 步，40 ⇒ 9 步，24 ⇒ 15 步。
 * ⚠️ 上/下拉共用同一常量：用户说的两件事是同一条滑动路径的两个方向。 */
#define CC_SLIDE_STEP_PX   32
#define CC_SLIDE_TIMER_MS  1        /* 定时器周期：只负责"尽快来下一步"，节流靠内部等 TE */
/* ☝️ 2026-10-24 由 4ms 降到 1ms —— 依据是探针里的那个 `max=21ms`：
 *   每步的真实结构 = 【tick 触发前的空转】 + 【等 TE】 + 【传输】。
 *   上一次写完到下一次 tick 之间要白等**一个 timer 周期**，这段完全是相位量化误差：
 *     4ms 周期 ⇒ 最坏 16.7 + 4 ≈ 20.7ms（实测正是 21ms，per_ms 里那一格）
 *     1ms 周期 ⇒ 最坏 ≈ 17.7ms，且总时长同步缩短（130ms → ~120ms）。
 *   ⇒ 这一步是**纯赚**：节奏更匀、总时长更短，写的像素一个没多。
 * ⚠️ 不要设 0（LVGL 的 0 表示"每轮都跑"，会把这个 timer 变成忙等，抢 LVGL 的时间片）。 */

static lv_timer_t *s_slide_timer   = NULL;
static int         s_slide_cov     = 0;      /* 当前覆盖行数 0..360 */
static bool        s_slide_opening = true;

/* ---- 每步耗时的**自证探针**（2026-10-24）-----------------------------------------
 * 用户口径：「上下拉控制中心，帧率不够」。可这一路的帧率只由两件事决定：
 *   ① 每步在 `sdgoods_lcd_anim_*()` 里等一次 TE（60Hz ⇒ 16.7ms）—— 这是**上限**；
 *   ② 每步自己的工作（从 PSRAM 取源 + 送屏）如果超过 16.7ms，就会丢掉一整拍 ⇒ 30fps。
 * 没有第 ② 项的实测数，就只能靠"看着卡"下结论 ⇒ 一定会调错方向（改步长只改帧数，不改帧率）。
 * 所以每步量一次，收尾打一行：
 *   `slide perf: steps=8 total=134ms per=[16 17 16 33 ...] max=33`
 * 判据：**max ≤ 17ms** ⇒ 已经是 60fps，用户嫌的是"帧数少"（去调 `CC_SLIDE_STEP_PX`）；
 *       **max ≈ 33ms 或更高** ⇒ 真的掉帧，去看是哪一步（通常是末步整屏 360 行）。
 * ⚠️ 只在收尾打一行，别在 tick 里打 —— 串口输出本身就会把下一拍顶掉，量出来的是假数。 */
#define SLIDE_PERF_MAX 32
static int32_t     s_perf_us[SLIDE_PERF_MAX];
static int         s_perf_n;
static int64_t     s_perf_t0;

/* 记一步（从 tick 进门到写完屏返回，含等 TE 的那一段 —— 那正是"这一帧多久"。 */
static void slide_perf_push(int64_t t_step)
{
    if (s_perf_n < SLIDE_PERF_MAX) {
        s_perf_us[s_perf_n++] = (int32_t)(esp_timer_get_time() - t_step);
    }
}

/* 收尾一行：步数 / 总时长 / 每步 us / 最慢一步。打完即清零，下一次滑动重新计。 */
static void slide_perf_report(const char *tag)
{
    int32_t worst = 0;
    char buf[SLIDE_PERF_MAX * 8 + 1];
    int  off = 0;
    for (int i = 0; i < s_perf_n; i++) {
        if (s_perf_us[i] > worst) {
            worst = s_perf_us[i];
        }
        off += snprintf(buf + off, sizeof(buf) - (size_t)off, "%s%d",
                        i ? " " : "", (int)(s_perf_us[i] / 1000));
    }
    buf[off] = '\0';
    const int64_t total = s_perf_t0 ? (esp_timer_get_time() - s_perf_t0) : 0;
    ESP_LOGI(TAG, "slide perf(%s): steps=%d total=%dms per_ms=[%s] max=%dms",
             tag, s_perf_n, (int)(total / 1000), buf, (int)(worst / 1000));
    s_perf_n  = 0;
    s_perf_t0 = 0;
}

/* 总闸：条带路线不可用时（快照分配失败 / 手动关掉）退回逐层动画老路。
 * 老路虽然只有 4~5 帧，但至少"能关上" —— 现场有救比好看重要。 */
static bool        s_blit_on       = true;

/* 两张全屏图的缓冲（各 259200B，PSRAM，分配一次反复用）。
 * ⚠️ 不用 lv_img 对象：条带是直接写进面板的，不经过 LVGL。 */
static lv_obj_t    *s_blit_scr     = NULL;   /* sdgoods_cc_bind() 传来的主屏句柄 */
static lv_img_dsc_t s_blit_home_dsc;
static lv_img_dsc_t s_blit_cc_dsc;
static uint8_t     *s_blit_home_buf = NULL;
static uint8_t     *s_blit_cc_buf   = NULL;
static size_t       s_blit_home_sz  = 0;
static size_t       s_blit_cc_sz    = 0;

static void slide_stop_timer(void)
{
    if (s_slide_timer) {
        lv_timer_del(s_slide_timer);
        s_slide_timer = NULL;
    }
}

static void slide_hide_one(lv_obj_t *L, void *ud)
{
    (void)ud;
    lv_obj_add_flag(L, LV_OBJ_FLAG_HIDDEN);
}

static void slide_show_one(lv_obj_t *L, void *ud)
{
    lv_obj_clear_flag(L, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_translate_y(L, (lv_coord_t)(intptr_t)ud, 0);
}

/* 主屏句柄解析：bind 时存的那个一旦失效（主页被重建），退回当前活动屏 ——
 * cc 各层就建在 lv_scr_act() 上，所以两者此时必须是同一个对象。 */
static lv_obj_t *blit_scr(void)
{
    if (s_blit_scr && lv_obj_is_valid(s_blit_scr)) {
        return s_blit_scr;
    }
    return lv_scr_act();
}

/* cc 各层是主屏的**同级**子对象 ⇒ 藏主屏内容时必须排除它们，
 * 否则会把正在开的控制中心一起藏没。 */
static bool blit_is_cc_layer(lv_obj_t *o)
{
    lv_obj_t *const layers[] = { s_cc, s_kb, s_wifi, s_dev, s_lang, s_data, s_volt, s_slider,
                                 s_about, s_set };
    for (size_t i = 0; i < sizeof(layers) / sizeof(layers[0]); i++) {
        if (layers[i] && o == layers[i]) {
            return true;
        }
    }
    return false;
}

/* 🔴 只记「自己藏过的」对象，放的时候也只放这些。
 *    主屏有一批**按状态显隐**的子对象（时钟 / 页码 / 启动按钮…）——
 *    无条件清 HIDDEN 会把本该藏着的错误放出来，而且是静默的。 */
#define BLIT_HIDE_MAX 64
static lv_obj_t *s_blit_hidden[BLIT_HIDE_MAX];
static uint32_t  s_blit_hidden_n;

static void blit_home_children_hide(bool hide)
{
    lv_obj_t *scr = blit_scr();
    if (!scr) {
        return;
    }
    if (!hide) {
        for (uint32_t i = 0; i < s_blit_hidden_n; i++) {
            lv_obj_t *c = s_blit_hidden[i];
            if (c && lv_obj_is_valid(c)) {
                lv_obj_clear_flag(c, LV_OBJ_FLAG_HIDDEN);
            }
        }
        s_blit_hidden_n = 0;
        return;
    }
    s_blit_hidden_n = 0;
    const uint32_t n = lv_obj_get_child_cnt(scr);
    for (uint32_t i = 0; i < n && s_blit_hidden_n < BLIT_HIDE_MAX; i++) {
        lv_obj_t *c = lv_obj_get_child(scr, i);
        if (blit_is_cc_layer(c)) {
            continue;
        }
        if (lv_obj_has_flag(c, LV_OBJ_FLAG_HIDDEN)) {
            continue;   /* 本来就藏着的：不记、不放 */
        }
        lv_obj_add_flag(c, LV_OBJ_FLAG_HIDDEN);
        s_blit_hidden[s_blit_hidden_n++] = c;
    }
}

/* 把 obj 拍成一张 RGB565 图写进 buf（按需扩容）。只动调用方给的缓冲，不碰面板。 */
static bool blit_snap(uint8_t **buf, size_t *sz, lv_img_dsc_t *dsc, lv_obj_t *obj)
{
    const uint32_t need = lv_snapshot_buf_size_needed(obj, LV_IMG_CF_TRUE_COLOR);
    if (need == 0) {
        ESP_LOGW(TAG, "blit: snapshot size = 0");
        return false;
    }
    if (!*buf || *sz < need) {
        if (*buf) {
            heap_caps_free(*buf);
            *buf = NULL;
            *sz  = 0;
        }
        *buf = (uint8_t *)heap_caps_aligned_alloc(32, need, MALLOC_CAP_SPIRAM);
        if (!*buf) {
            ESP_LOGW(TAG, "blit: alloc %u B failed", (unsigned)need);
            return false;
        }
        *sz = need;
    }
    if (lv_snapshot_take_to_buf(obj, LV_IMG_CF_TRUE_COLOR, dsc, *buf, (uint32_t)*sz) != LV_RES_OK) {
        ESP_LOGW(TAG, "blit: snapshot FAILED (need=%u)", (unsigned)need);
        return false;
    }
    return true;
}

/* 丢掉 LVGL 积压的失效区 —— **不刷屏**（这是"整屏滑动"能不能成立的前提）。
 *
 * 【为什么不能用 lv_refr_now()】动画前必须把所有对象藏起来，而
 *   `lv_obj_add_flag(HIDDEN)` 在置位前会**先失效自己的面积**（lv_obj.c:236）⇒
 *   "藏完再 lv_refr_now()"渲染出来的是一张**什么都没画**的屏 ⇒ 面板被刷成底色。
 *   用户看到的就是"瞬间没掉、然后一条一条补上来"的假动画。
 * 【为什么丢失效区是安全的】开演前那一刻面板上显示的就是我们要的底图：
 *   开 ⇒ 主屏；关 ⇒ cc 真身。GRAM 与它只差最近 ~30ms 的零碎更新（时钟/信号格），
 *   丢掉不吃亏；而刷新定时器只在 `inv_p != 0` 时才动面板（lv_refr.c:328）。
 * ⚠️ 只清 `inv_p`。 */
static void discard_pending_invalidations(void)
{
    lv_disp_t *d = lv_disp_get_default();
    if (d) {
        d->inv_p = 0;
    }
    /* 🔴 2026-11-22（异步送屏配套）：**已经交棒给送屏任务的那一块也要等它落地**。
     * 光清 `inv_p` 只挡住"还没开始画"的帧；异步模式下上一帧可能已经从 flush_cb
     * 交出去了、正排在送屏任务里。若不在这里等，它会在第一条条带之后才写进面板，
     * 把刚滑出来的那几行打回上一拍（同步模式不会：那时 flush 是阻塞的，天然有序）。
     * ⚠️ 必须在拿 `s_panel_mutex` 之前调用（见 sdgoods_lvgl_send_drain 的说明）。 */
    sdgoods_lvgl_send_drain();
}

/* 结束本次滑动。同时是"条带写失败"的恢复路径。 */
static void slide_finish(void)
{
    slide_stop_timer();
    slide_perf_report(s_slide_opening ? "open" : "close");
    if (s_slide_opening) {
        cc_slide_walk(slide_show_one, (void *)0);      /* 显示 + translate 归 0 */
        s_cc_closing = false;
        lv_refr_now(lv_disp_get_default());
        ESP_LOGI(TAG, "slide-in done (cov=%d, strips=%u)", s_slide_cov,
                 (unsigned)sdgoods_lcd_anim_strips());
    } else {
        s_cc_closing = false;
        sdgoods_cc_close();                            /* 拆真层 + 放回主屏子对象 */
        lv_refr_now(lv_disp_get_default());
        ESP_LOGI(TAG, "slide-out done -> teardown (cov=%d, strips=%u)", s_slide_cov,
                 (unsigned)sdgoods_lcd_anim_strips());
    }
}

static void slide_tick(lv_timer_t *t)
{
    (void)t;
    const int64_t t_step = esp_timer_get_time();
    if (s_slide_opening) {
        int nxt = s_slide_cov + CC_SLIDE_STEP_PX;
        if (nxt > CC_SLIDE_PX) {
            nxt = CC_SLIDE_PX;
        }
        const int d = nxt - s_slide_cov;
        if (d > 0) {
            /* 屏上 [0,nxt) ← cc 图**底部 nxt 行**（cc 整块往下插）。
             * 🔴 每帧重写整个 [0,nxt)：位移是刚性的，上一帧写过的行这一帧全换了内容。 */
            const uint16_t *src = (const uint16_t *)s_blit_cc_buf +
                                  (size_t)(CC_SLIDE_PX - nxt) * LCD_WIDTH;
            if (!sdgoods_lcd_anim_strip(0, nxt, src)) {
                slide_finish();
                return;
            }
            slide_perf_push(t_step);
        }
        s_slide_cov = nxt;
        if (s_slide_cov >= CC_SLIDE_PX) {
            slide_finish();
        }
    } else {
        int nxt = s_slide_cov - CC_SLIDE_STEP_PX;
        if (nxt < 0) {
            nxt = 0;
        }
        const int d = s_slide_cov - nxt;
        if (d > 0) {
            /* 屏上 [0,nxt) ← cc 图**底部 nxt 行** ⇒ cc 整块**向上滑出**（刚性平移）。
             * 屏上 [nxt,cov) ← 主屏图**同号行** ⇒ 主页**原地不动**，只是被 cc 让出来。
             * 🔴 两块来源不同 ⇒ 必须 anim_pair 共用一次 TE（拆成两次会各等一次 ⇒ 30 帧）。
             * 🔴🔴 **小块必须排在大块前面**：anim_pair 是**串行**的，第一块发完才发第二块。
             *    原来"先 360 行 cc 大块、再 24 行主页小带"⇒ 小带要等 ~8ms 才发（扫描已过
             *    176 列）⇒ 该带左半边仍显示上一帧的 cc = 用户报的"尾部一条横纹"。
             *    小带 0.5ms 先发完，只有最左 ~30 列会掠到；cc 大块推后 1.5ms 只把拖影整体
             *    右移，面积不变。⚠️ 别改成"按 y 从上到下"——那就把小带排到最后了。 */
            const uint16_t *ccsrc = (const uint16_t *)s_blit_cc_buf +
                                    (size_t)(CC_SLIDE_PX - nxt) * LCD_WIDTH;
            const uint16_t *homesrc = (const uint16_t *)s_blit_home_buf +
                                      (size_t)nxt * LCD_WIDTH;
            if (!sdgoods_lcd_anim_pair(nxt, s_slide_cov, homesrc, 0, nxt, ccsrc)) {
                slide_finish();
                return;
            }
            slide_perf_push(t_step);
        }
        s_slide_cov = nxt;
        if (s_slide_cov <= 0) {
            slide_finish();
        }
    }
}

/* 起一次滑动。opening=true 开（cov 0→360），false 关（360→0）。
 * from_cov = 起始覆盖行数：正常开合传 0 / 360；被手势打断时传当前视觉位置。
 * 返回 false ⇒ 现场已还原，调用方回退到逐层动画老路。 */
static bool slide_start(bool opening, int from_cov)
{
    if (!s_blit_on) {
        return false;
    }
    lv_obj_t *scr = blit_scr();
    if (!scr) {
        return false;
    }
    const int64_t t_prep = esp_timer_get_time();
    if (opening) {
        /* ① 拍 cc 图。真层必须先在 translate 0 且**可见**：被上一次滑动打断时
         *    它们是藏着的，直接拍会拍到一张空屏。藏起主屏内容 ⇒ 省一半渲染时间。 */
        cc_slide_walk(slide_show_one, (void *)0);
        blit_home_children_hide(true);
        const bool ok = blit_snap(&s_blit_cc_buf, &s_blit_cc_sz, &s_blit_cc_dsc, scr);
        blit_home_children_hide(false);
        if (!ok) {
            return false;
        }
    } else {
        /* ① 拍主屏图。cc 各层必须**先藏掉**：不藏就会把"cc 合成在主页上"拍进 home 图，
         *    滑开后露出来的主屏上冻着一层 cc（静默错误，只有眼睛能发现）。
         *    主屏子对象此刻是藏着的（开着的时候藏的）⇒ 先放出来再拍。 */
        cc_slide_walk(slide_hide_one, NULL);
        blit_home_children_hide(false);
        const bool ok = blit_snap(&s_blit_home_buf, &s_blit_home_sz, &s_blit_home_dsc, scr);
        if (!ok) {
            cc_slide_walk(slide_show_one, (void *)0);
            return false;
        }
        /* ①b 再拍 **cc 图**（关动画是"cc 整块上滑"，那块内容来自这张图）。
         * 🔴 不能用开页那张旧快照：用户在 cc 里刚改过音量/静音/亮度/语言，旧快照会让
         *    这些值在滑出过程中"跳回去"。 */
        cc_slide_walk(slide_show_one, (void *)0);
        blit_home_children_hide(true);
        const bool ok_cc = blit_snap(&s_blit_cc_buf, &s_blit_cc_sz, &s_blit_cc_dsc, scr);
        blit_home_children_hide(false);
        if (!ok_cc) {
            cc_slide_walk(slide_show_one, (void *)0);
            return false;
        }
    }
    /* ② 全部藏起来 ⇒ 动画期间不产生失效区 ⇒ LVGL 不会刷屏冲掉条带。 */
    blit_home_children_hide(true);
    cc_slide_walk(slide_hide_one, NULL);
    /* ③ 🔴 **丢掉**藏动作产生的失效区，不要刷（理由见 discard_pending_invalidations）。 */
    discard_pending_invalidations();
    /* ④ 起定时器。节流靠 anim_strip 内部等 TE，周期只负责"尽快来下一步"。 */
    s_perf_n        = 0;
    s_perf_t0       = esp_timer_get_time();   /* 总时长从"开始发第一帧"算，不含 prep */
    s_slide_cov     = from_cov;
    s_slide_opening = opening;
    slide_stop_timer();
    s_slide_timer = lv_timer_create(slide_tick, CC_SLIDE_TIMER_MS, NULL);
    ESP_LOGI(TAG, "slide: start %s from cov=%d (step=%d px, %s %u B, prep=%dms)",
             opening ? "open" : "close", from_cov, CC_SLIDE_STEP_PX,
             opening ? "cc" : "home",
             (unsigned)(opening ? s_blit_cc_sz : s_blit_home_sz),
             (int)((esp_timer_get_time() - t_prep) / 1000));
    return true;
}

/* 拆掉滑动现场：停表 + 放回主屏子对象。
 * 🔴 必须在**所有**"直接拆 cc"的路径尽头调用（已接在 sdgoods_cc_close 末尾）。 */
static void slide_teardown(void)
{
    slide_stop_timer();
    blit_home_children_hide(false);
    s_slide_cov = 0;
}

/* ---- 控制中心的开合动画：「整屏拖下 / 拖上」（2026-10-03 用户口径）-------------------
 * 用户原话：「控制中心才是整屏拖下和整屏拖上」（同一句里还更正了：**极简模式**仍是
 * 淡入淡出，见 ui_launcher.c 里那段回滚说明）。
 *   · 打开（主页顶部下滑唤出）：整层从屏幕上方（y = −360）**拖下来**到位；
 *   · 关闭（各页底部上滑 / 左缘右滑 / 电源短按）：整层**拖上去**，跑完才真删。
 *
 * 🔴 必须**逐层**设位移，不能只动 s_cc：CC 的每一页（s_cc / s_kb / s_wifi / s_dev /
 *    s_data / s_volt / s_slider / s_about / s_set）都是 `lv_scr_act()` 的**同级**子对象
 *    （各自的 `lv_obj_create(scr)`，见 open_set/open_wifi/open_device/…），不是父子 ——
 *    父对象位移能带走子树，但**带不了兄弟**。只动 s_cc 的话，二级页会原地看着不动，
 *    而它正好盖在最上面（那一眼就是"没做动画"）。
 * 🔴 位移用 `LV_STYLE_TRANSLATE_Y` 而**不是** lv_obj_set_y()：translate 带
 *    `LV_STYLE_PROP_LAYOUT_REFR`（lv_style.c:51）⇒ 设它真会触发重排（少了这个 flag
 *    就只剩重绘、屏上不动）；且它是**加在 pos/align 结果之上**的（lv_obj_pos.c:649）
 *    ⇒ s_cc 的 `lv_obj_set_pos(0,0)` 语义不被破坏。落点精确的 0 / −360。
 * 🔴 关闭入口有两条，都**同步**拆除（2026-10-03 晚动画删除后，两者行为已完全等价，
 *    保留两条只是为了语义清晰）：
 *      · `sdgoods_cc_close()`      —— **程序性**调用点用：
 *        ui_launcher_create() 删旧屏前；以及各 `debug_open_*`（它们 close 完立刻 open，
 *        必须同步，否则那句 open 会被 `if (s_cc) return` 吃掉）。
 *      · `sdgoods_cc_close_anim()` —— **用户手势**用（各页上滑 / 左缘右滑 / 电源短按）。
 *        ⚠️ 名字里的 "anim" 是历史遗留：删动画之前它走"拖上去 + ready_cb 里再拆"，
 *           现在它内部同样是直接就位 + 立刻调 ready ⇒ 效果与上面那条一致。
 * ---------------------------------------------------------------------------------- */
/* ⚠️ `CC_SLIDE_MS` / `CC_SLIDE_PX` 的定义已上移到条带滑动那一节（本节也要用它们）。
 *    行程仍是 360px；**速度不再由 `CC_SLIDE_MS` 决定**（本节的逐层动画 2026-10-03 晚已删，
 *    实际滑动走条带路线）⇒ 调快慢请看 `CC_SLIDE_STEP_PX`（2026-10-22 24→48，约 250ms→134ms）。 */

/* ⚠️ s_cc_closing 的定义在文件靠上（sdgoods_cc_close() 之前，因为那里要复位它）。 */

/* 本轮的位移回调次数（只数第一层 s_cc）= 动画的**有效帧数**。
 * 🔴 这是"掉帧"唯一的量化判据：它 ≈ 动画时长 / anim_timer 周期，**与 refr 周期无关**
 *    （2026-10-03 的根因就是后者提速了、前者没有，见 sdgoods_lvgl.c 第 4 档那段）。
 * ⚠️ 只数第一层：9 层各自独立起动画，全数会得到 9 倍。
 * 🔴 2026-10-03 晚动画删除后：位移只剩一次"直接就位"、不再走 anim 回调 ⇒
 *    **它恒为 0**。日志里的 `(0 frames)` 现在是"无动画"的正面判据（真机已验），
 *    **不再是**掉帧判据 —— 别把 0 当成"掉帧到 0 帧"。 */
static uint32_t s_slide_frames = 0;

static void cc_slide_exec(void *var, int32_t v)
{
    if (var == (void *)s_cc) {
        s_slide_frames++;
    }
    lv_obj_set_style_translate_y((lv_obj_t *)var, (lv_coord_t)v, 0);
    /* 🔴 只设 translate 是**不够**的（2026-10-03 定位「整屏拖动掉帧」时发现）：
     *   `lv_obj_set_style_translate_y()` 只 mark layout dirty，**不会 invalidate 对象自身**；
     *   真正让子对象跟着走并失效的是 `lv_obj_refr_pos()` 里的
     *   `lv_obj_move_children_by(obj, tx, ty, false)` —— 它对**每个子对象**各调一次
     *   `lv_obj_invalidate()`。后果有两个，且都实测到了：
     *     ① **面板自己的底色不重绘** ⇒ 位移后"面板背景"是上一帧的残留
     *        （s_cc 是纯黑、主屏也暗，所以肉眼不易察觉，但壁纸一花就是残影）；
     *     ② **失效区碎成 N 个互不相邻的小矩形** ⇒ 真机日志 `px=.../6f`
     *        （draw buffer 明明是**全屏**双块 ⇒ 本该 1 flush/帧），
     *        每个小区域都要**重新遍历整棵对象树 + 重算 clip** ⇒ 每帧 ~60ms、
     *        180ms 只跑得出 5 帧（`cc: slide-in done (5 frames)`）。
     *   ⇒ 这里补一次整屏失效：区域合并成 1 块 ⇒ 1 flush/帧、只遍历一次。
     *   ⚠️ 必须在 `set_style` **之后**调：此时 coords 还没被 `lv_obj_refr_pos` 更新，
     *      所以刻意不用 `lv_obj_invalidate(var)`（那会用到旧 coords）。
     *   ⚠️ 用 scr 而不是各层自己：面板就是整屏的，scr 的矩形与它一致，且它是**稳定的**。 */
    lv_obj_invalidate(lv_scr_act());
}

/* 递归清掉子树的可点击性（层自身保持 CLICKABLE）。
 * 🔴 为什么必须做（最初是给关闭动画的 260ms 过渡期写的）：过渡期里各层**还在树上**、
 *    按钮也还活着 ⇒ 一个杂散点按（串口一开就常有幻触）就能 `lv_async_call` 出一个
 *    新的二级页，而它可能在 ready_cb 真删**之后**才执行 ⇒ 留下"s_cc 已为 NULL、
 *    却有人开着页"的半截状态。清掉子树可点击后，命中测试落到**层自身**（仍 CLICKABLE）
 *    ⇒ 点按被吞掉；又不会穿透到下面的主屏去点图标（那正是"连层的 CLICKABLE 一起清"的坑）。
 * 🔴 动画删除后（2026-10-03 晚）这个窗口缩短到同一帧内，**本函数理论上已无必要**；
 *    仍然保留，因为①成本只有一次小树遍历，②一旦将来恢复动画它就是必需的安全网。
 * ⚠️ 副作用可接受：期间"底部上滑 / 左缘右滑"也不响应了 —— 但那本来就是"正在关"的动作。 */
static void cc_slide_mute_descendants(lv_obj_t *o)
{
    const uint32_t n = lv_obj_get_child_cnt(o);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *c = lv_obj_get_child(o, i);
        lv_obj_clear_flag(c, LV_OBJ_FLAG_CLICKABLE);
        cc_slide_mute_descendants(c);
    }
}

/* 把"当前所有开着的 CC 层"逐个喂给 cb。
 * 🔴 为什么用"遍历回调"而不是先取一个数组：那 9 个句柄是**各自独立的静态变量**、
 *    不是数组；而且取样时刻必须就在动画起跑那一下（不能提前缓存一份）。
 * ⚠️ 顺序无所谓：只是"一起设同一个位移 / 一起冻住"，层与层之间的盖压关系不变。 */
static void cc_slide_walk(cc_layer_visit_t cb, void *ud)
{
    /* 🔴 每加一个二级页都要同步加进这张表：整层"拖上/拖下"是靠逐层设 translate_y 实现的，
     *    漏一层它就会**原地不动**而正好盖在最上面（那一眼就是"没做动画"）。 */
    lv_obj_t *const layers[] = { s_cc, s_kb, s_wifi, s_dev, s_lang, s_data, s_volt, s_slider,
                                 s_about, s_set };
    for (size_t i = 0; i < sizeof(layers) / sizeof(layers[0]); i++) {
        if (layers[i] && lv_obj_is_valid(layers[i])) {
            cb(layers[i], ud);
        }
    }
}

/* cc_slide_set() 的参数包（文件级：两个函数共用同一个类型，别各自在函数里再声明一份 —
 * 那样两边的布局只是"碰巧一样"，将来加字段就会静默错位）。
 * ⚠️ `ready` / `ready_used` 两个字段**当前无人读取**（动画删除后 ready 由 cc_slide_set
 *    在遍历外直接调用，不走这个包）—— 保留是为了将来恢复动画时参数包不用重新设计。 */
typedef struct {
    int32_t           from;
    int32_t           to;
    bool              ease_in;
    lv_anim_ready_cb_t ready;
    bool             *ready_used;
} cc_slide_arg_t;

/* 🔴 2026-10-03 用户口径：**删掉控制中心的下拉 / 上拉动画** —— 直接落到位。
 *
 * 保留「先设位移 → 再调 ready」这两步（而不是把两个调用点改成 set + 手工收尾），
 * 因为 ready 不只是"动画跑完的通知"：
 *   · open 路径的 ready（cc_slide_in_done）负责打帧数日志；
 *   · close 路径的 ready（cc_slide_out_done）**负责真正拆除整个 CC**（sdgoods_cc_close）
 *     —— 漏掉它就永远关不掉（面板会停在屏外）。
 * 两个 ready 都不读 lv_anim_t 参数 ⇒ 传 NULL 是安全的。
 * ⚠️ ready **必须在整轮 cc_slide_walk 之后**调：close 路径的 ready 会删层，
 *    在遍历回调里调等于边遍历边删对象。
 * ⚠️ `lv_anim_del(L, cc_slide_exec)` 必须保留：上一次动画没跑完用户又操作时，
 *    得把那次顶掉，否则它的 exec_cb 会把 translate_y 又拖回中间值。 */
static void cc_slide_place_one(lv_obj_t *L, void *ud)
{
    cc_slide_arg_t *a = (cc_slide_arg_t *)ud;
    lv_anim_del(L, cc_slide_exec);
    lv_obj_set_style_translate_y(L, (lv_coord_t)a->to, 0);
}

static void cc_slide_set(int32_t from, int32_t to, bool ease_in, lv_anim_ready_cb_t ready)
{
    (void)ease_in;                        /* 动画已删 ⇒ 缓动曲线不再有意义 */
    (void)from;                           /* 不再"从起点起步"：直接就位 */
    s_slide_frames = 0;                   /* 帧数探针复位；无动画后它恒为 0（**这是预期**，不是掉帧） */
    cc_slide_arg_t arg = { from, to, ease_in, NULL, NULL };
    cc_slide_walk(cc_slide_place_one, &arg);
    if (ready) {
        ready(NULL);
    }
}

/* 当前这批层"已经挪到哪儿了"（取第一层的位移当代表：它们总是一起起跑的）。
 * 用途：上一次"拖下来"还没跑完时用户就上滑关闭 ⇒ 从**当前**位置接着往上拖，
 * 而不是先瞬间弹回 0 再走（那样能看到一次明显的"跳"）。 */
static void cc_slide_cur(lv_obj_t *L, void *ud)
{
    int32_t *cur = (int32_t *)ud;
    if (*cur == INT32_MIN) {
        *cur = (int32_t)lv_obj_get_style_translate_y(L, 0);
    }
}

static void cc_slide_mute_one(lv_obj_t *L, void *ud)
{
    (void)ud;
    cc_slide_mute_descendants(L);
}

/* "关"的收尾 ⇒ 真正拆除。
 * 🔴 动画删除后（2026-10-03 晚）它是**被 `cc_slide_set` 同步调用**的，不再是 anim 的
 *    ready_cb（签名保留是为了少改调用点）。**这一步绝不能省**：它就是真正拆掉整个
 *    控制中心的地方，漏掉面板会停在屏外永远关不掉。
 * ⚠️ 用 s_cc_closing 当一次性闸门：现在虽然只有一次调用，但闸门能兜住"已取消/已处理"，
 *    将来恢复动画时也能兜住"同一帧里还有别的层也正好跑完"这类意外。 */
static void cc_slide_out_done(lv_anim_t *a)
{
    (void)a;
    if (!s_cc_closing) {
        return;   /* 已被处理过 / 已被取消 */
    }
    s_cc_closing = false;
    ESP_LOGI(TAG, "slide-out done -> teardown (%u frames)", (unsigned)s_slide_frames);
    sdgoods_cc_close();
}

/* "拖下来"的收尾。这里没有要拆除的东西，只留一行**帧数**。
 * 🔴 动画删除后（2026-10-03 晚）帧数恒为 0 —— 这行日志现在的价值是**证明走的是
 *    "开门"这条路**（而不是量化流畅度）。别再把 `(N frames)` 当掉帧判据。 */
static void cc_slide_in_done(lv_anim_t *a)
{
    (void)a;
    ESP_LOGI(TAG, "slide-in done (%u frames)", (unsigned)s_slide_frames);
}

void sdgoods_cc_close_anim(void)
{
    if (s_cc_closing) {
        return;   /* 已经在"拖上去"：别重复起（否则位移会从当前位置重来一次） */
    }
    /* ⚠️ 这里刻意**不用** sdgoods_cc_is_open() 判空：那个函数漏了 s_dev（见它的实现），
     *    而设备页是叠在 s_set 之上的 —— 依赖它会把"设备页在场"判成"没开着"。
     *    本函数只看层集合本身。 */
    int32_t cur = INT32_MIN;
    cc_slide_walk(cc_slide_cur, &cur);
    if (cur == INT32_MIN) {
        return;   /* 一层都没有：没什么可关的 */
    }
    s_cc_closing = true;
    cc_slide_walk(cc_slide_mute_one, NULL);          /* 冻住按钮，理由见其注释 */
    /* ★ 2026-10-22 关页：默认走条带滑动（cc 整块往上滑出 + 主页原地露出）。
     * 起始覆盖行数取**当前看着的位置**：开页动画没跑完就来关 ⇒ 从当前视觉位置接着
     * 往上收，而不是"瞬回全屏再收"。 */
    const int from_cov = (s_slide_timer && s_slide_opening) ? s_slide_cov
                                                            : (int)CC_SLIDE_PX;
    if (slide_start(false /* 关 */, from_cov)) {
        ESP_LOGI(TAG, "slide-out -> strip slide from cov=%d (step=%d px)",
                 from_cov, CC_SLIDE_STEP_PX);
    } else {
        /* 回退：逐层动画老路（单帧 ~63ms ⇒ 180ms 只出 4 帧）。现场已被 slide_start 还原。 */
        cc_slide_set(cur, -CC_SLIDE_PX, true /* ease_in（老路已无动画，仅占参数位） */,
                     cc_slide_out_done);
        ESP_LOGI(TAG, "slide-out %dpx -> instant place (slide unavailable) from %d",
                 CC_SLIDE_PX, (int)cur);
    }
    /* 验收判据（真机，整屏滑动）：
     *   · `slide: start close from cov=360 (step=24 px, home 259200 B)`；
     *   · `slide-out done -> teardown (cov=0, strips=N)`，N 应 = 15；
     *   · 起止时间戳之差 ≈ 320~340ms（>600ms 说明 LVGL 线程被抢或 TE 被漏等）；
     *   · 全程**不应**出现 `flush 360x360`（那是 LVGL 在整屏刷，会冲掉条带），
     *     只有收尾那一次强制刷新例外。 */
}

/* ---- 关于页（About）------------------------------------------------------ */

static void about_back(void)
{
    /* 🔴 关页前先关掉可能开着的 ①/② 弹窗：它们是 s_about 的子对象，会随之销毁，
     *    但**句柄不置空就会留下野指针** ⇒ 下次进关于页时 `s_about_dlg` 非空，
     *    `about_reset_choose_open()` 直接 return（"点了重置没反应"）。
     * ⚠️ **进度层 ③ 不在这里关**：它建在屏幕根上、且要活到 esp_restart()。 */
    about_dlg_close();
    if (s_about) {
        lv_obj_del(s_about);
        s_about = NULL;
    }
}

/* ---- 关于页文字块的行距（2026-09-27 用户口径「文案要整体左右和上下居中」）------
 * 🔴 **标题 "About" 不动**（用户 2026-09-27 明确「标题不变」）：仍在 TOP_MID y=40，
 *    与其它二级页标题同一高度。只把**下面的数据行**当作一整块做上下 + 左右居中。
 * 旧写法：数据行用 `LV_ALIGN_CENTER, 0, -64 + i*34` 逐行摆 ⇒ 4 行时整块中心在
 *   y≈167、5 行时 y≈169，**整体偏上 11~13px**，而且行数一变中心还会跳
 *   （用户看到的正是「没有居中」）。
 * 新写法：n 行放进一个**透明容器**，容器高度 = (n-1)*节距 + 行高，再 `lv_obj_center()`
 *   —— 左右由容器的 TOP_MID 对齐保证，上下由容器居中保证，行数变化自动重新居中。
 *   4 行 ⇒ 高 104（y 128..231）  5 行（多应用带 Slot 行）⇒ 高 132（y 114..245）
 *   两种情形都以 y=180 为中心，且**都不会碰到**底部小横条（y 247..251）。 */
#define ABOUT_LH         20   /* 16 号字体的真实行高（line_height=20，不是字号） */
#define ABOUT_PITCH      28   /* 数据行节距 = 行高 20 + 行距 8 */

/* ---- 🔴 关于页「重置」流程的几何（2026-10-10 重排；2026-10-23 按标定结论重新放宽）----
 *
 * 用户原话（2026-10-10）：「关于页面的 reset 和弹窗按钮现在都要往上按才能点中，优化一下；
 *           点击 reset 进入弹窗，两个按钮要竖着排列」。
 * 用户原话（2026-10-23）：「面板上报区在 y≈269 以下是死区，错误的，要优化」
 *           ＋「关于页面，把 reset 按钮往下挪一点」。
 *
 * 🔴🔴 **「有效圆 R≈137 / 下方 y≈269 是面板边界」这条前提已作废**（2026-10-04 真机 9 靶心
 *   标定）：raw 坐标能顶到量程两端（display_x 到 359、display_y 到 358）⇒ **芯片有效区覆盖
 *   整块圆屏**，不存在"某条线以下不产生坐标"。证据与复核步骤见 `sdgoods_input.h`、
 *   `tools/verify_shots/touch_calib_2026-10-04/README.md`，同一条更正也写在 KB_W 段
 *   （v2.0.104 那两块）。
 *   ⇒ 当年据此推出的「可点控件下缘 ≤ 267」是**建立在错前提上的经验值**，本页不再当硬约束。
 *     （2026-10-23 之前 Reset 键因此被压在 220..266，比现在高 16px、贴着数据块。）
 *
 * 「靠边要往上按」的真因是另外两条 —— 这两条才是现在要复核的：
 *   ① **目标太小**（2026-10-04 标定的结论、2026-10-05 在 Wi-Fi 开关上复核过）：
 *      指尖接触面 ≈ 63~79px、瞄准噪声 ±10~35px ⇒ 一个 32px 高的键"按中心"必然常常落空，
 *      只有往上缘按（少走那十几 px）才中 —— 用户看到的就是"要往上按"。
 *      **不是坐标被放大**：`map_raw_to_lvgl()` 是纯旋转+镜像、增益恒等（标定 README §一）。
 *      ⇒ 判据是"**有效命中尺寸** ≥56px"（可用 `lv_obj_set_ext_click_area` 外扩），而不是
 *      "键体不许超过某个 y"。
 *   ② **命中区/兜底垫覆盖不足**（键盘页当年末排只剩 1px 余量 ⇒ 手指稍低就"什么都不发生"）。
 *      本页 Reset 键是页内唯一可点控件、键体 200×44 ⇒ 不存在这类余量问题。
 *
 * 现行约束（改任何数之前先复核这三条）：
 *   ① 键体四角在**显示圆** R=176 内（180 留 4px 边框）：(±100, cy±22) 的 r ≤ 176；
 *   ② 键体不与底部提示横条（36×5 居中 @ y=336 ⇒ 上沿 ≈331.5）相撞；
 *   ③ 有效命中尺寸 ≥ 56（Reset 键 200×44 的最短边是 44 ⇒ 见下面"命中区"那条）。
 *
 * ⚠️⚠️ 合成触摸（devtap `{rt…!` / 通用 `{x,y,dx,dy,frames!`）**绕过面板**，注入什么坐标就
 *   命中什么对象 ⇒ **"自检全通过"不能证明手指按得上**。本页验收判据是
 *   `sdgoods_cc_geometry_lint()`（串口 `{geo!`）量出来的几何 + 真机手指。
 *
 * 布局账（屏幕坐标，2026-10-23 版）：
 *   标题 TOP_MID y40（不动） · 数据块 4 行 104 高：居中再上移 18 ⇒ y 110..214
 *   Reset 键 200×44 键心 (180,260) ⇒ **238..282**（与数据块留 24px）
 *       ① 最远角 (80,282)：dx100 dy102 ⇒ r ≈ **142.8 < 176** ✓（余量 33px）
 *       ② 下缘 282 距横条上沿 331.5 ⇒ **49.5px** ✓
 *       ③ 44 高 < 56 ⇒ 建键时用 `ABT_RESET_HIT_PAD` 把命中区上下各外扩 6px
 *          （对外仍是 200×44，外观一个像素不变）。
 *   弹窗面板 280×216 居中 ⇒ y 72..288；三枚键屏幕 **136 / 196 / 256**（缝 16px，
 *       末枚下缘 **278**，面板底 288 还剩 10px；距横条上沿 53.5px）
 *   底部小横条 HINT_CY_CC=336（不动，它是装饰、不需上报）
 *
 * ==========================================================================
 * 🔴 2026-10-12 晚重排（用户逐张点名的口径）：**弹窗按钮从 2 枚变 3 枚**
 *    「reset弹窗，要加取消按钮……删除app和data弹窗，确认按钮取消实心红色，取消按钮改为
 *      实心主题色；restore弹窗，……」
 *    ① 选档弹窗（Reset）变成 **3 枚竖排**：删除 APP 和数据 / 还原 / 取消（实心主题色）；
 *    ② 两档二次确认仍是 2 枚，但**改成** [取消（实心主题色）] / [确认（灰）]。
 *
 * 🔴 为什么面板必须长高、而且**选档弹窗要去掉那行小字**（改之前先读这一段）：
 *    360² 圆屏上"面板整块落在圆内"的硬约束是 `√(140² + (H/2)²) < 180`（宽 280 时）
 *    ⇒ **H < 226**，取 216。
 *    216 高的面板居中 ⇒ y 72..288；标题盒占 **84..104**（`ABT_TITLE_DY = 12` + 行高 20）。
 *    标题盒下沿 104、再留 10px 缝 ⇒ 首键盒顶 114；3 枚 44 高 + 2 道 10px 缝 = **152**
 *    ⇒ 末枚下缘 = 114 + 152 = **266**（距横条上沿 331.5 还有 65px，且远在显示圆内）。
 *    ⚠️ 2026-10-23 更正：当年这段的写法是"末枚下缘必须 ≤267，所以塞不下一行小字"。
 *       267 那条已作废（见上一节），但**结论不变**：216 已是"面板整块留圆"的上限，
 *       再插一行 20px 副标题就得把首键推到 134 起、末枚下缘 286 ⇒ 面板内挤成一团，
 *       与底部横条的留白也会被吃掉。⇒ 用户已确认取舍：「去掉那行小字，三键竖排」
 *       （那行字本来就只是"请选择要执行的操作"，标题「重置」已经说尽了）。
 *    ② 的二次确认**保留**副标题（它写的是"会动什么 / 留什么"，是用户据以按确认的唯一依据，
 *       不能删）⇒ 那一档按钮从 cy 118 / 172 起（副标题两行占 48..88）。
 *
 * 三条自证（改任何数之前先复核）：
 *   ① 末枚键心 184 ⇒ 面板内 **162..206** ⇒ 屏幕 **234..278**：面板底 288 之内、横条之上 ✓
 *   ② 面板四角仍在圆内：280×216 居中 ⇒ 角点 (40,72) 距屏心 √(140²+108²) ≈ **176.8 < 180** ✓
 *   ③ 标题↔首键间距：标题盒 84..104、首键盒顶 114 ⇒ **10px**（2026-10-12 晚 ③ 之前是 1px，
 *      真机墨迹只有 6px ⇒ 用户报"要加间距"。推导与"为什么只能动标题"见 `ABT_TITLE_DY` 宏头）✓
 *
 * ⚠️ 上面这一段的旧账（190 高 / cy 110|160 / 标题 y=22）只在**没有**动过的档位上还成立 ——
 *    本页三张弹窗现在都用新几何，别拿旧数字去对。
 */
#define ABOUT_BOX_LIFT   18   /* 数据块在"居中"的基础上再上移这么多，给 Reset 键让出可报区 */
#define ABT_RESET_W     200
#define ABT_RESET_H      44
#define ABT_RESET_CY    260   /* 键心 y ⇒ 238..282（2026-10-23 由 244 下移 16px，见上方三条约束） */
/* 命中区外扩（每边 +N px）。44 高的可见键 < `CC_GEO_HIT_MIN`(56) ⇒ 补到 56×56。
 * 用 LVGL 原生的 `lv_obj_set_ext_click_area`：只影响命中测试，不动绘制与布局。
 * ⚠️ 本页只有这一颗可点控件 ⇒ 外扩不会与任何邻居重叠（换成密集页面要先查重叠）。 */
#define ABT_RESET_HIT_PAD 6
#define ABT_DLG_W       280
/* 🔴 190 → 216（2026-10-12 晚）：190 装不下 3 枚竖排按钮；再高就出圆（见上面那条推导）。
 * ⚠️ 与 ABT_DLG_H 一起改动的还有 `ABT_BTN_CY1/2/3` 三个键心 —— 它们都是**面板内坐标**，
 *    面板一高，屏幕位置就跟着变（Reset 键不走这里，它是页内绝对坐标，不受影响）。 */
#define ABT_DLG_H       216   /* 居中 ⇒ 72..288；四角 r ≈ 176.8 < 180 ✓ */
#define ABT_BTN_W       200   /* 竖排 ⇒ 每枚能给满 200（横排时两枚并排只有 116） */
#define ABT_BTN_H        44
/* 竖排键的命中区外扩（每边 +6 ⇒ 44 补到 56）。相邻两枚**可见缝 16px** ⇒
 * 各外扩 6 之后还剩 4px，不会互相抢（外扩是四边对称，LVGL 只给一个标量）。
 * ⚠️ 若把键距改回 <14px，这两枚会重叠 ⇒ 命中逆序会让下面那颗吃掉上面那颗的边缘，
 *    那正是"按上面那颗却触发下面那颗"的经典成因。 */
#define ABT_BTN_HIT_PAD  6
#define ABT_BTN_CX      140   /* 面板内居中 */
/* 三个键心（面板内 y）：① 用全三枚（CY1/CY2/CY3），② 只用后面两枚（CY2/CY3）。
 * ⇒ 屏幕坐标 ① = 136 / 196 / 256，② = 196 / 256。
 * 🔴 2026-10-23：键距 54 → **60**（10px 缝 → **16px**），末枚下缘 266 → **278**。
 *    依据是 `CC_GEO_*` 那三条现行判据（面板覆盖全屏、目标不能太小），
 *    而**不是**"267 天条"—— 那条已作废（见上面那段）。
 *    16px 缝的来历：指尖接触面 63~79px ⇒ 相邻两枚 44 高的键之间如果只有 10px，
 *    一次按压会同时压到两枚的边缘，用户读作"按了中间那颗/没反应"。
 * ⚠️ 次序即"从轻到重、以取消收尾"：取消恒在最下（离拇指最近、也最不容易按错）。 */
#define ABT_BTN_CY1      64   /* 面板内 ⇒ 屏幕 136（仅 ① 的第 1 枚；顶边 114，与标题留 10px） */
#define ABT_BTN_CY2     124   /* 面板内 ⇒ 屏幕 196 */
#define ABT_BTN_CY3     184   /* 面板内 ⇒ 屏幕 256（末枚，下缘 278；面板底 288 还剩 10px） */

/* 标题在面板内的顶边偏移（面板内坐标，`about_dlg_frame()` 用）。
 *
 * 🔴 2026-10-12 晚 ③（用户口径）：「reset 弹窗标题和按钮之间增加间距」。
 *    原值 22 ⇒ 标题盒占 94..113（16 号字 `si_yuan_black_icon_16` 行高 **20**），
 *    而 ① 的首枚键盒顶正好是 `72 + ABT_BTN_CY1 - ABT_BTN_H/2 = 114`
 *    ⇒ **盒间距只有 1px**（真机截屏量到的墨迹带是 100..108 ⇒ 视觉间距 6px，
 *      与首键墨迹 131..143 一比就看出"标题像贴在第一枚键上"）。
 *
 * 为什么只能从**标题上方**取这份间距（别看错方向去抬按钮）：
 *   ⚠️ 2026-10-23 更正：当年这里写的是「末枚键下缘 266 已顶在 y≥269 的可点区最后 1px 上
 *      ⇒ 按钮整体下移就是功能退化」。那条立论（面板只覆盖到 269）**已被 2026-10-04 标定
 *      证伪**，本次重排也把末枚下缘放到了 278（面板底 288 还剩 10px）。
 *   但本宏的**结论不变**：面板内只剩 10px 的下边距，再往下挤会把取消键贴到面板底边、
 *   与"标题上边距 12"配不平；而在标题上方取这 10px 是**观感**上的最优解（上紧下松更像
 *   对话框）。⇒ 想再拉开标题↔首键，只能同时加高面板（H 上限 226，见上面那条推导）。
 *
 * 取 12 ⇒ 面板上边距 12、标题↔首键盒间距 10（原先 22 / 1）—— 上下大致配平。
 * 两条自证（改任何相邻常量之前先复核）：
 *   ① 标题盒 = 72+12 .. 72+12+20 = **84..104**；首键盒顶 = 114 ⇒ 间距 **10px** ✓
 *   ② 标题盒顶 84 > 面板顶 72 ⇒ 不出面板；且 x 方向标题居中，
 *      圆屏的切角只发生在 x<56 / x>304 的两角 ⇒ 与标题无关 ✓
 * ⚠️ 与 `ABT_BTN_CY1` 是**一对**：动其中一个就要回头复核上面 ①（本次只动本宏）。 */
#define ABT_TITLE_DY    12

static void open_about(void)
{
    about_back();
    lv_obj_t *scr = lv_scr_act();
    s_about = lv_obj_create(scr);
    lv_obj_set_size(s_about, 360, 360);
    lv_obj_set_pos(s_about, 0, 0);
    lv_obj_set_style_bg_color(s_about, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_about, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_about, 0, 0);
    lv_obj_set_style_pad_all(s_about, 0, 0);
    lv_obj_clear_flag(s_about, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(s_about);

    /* 运行中的 app 描述：名称 / 编译时间 取自 esp_app_desc_t */
    const esp_app_desc_t *d = esp_app_get_description();
    const char *name  = (d && d->project_name[0]) ? d->project_name : "?";
    const char *bdate = (d && d->date[0])  ? d->date  : "--";
    const char *btime = (d && d->time[0])  ? d->time  : "--";
    /* 版本：SDGOODS_APP_VERSION 透传 version.txt，与弹框读的 esp_app_desc.version 同源（不再 +1） */
    const char *ver = SDGOODS_APP_VERSION;

    /* app 包大小：运行时解析运行分区镜像 */
    uint32_t img_len = sdgoods_app_image_size();
    char szbuf[40];
    if (img_len > 0) {
        if (img_len >= 1024 * 1024)
            snprintf(szbuf, sizeof(szbuf), "%.2f MB", (double)img_len / (1024.0 * 1024.0));
        else
            snprintf(szbuf, sizeof(szbuf), "%.1f KB", (double)img_len / 1024.0);
    } else {
        snprintf(szbuf, sizeof(szbuf), "--");
    }

    /* 本机 MAC（2026-10-22 用户口径：「原来包大小的位置改为显示设备的 mac 地址」）。
     *
     * 取 `ESP_MAC_WIFI_STA` 而不是 BT / ETH：与平台配对（main/sdgoods_devlink.c）报给
     * 后台的是同一个地址 ⇒ 用户在「关于」页读到的这串字符，就是平台上这台设备的那一行，
     * 可以逐字符对照。换成别的接口类型，屏上的值与平台记录会差 1~2（ESP32 的 STA/BT/AP
     * 三个地址由同一基址派生），那种"看起来只差一点"的差异最难解释。
     * ⚠️ 读失败不能显示 0 —— 打印 "--" 才诚实（0 会被当成合法 MAC 去跟平台对）。
     * 格式固定大写、冒号分隔：17 字符，与 devlink 写进配对报文的那份**逐字节相同**。 */
    uint8_t mac[6] = { 0 };
    char mcbuf[24];
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
        snprintf(mcbuf, sizeof(mcbuf), "%02X:%02X:%02X:%02X:%02X:%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else {
        snprintf(mcbuf, sizeof(mcbuf), "--");
    }

    /* 安装槽编号：仅多应用（从 ota_N 启动）显示；单应用不显示 */
    char slotbuf[40];
    bool has_slot = false;
    const esp_partition_t *rp = esp_ota_get_running_partition();
    if (rp && rp->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_0 &&
        rp->subtype <= ESP_PARTITION_SUBTYPE_APP_OTA_15) {
        int idx = rp->subtype - ESP_PARTITION_SUBTYPE_APP_OTA_0;
        snprintf(slotbuf, sizeof(slotbuf), "Slot %d (%s)", idx, rp->label);
        has_slot = true;
    }

    /* ⚠️ 行缓冲放大到 64：l3/l4 由运行时值填充、长度不可静态推断，
     * 在 -Werror=format-truncation 下会判为「可能截断」而报错；加大到 64 即可消除。
     * 四行只显示值，不带 App/Ver/Build/Size 标签（2026-09-22 用户口径：删的是
     * 前缀词，数值行保留——单/多应用一视同仁）。
     * 🔴 2.0 起**恒为 4 行**：原先"Slot 行仍仅多应用显示"那条已作废 —— 槽号行整行不再上屏
     *    （理由见下方 `(void)slotbuf;` 那段），单/多应用的行数因此也**不再有差别**。 */
    char l1[64], l2[64], l3[64], l4[64];
    snprintf(l1, sizeof(l1), "%.20s", name);
    /* 🔴 2026-10-02 用户口径「把项目名都统一改为大写字母显示」。
     *    只压**上屏**的这一份；本函数末尾那条 ESP_LOGI 仍打原始 project_name ——
     *    日志里保持原样，才能拿屏上那个大写名反查回源码 / 平台上的工程名。
     * ⚠️ 不复用 main/ 的 ui_name_upper()：本文件属 components/sdgoods_launcher，
     *    依赖方向是 main → components（反向 include 会破环），就地等价实现。
     *    同理只认 ASCII `a`~`z`，UTF-8 多字节字节值都 > 'z' ⇒ 不会被误伤。 */
    for (char *p = l1; *p; p++) {
        if (*p >= 'a' && *p <= 'z') {
            *p = (char)(*p - 'a' + 'A');
        }
    }
    /* 第 2 行：版本 + 包大小合成一行（2026-10-22 用户口径「版本号和包大小放在一行，
     * 中间用 / 隔开」）。两侧留空格是刻意的：`v2.2.79/1.20MB` 在 16 号字上挤成一团，
     * "1.20" 的小数点会贴着斜杠，看起来像 `v2.2.79/1.20MB` 两串数字粘在一起。
     * ⚠️ 合并之后**行数仍是 4**（原来 l2=版本、l4=包大小；现在 l2=版本/大小、l4=MAC），
     *    所以 `box_h = (n-1)*ABOUT_PITCH + ABOUT_LH` 那套几何**不用动**。 */
    snprintf(l2, sizeof(l2), "v%s / %s", ver, szbuf);
    snprintf(l3, sizeof(l3), "%s %s", bdate, btime);
    /* 第 4 行：原来放包大小，现在放 MAC（用户 2026-10-22 口径）。 */
    snprintf(l4, sizeof(l4), "%s",    mcbuf);

    const char *lines[5];
    int n = 0;
    lines[n++] = l1;
    lines[n++] = l2;
    lines[n++] = l3;
    lines[n++] = l4;
    /* 🔴 2.0 §4.8 第 1 条「「槽」从用户界面彻底消失」：本页原先在多应用模式下**多画一行**
     *    `Slot N (ota_N)`（2026-09-22 口径「Slot 行仍仅多应用显示」）。
     *    这是**本轮清点时新发现**的漏网处（§4.8 的清单里没有它），而且它是真画在屏上的
     *    （`lines[]` 逐个 lv_label_create，见下方循环），不是只在日志里。
     *    ⇒ 屏上删掉；槽号仍在本函数末尾那条 `about page: …` 日志里（日志口径不变）。
     * ⚠️ 别顺手把 `slotbuf` / `has_slot` 也删了 —— 下面那条 ESP_LOGI 还要用。
     * ⚠️ 行数从 5 变 4 是**自动**收敛的：`box_h = (n-1)*ABOUT_PITCH + ABOUT_LH`，
     *    底部横条固定在 HINT_CY_CC ⇒ 不需要改任何几何常量（块只会更短、不会撞横条）。 */
    (void)slotbuf;

    /* 标题：**位置不变**（用户 2026-09-27「标题不变」）—— 仍与其它二级页同一高度。 */
    lv_obj_t *t = lv_label_create(s_about);
    lv_label_set_text(t, SDG_T("关于", "About"));
    lv_obj_set_style_text_font(t, &si_yuan_black_icon_16, 0);
    lv_obj_set_style_text_color(t, lv_color_white(), 0);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 40);

    /* 数据块：n 行放进透明容器后**整块居中**（左右 + 上下），见 ABOUT_LH 的说明。
     * ⚠️ 容器必须自己 clear(CLICKABLE)：普通 lv_obj 默认可点，会吃掉底部上滑捕获带
     *    那一片（sdgoods_tap_normalize 只穿透 lv_label / lv_canvas）。
     * ⚠️ 文字是纯装饰 ⇒ 即便落在捕获带（y 232..360）上也不抢手势：标签不可点，
     *    点按会穿透到下面的捕获层。 */
    const int box_h = (n - 1) * ABOUT_PITCH + ABOUT_LH;
    lv_obj_t *box = lv_obj_create(s_about);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, 320, box_h);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    /* 🔴 2026-10-10：由「纯居中」改成「居中再上移 ABOUT_BOX_LIFT」。
       理由不是好看，是**给 Reset 键让出可报区**：数据块 4 行 104 高，居中即 128..231；
       而面板下方 y≈269 之外不上报坐标（见本页几何宏头的两条硬约束）⇒ 可点控件只能落在
       `231..269` 这 38px 里，装不下 44 高的键。上移 18 后数据块到 110..214，
       Reset 键就能放在 220..266（下缘 266 ≤ 267）且与数据块留 6px 间距。
       ⚠️ 行数变化（4 行 ⇄ 未来更多行）时**上移量不变** ⇒ 整块仍随行数自动居中，
          只是重心整体上移 18px；别改成写死的 TOP_MID 绝对 y（那会把"行数自适应"丢掉）。 */
    lv_obj_align(box, LV_ALIGN_TOP_MID, 0, (360 - box_h) / 2 - ABOUT_BOX_LIFT);

    for (int i = 0; i < n; i++) {
        lv_obj_t *l = lv_label_create(box);
        lv_label_set_text(l, lines[i]);
        lv_obj_set_style_text_font(l, &si_yuan_black_icon_16, 0);
        lv_obj_set_style_text_color(l, lv_color_white(), 0);
        lv_obj_align(l, LV_ALIGN_TOP_MID, 0, i * ABOUT_PITCH);
    }

    ESP_LOGI(TAG, "about page: %s | v%s / %s | %s %s | mac=%s | %s",
             name, ver, szbuf, bdate, btime, mcbuf, has_slot ? slotbuf : SDG_T("（无槽）", "(no slot)"));

    /* ---- 页内「重置」键（2026-10-10 用户口径：「在控制中心的关于里，增加一个重置按钮」）
     * 🔴 几何见本页几何宏头（2026-10-23 版）：键心 260 / 高 44 ⇒ **238..282**。
     *    2026-10-23 用户口径「把 reset 按钮往下挪一点」⇒ 由 244（220..266）下移 16px。
     *    ⚠️ 当年的限制（"下缘必须 ≤267，269 以下是死区"）已被 2026-10-04 的触摸标定推翻
     *       （raw 能顶到 display_y=358）⇒ 别再拿 267 当理由把这枚键挪回去。
     *    真正要守住的是 `CC_GEO_*` 那三条：四角在 R=176 内 / 不撞底部横条 /
     *    **有效命中尺寸 ≥56**（44 高不够 ⇒ 见下面的 `ABT_RESET_HIT_PAD`）。
     *    ⚠️ 2026-10-23 更正：此前这里写"坐标绕圆心放大 ~15%"，标定 README 已否掉
     *       （映射是纯旋转+镜像、无缩放）；"要往上按"的真因是**键太小**。
     * ⚠️ 它是本页**唯一**的可点控件：上面那段注释里"整条捕获带都是空的"已不再成立，
     *    键本身的区域会吃掉点按（这是对的），其余区域仍然穿透。
     *
     * 🔴 **未接线的固件（没编 main/sdgoods_reset.c）根本不画这枚键**，而不是画出来
     *    点了没反应 —— 后者是最难查的一类症状（串口也只是一行 WARN，屏上毫无迹象）。
     *    与设备页「未配对时 Unpair 置灰」同一条思路：能力不存在就把入口收掉。 */
    if (sdgoods_reset_request) {
        lv_obj_t *rb = make_text_btn(s_about, 180, ABT_RESET_CY, ABT_RESET_W, ABT_RESET_H,
                                     SDG_T("重置", "Reset"), tap_about_reset, NULL,
                                     &s_about_ctx[ABOUT_CTX_RESET]);
        /* 44 < 56 ⇒ 四边各 +6 把有效命中补到 56×56（对外仍是 200×44，外观零变化）。
         * 本页只有这一颗可点控件，外扩不会抢别人的区域。 */
        lv_obj_set_ext_click_area(rb, ABT_RESET_HIT_PAD);
    } else {
        ESP_LOGW(TAG, "about: reset not wired into this build -> Reset button not drawn");
    }

    /* 底部小横条：数据块最下沿 214，Reset 键下缘 282 ⇒ 与横条（36×5 @ y=336，
     * 上沿 ≈331.5）都留足空隙。本页除上面那枚键外没有控件。 */
    make_bottom_hint(s_about, HINT_CY_CC);
    sdgoods_swipe_page_bind(s_about, about_back, sdgoods_cc_close_anim);   /* 上滑直接回主页 */
    sdgoods_tap_normalize(s_about);
}

/* ==========================================================================
 * 关于页「重置」：① 选档弹窗 → ② 二次确认 → ③ 全屏进度层 → 重启
 *
 * 用户口径（2026-10-10 原文）：
 *   「点击重置按钮弹窗，上面有2个按钮，一个是删除app和数据按钮，一个是还原按钮；
 *     点击删除app和数据按钮，再弹二次确认，说明只删除app和数据，保留wifi、配对、
 *     壁纸等信息，点确认后，显示删除中，并提醒用户耐心等待，等删除所有app和数据，
 *     并把连续块恢复到最大然后重启；
 *     点击还原按钮，弹二次确认说明，会删除所有设置，包括wifi，配对信息和壁纸信息，
 *     点确认后，显示还原中，并提醒用户耐心等待，还原后重启设备即可」
 *
 * 🔴 本页只负责"问清楚 + 显示进度"；擦除与清设置全在 main/sdgoods_reset.c，
 *    经**弱符号** `sdgoods_reset_request()` 接线（未接线的固件按钮报"不支持"）。
 * ======================================================================== */

static void about_reset_progress_show(int kind);
static void about_reset_start(int kind);
static void about_reset_choose_open(void);
static void about_reset_confirm_open(int kind);

/* 关掉 ①/②。**进度层 ③ 不在这里关** —— 它建在屏幕根上，要一直活到 esp_restart()。 */
static void about_dlg_close(void)
{
    if (s_about_dlg) {
        lv_obj_del(s_about_dlg);
        s_about_dlg = NULL;
    }
    if (s_about_dlg_scrim) {
        lv_obj_del(s_about_dlg_scrim);
        s_about_dlg_scrim = NULL;
    }
    s_about_stage = 0;
}

/* 遮罩与「取消」共用这一个回调。 */
static void tap_about_dlg_cancel(void *ud)
{
    (void)ud;
    ESP_LOGI(TAG, "about: reset dialog dismissed (no change)");
    about_dlg_close();
}

/* ① 的左键 = 选「删除 APP 和数据」→ 进 ② 的确认。 */
static void tap_about_choose_apps(void *ud)
{
    (void)ud;
    about_dlg_close();
    about_reset_confirm_open(ABOUT_RESET_APPS);
}

/* ① 的右键 = 选「还原」→ 进 ② 的确认。 */
static void tap_about_choose_factory(void *ud)
{
    (void)ud;
    about_dlg_close();
    about_reset_confirm_open(ABOUT_RESET_FACTORY);
}

/* ② 的右键 = 真的执行。 */
static void tap_about_confirm_go(void *ud)
{
    (void)ud;
    const int kind = s_about_kind;
    about_dlg_close();
    about_reset_progress_show(kind);
    about_reset_start(kind);
}

/* 页内「重置」键 → 开 ①。 */
static void tap_about_reset(void *ud)
{
    (void)ud;
    if (s_about_busy) {
        return;   /* 已经在跑 ⇒ 吞掉重复点击（与设备页 s_dev_busy 同一条纪律） */
    }
    about_reset_choose_open();
}

/* ①/② 共用的面板骨架：遮罩 + 面板 + 标题 + 副标题。
 * 🔴 抽出来而不是两处各写一遍：弹窗的"模态观感"（遮罩 50% 黑、面板圆角 16、
 *    标题 y=`ABT_TITLE_DY`、副标题 y=48）必须两处**完全一致**，各写一遍迟早漂。
 *    ⚠️ 「标题 y」只留**一处**真值：偏移量取宏（`ABT_TITLE_DY`），宏头有推导与自证。
 * ⚠️ `sub` 现在**允许为 NULL**（2026-10-12 晚的 ① 就是没有副标题的，理由见几何宏头）：
 *    此时不建那枚 label、也不占它的纵向位置 —— 按钮位置由调用方自己按
 *    ABT_BTN_CY1/2/3 指定，骨架不替它做"有没有副标题"的推演（两处算同一件事必然漂）。 */
static lv_obj_t *about_dlg_frame(const char *title, const char *sub)
{
    if (!s_about) {
        return NULL;
    }
    s_about_dlg_scrim = lv_obj_create(s_about);
    lv_obj_remove_style_all(s_about_dlg_scrim);
    lv_obj_set_size(s_about_dlg_scrim, 360, 360);
    lv_obj_set_pos(s_about_dlg_scrim, 0, 0);
    lv_obj_set_style_bg_color(s_about_dlg_scrim, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_about_dlg_scrim, LV_OPA_50, 0);
    lv_obj_clear_flag(s_about_dlg_scrim, LV_OBJ_FLAG_SCROLLABLE);
    sdgoods_tap_bind(s_about_dlg_scrim, &s_about_ctx[ABOUT_CTX_SCRIM],
                     tap_about_dlg_cancel, NULL);

    s_about_dlg = lv_obj_create(s_about);
    lv_obj_set_scrollbar_mode(s_about_dlg, LV_SCROLLBAR_MODE_OFF);
    /* 🔴 高 216（不是共用几何那套 150）：按键要**竖排**，① 有三枚 44 高的键叠起来需要这个
       高度（推导与两条自证见几何宏头）。面板因此从 85..275 变成 72..288 —— 面板**不可点**，
       底部那点余量进死区无妨；真正要守的是**按钮**的下缘 ≤ 267。
       ⚠️ 再往上/往下加高会**出圆**（四角 r > 180 ⇒ 圆屏上被切角），所以 216 是上限，
          不是随手取的数。 */
    lv_obj_set_size(s_about_dlg, ABT_DLG_W, ABT_DLG_H);
    lv_obj_align(s_about_dlg, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_about_dlg, lv_color_hex(DLG_COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_about_dlg, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_about_dlg, 16, 0);
    lv_obj_set_style_border_width(s_about_dlg, 0, 0);
    lv_obj_set_style_shadow_width(s_about_dlg, 0, 0);
    lv_obj_set_style_pad_all(s_about_dlg, 0, 0);
    /* 面板**故意不绑回调**：点面板空白什么也不做（既不是确认也不是取消）。 */

    lv_obj_t *t = lv_label_create(s_about_dlg);
    lv_label_set_text(t, title);
    lv_obj_set_style_text_font(t, &si_yuan_black_icon_16, 0);
    lv_obj_set_style_text_color(t, lv_color_white(), 0);
    /* 🔴 偏移取宏、别写数字：这个值不是"随手 22"，它与 ABT_BTN_CY1 是一对
     *    （两者的差就是"标题↔首键"的间距）。推导与两条自证见 ABT_TITLE_DY 的宏头。 */
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, ABT_TITLE_DY);

    if (sub) {
        /* 副标题用**显式 \n** 分行（同设备页那条理由）：自动换行的断点取决于实测墨迹宽，
         * 换个字就可能断成难看的样子；显式断行是确定的。两行占面板内 48..88。 */
        lv_obj_t *s = lv_label_create(s_about_dlg);
        lv_label_set_text(s, sub);
        lv_obj_set_style_text_font(s, &si_yuan_black_icon_14, 0);
        lv_obj_set_style_text_color(s, lv_color_hex(0x8E8E93), 0);
        lv_obj_set_style_text_align(s, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(s, LV_ALIGN_TOP_MID, 0, 48);
    }
    return s_about_dlg;
}

/* ① 选档：上「删除 APP 和数据」/ 中「还原」/ 下「取消（实心主题色）」。
 * ⚠️ 次序与设备页「取消 / 解绑」同惯例的**翻版**：这里把"破坏性动作在上、取消在下"，
 *    因为本页要同时摆两个破坏性动作 + 一个退出键 —— 退出键放最下（离拇指最近、
 *    也最不可能被当成"继续往下按"）。
 *
 * 🔴 2026-10-12 晚（用户口径）：「reset弹窗，要加取消按钮，restore按钮取消实心红色，
 *    取消按钮要用实心主题色」。
 *    · 新增第 3 枚「取消」= **实心主题绿**（`make_primary_btn`，配色见 DLG_COLOR_PRIMARY）；
 *    · 「还原」原本是**实心红**（DLG_COLOR_DISC）⇒ 退回普通灰底（DLG_COLOR_SAFE），
 *      与左键「删除 APP 和数据」同一档。
 *    为什么这样反而更安全：这一屏是**选择页**，点下去还有 ② 二次确认兜着 ——
 *    在"还没决定"的那一步用红色抢视觉重心，会让用户误以为"红色那个是推荐动作"；
 *    真正需要红色警示的是 ② 的最后一问。取消升成实心块则给了"想反悔"一个明确的落点。
 *
 * ⚠️ 本张**没有副标题**（用户已确认取舍）：三枚竖排 + 一行小字在圆屏可点区里塞不下，
 *    推导见几何宏头那一段。别顺手把「请选择要执行的操作」加回来 ——
 *    那会把末枚键（取消）推到 y 286，落进 y ≥ 269 的**坐标不上报死区**。 */
static void about_reset_choose_open(void)
{
    if (!s_about || s_about_dlg) {
        return;                 /* 页没了 / 已经开着：不重复弹 */
    }
    if (!sdgoods_reset_request) {
        /* 未接线（没编 main/sdgoods_reset.c 的固件）：不弹窗，直接告诉用户。 */
        ESP_LOGW(TAG, "about: reset not wired into this build -> not offered");
        return;
    }
    lv_obj_t *p = about_dlg_frame(SDG_T("重置", "Reset"), NULL);
    if (!p) {
        return;
    }
    s_about_stage = 1;

    /* 🔴 2026-10-10 用户口径：「点击 reset 进入弹窗，两个按钮要**竖着**排列」——
     *    本轮的第三枚沿用同一竖排（每枚 200 宽 ⇒ 文案单行不被裁）。
     * 纵向位置由 ABT_BTN_CY1/2/3 定（屏幕 136 / 196 / 256，缝 16px；末枚下缘 278、
     * 面板底 288 还剩 10px）。44 高 < 56 ⇒ 三枚都按 `ABT_BTN_HIT_PAD` 外扩命中区。 */
    lv_obj_t *l = make_text_btn(p, ABT_BTN_CX, ABT_BTN_CY1, ABT_BTN_W, ABT_BTN_H,
                                SDG_T("删除 APP 和数据", "Delete apps & data"),
                                tap_about_choose_apps, NULL, &s_about_ctx[ABOUT_CTX_LEFT]);
    lv_obj_set_style_bg_color(l, lv_color_hex(DLG_COLOR_SAFE), 0);
    lv_obj_set_ext_click_area(l, ABT_BTN_HIT_PAD);

    lv_obj_t *r = make_text_btn(p, ABT_BTN_CX, ABT_BTN_CY2, ABT_BTN_W, ABT_BTN_H,
                                SDG_T("还原", "Restore"),
                                tap_about_choose_factory, NULL, &s_about_ctx[ABOUT_CTX_RIGHT]);
    /* ⚠️ 这里**不再**是 DLG_COLOR_DISC（红）：用户口径「restore 按钮取消实心红色」。
     *    与左键同一档灰 ⇒ 屏上"唯一有底色的"只剩下面那枚取消键。 */
    lv_obj_set_style_bg_color(r, lv_color_hex(DLG_COLOR_SAFE), 0);
    lv_obj_set_style_bg_color(r, lv_color_hex(DLG_COLOR_SAFE), LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(r, ABT_BTN_HIT_PAD);

    lv_obj_t *c = make_primary_btn(p, ABT_BTN_CX, ABT_BTN_CY3, ABT_BTN_W, ABT_BTN_H,
                                   SDG_T("取消", "Cancel"),
                                   tap_about_dlg_cancel, NULL, &s_about_ctx[ABOUT_CTX_THIRD]);
    lv_obj_set_ext_click_area(c, ABT_BTN_HIT_PAD);

    ESP_LOGI(TAG, "about: reset dialog 1/2 open (Delete apps & data / Restore / Cancel) "
                  "cy1..3=%d,%d,%d title_dy=%d (gap to btn1 = %dpx)",
             ABT_BTN_CY1, ABT_BTN_CY2, ABT_BTN_CY3, ABT_TITLE_DY,
             (ABT_BTN_CY1 - ABT_BTN_H / 2) - (ABT_TITLE_DY + 20));
    (void)c;
}

/* ② 二次确认：把这一档**会动什么、不动什么**写在副标题上。
 * 🔴 两档的副标题必须各写各自的范围 —— 用户就是靠这一句决定按不按确认，
 *    写含糊了等于没确认（"还原"清掉了 Wi-Fi 而用户以为只是删应用，是最坏的一种）。 */
static void about_reset_confirm_open(int kind)
{
    if (!s_about || s_about_dlg) {
        return;
    }
    s_about_kind = kind;
    const char *title = (kind == ABOUT_RESET_FACTORY)
                      ? SDG_T("还原", "Restore")
                      : SDG_T("删除 APP 和数据", "Delete apps & data");
    /* 两行：第一行说"动什么"，第二行说"留什么 / 还动什么"。 */
    const char *sub = (kind == ABOUT_RESET_FACTORY)
                    ? SDG_T("会删除所有设置，包括\nWi-Fi、配对信息和壁纸", "This erases every setting, including\nWi-Fi, pairing and wallpaper")
                    : SDG_T("只删除应用和数据，\n保留 Wi-Fi、配对和壁纸", "Only apps and data are deleted.\nWi-Fi, pairing and wallpaper are kept");

    lv_obj_t *p = about_dlg_frame(title, sub);
    if (!p) {
        return;
    }
    s_about_stage = 2;

    /* 竖排同上（口径一致）：上「取消」/ 下「确认」。
       ⚠️ 危险动作在**下方** —— 误按的代价比误按"取消"大，但这是 iOS 弹窗的既定顺序，
          而且本流程点下去还有进度层 + 重启，用户看得到。位置约束见几何宏头。
       🔴 2026-10-12 晚（用户口径）：「（删除app和data弹窗 / restore弹窗）确认按钮取消实心红色，
          取消按钮改为实心主题色」。
          · 「取消」= **实心主题绿**（make_primary_btn）—— 本屏唯一的实心块，也就是
            "最醒目的一枚"给了安全动作；
          · 「确认」去红 ⇒ 退回普通灰底（DLG_COLOR_SAFE）。
          为什么把警示色从这个最后确认页上撤掉仍然安全：**红色不是唯一的信号**——
          这一页的副标题已经把"会动什么 / 留什么"逐字写清楚了（那才是用户据以决定的依据），
          而"确认"键的位置（固定在下方、上文已说明）与文案「确认 / Confirm」本身也没变。
          反过来，红色留在"选择页"会让用户把红色误读成推荐动作（见 ① 的注释）。
          ⚠️ 别顺手把两个键都做成实心：那是"两个主操作并列"，层级又立不住了
             （与 ui_app_menu.c 里 Open 那一轮同一个教训）。 */
    lv_obj_t *c = make_primary_btn(p, ABT_BTN_CX, ABT_BTN_CY2, ABT_BTN_W, ABT_BTN_H,
                                   SDG_T("取消", "Cancel"), tap_about_dlg_cancel, NULL,
                                   &s_about_ctx[ABOUT_CTX_LEFT]);
    lv_obj_set_ext_click_area(c, ABT_BTN_HIT_PAD);

    lv_obj_t *g = make_text_btn(p, ABT_BTN_CX, ABT_BTN_CY3, ABT_BTN_W, ABT_BTN_H,
                                SDG_T("确认", "Confirm"), tap_about_confirm_go, NULL,
                                &s_about_ctx[ABOUT_CTX_RIGHT]);
    lv_obj_set_style_bg_color(g, lv_color_hex(DLG_COLOR_SAFE), 0);
    lv_obj_set_style_bg_color(g, lv_color_hex(DLG_COLOR_SAFE), LV_STATE_PRESSED);
    lv_obj_set_ext_click_area(g, ABT_BTN_HIT_PAD);

    ESP_LOGI(TAG, "about: reset dialog 2/2 open kind=%d (%s) -- Cancel(primary) / Confirm "
                  "cy2..3=%d,%d title_dy=%d",
             kind, (kind == ABOUT_RESET_FACTORY) ? "FACTORY" : "APPS",
             ABT_BTN_CY2, ABT_BTN_CY3, ABT_TITLE_DY);
    (void)c;
}

/* ---- ③ 进度层 + 真的开始干 ---------------------------------------------- */

/* 完成后把文案换成"...完成，正在重启"，并定时重启。
 * 🔴 必须**先让这一帧上屏**再重启：直接 esp_restart() 的话用户看到的最后一帧还是
 *    「删除中…请耐心等待」，像是"卡在删除中重启了"，说不清到底是成了还是没成。 */
#define ABOUT_RESET_REBOOT_MS  1500

static void about_reset_reboot_cb(lv_timer_t *t)
{
    (void)t;
    lv_timer_set_repeat_count(t, 0);   /* 一次性（见 save_timer_cb 那条：必须设 0 不是 1） */
    ESP_LOGW(TAG, "about: reset done -> restarting");
    esp_restart();
}

/* 从 cmd 任务（非 LVGL 线程）经 sdgoods_lvgl_post 转过来的完成回调。 */
static void about_reset_done_async(void *arg)
{
    const bool ok = ((int)(intptr_t)arg) != 0;
    bool recreated = false;

    if (!s_about_prog_lbl || !lv_obj_is_valid(s_about_prog_lbl)) {
        /* 🔴 进度层没了 —— **补建一层**，绝不裸重启（2026-10-10 改）。
         *
         * 旧实现在这里是 `esp_restart(); return;`，注释写的是"用户硬复位之类"。
         * 那个标签**标错了**：真机上走到这条路的不是硬复位，而是**主页重建换屏**
         * （wipe 内部的 `slot INSTALLED` 通知 ⇒ `ui_launcher_create()` ⇒ 旧屏被
         * `lv_obj_del()` 回收 ⇒ 建在旧屏上的进度层跟着没了）。
         * 后果就是用户报障的那一句：「删除完回到 launcher 主页后才重启」——
         * 屏上先出现**全新的空主页**（0.10 s 后）才重启，页面切来切去。
         *
         * 现在两道防线：
         *   ① 主页侧 `ui_launcher_create()` 在重置期间**根本不换屏**（主修，见那边注释）；
         *   ② 就是这里 —— 万一还有别的路径换了屏，也**补建黑底进度层**盖住当前屏，
         *      让"重启前最后一帧"仍然是"已完成，正在重启…"，而不是主页。
         * ⚠️ 补建走 `about_reset_progress_show()`（它内部取 `lv_scr_act()`，
         *    所以必然落在**当前那颗屏**上，正好就是要盖住的那颗）。
         * ⚠️ `s_about_prog` 必须一并置空：旧对象已经随屏销毁，留着是野指针。 */
        ESP_LOGW(TAG, "about: progress layer MISSING at completion -> rebuilding it (screen "
                      "was swapped under us); a bare restart would show the home page");
        s_about_prog     = NULL;
        s_about_prog_lbl = NULL;
        about_reset_progress_show(s_about_kind);
        recreated = true;
        if (!s_about_prog_lbl || !lv_obj_is_valid(s_about_prog_lbl)) {
            /* 连补建都失败（内存不够等）⇒ 只剩裸重启这条路，但要**出声**：
             * 这一行出现时才允许接受"重启后先看到主页"。 */
            ESP_LOGE(TAG, "about: cannot rebuild the progress layer (%s) -> bare restart",
                     s_about_prog ? "label create failed" : "layer create failed");
            esp_restart();
            return;
        }
    }
    /* 🔴 判据必须**正向**打出走的是哪一支：「层还在」= 主修生效；
     *    「层被重建」= 兜底生效（说明还有换屏路径没堵住，要看同一次日志里
     *    有没有 `home rebuild SUPPRESSED`）。只有这一行能区分这两种情形 ——
     *    上一次就是因为它不存在，把"进度层被换屏删掉"误判成了"用户硬复位"。 */
    ESP_LOGW(TAG, "about: reset finished ok=%d layer=%s", (int)ok,
             recreated ? "recreated(fallback)" : "alive");
    lv_label_set_text(s_about_prog_lbl,
                      ok ? SDG_T("已完成\n正在重启…", "Done\nRestarting...")
                         : SDG_T("没能全部清除\n正在重启…", "Not fully cleared\nRestarting..."));
    lv_obj_center(s_about_prog_lbl);
    lv_obj_update_layout(s_about_prog);
    if (!lv_timer_create(about_reset_reboot_cb, ABOUT_RESET_REBOOT_MS, NULL)) {
        ESP_LOGE(TAG, "about: cannot arm the reboot timer -> restart at once");
        esp_restart();
    }
}

/* ⚠️ 这个函数是 `sdgoods_reset_request()` 的 cb ⇒ **跑在 cmd 任务上**，
 *    一个 LVGL 对象都不能碰，只能 post。 */
static void about_reset_done_cb(bool ok)
{
    sdgoods_lvgl_post(about_reset_done_async, (void *)(intptr_t)(ok ? 1 : 0));
}

static void about_reset_start(int kind)
{
    s_about_busy = true;
    ESP_LOGW(TAG, "about: reset start kind=%d (%s)", kind,
             (kind == ABOUT_RESET_FACTORY) ? "FACTORY" : "APPS");
    const esp_err_t r = sdgoods_reset_request(kind, about_reset_done_cb);
    if (r != ESP_OK) {
        /* 入队失败（队列满）。**不重启** —— 什么都没做，重启只会让用户白等一场；
         * 把进度层换成一句差错提示，让用户自己退回去再试。 */
        s_about_busy = false;
        ESP_LOGE(TAG, "about: reset request failed: %s (queue full?)", esp_err_to_name(r));
        if (s_about_prog_lbl && lv_obj_is_valid(s_about_prog_lbl)) {
            lv_label_set_text(s_about_prog_lbl,
                              SDG_T("没能开始\n请退出后重试", "Could not start\nPlease go back and retry"));
            lv_obj_center(s_about_prog_lbl);
            lv_obj_update_layout(s_about_prog);
        }
    }
}

/* ③ 全屏进度层。**建在屏幕根上**而不是 s_about 里 —— 理由见 s_about_dlg 声明处：
 *   s_about 上绑着"上滑关控制中心"，进度层若是它的子对象，那次上滑会把控制中心
 *   整层关掉，用户看到"删除中"凭空消失而擦除还在跑。 */
static void about_reset_progress_show(int kind)
{
    lv_obj_t *scr = lv_scr_act();
    if (!scr) {
        return;
    }
    s_about_prog = lv_obj_create(scr);
    lv_obj_remove_style_all(s_about_prog);
    lv_obj_set_size(s_about_prog, 360, 360);
    lv_obj_set_pos(s_about_prog, 0, 0);
    lv_obj_set_style_bg_color(s_about_prog, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_about_prog, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_about_prog, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(s_about_prog);
    /* 🔴 **可点但不绑回调** ⇒ 吃掉落在它上面的所有点按与手势起手点：
     *   用户在这段时间里**什么都做不了**（这正是"耐心等待"的意思），
     *   也不会误触到下面的控制中心。 */

    s_about_prog_lbl = lv_label_create(s_about_prog);
    lv_label_set_text(s_about_prog_lbl,
                      (kind == ABOUT_RESET_FACTORY)
                        ? SDG_T("还原中…\n请耐心等待", "Restoring...\nPlease wait")
                        : SDG_T("删除中…\n请耐心等待", "Deleting...\nPlease wait"));
    lv_obj_set_style_text_font(s_about_prog_lbl, &si_yuan_black_icon_16, 0);
    lv_obj_set_style_text_color(s_about_prog_lbl, lv_color_white(), 0);
    lv_obj_set_style_text_align(s_about_prog_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(s_about_prog_lbl);

    /* 🔴 第二行"请耐心等待"是**必须**的（用户口径原话）：擦除要擦掉整个槽区
     *    （3~12 MB 的 flash 擦写 + 改分区表），十几秒是常态。不写这句，用户会以为
     *    机器卡死了而去硬复位 —— 那才是真危险（改表途中掉电）。 */
    ESP_LOGW(TAG, "about: progress layer shown kind=%d", kind);
}

/* ---- 无人手验收入口（串口合成点按）----------------------------------------
 * 与 `sdgoods_cc_debug_devtap()` 同一范式（那边的注释有完整理由，这里只说差异）：
 *   0 → **打开关于页**（控制中心 → About）
 *   1 → 点页内「重置」键（开 ①）
 *   2 → 点弹窗第 1 枚键（①「删除 APP 和数据」 / ②「取消」）
 *   3 → 点弹窗第 2 枚键（①「还原」           / ②「确认」）
 *   4 → 点弹窗第 3 枚键（①「取消」；② 只有两枚 ⇒ 打一条 WARN 后忽略）
 *
 * 🔴 0..4 的映射**随 stage 变**（2026-10-12 晚 ① 从两枚变三枚）：① 的按钮在面板内
 *    cy 64/118/172，② 的在 118/172 —— 也就是 ② 的"第 1 枚"其实落在 cy 118。
 *    写死一个偏移量必然在某个 stage 上打空，所以分叉逻辑只写在 `which >= 2` 那一支里，
 *    这里只记语义。串口键 `{rt0!`..`{rt4!`（见 launcher_main.c）与之一一对应。
 *
 * 🔴 为什么必须有它：这条链**没有真手就走不完**（控制中心要顶滑唤出、再点图标、
 *    再点两级弹窗），而"删除 app 和数据"这一步会**当场重启** —— 重启后串口就没了，
 *    没有任何"事后补验"的机会。没有这个入口，这条链只能靠肉眼点一遍，
 *    回归时等于没验。
 * ⚠️ 全部走**合成触摸**：「点得到吗」本身就是要验的东西（命中窗口 + 坐标算对没）。
 * ⚠️ 坐标一律从**实时对象**推（写死屏幕常量会静默打空，且打空没有任何回执）。 */
static void debug_open_about_async(void *p)
{
    (void)p;
    sdgoods_cc_close();
    sdgoods_cc_open();
    open_about();
}

void sdgoods_cc_debug_resettap(int which)
{
    if (which == 0) {
        ESP_LOGI(TAG, "about: debug open (cc -> About)");
        sdgoods_lvgl_post(debug_open_about_async, NULL);
        return;
    }
    if (which == 1) {
        if (!s_about) {
            ESP_LOGW(TAG, "about: resettap(1) but the About page is not open");
            return;
        }
        /* 与 open_about() 里那枚键 `make_text_btn(s_about, 180, ABT_RESET_CY, …)`
         * 同源 ⇒ 圆心 (180, ABT_RESET_CY)。⚠️ 别再写死数字：2026-10-10 那轮几何重排
         * （可报区约束）把 280 改成 244，写死的话这里会**静默打空**。 */
        ESP_LOGI(TAG, "about: debug tap Reset at (180,%d)", ABT_RESET_CY);
        sdgoods_tap_synth(180, ABT_RESET_CY, 0, 0, 4);
        return;
    }
    if (which >= 2 && which <= 4) {
        if (!s_about_dlg) {
            ESP_LOGW(TAG, "about: resettap(%d) but no dialog is open (stage=%d)",
                     which, s_about_stage);
            return;
        }
        lv_area_t a;
        lv_obj_get_coords(s_about_dlg, &a);
        /* 键心是**面板内**坐标（ABT_BTN_CY1/2/3）⇒ 必须加上面板自己的 y 才落到屏上。
         * 🔴 索引 → 键位的映射**与 stage 有关**（2026-10-12 晚 ① 变成三枚之后）：
         *      stage 1（选档）: 2 → CY1「删除 APP 和数据」 / 3 → CY2「还原」 / 4 → CY3「取消」
         *      stage 2（确认）: 2 → CY2「取消」            / 3 → CY3「确认」 / 4 → 不存在
         *    屏幕坐标：① = 136 / 190 / 244，② = 190 / 244（见几何宏头那两条自证）。
         * ⚠️ 老的写法是"which==3 ⇒ 下键、否则上键"，那在 stage 1 上会打到**中间那枚**
         *    （还原）—— 一个偏移量在两种 stage 下必有一边是错的，所以必须按 stage 分叉。
         * ⚠️ 一律走合成触摸（不是直接调回调）：「按得上吗」本身就是要验的东西。 */
        int cy;
        const char *what;
        if (s_about_stage == 2) {
            if (which == 4) {
                ESP_LOGW(TAG, "about: resettap(4) but stage 2 has only 2 buttons -> ignored");
                return;
            }
            cy   = (which == 2) ? ABT_BTN_CY2 : ABT_BTN_CY3;
            what = (which == 2) ? "Cancel" : "Confirm";
        } else {
            cy   = (which == 2) ? ABT_BTN_CY1 : ((which == 3) ? ABT_BTN_CY2 : ABT_BTN_CY3);
            what = (which == 2) ? "Delete apps & data"
                 : ((which == 3) ? "Restore" : "Cancel");
        }
        const int x = a.x1 + ABT_BTN_CX;
        const int y = a.y1 + cy;
        ESP_LOGI(TAG, "about: debug tap dialog stage=%d #%d (%s) at (%d,%d)",
                 s_about_stage, which, what, x, y);
        sdgoods_tap_synth(x, y, 0, 0, 4);
    }
}

static void open_about_async(void *p) { (void)p; open_about(); }

static void on_about_click(lv_event_t *e) { (void)e; lv_async_call(open_about_async, NULL); }

static void tap_about(void *ud) { (void)ud; ESP_LOGI(TAG, "tap: About"); on_about_click(NULL); }

/* ---- 一级页底部电池（2026-11-27 移植启动器主页那枚）-------------------------
 * 宏与句柄在 s_cc_bat_timer 的声明处（含几何推导与「先比后写」等红线）。
 * 2026-11-27 第二轮（用户：「模式名都不用显示了，只显示电量」）之后这里**只摆电池**。 */

/* 电池（含正极凸点，24+1+3 = 28 宽）整组居中到屏心 180。
 * 启动器那版是 [Wi-Fi][云朵][电池] 三项联动居中，本页只有电池一项 ⇒ 居中点直接算。 */
static void cc_bat_layout(void)
{
    if (!s_cc_bat_body || !lv_obj_is_valid(s_cc_bat_body)) {
        return;
    }
    const int w_bat = CC_BAT_W + CC_BAT_CAP_GAP + CC_BAT_CAP_W;   /* = 28 */
    const int x0    = 180 - w_bat / 2;                            /* = 166 */

    lv_obj_set_pos(s_cc_bat_body, x0, CC_BAT_Y);
    if (s_cc_bat_cap && lv_obj_is_valid(s_cc_bat_cap)) {
        lv_obj_set_pos(s_cc_bat_cap, x0 + CC_BAT_W + CC_BAT_CAP_GAP,
                       CC_BAT_Y + (CC_BAT_H - CC_BAT_CAP_H) / 2);
    }
    /* 🔴 set_pos 之后**立刻 get 拿到的是旧值**（本工程踩过多次）⇒ 先 update_layout 再读。 */
    lv_obj_update_layout(s_cc);
    /* 验收锚点：电池框 + 凸点必须正好落在 166..194（中心 180）。 */
    ESP_LOGI(TAG, "cc bat layout: body=(%d,%d %dx%d) cap_x=%d",
             (int)lv_obj_get_x(s_cc_bat_body), (int)lv_obj_get_y(s_cc_bat_body),
             (int)lv_obj_get_width(s_cc_bat_body), (int)lv_obj_get_height(s_cc_bat_body),
             (int)lv_obj_get_x(s_cc_bat_cap));
}

/* 读电量并上色。1 秒一拍（cc_bat_timer_cb）。
 * 口径：亮几格 = ceil(pct/25)（1% 也亮一格）；读数失败(pct<0) ⇒ 零格（空电池，
 * 与 0% 同形，比写 "--" 诚实）；空格全透明（画暗格会让 100% 与 20% 糊成同一片）。 */
static void cc_bat_refresh(void)
{
    if (!s_cc_bat_body || !lv_obj_is_valid(s_cc_bat_body)) {
        return;
    }

    const int  pct  = sdgoods_cc_bat_read(NULL);
    const bool plug = usb_serial_jtag_is_connected();

    int seg_on = 0;
    if (pct > 0) {
        seg_on = (pct * CC_BAT_SEG_N + 99) / 100;
        if (seg_on > CC_BAT_SEG_N) {
            seg_on = CC_BAT_SEG_N;
        }
        if (seg_on < 1) {
            seg_on = 1;
        }
    }
    const bool low = (!plug && pct >= 0 && pct <= CC_BAT_LOW_PCT);
    /* 颜色档：0 = 白（正常）/ 1 = 红（≤20%）/ 2 = 主题绿（插 USB） */
    const int col   = plug ? 2 : (low ? 1 : 0);
    const int paint = seg_on | (col << 4);

    /* 🔴 先比后写：set_style_* 对相同值**不是 no-op**，照样标脏重绘 ⇒
     *    不比较就等于每秒白刷一次电池。 */
    if (paint != s_cc_bat_paint) {
        s_cc_bat_paint = paint;
        const lv_color_t seg_col = plug ? lv_color_hex(CC_COLOR_THEME)
                                        : (low ? lv_color_hex(CC_BAT_LOW_COLOR) : lv_color_white());
        for (int i = 0; i < CC_BAT_SEG_N; i++) {
            if (!s_cc_bat_seg[i]) {
                continue;
            }
            lv_obj_set_style_bg_color(s_cc_bat_seg[i], seg_col, 0);
            lv_obj_set_style_bg_opa(s_cc_bat_seg[i],
                                    (i < seg_on) ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        }
        lv_obj_set_style_border_color(s_cc_bat_body,
                                      lv_color_hex(plug ? CC_COLOR_THEME : CC_BAT_OFF_COLOR), 0);
        if (s_cc_bat_cap && lv_obj_is_valid(s_cc_bat_cap)) {
            lv_obj_set_style_bg_color(s_cc_bat_cap,
                                      lv_color_hex(plug ? CC_COLOR_THEME : CC_BAT_OFF_COLOR), 0);
        }
    }

    /* 真机验收锚点：只在**亮格数**变化时打（ADC ±1% 抖动按 pct 打会刷出三行而屏上没动）。 */
    if (seg_on != s_cc_bat_seg_last) {
        s_cc_bat_seg_last = seg_on;
        ESP_LOGI(TAG, "cc bat: %d%% -> %d/%d blocks%s", pct, seg_on, CC_BAT_SEG_N,
                 plug ? " (usb)" : "");
    }
}

/* 建电池。位置交给 cc_bat_layout()（它依赖文案宽度，必须等 label 有内容后再排）。 */
static void cc_bat_create(lv_obj_t *parent)
{
    if (!parent) {
        return;
    }
    s_cc_bat_paint    = -1;   /* -1 ⇒ 第一拍必定落笔（否则建屏后屏上是空框） */
    s_cc_bat_seg_last = -1;

    s_cc_bat_body = lv_obj_create(parent);
    lv_obj_remove_style_all(s_cc_bat_body);
    lv_obj_set_size(s_cc_bat_body, CC_BAT_W, CC_BAT_H);
    lv_obj_clear_flag(s_cc_bat_body, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(s_cc_bat_body, CC_BAT_RADIUS, 0);
    lv_obj_set_style_bg_opa(s_cc_bat_body, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_cc_bat_body, CC_BAT_BORDER, 0);
    lv_obj_set_style_border_color(s_cc_bat_body, lv_color_hex(CC_BAT_OFF_COLOR), 0);
    lv_obj_set_style_pad_all(s_cc_bat_body, 0, 0);

    /* 正极凸点：父对象是**页**（见声明处的 🔴：做成外框子对象会被裁掉）。 */
    s_cc_bat_cap = lv_obj_create(parent);
    lv_obj_remove_style_all(s_cc_bat_cap);
    lv_obj_set_size(s_cc_bat_cap, CC_BAT_CAP_W, CC_BAT_CAP_H);
    lv_obj_clear_flag(s_cc_bat_cap, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(s_cc_bat_cap, 2, 0);
    lv_obj_set_style_bg_color(s_cc_bat_cap, lv_color_hex(CC_BAT_OFF_COLOR), 0);
    lv_obj_set_style_bg_opa(s_cc_bat_cap, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_cc_bat_cap, 0, 0);

    for (int i = 0; i < CC_BAT_SEG_N; i++) {
        s_cc_bat_seg[i] = lv_obj_create(s_cc_bat_body);
        lv_obj_remove_style_all(s_cc_bat_seg[i]);
        lv_obj_set_size(s_cc_bat_seg[i], CC_BAT_SEG_W, CC_BAT_SEG_H);
        lv_obj_set_pos(s_cc_bat_seg[i],
                       CC_BAT_SEG_X0 + i * (CC_BAT_SEG_W + CC_BAT_SEG_GAP), CC_BAT_SEG_INSET_Y);
        lv_obj_clear_flag(s_cc_bat_seg[i], LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        /* 初始透明：紧接着的 cc_bat_refresh() 会落真值；先画成 COVER 会闪一下"满电"。 */
        lv_obj_set_style_bg_opa(s_cc_bat_seg[i], LV_OPA_TRANSP, 0);
    }

    cc_bat_refresh();
    cc_bat_layout();
}

/* 顶部时钟：联网且时间同步才显示；12 小时制、只到分钟。 */
static void cc_clock_refresh(void)
{
    if (!s_cc_clock || !lv_obj_is_valid(s_cc_clock)) {
        return;
    }
    char buf[16] = "";
    const time_t now = time(NULL);
    /* 与 sdgoods_devlink / farm_night 同一门槛：1970/SRTC 未同步一律不显示。 */
    if (sdgoods_wifi_is_connected() && now > (time_t)1700000000) {
        struct tm tmv;
        localtime_r(&now, &tmv);          /* 依赖 TZ=CST-8（devlink init 里设的） */
        int h = tmv.tm_hour % 12;
        if (h == 0) {
            h = 12;                        /* 0 点显示 12 AM，不是 0 AM */
        }
        snprintf(buf, sizeof(buf), "%d:%02d %s", h, tmv.tm_min,
                 tmv.tm_hour < 12 ? "AM" : "PM");
    }
    if (strcmp(buf, s_cc_clock_last) == 0) {
        return;                            /* 文案没变：别每秒重排一次 */
    }
    snprintf(s_cc_clock_last, sizeof(s_cc_clock_last), "%s", buf);
    lv_label_set_text(s_cc_clock, buf);
    /* 🔴 set_text 之后必须重排：label 是自适宽，尺寸变了 align 不会自动跟着算。 */
    lv_obj_align(s_cc_clock, LV_ALIGN_TOP_MID, 0, CC_CLOCK_Y);
}

/* 1 秒一拍：读电量 → 只在画法（格数/颜色档）变化时落笔；顺手刷时钟。
 * 建页时也会直接调一次 cc_bat_refresh()，不等第一拍。 */
static void cc_bat_timer_cb(lv_timer_t *t)
{
    (void)t;
    cc_bat_refresh();
    cc_clock_refresh();
}

void sdgoods_cc_open(void)
{
    /* 🔴 重置在飞 ⇒ **不打开**（2026-10-10）。
     *
     * 进度层（`s_about_prog`）是建在屏幕根上 + `move_foreground()` 的，靠"全屏可点、
     * 不绑回调"吃掉落在它上面的手势 —— 但**只吃掉落在它上面的**：本工程真机的幻触
     * 是记录在案的（见 sdgoods_cc_close() 开头那条"一次幽灵上滑就把整层 CC 收掉"），
     * 一次幽灵**下滑**就足以在这一刻把控制中心重新建到进度层**之上**
     * ⇒ 用户正在等"删除中"，屏上却冒出控制中心 —— 与报障的"页面切来切去"同一类。
     *
     * ⚠️ 这是"什么都不做"型的分支 ⇒ 必须出声，否则它与"手势压根没触发"同形。 */
    if (reset_in_flight()) {
        ESP_LOGW(TAG, "cc: open REFUSED -- reset in flight (the progress layer owns the screen)");
        return;
    }
    if (s_cc && s_cc_closing) {
        /* "拖上去"还没跑完（用户在这 260ms 里又滑下来了）：先**同步**落干净再重建 ——
         * 否则下面那句 `if (s_cc) return` 会把这次"重新打开"整个吃掉，
         * 用户看到的就是"滑下来没反应"。重建后照常从屏外拖下来，观感是连贯的。 */
        s_cc_closing = false;
        sdgoods_cc_close();
    }
    if (s_cc) {
        return;   /* 已打开，避免重复创建 */
    }

    s_btn_ctx_n    = 0;    /* 重建一级页：守卫上下文池重新分配 */
    s_btn_ctx_base = 0;    /* 页基线归零；一级页槽数在下面按实际分支记入 s_btn_l1_n */
    lv_obj_t *scr = lv_scr_act();
    s_cc = lv_obj_create(scr);
    lv_obj_set_size(s_cc, 360, 360);
    lv_obj_set_pos(s_cc, 0, 0);
    lv_obj_set_style_bg_color(s_cc, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_cc, LV_OPA_COVER, 0);   /* 不透明：菜单页不漏出主屏 */
    lv_obj_set_style_border_width(s_cc, 0, 0);
    lv_obj_set_style_pad_all(s_cc, 0, 0);
    lv_obj_clear_flag(s_cc, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(s_cc);

    lv_obj_t *t = lv_label_create(s_cc);
    lv_label_set_text(t, SDG_T("控制中心", "Control Center"));
    lv_obj_set_style_text_font(t, &si_yuan_black_icon_16, 0);
    lv_obj_set_style_text_color(t, lv_color_white(), 0);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 40);   /* 与首页标题同高 */

    s_cc_icon_n = 0;   /* 重置图标缓冲槽位，每个按钮各占一个 */
    s_cc_icon_base = 0;   /* 页基线：一级页固定从槽 0 起、设置页从槽 3 起（见 s_cc_icon_base 注释） */

    /* 应用上下文：小鸟游戏下只留「音量 / 亮度 / 返回主页」三个键，专注游戏、减少误触。
     * 🔴 旧注释写的是「隐藏 Data / Battery / About，第 5 键改成『返回主页』」—— 那是
     *    **一级页本身还有 5 个键**时的说法，早已作废（现在 Data 在设置二级页、About 也在
     *    二级页体系里，Battery 键则已于 2026-10-02 按用户口径删除）。 */
    const bool bird = (s_app_ctx == SDGOODS_CC_CTX_BIRD);

    /* 鸟上下文实际启用的按钮数：Home 恒在，声音/亮度按勾选加入。
     * 位置公式 180-(N-1)*48+i*96：N=3→84/180/276，N=2→132/228，N=1→180，
     * 任意勾选组合下整行都绕屏心居中（关掉功能后 Home 不再偏右）。 */
#define CC_BIRD_N  (1 + SDGOODS_CC_AUDIO + SDGOODS_CC_BRIGHTNESS)
#define CC_BIRD_X(i) (180 - (CC_BIRD_N - 1) * 48 + (i) * 96)
    if (bird) {
        /* 小鸟上下文：一行居中（cy=169），专注游戏、减少误触。
         * ⚠️ 这一档**没有**关机键（最后键是「返回主页」）⇒ 句柄必须清掉：
         *    `{cctap!` 只看这个句柄，留着上一轮的旧指针就是对着已释放对象取坐标。 */
        s_btn_l1_pwr = NULL;
        int bi = 0;
#if SDGOODS_CC_AUDIO
        make_round_btn(s_cc, CC_BIRD_X(bi++), 169, 68, CC_ICON_VOL,  SDG_T("声音", "Volume"),  tap_vol,  NULL);
#endif
#if SDGOODS_CC_BRIGHTNESS
        make_round_btn(s_cc, CC_BIRD_X(bi++), 169, 68, CC_ICON_BRI,  SDG_T("亮度", "Brightness"), tap_bri, NULL);
#endif
        make_round_btn(s_cc, CC_BIRD_X(bi++), 169, 68, CC_ICON_HOME, SDG_T("主页", "Home"),    tap_home, NULL);
    } else {
        /* 2026-09-26 用户口径：一级控制中心只保留「设置 / 关于 / Power」三个键，
         * 声音、亮度、数据、电池四项全部收进「设置」的二级页（见 open_set）。
         * 2026-09-27 口径：三个键**整块（按钮 + caption）垂直居中**。
         * 整块高 = 68（按钮）+ 6（间距）+ ~17（caption）= 91px ⇒ 上下留白各 (360-91)/2 = 134.5，
         * 按钮圆心 cy = 134.5 + 34 = 168.5 ≈ **169**（与小鸟上下文那排同一几何，见上分支）。
         * x 仍是 84 / 180 / 276（相邻圆心距 96、直径 68 ⇒ 间隙 28，整块宽 260，左右留白对称）。
         * 🔴 历史坑（2026-09-28 踩过）：本段曾写「沿用原来下排那一行，cy = 218」——那是**改之前**
         *    的几何，早被上面的 169 取代；结果有人 grep 到这个 218 就误判「两个开源工程的 CC
         *    分叉了」（实际三工程都是 169）。⇒ **注释里不许留旧几何数值**：改几何时旧值必须删掉，
         *    只留当前值 + 理由；判几何/常量一律看实参，别看注释。
         * 圆内校验（贴 360² 圆屏，别靠肉眼）：按钮最远点 |OC|+r —— (84,169) 96.6+34 = 130.6 ✓、
         * (180,169) 11+34 = 45 ✓、(276,169) 130.6 ✓，均 < 180。
         * caption "Settings" 左下角约 (56,226)、距圆心 sqrt(124²+46²) = 132.3 ✓ < 180。
         * 上下不打架：按钮顶 135（标题 "Control Center" 在 y≈40 以下 ✓）；
         * caption 底 ≈226（底部 "SINGLE/MULTI" 小字在 y≈316 ✓）。
         * ⚠️ 「关机 / Exit」固定排在最右：误触代价最大。
         * ⚠️ 第 3 个按钮不能用「设备模式 == MULTI」来选语义：启动器自己也是 MULTI，
         *    但它要的是关机。判据必须是「本固件是不是被启动器管理的 app」：
         *    从 ota_N 启动 ⇒ 被管理 ⇒ 提供 Exit（重启才回得去启动器）；
         *    从 factory 启动（启动器宿主 / 单应用主机固件）⇒ 提供 Power（关机）。 */
        make_round_btn(s_cc, 84,  169, 68, CC_ICON_SET,  SDG_T("设置", "Settings"), tap_set, NULL);
        make_round_btn(s_cc, 180, 169, 68, CC_ICON_INFO, SDG_T("关于", "About"), tap_about, NULL);
        const bool managed_app = sdgoods_device_is_managed_app();
        s_btn_l1_pwr = make_round_btn(s_cc, 276, 169, 68, CC_ICON_PWR,
                                      managed_app ? SDG_T("退出", "Exit") : SDG_T("关机", "Power"),
                                      managed_app ? tap_exit : tap_pwr, NULL);
        /* 非 Power 态（被启动器管理的 app ⇒ 这枚键是 Exit）⇒ 没有"关机键"可点：
         * 句柄清掉，`{cctap!` 那个调试钩子据此拒绝（别去点 Exit，那会重启设备）。 */
        if (managed_app) {
            s_btn_l1_pwr = NULL;
        }
    }
    /* 一级页实际占用的守卫槽数 —— 设置页的页基线就是 base + 它。
     * 标准分支恒 3 键；鸟分支随勾选变（CC_BIRD_N）。**改动一级页按钮数必须同步这里**，
     * 否则设置页会从错误的基线取槽（轻则踩槽、重则点错按钮）。 */
    s_btn_l1_n = bird ? CC_BIRD_N : 3;

    /* 底部小横条：提示「从底部往上滑返回主页」 */
    make_bottom_hint(s_cc, HINT_CY_CC);

    /* 底部只放电池（2026-11-27 用户口径：「单应用和多应用模式的标识都不用显示了，
     * 只显示电量」）。原来这行的 SSID / SINGLE / MULTI 两态文案已**整段删除**。
     * 位置：底部提示横条在 y=334，电池贴它上方（CC_BAT_ROW_TOP=306，仍在 360 圆内）。
     * 🔴 电池的框/凸点/格子都必须显式清 CLICKABLE —— 普通 lv_obj 默认可点，
     *    不清会把「从底部上滑关闭 CC」的手势吃掉（cc_bat_create 里每处都清了）。 */
    cc_bat_create(s_cc);

    /* 顶部时钟：标题在 y=40，图标顶在 135 ⇒ 中间这块正好放一行时间（不挤图标）。
     * 颜色（2026-11-29 用户口径）= 主题绿 CC_COLOR_THEME（0xA1E307），
     * 即电池插 USB 充电时那一档绿，与电池图标同色系。 */
    s_cc_clock = lv_label_create(s_cc);
    lv_obj_set_style_text_font(s_cc_clock, &si_yuan_black_icon_16, 0);
    lv_obj_set_style_text_color(s_cc_clock, lv_color_hex(CC_COLOR_THEME), 0);
    lv_obj_clear_flag(s_cc_clock, LV_OBJ_FLAG_CLICKABLE);
    /* 🔴 必须先显式置空：lv_label_create 的默认文案是 "Text"，而 cc_clock_refresh()
     *    在"缓存空 + 当前应显示空"时走 strcmp 相等早退 ⇒ 永不落笔 ⇒ 断网时屏上
     *    赫然写着 "Text"（2026-11-27 真机截图抓到）。 */
    lv_label_set_text(s_cc_clock, "");
    lv_obj_align(s_cc_clock, LV_ALIGN_TOP_MID, 0, CC_CLOCK_Y);
    s_cc_clock_last[0] = '\0';       /* 清缓存 ⇒ 首次必落笔 */
    cc_clock_refresh();
    /* 定时器每开一次页建一份（它是 s_cc 生命周期内的东西，不是跨会话复用的）：
     * 存活期严格包住电池对象，close 里成对销毁 ⇒ 不存在指向旧页的回调。 */
    s_cc_bat_timer = lv_timer_create(cc_bat_timer_cb, 1000, NULL);

    /* 一级页的离开手势：底部上滑 / 左缘右滑都关控制中心回主页
     * （控制中心之上即主页，没有"上一级"）。
     * ★ 2026-10-22：统一到一个仲裁层，判据与亮度·音量页同值 —— 上滑可在底部
     *   任意 x 起手（老的 swipe_up 只覆盖中间 212px，两侧滑了没反应）。 */
    sdgoods_swipe_page_bind(s_cc, sdgoods_cc_close_anim, sdgoods_cc_close_anim);

    /* 全局手势策略（放在最后：按钮 / caption / 底部横条都已创建）：
     *   - caption 等文字变触摸穿透 ⇒ 从底部上滑时按到文字也能落到捕获带上；
     *   - 页面与按钮锁定按下所有权 ⇒ 从底部上滑（起手点略高于捕获带）不会再
     *     被中途接管成「点了上面的按钮」（用户报的误触）。 */
    sdgoods_tap_normalize(s_cc);

    /* ★ 2026-10-22 开页：默认**条带滑动**（用户口径「上滑和下滑都要拖拉效果，且非常流畅」）。
     * 🔴 必须放在建屏**末尾**：后面不再新建任何子对象，快照拍到的就是"整层已就位"的
     *    最终样子（中途加子对象会让它的坐标按父对象当前位移重新推导）。
     * 这一版同时解决"顿"和"撕"：每帧只写 d 行（~3ms）⇒ 15 步 @60fps ≈ 250ms；
     * 每步强制从帧首起手（内部等 TE）⇒ 扫描追不上写指针 ⇒ 撕裂真消失。 */
    if (slide_start(true /* 开 */, 0)) {
        ESP_LOGI(TAG, "slide-in -> strip slide (step=%d px)", CC_SLIDE_STEP_PX);
    } else {
        /* 回退：逐层动画老路（单帧 ~63ms ⇒ 180ms 只出 4 帧）。现场已被 slide_start 还原。 */
        cc_slide_set(-CC_SLIDE_PX, 0, false /* ease_out（老路已无动画，仅占参数位） */,
                     cc_slide_in_done);
        ESP_LOGI(TAG, "slide-in %dpx -> instant place (slide unavailable)", CC_SLIDE_PX);
    }

    /* 通知应用外壳：系统浮层已打开 ⇒ app 暂停推进（游戏类停止）。
     * 与旧的应用外壳菜单 pause/resume 语义一致，避免换成控制中心后丢掉暂停能力。 */
    if (!s_overlay_open) {
        s_overlay_open = true;
        sdgoods_app_shell_notify_overlay(true);
    }
}

bool sdgoods_cc_is_open(void)
{
    /* ⚠️ 2026-10-06（加语言页）：本函数**只增不改**了 s_lang。
     *    它目前**仍然漏了 s_dev**（见 sdgoods_cc_close_anim() 里那段注释 ——
     *    依赖本函数会把「设备页在场」判成「没开着」）。补 s_dev 会牵动电源短按
     *    sdgoods_cc_power_short() 的判定路径，属于另一个改动面，本次不动。
     *    语言页（s_lang）必须显式列进来：它不叠在任何页之上（从设置页进、退也退回设置页，
     *    但关闭时它是独立一层），漏了会出现「语言页开着、电源短按却判成没开
     *    ⇒ 不关界面反而直接关机」的形态。 */
    return s_cc != NULL || s_slider != NULL || s_data != NULL || s_volt != NULL ||
           s_set != NULL || s_wifi != NULL || s_kb != NULL || s_lang != NULL;
}

/* 「任意一层在场吗」（声明见 sdgoods_cc.h）。
 *
 * 🔴 **为什么不能直接用上面那个 sdgoods_cc_is_open()**（2026-10-11 踩）：
 *    它**故意**漏了 s_dev（设备页），因为 sdgoods_cc_power_short() 依赖「设备页在场
 *    也判成没开着」这条语义。而本轮要修的现象恰好**包含设备页**（用户在设备页配对时
 *    被开机后台的主页重建踹出去）⇒ 借用它会让设备页那条腿照旧漏掉，**修一半**。
 * ⇒ 单开一个"宽口径"版本，两边的用途正交，谁也别改谁。
 *
 * ⚠️ 清单必须与 sdgoods_cc_close() 的收层清单逐字一致（十层）：
 *    cc / slider / data / volt / about / set / wifi / kb / dev / lang。
 *    少列一层 ⇒ 那一层上开着页时主页重建仍会拆掉它；多列一层 ⇒ 主页重建被永久推迟
 *    （那一层其实没人建，判据恒真 ⇒ 主页再也不刷新，属于"静默失效"最坏的一类）。
 *    ⇒ 改 close 的清单时**必须同批改这里**。下面这行以 `_Static_assert` 无法表达，
 *      只能靠这条注释+两处相邻位置约束（两者都在本文件，物理相邻约 1000 行内）。 */
bool sdgoods_cc_any_page_open(void)
{
    return s_cc != NULL || s_slider != NULL || s_data != NULL || s_volt != NULL ||
           s_about != NULL || s_set != NULL || s_wifi != NULL || s_kb != NULL ||
           s_dev != NULL || s_lang != NULL;
}

/* 🔴🔴 2026-10-13：「CC 打开 ⇒ 下载让路」的**豁免开关**（语义与推导见 sdgoods_cc.h）。
 *
 * 一句话：语言页**就在 CC 里**，而 devlink 的流式读循环在 `any_page_open()` 时
 * 无限自旋 ⇒ 不豁免就是「在 CC 里点简体中文 ⇒ 下载永远不动」的死锁。
 * 由 `lang_dl_task` 在**自己的生命周期内**开关（唯一入口、唯一出口，见该函数）。 */
static volatile bool s_dl_yield_exempt = false;

void sdgoods_cc_set_dl_yield_exempt(bool on)
{
    s_dl_yield_exempt = on;
}

bool sdgoods_cc_dl_yield_exempt(void)
{
    return s_dl_yield_exempt;
}

bool sdgoods_cc_power_short(void)
{
    if (sdgoods_cc_is_open()) {
        /* 用户动作（电源短按 = "返回"）⇒ 与手势同款动画「整屏拖上去」，
         * 而不是原地消失。本函数立刻返回 true（短按已被消费、不关机、不暂停下载），
         * 动画在后台跑完才真删 —— 见 sdgoods_cc_close_anim()。 */
        sdgoods_cc_close_anim();
        return true;   /* 已消费：关闭浮层即“回到主页” */
    }
    return false;
}

/* ---- 主页顶部下滑手势 ----------------------------------------------------- */

#define CC_TOP_ZONE  70   /* 顶部手势区高度（覆盖标题区，更宽容地接住「从上往下滑」） */
#define CC_SWIPE_DY  50   /* 下滑判定阈值 */

static lv_coord_t s_cc_start_y = 0;

/* 顶部下滑的过滤器（见 sdgoods_cc.h 的说明）：非 NULL 且返回 true ⇒ 本次下滑被
 * 调用方消费掉，不唤出控制中心。当前唯一使用者 = 启动器主页的「极简模式」：
 * 极简态下这一滑要退出极简，而不是弹出系统面板（用户 2026-10-02 口径
 * 「在极简模式下，手势下滑屏蔽打开控制中心」）。
 * ⚠️ 只写一个指针，所以从任意任务注册都安全；但**回调本身在 LVGL 线程被调用**
 *    （输入事件的释放回调里），回调里只能做 LVGL 线程能做的事。 */
static sdgoods_cc_top_swipe_filter_t s_top_filter = NULL;

void sdgoods_cc_set_top_swipe_filter(sdgoods_cc_top_swipe_filter_t cb)
{
    s_top_filter = cb;
}

static void on_cc_pressed(lv_event_t *e)
{
    (void)e;
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) {
        return;
    }
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    s_cc_start_y = p.y;
}

static void on_cc_released(lv_event_t *e)
{
    (void)e;
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev) {
        return;
    }
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    int dy = (int)p.y - (int)s_cc_start_y;
    ESP_LOGI(TAG, "swipe-down start_y=%d dy=%d", (int)s_cc_start_y, dy);
    if (s_cc_start_y <= CC_TOP_ZONE && dy >= CC_SWIPE_DY) {
        /* 先问过滤器（主页极简模式：这一滑归它 ⇒ 退出极简，不弹面板）。
         * ⚠️ 日志写在 if 里：被消费时**不打** "open cc"，验收脚本据此区分两种结局。 */
        if (s_top_filter && s_top_filter()) {
            ESP_LOGI(TAG, "swipe-down consumed by home filter -> control center NOT opened");
            return;
        }
        /* async：避免在输入事件回调里同步创建整屏浮层（indev 状态错乱坑） */
        lv_async_call((lv_async_cb_t)sdgoods_cc_open, NULL);
    }
}

void sdgoods_cc_bind(lv_obj_t *home_scr)
{
    if (!home_scr) {
        return;
    }
    /* ★ 2026-10-22：开合动画要拍"主屏"那一张快照，句柄在此记下。
     *   主页重建会换屏 ⇒ 每次 bind 都覆盖；用前还会校验有效性（见 blit_scr），
     *   失效就退回 lv_scr_act()（cc 各层就建在它上面，此时两者必是同一个对象）。 */
    s_blit_scr = home_scr;
    lv_obj_t *cat = lv_obj_create(home_scr);
    lv_obj_remove_style_all(cat);
    lv_obj_set_size(cat, 360, CC_TOP_ZONE);
    lv_obj_set_pos(cat, 0, 0);
    lv_obj_set_style_bg_opa(cat, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(cat, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(cat, LV_OBJ_FLAG_CLICKABLE);
    /* ⚠️ PRESS_LOCK 必须加：LVGL 按下期间每个输入周期都会重新命中测试，
     * 手指滑出捕获区（落到 app 图标上）会把按下对象切走 -> PRESS_LOST ->
     * RELEASED 永不触发（下滑手势失效）且松手时 CLICKED 落到图标上 -> 误启动 app。
     * PRESS_LOCK 让整个滑动期间按下状态锁死在本捕获区上。 */
    lv_obj_add_flag(cat, LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_move_foreground(cat);   /* 置顶，捕获顶部下滑手势 */
    lv_obj_add_event_cb(cat, on_cc_pressed, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(cat, on_cc_released, LV_EVENT_RELEASED, NULL);
}

/* ==========================================================================
 * ---- 电源二次确认弹窗（2026-11-29 用户口径，全勾选控制中心通用）----------
 *
 * 「点击 power 和短按电源键，都要跳到主页弹窗显示是否要关机，是才关机；
 *  如果是多应用模式，就询问是否跳到启动器，是跳到启动器页面」。
 *
 * 两个电源入口（控制中心 Power 键的弱默认 / 短按电源键的 app 钩子）都汇到
 * sdgoods_cc_power_confirm()，行为一字不差：
 *   · 先 sdgoods_cc_close() 收掉控制中心（回主页）——同步关，弹窗建在屏幕根，
 *     不会落在 CC 底下；
 *   · 单应用（sdgoods_device_is_multi_app_mode() == false）→
 *       标题「Shut down?」 / [Cancel][Shut down] → 确认调 sdgoods_cc_power_off_now()；
 *   · 多应用（== true）→
 *       标题「Back to launcher?」 / [Cancel][Launcher] → 确认调
 *       sdgoods_multi_app_exit_to_launcher()（写 otadata 回 factory + 重启）。
 *
 * 🔴 文案只用 ASCII：派生工程按「最小体积」裁剪掉了中文字库（详见 apps_registry.c 头注释），
 *    用中文会显示成方框。若将来要中文，须先恢复字库 + 走 SDG_T()。
 * 🔴 弹窗建在 lv_scr_act()（屏幕根）而非 s_cc 子对象：要先关 CC 再弹，
 *    建在 CC 里会随 s_cc 销毁一起消失。
 * 🔴 按钮复用 make_text_btn + sdgoods_tap_bind（与解绑/断开确认框同款命中守卫），
 *    ctx 用本模块**独立**的一份，不碰设备页/关于页的 ctx（那些随页销毁会失效）。
 * ⚠️ 入口可能来自 LVGL 事件回调（Power 键）或平台输入轮询（短按）⇒ 统一走
 *    lv_async_call，绝不在调用线程里同步建对象/删 CC。
 * ========================================================================== */
typedef enum {
    PWR_CFM_SINGLE = 0,   /* 单应用：是否关机 */
    PWR_CFM_MULTI  = 1,   /* 多应用：是否跳启动器 */
} pwr_cfm_kind_t;

static lv_obj_t *s_pwr_cfm       = NULL;   /* 确认面板（NULL = 没弹） */
static lv_obj_t *s_pwr_cfm_scrim = NULL;   /* 遮罩（点它 = 取消） */
static sdgoods_tap_ctx_t s_pwr_cfm_ctx[3]; /* 遮罩 + 取消 + 确认 */

static void pwr_cfm_close(void)
{
    if (s_pwr_cfm) {
        lv_obj_del(s_pwr_cfm);
        s_pwr_cfm = NULL;
    }
    if (s_pwr_cfm_scrim) {
        lv_obj_del(s_pwr_cfm_scrim);
        s_pwr_cfm_scrim = NULL;
    }
}

static void pwr_cfm_cancel(void *ud)
{
    (void)ud;
    ESP_LOGI(TAG, "power confirm: cancelled -> staying on");
    pwr_cfm_close();
}

static void pwr_cfm_confirm(void *ud)
{
    const pwr_cfm_kind_t kind = (pwr_cfm_kind_t)(intptr_t)ud;
    pwr_cfm_close();
    if (kind == PWR_CFM_MULTI) {
        ESP_LOGW(TAG, "power confirm: -> launcher");
        if (!sdgoods_multi_app_exit_to_launcher()) {
            /* 不是被启动器管理的 app（边界）：退回关机，绝不留「按了没反应」。 */
            ESP_LOGW(TAG, "power confirm: exit-to-launcher refused -> power off instead");
            sdgoods_cc_power_off_now();
        }
    } else {
        ESP_LOGW(TAG, "power confirm: -> power off");
        sdgoods_cc_power_off_now();
    }
}

static void pwr_cfm_build_async(void *arg)
{
    const pwr_cfm_kind_t kind = (pwr_cfm_kind_t)(intptr_t)arg;

    /* 回主页：先收掉控制中心（若开着）。同步关，紧接着建面板。 */
    if (sdgoods_cc_is_open()) {
        sdgoods_cc_close();
    }
    if (s_pwr_cfm) {
        pwr_cfm_close();   /* 幂等：连按两次不叠两层 */
    }

    lv_obj_t *scr = lv_scr_act();
    if (!scr) {
        return;
    }

    /* 遮罩：点它 = 取消（与解绑/断开确认框同惯例）。 */
    s_pwr_cfm_scrim = lv_obj_create(scr);
    lv_obj_remove_style_all(s_pwr_cfm_scrim);
    lv_obj_set_size(s_pwr_cfm_scrim, 360, 360);
    lv_obj_set_pos(s_pwr_cfm_scrim, 0, 0);
    lv_obj_set_style_bg_color(s_pwr_cfm_scrim, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_pwr_cfm_scrim, LV_OPA_60, 0);
    lv_obj_clear_flag(s_pwr_cfm_scrim, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_pwr_cfm_scrim, LV_OBJ_FLAG_CLICKABLE);
    /* 点遮罩取消走 sdgoods_tap 体系（与按钮同一守卫，内部已注册 LVGL 事件回调）。 */
    sdgoods_tap_bind(s_pwr_cfm_scrim, &s_pwr_cfm_ctx[0], pwr_cfm_cancel, NULL);
    lv_obj_move_foreground(s_pwr_cfm_scrim);

    /* 面板：DLG_* 共用几何（280×160 居中）。 */
    s_pwr_cfm = lv_obj_create(scr);
    lv_obj_remove_style_all(s_pwr_cfm);
    lv_obj_set_size(s_pwr_cfm, DLG_W, DLG_H);
    lv_obj_align(s_pwr_cfm, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(s_pwr_cfm, lv_color_hex(DLG_COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_pwr_cfm, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_pwr_cfm, 16, 0);
    lv_obj_set_style_border_width(s_pwr_cfm, 0, 0);
    lv_obj_set_style_shadow_width(s_pwr_cfm, 0, 0);
    lv_obj_set_style_pad_all(s_pwr_cfm, 0, 0);
    lv_obj_clear_flag(s_pwr_cfm, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *t = lv_label_create(s_pwr_cfm);
    lv_label_set_text(t, (kind == PWR_CFM_MULTI) ? "Back to launcher?" : "Shut down?");
    lv_obj_set_style_text_font(t, &si_yuan_black_icon_16, 0);
    lv_obj_set_style_text_color(t, lv_color_white(), 0);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 22);

    lv_obj_t *sub = lv_label_create(s_pwr_cfm);
    lv_label_set_text(sub, (kind == PWR_CFM_MULTI)
                      ? "Return to the app launcher?" : "Turn the device off?");
    lv_obj_set_style_text_font(sub, &si_yuan_black_icon_14, 0);
    lv_obj_set_style_text_color(sub, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_style_text_align(sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(sub, LV_ALIGN_TOP_MID, 0, 48);

    /* 左 = Cancel（灰），右 = 执行（单应用红 / 多应用主题绿，与危险度匹配）。 */
    lv_obj_t *cancel = make_text_btn(s_pwr_cfm, DLG_BTN_CX1, DLG_BTN_CY, DLG_BTN_W, DLG_BTN_H,
                                     "Cancel", pwr_cfm_cancel, NULL, &s_pwr_cfm_ctx[1]);
    lv_obj_set_style_bg_color(cancel, lv_color_hex(DLG_COLOR_SAFE), 0);
    lv_obj_set_ext_click_area(cancel, DLG_BTN_HIT_PAD);

    lv_obj_t *go = make_text_btn(s_pwr_cfm, DLG_BTN_CX2, DLG_BTN_CY, DLG_BTN_W, DLG_BTN_H,
                                 (kind == PWR_CFM_MULTI) ? "Launcher" : "Shut down",
                                 pwr_cfm_confirm, (void *)(intptr_t)kind, &s_pwr_cfm_ctx[2]);
    if (kind == PWR_CFM_MULTI) {
        lv_obj_set_style_bg_color(go, lv_color_hex(DLG_COLOR_PRIMARY), 0);
        lv_obj_set_style_bg_color(go, lv_color_hex(DLG_COLOR_PRIMARY_PRESSED), LV_STATE_PRESSED);
        lv_obj_set_style_text_color(lv_obj_get_child(go, 0), lv_color_hex(DLG_COLOR_PRIMARY_FG), 0);
    } else {
        lv_obj_set_style_bg_color(go, lv_color_hex(DLG_COLOR_DISC), 0);
        lv_obj_set_style_bg_color(go, lv_color_hex(DLG_COLOR_DISC_PRESSED), LV_STATE_PRESSED);
    }
    lv_obj_set_ext_click_area(go, DLG_BTN_HIT_PAD);

    ESP_LOGW(TAG, "power confirm: sheet open (kind=%s) -- nothing powered off yet",
             (kind == PWR_CFM_MULTI) ? "multi/launcher" : "single/shutdown");
}

void sdgoods_cc_power_confirm(void)
{
    const pwr_cfm_kind_t kind = sdgoods_device_is_multi_app_mode()
                              ? PWR_CFM_MULTI : PWR_CFM_SINGLE;
    lv_async_call(pwr_cfm_build_async, (void *)(intptr_t)kind);
}
