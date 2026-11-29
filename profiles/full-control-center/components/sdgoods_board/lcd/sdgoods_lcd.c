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

#include "sdgoods_lcd.h"
#include "lvgl.h"

#include <string.h>   /* memcpy：弹跳带逐带拷贝 */
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "soc/soc_caps.h"
#if CONFIG_SPIRAM && SOC_CACHE_WRITEBACK_SUPPORTED
#include "esp_cache.h"
#endif
#include "sdkconfig.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_timer.h"

static const char *TAG = "lcd";

esp_lcd_panel_handle_t panel_handle;
static SemaphoreHandle_t s_panel_mutex;
static SemaphoreHandle_t s_spi_color_done_sem;
static ledc_channel_config_t s_ledc_ch;
static bool s_backlight_ready;
static uint8_t s_backlight_pct;

/* 异步 LVGL flush 完成回调需要通知 LVGL 哪块已刷好；由 sdgoods_lvgl 在 drv 注册后赋值。
 * 注意：开机清屏(lcd_clear_black)调用 draw_bitmap_safe 时本指针尚为 NULL，
 * 故其完成只会给同步信号量、不会误触发 lv_disp_flush_ready。 */
static lv_disp_drv_t *s_lvgl_drv = NULL;

/* ---- 刷屏健康统计（2026-10-01「下载时花屏」排查探针）------------------
 * 背景：spi_master 为每片 4092B 分片在【内部 DMA 堆】上临时 malloc 一块弹跳缓冲
 * （S3 的 PSRAM 不在 SOC_DMA_LOW..HIGH 窗口内 ⇒ esp_ptr_dma_capable()==false
 *  ⇒ 必弹跳）。而下载/网络突发期内部堆会被 TLS/Wi-Fi 挤到只剩 ~20 KB，
 *  最大连续块随时可能跌破 4096 ⇒ 分片分配失败 ⇒ 该片画面被丢（花屏）。
 * 这里把「成功与否」之外的过程量都记下来：重试次数（NO_MEM 但 5ms 后拿到了）、
 * 完成信号量等待时长（被 flash 写/其他高优任务拖住的证据）、以及历次刷屏时
 * 看到的最小 dma_largest。`{dma!` 一次读走，不用全程刷日志。 */
static uint32_t s_st_retry;      /* NO_MEM 重试后成功的分片次数（≈「差点花屏」） */
static uint32_t s_st_fail;       /* 重试 12 次仍失败的整块次数（= 真花屏） */
static uint32_t s_st_slow_wait;  /* done 信号量等待 >50ms 的次数 */
static int64_t  s_st_worst_wait_us;
static size_t   s_st_min_dma_largest = SIZE_MAX;   /* 刷屏时见过的最小连续块 */
static int64_t  s_st_last_warn_us;                 /* NO_MEM 告警限流（250ms 一条） */

/* ---- 自有内部 DMA 弹跳带（2026-10-01「下载时花屏」治本）----------------
 * 🔴 为什么必须：S3 的 PSRAM 不在 DMA 窗口（SOC_DMA_LOW..HIGH = 0x3FC88000..0x3FD00000）
 * ⇒ spi_master 对每个 4092B 分片都要【临时 malloc】一块内部 DMA 弹跳缓冲
 * （spi_master.c setup_priv_desc → heap_caps_aligned_alloc(MALLOC_CAP_DMA)）。
 * 下载期间 Wi-Fi 动态 TX/RX 缓冲 + TLS 在同一个堆上反复拿/还，实测把
 * 最大连续块打碎到 **2304B**（free 还有 13KB，但全是碎块）⇒ 每片都 NO_MEM
 * ⇒ 12 次重试仍失败 ⇒ 整帧被丢 = 用户看到的「下载时花屏」（真机 A/B 复现，
 * `{dma!`: retry=348 fail=29 min_dma_largest=2304）。
 * ✅ 治本：刷屏先把画面按「带」拷进**开机就占住、永不释放**的内部 DMA 缓冲，
 *    再从它发起 SPI —— 源在 DMA 窗口内 ⇒ spi_master 直接用，不再向堆要弹跳。
 *    刷屏从此与堆碎片完全无关。开销 = 一次 PSRAM→内部 memcpy（259KB 全屏 ~8ms）。
 * ⚠️ 尺寸 8KB 是权衡：太小（4KB）每屏分带次数翻倍；太大（16KB+）会把下载期
 *    本就只剩 ~13KB 的内部堆进一步挤爆（Wi-Fi 动态缓冲会拿不到）。
 *    若将来改这个值，必须连 `sdgoods_devlink.c` 下载期的 heap_int 数据一起看。 */
