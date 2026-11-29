/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 完整控制中心 profile（从谷仓牧场移植，Apache-2.0）
 * Copyright (c) 2026 深圳希德创新网络有限公司 (SDGOODS)
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * 谷仓牧场 · 平台层「控制中心移植」兼容垫片
 *
 * 背景：控制中心（sdgoods_cc.c）是从启动器工程整份移植过来的，它依赖启动器那版
 * 更新的 BSP。本工程的 BSP 是**更早的分支**（还带着本游戏专用的音频/触摸改动），
 * 不能整体替换。这里只补 CC 真正用到、而本工程缺的那几个符号，实现一律落到
 * 现有驱动能力上，语义与启动器版对齐。
 *
 * 补了 4 个：
 *   sdgoods_touch_get_raw()      —— 触摸原始坐标（CC 的触摸探针页用）
 *   sdgoods_lvgl_send_drain()    —— 等「在途的一帧」落地（本驱动 flush 自带等待 ⇒ 空实现）
 *   sdgoods_lcd_anim_strip/pair/strips —— 整屏条带直写（CC 开合动画用）
 */
#include <stdint.h>
#include <stdbool.h>

#include "esp_log.h"

#include "esp_timer.h"

#include "sdgoods_input.h"
#include "sdgoods_lcd.h"
#include "sdgoods_lvgl.h"

static const char *TAG = "cc-compat";
static uint32_t s_anim_strips;

/* 触摸原始坐标：本驱动不保留传感器 raw（CST816 读出来直接映射成 LVGL 坐标），
 * 这里返回最近一次映射后的点 —— 探针页只用它判断「摸到边缘时坐标有没有到 0/359」，
 * 两者在本硬件上是一一对应的（无额外裁边）。 */
void sdgoods_touch_get_raw(uint16_t *x, uint16_t *y)
{
    lv_point_t p = { 0, 0 };
    sdgoods_touch_get_point(&p);
    if (x) {
        *x = (uint16_t)p.x;
    }
    if (y) {
        *y = (uint16_t)p.y;
    }
}

/* 本工程的 flush 是「提交 DMA 后必须等完成信号才返回」的（sdgoods_lcd_draw_bitmap_safe
 * 内部等），LVGL 线程返回时屏上已经落地 ⇒ 没有在途帧可等。留成空实现，
 * 语义上等价于启动器那版的「最多等 100ms」。 */
void sdgoods_lvgl_send_drain(void)
{
}

/* 条带直写：src 是 (y2-y1) 行 × 360 列的 RGB565，写到屏 y1..y2-1。
 * 用现有 draw_bitmap_safe（坐标右开）即可，它内部有一次完整的 SPI 传输等待。 */
static bool anim_write(int y1, int y2, const void *src)
{
    if (!src || y1 < 0 || y2 > 360 || y2 <= y1) {
        return false;
    }
    esp_err_t err = sdgoods_lcd_draw_bitmap_safe(0, y1, 360, y2, src);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "anim strip %d..%d failed: %s", y1, y2, esp_err_to_name(err));
        return false;
    }
    s_anim_strips++;
    return true;
}

bool sdgoods_lcd_anim_strip(int y1, int y2, const void *src)
{
    return anim_write(y1, y2, src);
}

/* 一帧写两块（来源不同）。本实现分两次写：启动器那版靠"只等一次 TE"省时间，
 * 本驱动没有 TE 门控，分两次写最多多等一次传输，动画观感不受影响。 */
bool sdgoods_lcd_anim_pair(int ay1, int ay2, const void *a,
                           int by1, int by2, const void *b)
{
    bool ok = true;
    if (ay2 > ay1) {
        ok = anim_write(ay1, ay2, a) && ok;
    }
    if (by2 > by1) {
        ok = anim_write(by1, by2, b) && ok;
    }
    return ok;
}

uint32_t sdgoods_lcd_anim_strips(void)
{
    return s_anim_strips;
}

/* 用户是否"正在操作"（启动器的 sdgoods_ui_interactive 契约）：
 * 手指按住，或松手后 400ms 内都算 —— 覆盖弹窗动效与滚动惯性。
 * slot_manifest 的预擦分块用它做让路判据（本工程只读槽表、不装包，实际不会走到）。 */
bool sdgoods_ui_interactive(void)
{
    if (sdgoods_touch_get_state() == LV_INDEV_STATE_PRESSED) {
        return true;
    }
    const int64_t idle_ms = esp_timer_get_time() / 1000 - sdgoods_touch_last_press_ms();
    return idle_ms < 400;
}
