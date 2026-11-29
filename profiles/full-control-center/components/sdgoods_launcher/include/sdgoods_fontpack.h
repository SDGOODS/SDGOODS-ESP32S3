/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 平台层（板级支持包 BSP）· 多应用启动器 · 语言包（fontpack）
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
 * sdgoods_fontpack.h —— 语言包（fontpack）：把中文字库做成**可下载的资产**
 *
 * 方案：docs/LANGUAGE_PACK_PLAN.md（§2 总览 / §3 三个关键设计 / §4 切换流程 / §6 阶段表）。
 * 本模块 = 该方案阶段表里的 **P5「设备下载器」**（下载字节由调用方喂进来，见下「分工」）。
 *
 * ---------------------------------------------------------------------------
 * 为什么要它（一句话）
 * ---------------------------------------------------------------------------
 * 出厂固件默认英文、**不内嵌中文字体**（省下 323.7 KB）。中文改成按需下载：
 * 用户选「简体中文」→ 下载一份 ~102 KB 的语言包 → 落 `/appdata/.../font/` → 重启后加载。
 * 于是「会不会中文」不再由固件体积决定，而是由「有没有下过包」决定。
 *
 * ---------------------------------------------------------------------------
 * 分工：本模块**不做网络**
 * ---------------------------------------------------------------------------
 * 网络那一层在应用侧（启动器的 `main/sdgoods_devlink.c`）—— 本模块在
 * `components/sdgoods_launcher/`（平台层），而 devlink 在 `main/`（应用层），
 * 方向是「应用层调平台层」，不能反过来。所以本模块只接受**已到手的字节**：
 *
 *     devlink: GET /devices/me/font-pack?lang=zh  →  {url, sha256, bytes}
 *     devlink: get_stream(url) → PSRAM 缓冲
 *                          ↓  sdg_fontpack_install(buf, len, sha256)
 *     本模块: 校验 sha256 → 解析容器 → 原子落盘两个字号 + 元信息
 *                          ↓  （调用方写 NVS lang=zh）→ 重启
 *     本模块: sdg_fontpack_init()  →  lv_font_load → 逐码点自检 → 挂上 UI 字体指针
 *
 * 好处：**本模块一行网络代码都没有**，于是
 *   · 它能在**不联网**的工程里编译（派生最小体积工程删了 Wi-Fi 也照样能离线装包）；
 *   · 它能被 `sdg_fontpack_install_file()` 用**本地文件**驱动 ⇒ 验收不需要平台配合；
 *   · 多工程共用一份，不会有四份「下载代码各自演化」。
 *
 * ---------------------------------------------------------------------------
 * 容器格式 SDGFPACK v1（与 tools/gen_fontpack.py **逐字段对齐**）
 * ---------------------------------------------------------------------------
 * 小端。设备侧按固定偏移读结构体，表固定 8 槽：
 *
 *   偏移   内容
 *   0      "SDGFPACK"（8 B 魔数）
 *   8      u16 version = 1
 *   10     u16 hdr_len = 64
 *   12     u32 total_len          整包字节数
 *   16     u32 charset_hash       码点升序、每码点小端 4 B 的 FNV-1a 32
 *   20     u32 glyph_count        码点数（== charset 段解出来的个数）
 *   24     char lang[8]           语言码（"zh"，NUL 填充）
 *   32     u8  n_entries          字号个数（≤ 8）
 *   36     u32 manifest_off/len    §3.3 的平台侧元信息（设备不解析，只做完整性）
 *   44     u32 charset_off/len    UTF-8 码点串
 *   64     entry[8] × 64 B
 *   576    起：各字号 .bin（4 B 对齐）→ charset → manifest
 *
 *   entry = { u8 size(px); u8 bpp; u16 flags; u32 off; u32 len; u8 sha256[32]; u8 r[20] }
 *
 * 🔴 **解析逐字段重做 gen_fontpack.py 的全部结构校验**（magic / 版本 / hdr_len /
 *    total_len 与实际长度 / n_entries 上限 / 每段区间越界 / 每个 entry 的 sha256 /
 *    重算 charset_hash / glyph_count 与 charset 段一致）。少做一项，"看起来能读"
 *    就会蒙混过关 —— 而这正是方案 §3.2 要防的那类静默错误。
 *    ⚠️ 结构体加了 `_Static_assert(sizeof(...) == 64)`：偏移写错在**编译期**就炸，
 *       不留到真机上。
 *
 * ---------------------------------------------------------------------------
 * 「必需码点表」：够不够用是**可判定的**，不是靠赌（方案 §3.2）
 * ---------------------------------------------------------------------------
 * `components/sdgoods_board/include/sdg_font_required.h` 是**本固件**会用到哪些中文的
 * 权威清单（自动生成，269 个码点）。两道闸：
 *   · 落盘**前**：包里的 charset 必须 ⊇ 必需集（便宜，且能挡住"拿错语言的包"）；
 *   · 加载**后**：逐码点 `lv_font_get_glyph_dsc()`，缺一个就拒绝启用（**权威判据**）。
 * 🔴 sha256 只能证明「字节没坏」，码点自检才能证明「够用」。两者都要。
 *
 * ---------------------------------------------------------------------------
 * 开机三条兜底（方案 §4）—— 缺一条就会「变砖式白屏」
 * ---------------------------------------------------------------------------
 * | 现场                             | 行为                                    |
 * |----------------------------------|-----------------------------------------|
 * | lang=zh 且包可用                 | 加载，中文界面，`required=N/N ok`        |
 * | lang=zh 但包缺失/损坏/缺字        | **回落英文**（montserrat），**不改 NVS**  |
 * | lang=zh 但加载后 PSRAM 不足       | 先试只载 16px（UI 主字号），再试只载 14px |
 *
 * 🔴 回落时本模块**故意不改 NVS**：保留用户「我想用中文」的意图。否则每次重启都被清成英文，
 *    用户会以为开关坏了。界面给一句可操作提示即可（`sdg_fontpack_state_text()`）。
 *
 * 🔴🔴 但「意图」只在**包还在**时才值得保留（2026-10-19 用户报障后收紧）。
 *    语言存 NVS、字库存 `/appdata/<project>/font/` —— 两处存储，删 / 重装 launcher 只清后者
 *    ⇒ NVS 里那个 zh 变成**兑现不了的悬空偏好**，于是「重装后满屏方框」。
 *    ⇒ 宿主固件在 `sdg_fontpack_init()` 之后紧跟一道闸门
 *      （`main/launcher_main.c` 的 `lang_gate_with_fontpack()`）：
 *      **`!sdg_fontpack_is_loaded()` 且当前是 zh ⇒ 当场改英文并落盘**，
 *      坏包 / 缺字的还顺手 `sdg_fontpack_wipe()` 掉（否则再点中文会反复 commit→重启→被拒）。
 *    ⚠️ 所以「本模块不改 NVS」仍然成立；改 NVS 的是**宿主**那一层策略，分工没乱。
 *    ⚠️ 判据是"字库可用"而不是"包文件在"：本固件不内嵌中文字形 ⇒ 不可用即必然方框。
 *
 * ---------------------------------------------------------------------------
 * 🔴🔴 生命周期：卸载字体是**唯一**能造成 use-after-free 的操作
 * ---------------------------------------------------------------------------
 * `lv_font_free()` 之后，任何还引用着它的 LVGL 对象（label / 键盘 / 列表）下一次重绘
 * 就是野指针读。所以本模块定了一条**硬规则**：
 *
 *   · `sdg_fontpack_load_lang()` **永不释放**已加载的字体。若已经加载了**另一种**语言，
 *     它**拒绝**换语言并返回 `ESP_ERR_INVALID_STATE`（日志里写明要先 unload）。
 *   · 换语言必须显式三步，顺序不可颠倒：
 *         ① `sdg_fontpack_detach()`   —— 指针先指回 montserrat（**此时还不许 free**）
 *         ② 把引用旧字体的界面**删掉**（或整套重建）
 *         ③ `sdg_fontpack_release()`  —— 这时才 `lv_font_free()`
 *         ④ `sdg_fontpack_load_lang(新语言)` → 重建界面。
 *
 *     🔴🔴 为什么 ① 必须**早于** ②：界面是在**建屏那一刻**抓字体指针的值的
 *     （`&cn_font_14` 宏展开成 `sdg_ui_font_14`，见 sdgoods_fonts.h）。若按
 *     「先重建、再 unload」写，重建出来的新界面抓的恰恰是马上要被 free 的那份字体。
 *     2026-10-06 真机：`{fnu!` 这么写 ⇒ 下一帧 `lv_font_get_glyph_dsc()` 跳进已释放的
 *     字形表 ⇒ `InstructionFetchError`（PC=0x3c1b0014）。**看着合规、实则反了** ——
 *     单看"先重建后释放"这六个字是挑不出错的。
 *   · 于是"忘记顺序"只会**报错**，不会**静默崩**（第一次正常、第二次卡死那类）。
 *     ⚠️ 这条纪律来自 2026-10-05 P0 探针真机踩到的坑：挂在 `lv_scr_act()` 上的浮层
 *        会被主页重建连带删除，自存指针立刻变野 —— 和字体完全同构。
 *
 * ---------------------------------------------------------------------------
 * 落盘布局
 * ---------------------------------------------------------------------------
 *   /appdata/<app_id>/font/<lang>_<size>.bin   每个字号一份自包含字体（lv_font_load 的入参）
 *   /appdata/<app_id>/font/<lang>.meta         元信息（ASCII 文本 key=value，开机据此加载）
 *   /appdata/<app_id>/font/<lang>_<size>.tmp   下载/写入中（rename 前）；开机清孤儿
 *
 * 🔴 **先落盘、后写 NVS**（顺序不可颠倒，方案 §4）：反过来的话，掉电会留下
 *    「设置说中文、包却没有」的状态 —— 那正是上面第二条兜底要兜的事，能避免就别造。
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "lvgl.h"