#define LCD_FLUSH_BAND_BYTES   8192
static uint8_t *s_band = NULL;
/* 🔴 2026-10-01 晚「下载慢 + 花屏」二次定案：**带尺寸必须能降级**。
 * 起因：A/B 调试把弹跳带 free 掉之后再也分配不回来 —— 下载期内部 DMA 的
 * **最大连续块只剩 3072~6144 B**（`{dma!` 实测 min_dma_largest=3072），
 * 而旧代码只认 8192 这一个尺寸 ⇒ 拿不到就静默退回老路 ⇒ 屏又花了。
 * 带的作用只是「让源地址落在 DMA 窗口内」，**尺寸大小不影响有效性**，
 * 只影响分带次数（带越小、一次刷屏的 SPI 调用次数越多，memcpy 总量不变）。
 * ⇒ 改成 8192 → 4096 → 2048 → 1024 逐级降级，**宁可多分几次带也不能裸奔**。
 * 拿到多大记在 s_band_bytes，供 `{dma!` 观察（`band=` 一行）。 */
static size_t s_band_bytes = 0;
/* 运行时开关（调试键 `{band0!` / `{band1!`，见 launcher_main.c）。
 * 为什么要有：**下载吞吐 A/B** 必须能在同一台设备、同一条链路上来回切。
 * 2026-10-01 晚间用户报「下载好慢」，而弹跳带常驻占 8KB 内部 DMA ——
 * Wi-Fi 的动态 RX/TX 缓冲也在同一块堆上，两者是不是在抢，只能当场切换才测得出。
 * ⚠️ 关掉时**必须把缓冲 free 掉**才算还原旧布局（否则那 8KB 还占着，A/B 无意义）。
 * 关掉后刷屏回落到直接从 PSRAM 发（= 会花屏的老路），**只用于测速对照**。 */
static bool s_band_on = true;

