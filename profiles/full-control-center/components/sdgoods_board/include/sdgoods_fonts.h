/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 完整控制中心 profile（从谷仓牧场移植，Apache-2.0）
 * Copyright (c) 2026 深圳希德创新网络有限公司 (SDGOODS)
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * sdgoods_fonts.h - 字体别名层（默认英文，中文按需从语言包加载）
 *
 * 固件默认英文显示：编译期**不内嵌**任何中文字形（原 si_yuan_black_icon_* 与
 * cn_font_* 的 Noto Sans SC 子集约 1.84 MB 已不再编译，见
 * components/sdgoods_board/CMakeLists.txt）。中文改成**运行时**从语言包加载，
 * 见 components/sdgoods_launcher/include/sdgoods_fontpack.h 与
 * docs/LANGUAGE_PACK_PLAN.md §3.3。
 *
 * 本头把原调用点统一别名到**两个运行时指针**，调用点保持原样、无需逐处改动：
 *   si_yuan_black_icon_14 / cn_font_14  ->  (*sdg_ui_font_14)
 *   si_yuan_black_icon_16 / cn_font_16  ->  (*sdg_ui_font_16)
 *
 * 两个指针的**真身**在 components/sdgoods_launcher/src/sdgoods_fontpack.c，
 * 初值 = LVGL 自带的 montserrat（仅 ASCII）⇒ 没有语言包时英文界面与今天逐像素一致；
 * 语言包装好后它们改指向 PSRAM 里的字体对象 ⇒ 中文立即能画。
 *
 * ---------------------------------------------------------------------------
 * 🔴 为什么「编译期别名」可以改成「运行时指针」（正面回应原警告）
 * ---------------------------------------------------------------------------
 * LVGL 字体头里那句「别用运行时赋值」针对的是**写 flash 里的 const 对象**
 * （montserrat / 子集字体都是 `const lv_font_t`，写它会崩）。本做法的关键差别：
 *   · `si_yuan_black_icon_14` 展开成 `(*sdg_ui_font_14)`，于是调用点写的
 *     `&si_yuan_black_icon_14` 取值恰好 `== sdg_ui_font_14`（C 的 `&(*p) == p`）
 *     ⇒ **类型与取值都不变**；
 *   · 变的是**指针本身**（在 .data 段，可写），不是它指向的对象；
 *   · 指向的对象要么是 flash 里的 montserrat（**只读、从不写**），要么是
 *     `lv_font_load()` 返回的 PSRAM 堆对象（可写）—— 两种情况都不写 const 常量。
 * ⇒ 全工程 102 处 `&si_yuan_black_icon_1x` 一行都不用动。
 *
 * ⚠️ 唯一必须跟着改的是 **`LV_FONT_DECLARE(si_yuan_black_icon_1x)`** 那几处声明：
 *    它展开成 `extern const lv_font_t <宏>;`，宏变成解引用后就成了语法错误。
 *    这些声明现由本头下面的 `extern lv_font_t *sdg_ui_font_1x;` 取代
 *    （2026-10-06 已清掉 8 处，散在 ui_launcher.c / ui_app_menu.c / sdgoods_cc.c /
 *      sdgoods_screenshot.c / sdgoods_app_shell.c）。
 *
 * ⚠️ 前提：sdkconfig 必须开启 CONFIG_LV_FONT_MONTSERRAT_14 / _16
 *    (14 出厂已开，16 在此补开)。若未开，`fontpack.c` 里那两行初值编不过 ——
 *    报的是 montserrat 的未定义引用，正是"先把该字号开启"的提示。
 */
#pragma once

#include "lvgl.h"   /* lv_font_t */

extern lv_font_t *sdg_ui_font_14;   /* 真身：components/sdgoods_launcher/src/sdgoods_fontpack.c */
extern lv_font_t *sdg_ui_font_16;

#define si_yuan_black_icon_14  (*sdg_ui_font_14)
#define cn_font_14             (*sdg_ui_font_14)
#define si_yuan_black_icon_16  (*sdg_ui_font_16)
#define cn_font_16             (*sdg_ui_font_16)