/* =========================================================================== */
/* 容器常量（与 tools/gen_fontpack.py 的 MAGIC/FMT_VERSION/HDR_LEN/ENT_* 同值） */
/* =========================================================================== */

#define SDG_FONTPACK_MAGIC       "SDGFPACK"
#define SDG_FONTPACK_VERSION     1u
#define SDG_FONTPACK_HDR_LEN     64u
#define SDG_FONTPACK_ENT_MAX     8u
#define SDG_FONTPACK_ENT_LEN     64u
#define SDG_FONTPACK_PAYLOAD_OFF (SDG_FONTPACK_HDR_LEN + SDG_FONTPACK_ENT_LEN * SDG_FONTPACK_ENT_MAX)

/* 语言码最大长度（容器里 lang[8]；本模块的路径拼接也用这个上界）。 */
#define SDG_FONTPACK_LANG_MAX    8

/* 整包字节数上限。~102 KB 是当前实际值；放到 4 MB 是为了容得下「全量 GB2312」那条
 * 备选路线（方案 §3.1 口径 A ≈ 1.65 MB），同时挡住「拿错文件（比如整个固件）来装」。
 * 🔴 超过就**拒绝**，不要"尽力读一读" —— 那会把 PSRAM 拖垮且没有可判定的结果。 */