void sdgoods_lcd_band_enable(bool on)
{
    if (on == s_band_on) {
        return;
    }
    if (s_panel_mutex && xSemaphoreTake(s_panel_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
        s_band_on = on;
        if (!on && s_band) {
            heap_caps_free(s_band);
            s_band = NULL;
            s_band_bytes = 0;
        }
        xSemaphoreGive(s_panel_mutex);
    } else {
        s_band_on = on;      /* 拿不到锁：退而求其次只切标志（调试路径，够用） */
    }
    ESP_LOGW(TAG, "flush band %s (dma_largest=%u free=%u)",
             s_band_on ? "ON" : "OFF",
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
}

size_t sdgoods_lcd_band_bytes(void)
{
    return s_band_bytes;      /* 0 = 还没分配到（或已被关掉），刷屏走在老路上 */
}

/* 单带发送（含 NO_MEM 重试 + done 信号量等待 + 统计）。调用方必须已持 s_panel_mutex。 */
static esp_err_t draw_one_locked(int x1, int y1, int x2, int y2, const void *color_data)
{
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < 12; i++) {
        err = esp_lcd_panel_draw_bitmap(panel_handle, x1, y1, x2, y2, color_data);
        if (err == ESP_OK) {
            /* 同步等待本次传输真正完成（on_color_trans_done 仅在最后一个分片完成时给信号量）。
             * 关键：保证任意时刻只有“本事务”在飞，DMA 描述符池不会被整屏连续刷新的
             * 多个事务同时占满 -> 否则 setup_priv_desc 分配描述符失败返回 NO_MEM，
             * 整块区域被丢弃，表现为固定的水平黑带。 */
            if (s_spi_color_done_sem) {
                const int64_t tw0 = esp_timer_get_time();
                (void)xSemaphoreTake(s_spi_color_done_sem, 0);   /* 先清空可能残留的旧信号 */
                if (xSemaphoreTake(s_spi_color_done_sem, pdMS_TO_TICKS(500)) != pdTRUE) {
                    ESP_LOGW(TAG, "draw_bitmap done sem timeout x:%d y:%d", x1, y1);
                }
                const int64_t tw = esp_timer_get_time() - tw0;
                if (tw > s_st_worst_wait_us) {
                    s_st_worst_wait_us = tw;
                }
                if (tw > 50000) {
                    s_st_slow_wait++;
                }
            }
            break;
        }
        if (err == ESP_ERR_NO_MEM) {
            /* 描述符池/队列暂满：让出 CPU 让 SPI DMA 把已排队事务跑完、腾出资源，再重试 */
            s_st_retry++;
            const int64_t now = esp_timer_get_time();
            if (now - s_st_last_warn_us > 250000) {   /* 限流：花屏高发期每 250ms 至多一条 */
                s_st_last_warn_us = now;
                ESP_LOGW(TAG, "draw_bitmap NO_MEM retry (bounce alloc tight) dma_largest=%u free=%u",
                         (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL),
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
            }
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        ESP_LOGW(TAG, "draw_bitmap retry %d x:%d y:%d w:%d h:%d err=0x%x",
                 i, x1, y1, x2 - x1, y2 - y1, err);
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    return err;
}

void sdgoods_lcd_flush_stats(uint32_t *retry, uint32_t *fail, uint32_t *slow_wait,
                             uint32_t *worst_wait_ms, size_t *min_dma_largest)
{
    if (retry)           *retry           = s_st_retry;
    if (fail)            *fail            = s_st_fail;
    if (slow_wait)       *slow_wait       = s_st_slow_wait;
    if (worst_wait_ms)   *worst_wait_ms   = (uint32_t)(s_st_worst_wait_us / 1000);
    if (min_dma_largest) *min_dma_largest = (s_st_min_dma_largest == SIZE_MAX) ? 0
                                                                          : s_st_min_dma_largest;
}

void sdgoods_lcd_set_lvgl_drv(lv_disp_drv_t *drv)
{
    s_lvgl_drv = drv;
}

#include "st77916_vendor_init.inc"

static bool on_color_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *edata, void *ctx)
{
    (void)io;
    (void)edata;
    (void)ctx;
    BaseType_t hp = pdFALSE;
    /* 异步 LVGL flush：本块 DMA 完成，通知 LVGL 释放该缓冲给下次渲染
     * （此刻 CPU 已并行渲染另一块，渲染与传输重叠 -> 无串行卡顿）。 */
    if (s_lvgl_drv) {
        lv_disp_flush_ready(s_lvgl_drv);
        hp = pdTRUE;
    }
    /* 同步调用方（如开机清屏）等待完成信号 */
    if (s_spi_color_done_sem) {
        xSemaphoreGiveFromISR(s_spi_color_done_sem, &hp);
    }
    return hp == pdTRUE;
}

void sdgoods_lcd_apply_vendor_madctl(void)
{
    if (!panel_handle) {
        return;
    }
    esp_err_t err = esp_lcd_panel_st77916_set_madctl(panel_handle, BOARD_ST77916_VENDOR_MADCTL);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "MADCTL 0x%02x: %s", BOARD_ST77916_VENDOR_MADCTL, esp_err_to_name(err));
    }
}

esp_err_t sdgoods_lcd_draw_bitmap_safe(int x1, int y1, int x2, int y2, const void *color_data)
{
    if (!panel_handle || !color_data) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_panel_mutex) {
        s_panel_mutex = xSemaphoreCreateMutex();
    }
    if (!s_spi_color_done_sem) {
        s_spi_color_done_sem = xSemaphoreCreateBinary();
    }
    if (xSemaphoreTake(s_panel_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    /* 采样点：每次真实刷屏都记一次当时的最大连续块（ silent，只在变小时更新） */
    {
        const size_t dl = heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        if (dl < s_st_min_dma_largest) {
            s_st_min_dma_largest = dl;
        }
    }

    esp_err_t err;
    if (esp_ptr_external_ram(color_data) && s_band_on) {
        /* PSRAM 源：走**自有弹跳带**（见上方 LCD_FLUSH_BAND_BYTES 的说明）。
         * 带 = 若干整行，逐带 memcpy（CPU 读 PSRAM 走 cache，与 LVGL 刚写完的
         * 脏行天然一致，无需 C2M 回写）→ 从内部缓冲发起 SPI → 等本带完成。 */
        if (!s_band) {
            /* 逐级降级（理由见 s_band_bytes 处的留档）：下载期连续块可能只剩
             * 3~6KB，只认 8192 会拿不到而退回老路（= 花屏）。 */
            static const size_t k_try[] = { LCD_FLUSH_BAND_BYTES, 4096, 2048, 1024 };
            for (size_t t = 0; t < sizeof(k_try) / sizeof(k_try[0]); t++) {
                s_band = heap_caps_aligned_alloc(32, k_try[t],
                                                 MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
                if (s_band) {
                    s_band_bytes = k_try[t];
                    if (k_try[t] != LCD_FLUSH_BAND_BYTES) {
                        ESP_LOGW(TAG, "flush band degraded: %u -> %u B (dma_largest=%u)",
                                 (unsigned)LCD_FLUSH_BAND_BYTES, (unsigned)k_try[t],
                                 (unsigned)heap_caps_get_largest_free_block(
                                     MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
                    }
                    break;
                }
            }
            if (!s_band) {
                ESP_LOGW(TAG, "flush band alloc failed (down to 1024) -> fallback to direct draw");
            }
        }
        if (s_band) {
            const size_t row_bytes = (size_t)(x2 - x1) * 2u;
            int rows_per_band = (int)(s_band_bytes / row_bytes);
            if (rows_per_band < 1) {
                rows_per_band = 1;   /* 防御：带小到装不下一行时退化为逐行 */
            }
            err = ESP_OK;
            int y = y1;
            while (y < y2) {
                int rows = y2 - y;
                if (rows > rows_per_band) {
                    rows = rows_per_band;
                }
                memcpy(s_band,
                       (const uint8_t *)color_data + (size_t)(y - y1) * row_bytes,
                       (size_t)rows * row_bytes);
                err = draw_one_locked(x1, y, x2, y + rows, s_band);
                if (err != ESP_OK) {
                    break;
                }
                y += rows;
            }
        } else {
            /* 弹跳带都没拿到（极端）：退回老路 —— 直接从 PSRAM 发，靠 spi_master
             * 自己 malloc 弹跳（就是会花屏的那条路，仅作兜底不失败）。 */
#if CONFIG_SPIRAM && SOC_CACHE_WRITEBACK_SUPPORTED
            const size_t bytes = (size_t)(x2 - x1) * (size_t)(y2 - y1) * sizeof(uint16_t);
            (void)esp_cache_msync((void *)color_data, bytes,
                                  ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
#endif
            err = draw_one_locked(x1, y1, x2, y2, color_data);
        }
    } else {
        /* 内部 RAM 源（回退绘制缓冲模式）：本就在 DMA 窗口内，直接发。
         * ⚠️ `s_band_on == false`（A/B 对照）时 PSRAM 源也会走到这里 ——
         *    CPU 刚写过的脏行还在 cache 里，SPI DMA 从 PSRAM 直接读会读到旧内容
         *    ⇒ 必须先 C2M 回写，否则「关弹跳带」这一支本身就是错的（画面脏）。 */
#if CONFIG_SPIRAM && SOC_CACHE_WRITEBACK_SUPPORTED
        if (esp_ptr_external_ram(color_data)) {
            const size_t bytes = (size_t)(x2 - x1) * (size_t)(y2 - y1) * sizeof(uint16_t);
            (void)esp_cache_msync((void *)color_data, bytes,
                                  ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
        }
#endif
        err = draw_one_locked(x1, y1, x2, y2, color_data);
    }
    if (err != ESP_OK) {
        s_st_fail++;
        ESP_LOGE(TAG, "draw_bitmap FAILED x:%d y:%d w:%d h:%d err=0x%x ext=%d bytes=%d",
                 x1, y1, x2 - x1, y2 - y1, err,
                 (int)esp_ptr_external_ram(color_data),
                 (int)((size_t)(x2 - x1) * (size_t)(y2 - y1) * 2));
        /* 诊断：弹跳缓冲分配失败时报告内部 DMA 堆的真实余量，用来确定
         * LCD_SPI_MAX_TRANSFER_SIZE × LCD_SPI_TRANS_QUEUE_SZ 该压到多少。
         * 判据：largest_free 必须大于分片字节数，否则每一片都必然失败
         * （只降队列深度是没用的 —— 在途事务少不等于单块能拿到）。 */
        ESP_LOGE(TAG, "  internal DMA largest_free=%u bytes free=%u bytes (chunk=%d x queue=%d)",
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL),
                 (int)LCD_SPI_MAX_TRANSFER_SIZE, (int)LCD_SPI_TRANS_QUEUE_SZ);
    }
    xSemaphoreGive(s_panel_mutex);
    return err;
}

static void backlight_init(void)
{
    if (s_backlight_ready) {
        return;
    }
    ledc_timer_config_t timer = {
        .duty_resolution = LEDC_TIMER_13_BIT,
        .freq_hz = 5000,
        .speed_mode = LEDC_LS_MODE,
        .timer_num = LEDC_HS_TIMER,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer));

    s_ledc_ch.gpio_num = BOARD_LCD_GPIO_BACKLIGHT;
    s_ledc_ch.speed_mode = LEDC_LS_MODE;
    s_ledc_ch.channel = LEDC_HS_CH0_CHANNEL;
    s_ledc_ch.intr_type = LEDC_INTR_DISABLE;
    s_ledc_ch.timer_sel = LEDC_HS_TIMER;
    s_ledc_ch.duty = 0;
    s_ledc_ch.hpoint = 0;
#if defined(BOARD_LCD_BACKLIGHT_LEDC_INVERT) && BOARD_LCD_BACKLIGHT_LEDC_INVERT
    s_ledc_ch.flags.output_invert = 1;
#endif
    ESP_ERROR_CHECK(ledc_channel_config(&s_ledc_ch));
    s_backlight_ready = true;
}

void sdgoods_lcd_set_backlight(uint8_t light)
{
    if (!s_backlight_ready) {
        backlight_init();
    }
    if (light > 100) {
        light = 100;
    }
    s_backlight_pct = light;
    uint32_t duty = (LEDC_MAX_Duty * light) / 100;
    ESP_ERROR_CHECK(ledc_set_duty(s_ledc_ch.speed_mode, s_ledc_ch.channel, duty));
    ESP_ERROR_CHECK(ledc_update_duty(s_ledc_ch.speed_mode, s_ledc_ch.channel));
}

uint8_t sdgoods_lcd_get_backlight(void)
{
    return s_backlight_pct;
}

static void lcd_pow_on(void)
{
#if BOARD_LCD_POW_EN_GPIO >= 0
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << BOARD_LCD_POW_EN_GPIO,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&cfg);
    gpio_set_level(BOARD_LCD_POW_EN_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
#endif
}

static void lcd_hw_reset(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << BOARD_LCD_GPIO_RST,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&cfg);
    gpio_set_level(BOARD_LCD_GPIO_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(BOARD_LCD_GPIO_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(50));
}

static int lcd_qspi_bus_init(void)
{
#if CONFIG_IDF_TARGET_ESP32S3
    const int pins[] = {
        BOARD_LCD_SPI_IO_SCK, BOARD_LCD_SPI_IO_DATA0, BOARD_LCD_SPI_IO_DATA1,
        BOARD_LCD_SPI_IO_DATA2, BOARD_LCD_SPI_IO_DATA3, BOARD_LCD_SPI_IO_CS,
    };
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        if (pins[i] >= 0) {
            gpio_reset_pin((gpio_num_t)pins[i]);
        }
    }
#endif

    spi_bus_config_t bus = {
        .data0_io_num = BOARD_LCD_SPI_IO_DATA0,
        .data1_io_num = BOARD_LCD_SPI_IO_DATA1,
        .sclk_io_num = BOARD_LCD_SPI_IO_SCK,
        .data2_io_num = BOARD_LCD_SPI_IO_DATA2,
        .data3_io_num = BOARD_LCD_SPI_IO_DATA3,
        .data4_io_num = -1,
        .data5_io_num = -1,
        .data6_io_num = -1,
        .data7_io_num = -1,
        .max_transfer_sz = LCD_SPI_MAX_TRANSFER_SIZE,
        .flags = SPICOMMON_BUSFLAG_MASTER,
    };
    if (spi_bus_initialize(LCD_SPI_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize failed");
        return 0;
    }

    esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = BOARD_LCD_SPI_IO_CS,
        .dc_gpio_num = -1,
        .spi_mode = LCD_SPI_MODE,
        .pclk_hz = BOARD_LCD_SPI_PCLK_HZ,
        .trans_queue_depth = LCD_SPI_TRANS_QUEUE_SZ,
        .lcd_cmd_bits = LCD_SPI_CMD_BITS,
        .lcd_param_bits = LCD_SPI_PARAM_BITS,
        .flags = {
            .quad_mode = 1,
        },
    };
    esp_lcd_panel_io_handle_t io = NULL;
    if (esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_SPI_HOST, &io_cfg, &io) != ESP_OK) {
        ESP_LOGE(TAG, "panel_io failed");
        return 0;
    }

    if (!s_spi_color_done_sem) {
        s_spi_color_done_sem = xSemaphoreCreateBinary();
    }
    esp_lcd_panel_io_callbacks_t cbs = { .on_color_trans_done = on_color_done };
    (void)esp_lcd_panel_io_register_event_callbacks(io, &cbs, NULL);

    st77916_vendor_config_t vendor = {
        .init_cmds = vendor_specific_init_vendor,
        .init_cmds_size = sizeof(vendor_specific_init_vendor) / sizeof(vendor_specific_init_vendor[0]),
        .flags = {
            .use_qspi_interface = 1,
            .init_madctl_valid = 1,
        },
        .init_madctl = BOARD_ST77916_VENDOR_MADCTL,
    };
    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = BOARD_LCD_GPIO_RST,
        .rgb_ele_order = BOARD_LCD_RGB_ORDER_BGR ? LCD_RGB_ELEMENT_ORDER_BGR : LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = LCD_COLOR_BITS,
        .vendor_config = &vendor,
    };
    if (esp_lcd_new_panel_st77916(io, &panel_cfg, &panel_handle) != ESP_OK) {
        ESP_LOGE(TAG, "new_panel_st77916 failed");
        return 0;
    }

    esp_lcd_panel_reset(panel_handle);
    esp_lcd_panel_init(panel_handle);
    sdgoods_lcd_apply_vendor_madctl();
    esp_lcd_panel_disp_on_off(panel_handle, true);
    return 1;
}

static void lcd_clear_black(void)
{
    const size_t pixels = (size_t)LCD_WIDTH * LCD_HEIGHT;
    uint16_t *buf = heap_caps_malloc(pixels * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (!buf) {
        return;
    }
    for (size_t i = 0; i < pixels; i++) {
        buf[i] = 0;
    }
#if CONFIG_SPIRAM && SOC_CACHE_WRITEBACK_SUPPORTED
    (void)esp_cache_msync(buf, pixels * sizeof(uint16_t),
                          ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
#endif
    (void)sdgoods_lcd_draw_bitmap_safe(0, 0, LCD_WIDTH, LCD_HEIGHT, buf);
    heap_caps_free(buf);
}

void sdgoods_lcd_init_panel(void)
{
    lcd_pow_on();
    lcd_hw_reset();
    if (!lcd_qspi_bus_init()) {
        ESP_LOGE(TAG, "LCD init failed");
        return;
    }
    lcd_clear_black();
    backlight_init();
    sdgoods_lcd_set_backlight(0);
}