#define SDG_FONTPACK_MAX_BYTES   (4u * 1024u * 1024u)

/* =========================================================================== */
/* 运行时 UI 字体指针 —— 方案 §3.3「调用点零改动」的落点                       */
/* =========================================================================== */

/**
 * 界面 14px / 16px 字体的**唯一真身**。
 *
 * 默认指向 LVGL 自带的 montserrat（仅 ASCII）；语言包加载成功后本模块把它们改指向
 * `lv_font_load()` 返回的堆对象（PSRAM，**可写**）。
 *
 * 🔴 为什么这样改别名头是安全的（方案 §3.3 正面回应了字体头里的警告）：
 *    那条「别用运行时赋值」的警告针对的是**写 flash 里的 const 对象**。本做法
 *    `&(*p) == p`，指针本身在 `.data` 里可写，指向的对象在 PSRAM 里可写 ⇒
 *    不写任何 const 常量。调用点形态是 `&si_yuan_black_icon_14`（取地址），
 *    类型与取值都不变，所以 `sdgoods_fonts.h` 里把
 *        `#define si_yuan_black_icon_14  lv_font_montserrat_14`
 *    改成
 *        `#define si_yuan_black_icon_14  (*sdg_ui_font_14)`
 *    即可 —— 55 处 `sdgoods_cc.c` + 20 处 `ui_launcher.c` 一行都不用动。
 *
 * ⚠️ 读它可以在任意任务；**写它只在 `sdg_fontpack_load_lang()`/`_unload()` 里**，
 *    且那两处会先确认「屏上没有引用」（见文件头生命周期那节）。
 * ⚠️ 只有 LVGL 线程能调 load/unload（要重建界面）。
 */
extern lv_font_t *sdg_ui_font_14;
extern lv_font_t *sdg_ui_font_16;

/* =========================================================================== */
/* 状态                                                                        */
/* =========================================================================== */

/** 加载状态。UI 据此决定显示什么提示（`sdg_fontpack_state_text()` 给人话）。 */
typedef enum {
    SDG_FONTPACK_STATE_IDLE = 0,      /* 还没尝试过 / 当前语言不需要包（英文） */
    SDG_FONTPACK_STATE_LOADED,        /* 语言包已加载，`sdg_ui_font_*` 指向包里的字体 */
    SDG_FONTPACK_STATE_NOT_INSTALLED, /* 本地没有这个语言的包（或元信息读不到） */
    SDG_FONTPACK_STATE_CORRUPT,       /* 包在，但读坏 / 自检不通过 */
    SDG_FONTPACK_STATE_INCOMPLETE,    /* 包能读，但缺字（必需集没被覆盖）—— 拒用 */
    SDG_FONTPACK_STATE_NO_MEM,        /* PSRAM 不足以加载 */
} sdg_fontpack_state_t;

/** 当前状态。任意任务可读（几个 volatile 标量）。 */
sdg_fontpack_state_t sdg_fontpack_state(void);

/** 状态的人话说明（英文；给 UI 那行直接显示用，永不返回 NULL）。 */
const char *sdg_fontpack_state_text(void);

/** 最近一次自检缺了几个码点（0 = 不缺；-1 = 还没跑过）。 */
int sdg_fontpack_last_missing(void);

/** 已加载的语言码（"zh"）；没加载返回空串（不是 NULL）。 */
const char *sdg_fontpack_loaded_lang(void);

/** 当前是否已挂上语言包字体（等价于 `state() == LOADED`）。 */
bool sdg_fontpack_is_loaded(void);

/* =========================================================================== */
/* 落盘 / 安装                                                                 */
/* =========================================================================== */

/**
 * 安装一个语言包：`buf` 是**整份容器字节**。
 *
 * 做四件事，任何一步失败都**不留半成品**（旧包保持原样、`.tmp` 被清掉）：
 *   ① `want_sha256_hex`（可空）与实际字节比对 —— 平台下发的那个值，用来挡传输损坏；
 *   ② 逐字段解析容器（见文件头「容器格式」那节的 🔴）；
 *   ③ 包 charset ⊇ 本固件必需集（`sdg_font_required.h`）；
 *   ④ 原子落盘：先写 `<lang>_<size>.bin.tmp` → `stat` 核长度 → `rename` → 最后写 `<lang>.meta`。
 *
 * 🔴 `buf` **不会被保留**，返回后调用方即可释放（本函数同步跑完所有落盘）。
 * 🔴 **阻塞**：102 KB 的 FAT 写 ≈ 620 ms（单次小文件写盘）+ 解析。⇒
 *    必须在自带栈（≥8 KB）的任务里调，**绝不上 LVGL 线程**；且要过 UI 活动闸门
 *    （`sdgoods_ui_interactive()` 那条纪律），别在用户连续滑动时开写。
 * 🔴 本函数**不写 NVS**、不重启、不碰 UI。「先落盘、后写设置」的第二步由调用方做。
 *
 * 返回：
 *   ESP_OK                 —— 装好了（磁盘上 `<lang>_*.bin` + `<lang>.meta` 齐备）
 *   ESP_ERR_INVALID_ARG    —— buf/len 不合理（NULL、0、超 SDG_FONTPACK_MAX_BYTES）
 *   ESP_ERR_NOT_FOUND      —— 本固件没有 appdata 分区（单应用精简分区表）⇒ 装不了
 *   ESP_ERR_INVALID_SIZE   —— 容器结构不符（magic/版本/长度/越界）
 *   ESP_ERR_INVALID_CRC    —— sha256 不符（整体或某个字号）
 *   ESP_ERR_NOT_SUPPORTED  —— 包不覆盖本固件必需集（语言不对 / 包太旧）
 *   ESP_FAIL               —— 写盘失败
 */
esp_err_t sdg_fontpack_install(const void *buf, size_t len, const char *want_sha256_hex);

/**
 * 从**本地文件**安装（离线造态 / 真机验收 / 出厂预置用）。
 *
 * 语义与 `sdg_fontpack_install()` 完全一致（读文件 → 同一段校验与落盘代码路径），
 * 差别只是字节来源。`sha256_hex` 可空。
 *
 * 🔴 存在的理由是**验收不该依赖平台**：把 `zh.sdgpack` 推到设备上（串口 / SD / 别的
 *    通道），调本函数就能把「解析 → 覆盖判定 → 落盘 → 重启加载 → 自检」整条链路
 *    在断网状态下跑通。这也是唯一能**确定性复现**「缺字」与「包损坏」两条失败路径的入口。
 * ⚠️ **阻塞**（同 install）。
 */
esp_err_t sdg_fontpack_install_file(const char *path, const char *sha256_hex);

/**
 * 清掉某个语言在本地的全部痕迹（`<lang>_*.bin` + `<lang>.meta` + `<lang>_*.tmp`）。
 *
 * 用途：下载到一半放弃、用户主动"删除语言包"、包损坏后重下前清场。
 * 🔴 若该语言**正在使用**（已加载），先 `sdg_fontpack_unload()` 再调它 —— 否则删掉的
 *    是当前界面正在用的字体文件（内存里的字体对象还在，但下次重启就没了）。
 * ⚠️ **阻塞**（几次 unlink）。幂等：本来就没有就返回 ESP_OK。
 */
esp_err_t sdg_fontpack_wipe(const char *lang);

/**
 * 清掉孤儿 `.tmp`（开机调一次）。
 *
 * 掉电/断电会留下写了一半的 `.tmp`。它们永远不会被加载（`.meta` 是最后才写的），
 * 但会一直占着 FAT 空间。开机扫一遍清掉。
 * ⚠️ **阻塞**（读目录 + 若干 unlink）。放在开机早期、UI 起来之前。
 */
void sdg_fontpack_gc_tmp(void);

/* =========================================================================== */
/* 加载 / 卸载                                                                 */
/* =========================================================================== */

/**
 * 开机初始化：清孤儿 `.tmp` → 按当前 i18n 语言尝试加载。
 *
 * **不会失败**（返回 ESP_OK 总是成立）：加载不成功就回落英文并把原因记在
 * `sdg_fontpack_state()` 里 —— 这是刻意的，"中文字库不可用"绝不能让设备起不来。
 *
 * ⚠️ **阻塞**（最坏情况：45 KB × 2 的 FAT 读 + `lv_font_load` 解析 ≈ 1.8 s，
 *    真机实测）。所以必须排在「开机动画之前」那一段等待里（同 `sdgoods_wallpaper_init()`），
 *    且要在 LVGL 起来之前 —— 否则会顶掉一帧。
 * 🔴 必须在 `sdgoods_appdata_*` 可用之后调（本函数内部会 mount）。
 * 幂等：重复调用只生效一次（已加载就直接返回）。
 */
esp_err_t sdg_fontpack_init(void);

/**
 * 按语言加载：读 `<lang>.meta` → `lv_font_load()` 逐个字号 → 逐码点自检 → 挂指针。
 *
 * `lang` 为 NULL / 空 / "en" ⇒ 直接走**卸载语义**（英文不需要包），返回 ESP_OK。
 * 三种降级（方案 §4）：
 *   · 两个字号都载不上 ⇒ 回落英文，state = NOT_INSTALLED / CORRUPT；
 *   · 缺字 ⇒ **拒用**，回落英文，state = INCOMPLETE，`last_missing()` 给出缺几个；
 *   · PSRAM 不足 ⇒ 先试只载 16px（UI 主字号），再试只载 14px，都不行 ⇒ NO_MEM。
 *
 * 返回：ESP_OK 总会成立（降级也算"处理完了"）；只有参数/状态错才返回错误码：
 *   ESP_ERR_INVALID_ARG   —— lang 超长或不合法
 *   ESP_ERR_INVALID_STATE —— 已经加载了**另一种**语言（见文件头生命周期，先 unload）
 *
 * 🔴 只有 LVGL 线程能调：要重建引用字体的界面，且 `lv_font_get_glyph_dsc()` 会碰
 *    LVGL 的字形缓存（跨任务调它和 `lv_timer_handler` 抢同一份缓存）。
 */
esp_err_t sdg_fontpack_load_lang(const char *lang);

/**
 * 卸载（**一步版**）：把 `sdg_ui_font_14/16` 指回 montserrat 并释放包里的字体。
 *
 * 🔴🔴 只适用于**屏上还没有界面**的场合（开机初始化、`lang='en'` 的卸载语义）。
 *     屏上已经有界面时必须走 **detach → 重建 → release** 三步（见下面两个函数），
 *     用这个一步版就是 use-after-free：
 *
 *     2026-10-06 真机实测 —— 调试键 `{fnu!` 原写法是「先 `ui_launcher_create()`
 *     重建主页，再 `sdg_fontpack_unload()`」。看起来符合"先重建后释放"，但**重建
 *     发生在换指针之前**：界面是在建屏那一刻抓 `sdg_ui_font_14` 的值的
 *     （`&cn_font_14` 展开成 `sdg_ui_font_14`），于是新主页的每一个 label 抓的
 *     恰恰是马上要被 `lv_font_free()` 的那份字体 ⇒ 下一帧 `lv_font_get_glyph_dsc()`
 *     跳进已释放的字形表 ⇒ `InstructionFetchError`（PC=0x3c1b0014，flash mmap 区）。
 *
 * 🔴 只有 LVGL 线程能调。幂等（本来就没加载时什么都不做）。
 */
void sdg_fontpack_unload(void);

/**
 * ① detach：把 `sdg_ui_font_14/16` 指回 montserrat，**但不释放**包里的字体。
 *
 * 拆成两步的理由：界面在建屏那一刻抓取字体指针的值，所以「换指针」必须**早于**
 * 「重建界面」，而「释放」必须**晚于**「重建界面」—— 一步版塞不进这个中间态。
 * 本函数之后屏上对象**仍然**引用着旧字体，所以紧接着必须重建/撤层，然后再 release。
 * 🔴 只有 LVGL 线程能调。
 */
void sdg_fontpack_detach(void);

/**
 * ② release：真正 `lv_font_free()` 包里的字体并清状态。
 *
 * 🔴🔴 调用前必须已完成 detach **且** 已重建（或撤掉）所有引用旧字体的界面 ——
 *     此刻屏上不允许还剩任何对象引用它们。
 * 🔴 只有 LVGL 线程能调。幂等。
 */
void sdg_fontpack_release(void);

/* =========================================================================== */
/* 「下载编排」的回调契约（**只管形状，不管实现**）                             */
/* =========================================================================== */
/*
 * 为什么把一个"下载相关的类型"放在这个**一行网络都没有**的头里：
 * 因为界面（`sdgoods_cc.c`，平台层）要接收进度，而下载实现（`main/sdgoods_fontpack_fetch.c`，
 * 应用层）要发出进度 —— 两边都要看见同一个类型，而**平台层不能 include 应用层的头**
 * （`components/` 反向依赖 `main/` 会成环）。
 * 所以：类型定义在平台层这一侧，实现按下面的弱符号约定被界面调用。
 *
 * 界面怎么用（`sdgoods_cc.c` 的 Language 页就是这么写的）：
 *
 *     // 弱符号 ⇒ 被裁掉网络/派生最小体积的固件里它是 NULL，页面显示"本固件不支持"
 *     extern esp_err_t sdgoods_fontpack_fetch(const char *lang,
 *                                            sdg_fontpack_progress_cb_t cb, void *ud)
 *                                            __attribute__((weak));
 *     extern bool sdgoods_fontpack_installed(const char *lang) __attribute__((weak));
 *
 * 🔴 与「设备」页那三只 devlink 弱符号（`sdgoods_devlink_pair` 等）**完全同一条约定**：
 *    虚线是「应用层实现 → 平台层调用」，而不是反过来。这样同一份 `sdgoods_cc.c`
 *    能原样同步进 HELLOAPP / 2046 / CALC，那三个工程里没有下载器 ⇒ 页面自动降级。
 */

/**
 * 下载进度的阶段。
 *
 * 为什么要分阶段而不是「一个 0~100 的数」：落盘那 ~620 ms 里百分比是**不动**的
 * （100% 已经到顶了），界面会看起来像卡死。分开一个 VERIFY 阶段，界面就能说
 * 「正在校验并写入…」—— 用户等的理由变了，体验完全不同。
 */
typedef enum {
    SDG_FPK_STAGE_DOWNLOAD = 0,  /* 下载中：`pct` = 0..100 */
    SDG_FPK_STAGE_VERIFY   = 1,  /* 校验 + 落盘中：`pct` 无意义（恒为 -1） */
} sdg_fontpack_stage_t;

/**
 * 进度回调。`ud` 是透传的用户指针；回调可为 NULL（不关心进度）。
 * ⚠️ 在**下载任务**的上下文里执行（不是中断、也不是 LVGL 线程）⇒
 *    里面不许碰 LVGL 对象树，只能 `sdgoods_lvgl_post()` 转发。
 */
typedef void (*sdg_fontpack_progress_cb_t)(sdg_fontpack_stage_t stage, int pct, void *ud);

/* =========================================================================== */
/* 字形闸门 —— 平台下发的名字「当前字体画得出来吗」                            */
/* =========================================================================== */

/**
 * 这段 UTF-8 文本能不能**整串**都用当前 UI 字体（16px 主字号）画出来？
 *
 * ---------------------------------------------------------------------------
 * 为什么需要它（方案 §5 风险 #7 的落点，2026-10-06 用户口径）
 * ---------------------------------------------------------------------------
 * 屏上出现的中文有**两个来源**，性质完全不同：
 *   · 界面文案 —— 编译期字面量，**进得了必需码点表**（`sdg_font_required.h`），
 *     「包够不够用」在装包那一刻就判定完了；见 `sdg_fontpack_install()`。
 *   · **平台下发的名字**（推送列表 / 主页格的 app 展示名，`sdgoods_pushstore`）——
 *     运行时才知道，**既进不了必需表也进不了包**。今天补的字，明天来个新名字照样缺。
 *
 * 于是「该显示中文名还是英文名」**不能**靠"当前语言是不是 zh"来判：
 * 语言是 zh、语言包却加载失败（缺包/损坏/缺字）时会回落到英文，此时若按 zh 去画
 * 中文名，屏上就是一整行方框 —— 比"显示英文"糟得多。
 * **唯一可信的判据是逐码点问字体**，也就是本函数。
 *
 * ---------------------------------------------------------------------------
 * 判据与用法
 * ---------------------------------------------------------------------------
 * 对串里每个码点调 `lv_font_get_glyph_dsc(sdg_ui_font_16, …)`，全中才返回 true：
 *   · 没装语言包（`sdg_ui_font_16` = montserrat）：ASCII 全 true、CJK 全 false；
 *   · 装了 zh 包：包覆盖的 CJK 为 true，包外的 CJK 仍 false。
 *
 * 典型用法（三段回退，见 `ui_display_name()`）：
 *     中文名可画 → 用中文名；否则 → 用工程名（ASCII，一定有字形）；再否则 → 用 id。
 *
 * @param utf8 UTF-8 文本；NULL / 空串 ⇒ **false**
 * @return true = 整串都能画（可以放心上屏）；false = 至少一个码点会变方框
 *
 * ⚠️ 是 **LVGL 线程优先**：本函数只做"查字形描述符"，**不碰** LVGL 的 LRU 字形缓存
 *    （已核：`lv_font_get_glyph_dsc_fmt_txt` 体内 0 次 cache 访问，只读字体 cmap、写调用方
 *    的 dsc 缓冲）⇒ 从别的任务调**不会**与 `lv_timer_handler` 抢缓存。真正必须 LVGL 线程的
 *    是 **渲染**（`lv_font_get_glyph_bitmap` 那一条）。串口 dump 这类调试路径可以直接调。
 * ⚠️ 成本 = 每码点一次 `lv_font_get_glyph_dsc`（纯 cmap 查表）。展示名都是十几个字符的
 *    短串，**在"建屏 / 建弹窗"时算一次即可**，别放进逐帧重绘路径。
 * ⚠️ 判据带 `is_placeholder`（防御性，见 .c 里 fp_glyph_selfcheck 的说明）。
 * ⚠️ 问的是 **16px**；包里两个字号的字符集恒等（同一份必需集 ∪ icon ∪ ASCII）
 *    ⇒ 14px 的结论与它一致，不需要为每个字号各问一遍。
 */
bool sdg_fontpack_text_renderable(const char *utf8);

/* =========================================================================== */
/* 诊断                                                                        */
/* =========================================================================== */

/** 打一组状态行到串口（不发起任何网络动作、不落盘）。调试命令用。 */
void sdg_fontpack_dump_state(void);

/** 把当前语言包目录的绝对路径写进 `out`（形如 `/appdata/<app_id>/font`，**无尾斜杠**）。
 *  返回 ESP_OK / ESP_ERR_NOT_FOUND（没有 appdata）/ ESP_ERR_INVALID_SIZE。 */
esp_err_t sdg_fontpack_dir(char *out, size_t out_len);

/**
 * 算一段字节的 sha256 十六进制小写串（`out` ≥ 65 B）。
 *
 * 导出是为了让**下载器不必自己再实现一份**：它拿到流就要边收边算，
 * 而"两边各写一遍 sha256"必然有一天会漂。平台下发的 `sha256` 也是这个口径。
 */
void sdg_fontpack_sha256_hex(const void *buf, size_t len, char *out);
