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

#include "sdgoods_audio.h"

#include <stdint.h>
#include <string.h>
#include <math.h>

#include "board_pins.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define RATE_HZ      16000u
#define SAMPLES      (RATE_HZ * AUDIO_RECPLAY_SEC)
#define MIC_SHIFT    14
#define PLAY_VOL     70
#define WARMUP_MS    200
#define PREFILL_MS   80
#define PA_SETTLE_MS 50
#define TAIL_MS      60
#define HPF_A_Q15    31800
#define NORM_RMS     3500
#define LEVEL_SKIP_MS 300
#define FADE_MS      60
#define GAIN_Q10_MAX (2 << 10)

static int16_t *s_pcm;
static size_t s_pcm_n;
static i2s_chan_handle_t s_rx;
static i2s_chan_handle_t s_tx;
static bool s_rx_on;
static bool s_tx_on;
static volatile bool s_abort;
static bool s_ready;
static int32_t s_mic_raw[512];
static int16_t s_spk_stereo[512];
static int16_t s_silence[128];

/* ---------------------------------------------------------------------------
 * BGM（背景音乐）循环 + 拍翅音效（SFX）
 * ------------------------------------------------------------------------- */
#define BGM_RATE      16000u
#define BGM_BEAT_MS   200u
#define BGM_NOTES     16
#define BGM_FLAP_MS   120u
#define BGM_FADE_STEPS 4u   /* 淡出块数：每块 256 帧 @16kHz ≈ 16ms，共约 64ms */

static int16_t     *s_bgm;          /* 预生成的 BGM 立体声 PCM（循环播放） */
static size_t       s_bgm_frames;   /* 帧数（每帧 = 2 个 int16） */
static TaskHandle_t s_bgm_task;
static bool                s_bgm_run;
static audio_bgm_theme_t   s_bgm_theme = AUDIO_BGM_THEME_DEFAULT;
static volatile bool       s_bgm_fade_req;  /* 请求渐出（由 sdgoods_audio_bgm_stop 设置） */
static volatile bool s_bgm_stopped;   /* BGM 任务已完全退出（PA/SPK 已关、I2S 空闲） */
/* 音效：一条短音符序列（每项自带起止频率、时长、幅度）。
 * 用序列而不是单音，金币的「叮—叮」和升级的三连音才有层次；
 * 起振/收尾都走 5ms 斜坡，避免触发瞬间的阶跃爆音（见工程红线）。 */
typedef struct {
    float    f0, f1;
    uint16_t ms;
    uint16_t amp;
} sfx_note_t;

static const sfx_note_t k_sfx_flap[]  = { { 500.0f, 1000.0f, 120, 6500 } };
static const sfx_note_t k_sfx_coin[]  = { { 880.0f, 1320.0f, 55, 7000 },
                                          { 1320.0f, 1760.0f, 85, 5200 } };
static const sfx_note_t k_sfx_plant[] = { { 340.0f, 190.0f, 55, 4200 } };
static const sfx_note_t k_sfx_level[] = { { 523.25f, 523.25f, 75, 6000 },
                                          { 659.25f, 659.25f, 75, 6000 },
                                          { 783.99f, 783.99f, 110, 6400 } };

static const sfx_note_t *s_sfx_seq;
static int   s_sfx_cnt;
static int   s_sfx_idx;
static volatile int s_sfx_rem;   /* 当前音符剩余采样数（>0 时混音） */
static int   s_sfx_len;          /* 当前音符总采样数（算包络用） */
static float s_sfx_ph;

/* 录音版 BGM：32.6 秒循环 PCM（16kHz 单声道 int16），由 CMake EMBED_FILES 嵌入 flash。
 * 🔴 不能只做 gen_bgm —— 那是"平台自己合成的小曲"，用户要的是从 mp4 里挑出来的这首。 */
extern const uint8_t bgm_loop_pcm_start[] asm("_binary_bgm_loop_pcm_start");
extern const uint8_t bgm_loop_pcm_end[]   asm("_binary_bgm_loop_pcm_end");

static bool         s_bgm_file;     /* true = 播放 flash 里的 PCM（PASTORAL_LOOP），不走 gen_bgm */
static bool         s_spk_inited;   /* 扬声器硬件（PA GPIO + I2S 通道）是否已初始化 */
/* 全局音量（0~100）。**默认 20%**（用户 2026-11-26 指定）：
 * 这是「NVS 里没有记录」时的出厂值（清数据后第一次开机就是它），
 * 用户在控制中心调过之后以 NVS 为准，不会被这里覆盖。 */
static volatile int s_vol_pct = 20;

/* 运行时压限（0~100，100=不压）：在 s_vol_pct 之上再乘一次，只影响混音输出。
 * 省电策略用它，**不能**改成直接 set_volume —— 那个值会被 cc_settings_save()
 * 当成用户偏好写进 NVS（见 sdgoods_audio.h 的说明）。 */
static volatile int s_duck_pct = 100;

/* 三套 8-bit 风格旋律；lead = 主旋律，bass = 低音伴奏 */
static const float g_flappy_lead_f[BGM_NOTES] = {
    329.63f, 392.00f, 523.25f, 392.00f,
    329.63f, 440.00f, 523.25f, 440.00f,
    293.66f, 392.00f, 493.88f, 392.00f,
    523.25f, 392.00f, 329.63f, 523.25f
};
static const float g_flappy_bass_f[BGM_NOTES] = {
    130.81f, 196.00f, 130.81f, 196.00f,
    130.81f, 196.00f, 130.81f, 196.00f,
    130.81f, 196.00f, 130.81f, 196.00f,
    130.81f, 196.00f, 130.81f, 196.00f
};

/* 飞机：E 小调激昂上行 */
static const float g_plane_lead_f[BGM_NOTES] = {
    329.63f, 329.63f, 392.00f, 440.00f,
    493.88f, 493.88f, 440.00f, 392.00f,
    659.25f, 587.33f, 493.88f, 440.00f,
    392.00f, 440.00f, 493.88f, 659.25f
};
static const float g_plane_bass_f[BGM_NOTES] = {
    82.41f, 123.47f, 82.41f, 123.47f,
    82.41f, 123.47f, 82.41f, 123.47f,
    82.41f, 123.47f, 82.41f, 123.47f,
    82.41f, 123.47f, 82.41f, 123.47f
};

/* 俄罗斯方块：Korobeiniki 经典片段简化 */
static const float g_tetris_lead_f[BGM_NOTES] = {
    329.63f, 246.94f, 261.63f, 293.66f,
    261.63f, 246.94f, 220.00f, 220.00f,
    261.63f, 329.63f, 293.66f, 261.63f,
    246.94f, 261.63f, 293.66f, 329.63f
};
static const float g_tetris_bass_f[BGM_NOTES] = {
    82.41f, 82.41f, 82.41f, 82.41f,
    82.41f, 82.41f, 82.41f, 82.41f,
    65.41f, 65.41f, 65.41f, 65.41f,
    65.41f, 65.41f, 65.41f, 65.41f
};

/* 农场：C 大调五声音阶，田园轻快；低音走 C-G 的根音摆动 */
static const float g_farm_lead_f[BGM_NOTES] = {
    523.25f, 659.25f, 783.99f, 659.25f,
    880.00f, 783.99f, 659.25f, 587.33f,
    523.25f, 587.33f, 659.25f, 783.99f,
    880.00f, 783.99f, 659.25f, 523.25f
};
static const float g_farm_bass_f[BGM_NOTES] = {
    130.81f, 196.00f, 130.81f, 196.00f,
    174.61f, 196.00f, 174.61f, 196.00f,
    130.81f, 196.00f, 130.81f, 196.00f,
    174.61f, 196.00f, 130.81f, 130.81f
};

/* 田园慢板：C 大调五声音阶，**每个音站两拍**（16 拍只走 8 个音），音区压在 C4~A4。
 * 用户 2026-11-26："背景音乐换一首舒缓一点的" —— 上一版 420ms/拍、音区到 C5~A5，
 * 听起来仍像轻快的八音盒；这版 520ms/拍 + 低八度 + 长包络，才是"慢慢铺开"的慢板。
 * 低音每 4 拍换根音，走 C-Am-F-G。 */
static const float g_pastoral_lead_f[BGM_NOTES] = {
    261.63f, 261.63f, 329.63f, 329.63f,   /* C4 C4 | E4 E4 */
    392.00f, 392.00f, 329.63f, 329.63f,   /* G4 G4 | E4 E4 */
    293.66f, 293.66f, 349.23f, 349.23f,   /* D4 D4 | F4 F4 */
    440.00f, 440.00f, 392.00f, 392.00f    /* A4 A4 | G4 G4 */
};
static const float g_pastoral_bass_f[BGM_NOTES] = {
    130.81f, 130.81f, 130.81f, 130.81f,   /* C3 */
    110.00f, 110.00f, 110.00f, 110.00f,   /* A2 */
     87.31f,  87.31f,  87.31f,  87.31f,   /* F2 */
     98.00f,  98.00f,  98.00f,  98.00f    /* G2 */
};

static void pa_set(bool on)
{
    const int want = on ? BOARD_AUDIO_PA_EN_ACTIVE_LEVEL : (1 - BOARD_AUDIO_PA_EN_ACTIVE_LEVEL);
    gpio_set_level(BOARD_AUDIO_PA_EN_GPIO, want);
}

/* 功放使能策略：仅当「BGM 正在播放」且「音量 > 0」时才开功放；
 * 否则关功放。这样「声音关了（vol=0）但 BGM 仍在跑」时不会把
 * DAC/I2S 的静音底噪放大出来（用户反馈：静音后仍有杂音）。 */
static void pa_apply(void)
{
    pa_set(s_bgm_run && s_vol_pct > 0);
}

static inline int16_t sat16(int32_t s)
{
    if (s > 32767) {
        return 32767;
    }
    if (s < -32768) {
        return -32768;
    }
    return (int16_t)s;
}

static void rf_quiet_for_mic(bool quiet)
{
    /* 本固件已裁掉 Wi-Fi/BLE（DOODLEPLANE 单应用固件，不联网），
     * 原来这里会在录音前后 stop/start Wi-Fi 以降低射频噪声；现在没有射频可关，
     * 保持空实现即可。⚠️ 别把 esp_wifi_stop/start 加回来：组件已不参与链接。 */
    (void)quiet;
}

static int32_t isqrt64(int64_t x)
{
    if (x <= 0) {
        return 0;
    }
    int64_t y = x;
    for (int k = 0; k < 10; k++) {
        y = (y + x / y) / 2;
        if (y <= 0) {
            return 0;
        }
    }
    return (int32_t)y;
}

static esp_err_t mic_ensure(void)
{
    if (s_rx) {
        return ESP_OK;
    }
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    chan.auto_clear = true;
    chan.dma_desc_num = 8;
    chan.dma_frame_num = 256;
    esp_err_t err = i2s_new_channel(&chan, NULL, &s_rx);
    if (err != ESP_OK) {
        return err;
    }
    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(RATE_HZ),
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = GPIO_NUM_NC,
            .bclk = BOARD_MIC_I2S_GPIO_BCLK,
            .ws = BOARD_MIC_I2S_GPIO_WS,
            .dout = GPIO_NUM_NC,
            .din = BOARD_MIC_I2S_GPIO_DIN,
            .invert_flags = { false, false, false },
        },
    };
    std.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
    err = i2s_channel_init_std_mode(s_rx, &std);
    if (err != ESP_OK) {
        i2s_del_channel(s_rx);
        s_rx = NULL;
        return err;
    }
    return ESP_OK;
}

static esp_err_t spk_ensure(void)
{
    if (s_tx) {
        return ESP_OK;
    }
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan.auto_clear = true;
    chan.dma_desc_num = 6;
    chan.dma_frame_num = 240;
    esp_err_t err = i2s_new_channel(&chan, &s_tx, NULL);
    if (err != ESP_OK) {
        return err;
    }
    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(RATE_HZ),
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BOARD_SPK_I2S_GPIO_MCLK,
            .bclk = BOARD_SPK_I2S_GPIO_BCLK,
            .ws = BOARD_SPK_I2S_GPIO_WS,
            .dout = BOARD_SPK_I2S_GPIO_DOUT,
            .din = GPIO_NUM_NC,
            .invert_flags = { false, false, false },
        },
    };
    std.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_384;
    err = i2s_channel_init_std_mode(s_tx, &std);
    if (err != ESP_OK) {
        i2s_del_channel(s_tx);
        s_tx = NULL;
        return err;
    }
    return ESP_OK;
}

static void mic_set(bool on)
{
    if (!s_rx || s_rx_on == on) {
        return;
    }
    if (on) {
        (void)i2s_channel_enable(s_rx);
    } else {
        (void)i2s_channel_disable(s_rx);
    }
    s_rx_on = on;
}

static void spk_set(bool on)
{
    if (!s_tx || s_tx_on == on) {
        return;
    }
    if (on) {
        (void)i2s_channel_enable(s_tx);
    } else {
        (void)i2s_channel_disable(s_tx);
    }
    s_tx_on = on;
}

static void write_silence_ms(uint32_t ms)
{
    if (!s_tx_on || ms == 0) {
        return;
    }
    memset(s_silence, 0, sizeof(s_silence));
    const size_t frames = (RATE_HZ * ms) / 1000u;
    size_t left = frames;
    while (left > 0 && !s_abort) {
        size_t n = left > 64 ? 64 : left;
        size_t bw = 0;
        /* timeout 单位是**毫秒**（不是 tick）；套 pdMS_TO_TICKS 在 HZ=100 下会压成 20ms */
        (void)i2s_channel_write(s_tx, s_silence, n * 2 * sizeof(int16_t), &bw, 200);
        left -= n;
    }
}

static void pcm_remove_dc(void)
{
    if (s_pcm_n == 0) {
        return;
    }
    int64_t sum = 0;
    for (size_t i = 0; i < s_pcm_n; i++) {
        sum += s_pcm[i];
    }
    const int16_t dc = (int16_t)(sum / (int64_t)s_pcm_n);
    if (dc == 0) {
        return;
    }
    for (size_t i = 0; i < s_pcm_n; i++) {
        s_pcm[i] = sat16((int32_t)s_pcm[i] - dc);
    }
}

static void pcm_hpf(void)
{
    if (s_pcm_n == 0) {
        return;
    }
    int32_t x1 = s_pcm[0];
    int32_t y1 = 0;
    s_pcm[0] = 0;
    for (size_t i = 1; i < s_pcm_n; i++) {
        const int32_t x0 = s_pcm[i];
        const int32_t y0 = (HPF_A_Q15 * (y1 + x0 - x1)) >> 15;
        s_pcm[i] = sat16(y0);
        x1 = x0;
        y1 = y0;
    }
}

static void pcm_normalize_body(void)
{
    size_t skip = (RATE_HZ * LEVEL_SKIP_MS) / 1000u;
    if (skip + 1000u > s_pcm_n) {
        skip = s_pcm_n / 5u;
    }
    int64_t sum_sq = 0;
    int32_t peak = 0;
    size_t n = 0;
    for (size_t i = skip; i < s_pcm_n; i++) {
        const int32_t s = s_pcm[i];
        const int32_t a = s < 0 ? -s : s;
        if (a > peak) {
            peak = a;
        }
        sum_sq += (int64_t)s * (int64_t)s;
        n++;
    }
    if (n == 0 || peak < 40) {
        return;
    }
    const int32_t rms = isqrt64(sum_sq / (int64_t)n);
    int32_t gain_q10 = (rms > 0) ? ((NORM_RMS << 10) / rms) : 1024;
    if (gain_q10 > GAIN_Q10_MAX) {
        gain_q10 = GAIN_Q10_MAX;
    }
    if (gain_q10 < 512) {
        gain_q10 = 512;
    }
    if (peak > 0) {
        const int32_t max_g = (20000 << 10) / peak;
        if (gain_q10 > max_g) {
            gain_q10 = max_g;
        }
    }
    for (size_t i = 0; i < s_pcm_n; i++) {
        s_pcm[i] = sat16(((int32_t)s_pcm[i] * gain_q10) >> 10);
    }
}

static void pcm_fade_in(void)
{
    const size_t fade = (RATE_HZ * FADE_MS) / 1000u;
    if (fade == 0 || fade > s_pcm_n) {
        return;
    }
    for (size_t i = 0; i < fade; i++) {
        s_pcm[i] = (int16_t)(((int32_t)s_pcm[i] * (int32_t)i) / (int32_t)fade);
    }
}

static void pcm_fade_out(void)
{
    const size_t fade = (RATE_HZ * FADE_MS) / 1000u;
    if (fade == 0 || fade > s_pcm_n) {
        return;
    }
    for (size_t i = 0; i < fade; i++) {
        const size_t idx = s_pcm_n - fade + i;
        s_pcm[idx] = (int16_t)(((int32_t)s_pcm[idx] * (int32_t)(fade - 1 - i)) / (int32_t)fade);
    }
}

/* 扬声器硬件初始化：PA 功放 GPIO + I2S 发送通道（幂等，可被录音/BGM 共用） */
static void spk_hw_init(void)
{
    if (s_spk_inited) {
        return;
    }
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << BOARD_AUDIO_PA_EN_GPIO,
        .mode = GPIO_MODE_INPUT_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    pa_set(false);
    spk_ensure();
    s_spk_inited = true;
}

/* 预生成一段循环 BGM 到 PSRAM（方波主旋律 + 低音，带轻 ADSR 包络消除爆音） */
static esp_err_t gen_bgm(audio_bgm_theme_t theme)
{
    if (s_bgm && s_bgm_theme == theme) {
        return ESP_OK;
    }
    if (s_bgm) {
        heap_caps_free(s_bgm);
        s_bgm = NULL;
        s_bgm_frames = 0;
    }
    s_bgm_theme = theme;
    const float *lead_f = g_flappy_lead_f;
    const float *bass_f = g_flappy_bass_f;
    switch (theme) {
    case AUDIO_BGM_THEME_PLANE:
        lead_f = g_plane_lead_f;
        bass_f = g_plane_bass_f;
        break;
    case AUDIO_BGM_THEME_TETRIS:
        lead_f = g_tetris_lead_f;
        bass_f = g_tetris_bass_f;
        break;
    case AUDIO_BGM_THEME_FARM:
        lead_f = g_farm_lead_f;
        bass_f = g_farm_bass_f;
        break;
    case AUDIO_BGM_THEME_PASTORAL:
        lead_f = g_pastoral_lead_f;
        bass_f = g_pastoral_bass_f;
        break;
    case AUDIO_BGM_THEME_FLAPPY:
    default:
        lead_f = g_flappy_lead_f;
        bass_f = g_flappy_bass_f;
        break;
    }

    /* 舒缓主题：拍长 420ms（其余 200ms）、包络 70/180ms（其余 12/30ms）。
     * 🔴 慢 + 正弦波 + 低幅度三样一起上才叫"柔和"：只放慢还是方波，听感依旧硬。 */
    const bool soft = (theme == AUDIO_BGM_THEME_PASTORAL);
    const uint32_t beat_ms = soft ? 520u : BGM_BEAT_MS;   /* 慢板：16 拍 ≈ 8.3 秒一循环 */
    const size_t frames = BGM_NOTES * ((BGM_RATE * beat_ms) / 1000u);
    s_bgm = heap_caps_malloc(frames * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_bgm) {
        return ESP_ERR_NO_MEM;
    }
    s_bgm_frames = frames;

    /* 慢板包络：起振 110ms / 释音 300ms —— 音与音之间几乎连成一片，没有"一颗一颗"的颗粒感 */
    const float at  = (BGM_RATE * (soft ? 110u : 12u)) / 1000.0f;
    const float rel = (BGM_RATE * (soft ? 300u : 30u)) / 1000.0f;
    float lead_ph = 0.0f;
    float bass_ph = 0.0f;
    const size_t beat = (BGM_RATE * beat_ms) / 1000u;

    for (int n = 0; n < BGM_NOTES; n++) {
        for (size_t s = 0; s < beat; s++) {
            lead_ph += 2.0f * 3.14159265f * lead_f[n] / (float)BGM_RATE;
            if (lead_ph > 3.14159265f * 2.0f) {
                lead_ph -= 3.14159265f * 2.0f;
            }
            bass_ph += 2.0f * 3.14159265f * bass_f[n] / (float)BGM_RATE;
            if (bass_ph > 3.14159265f * 2.0f) {
                bass_ph -= 3.14159265f * 2.0f;
            }
            float env = 1.0f;
            if (s < at) {
                env = (float)s / at;
            } else if (s > beat - rel) {
                env = (float)(beat - s) / rel;
            }
            if (soft) {
                /* 🔴 慢板不能让音符掉到 0：520ms 的一拍里只有 110ms 满幅，其余都在衰减，
                 *    平均能量低到"听不见"。留 35% 的底音，音与音连成一片，才是氛围垫音。 */
                env = 0.35f + 0.65f * env;
            }
            float lead, bass;
            int32_t v;
            if (soft) {
                lead = sinf(lead_ph) * 0.9f;              /* 纯正弦，无方波谐波 */
                bass = sinf(bass_ph) * 0.9f;
                /* 🔴 正弦的感知响度只有方波的 ~0.6：同样 5000 的幅度，正弦听着像"没声"。
                 *    慢板必须把电平补回来 —— 8500/3000 在 vol=22% 下才和原来 farm 主题的
                 *    方波 5000 差不多响（用户报"没有背景音乐了"，其实是太轻，不是没播）。 */
                v = (int32_t)(lead * 8500.0f * env + bass * 3000.0f * env);
            } else {
                lead = (sinf(lead_ph) >= 0.0f) ? 1.0f : -1.0f;
                bass = (sinf(bass_ph) >= 0.0f) ? 1.0f : -1.0f;
                v = (int32_t)(lead * 5000.0f * env + bass * 3000.0f * env);
            }
            if (v > 32767) {
                v = 32767;
            }
            if (v < -32768) {
                v = -32768;
            }
            const int16_t sv = (int16_t)v;
            s_bgm[n * beat * 2 + s * 2]     = sv;
            s_bgm[n * beat * 2 + s * 2 + 1] = sv;
        }
    }
    return ESP_OK;
}

/* BGM 播放任务：循环读 BGM 缓冲，并实时混合“拍翅”音效，写入 I2S */
static void bgm_task(void *arg)
{
    (void)arg;
    size_t p = 0;
    const int16_t *fpcm = (const int16_t *)bgm_loop_pcm_start;
    const size_t fpm_n = (size_t)(bgm_loop_pcm_end - bgm_loop_pcm_start) / 2u;  /* 帧数 */
    size_t fp = 0;                       /* 当前帧（file 模式） */
    /* 块 512 帧 = 32ms：开机建界面时 LVGL 抢 CPU，256 帧（16ms）留给 DMA 的余量太小，
     * 一旦被连续抢占超过 DMA 缓冲（90ms）就会欠载 ⇒ 输出 0 再回波形 = "咔"。 */
    int16_t buf[512 * 2];
    bool fading = false;
    unsigned fade_idx = 0;
    /* 开头淡入：每块（256 帧 ≈ 16ms）加 4%，约 400ms 到满。
     * 功放刚上电时送满幅波形会"啵"，淡入把这一步变成听不见的渐起。 */
    int fade_in = 0;
    bool first_block = true;
    /* 开机静音阶梯（用户 2026-11-26："等初始化声音驱动后再让声音慢慢变大"）：
     *   ① 12 块 × 32ms = 384ms 纯静音，让 I2S 时钟/帧同步彻底稳定；
     *   ② 这时才开功放（输入端已经连着 384ms 的 0）；
     *   ③ 再静音 5 块 = 160ms，等功放上电建立（隔直电容充电）；
     *   ④ 之后才开始放音乐，并从 0 增益缓慢爬升 1.6s。
     * 之前是在主线程开 PA 后只等 60ms —— 功放"啪"那一下正好落在音乐起头的波形上。 */
    int settle = 12;
    int post_pa = 0;

    while (s_bgm_run) {
        /* 收到停止请求 -> 进入渐出：音量按块线性降到 0，避免直接静音/关功放产生爆音 */
        if (s_bgm_fade_req) {
            s_bgm_fade_req = false;
            fading = true;
            fade_idx = 0;
        }
        int gain = 100;
        if (fading) {
            fade_idx++;
            if (fade_idx > BGM_FADE_STEPS) {
                break;   /* 已降到 0，退出循环做收尾 */
            }
            gain = (int)(100u * (BGM_FADE_STEPS - fade_idx) / BGM_FADE_STEPS);
        }
        bool muted = false;
        if (settle > 0) {
            settle--;
            muted = true;
            if (settle == 0) {
                pa_apply();          /* I2S 已经稳定输出 0，现在才开功放 */
                post_pa = 5;
                ESP_LOGI("audio", "bgm: pa on after 384ms settle");
            }
        } else if (post_pa > 0) {
            post_pa--;
            muted = true;
            if (post_pa == 0) {
                ESP_LOGI("audio", "bgm: start music, fade-in 1.6s");
            }
        }

        if (muted) {
            memset(buf, 0, sizeof(buf));
        }

        if (!muted) {
            if (fade_in < 100) {
                /* 先用**当前**gain 再递增 ⇒ 第一块是纯 0（PCM 起点不为 0，直接 4% 也有台阶）。
                 * 每块 +2% ⇒ 50 块 × 32ms ≈ 1.6s 淡入，开机时"悄悄响起来"。 */
                gain = gain * fade_in / 100;
                fade_in += 2;
                if (fade_in > 100) {
                    fade_in = 100;
                }
            }

        for (size_t i = 0; i < 512; i++) {
            int32_t l;
            int32_t r;
            if (s_bgm_file) {
                if (fp >= fpm_n) {
                    fp = 0;              /* PCM 已做过等功率交叉淡化，直接回到开头即可 */
                }
                l = r = fpcm[fp];
                fp++;
            } else {
                if (p >= s_bgm_frames) {
                    p = 0;
                }
                l = s_bgm[p * 2];
                r = s_bgm[p * 2 + 1];
                p++;
            }

            int32_t flap = 0;
            if (s_sfx_rem > 0) {
                const sfx_note_t *nt = &s_sfx_seq[s_sfx_idx];
                const float t = 1.0f - (float)s_sfx_rem / (float)s_sfx_len;   /* 0→1 */
                const float f = nt->f0 + (nt->f1 - nt->f0) * t;
                s_sfx_ph += 2.0f * 3.14159265f * f / (float)BGM_RATE;
                if (s_sfx_ph > 3.14159265f * 2.0f) {
                    s_sfx_ph -= 3.14159265f * 2.0f;
                }
                float e = (float)s_sfx_rem / (float)s_sfx_len;               /* 线性衰减 */
                const int atk = (int)(BGM_RATE / 200);                       /* 5ms 起振 */
                const int elapsed = s_sfx_len - s_sfx_rem;
                if (elapsed < atk) {
                    e *= (float)elapsed / (float)atk;
                }
                flap = (int32_t)(sinf(s_sfx_ph) * e * (float)nt->amp);
                s_sfx_rem--;
                if (s_sfx_rem == 0) {
                    s_sfx_idx++;                                              /* 下一颗音符 */
                    if (s_sfx_idx < s_sfx_cnt) {
                        const sfx_note_t *nx = &s_sfx_seq[s_sfx_idx];
                        s_sfx_len = (int)((BGM_RATE * nx->ms) / 1000u);
                        s_sfx_rem = s_sfx_len;
                    }
                }
            }

            /* 真正按全局音量缩放：之前写死 *7/10（70%），导致调音量无效 */
            const int vol = s_vol_pct * s_duck_pct / 100;   /* 读一次 volatile（0=静音；背景音与音效同步缩放） */
            int32_t ol = (int32_t)((int32_t)l * vol / 100) + (int32_t)((int32_t)flap * vol / 100);
            int32_t or = (int32_t)((int32_t)r * vol / 100) + (int32_t)((int32_t)flap * vol / 100);
            ol = ol * gain / 100;   /* 渐出增益 */
            or = or * gain / 100;
            if (ol > 32767) {
                ol = 32767;
            } else if (ol < -32768) {
                ol = -32768;
            }
            if (or > 32767) {
                or = 32767;
            } else if (or < -32768) {
                or = -32768;
            }
                buf[i * 2]     = (int16_t)ol;
                buf[i * 2 + 1] = (int16_t)or;
            }
        }
        size_t bw = 0;
        /* ⚠️ 这个参数的单位是**毫秒**（i2s_channel_write 的 timeout_ms），
           不能再套 pdMS_TO_TICKS —— 否则 200ms 会被压成 20ms，块一大就整块丢弃。 */
        esp_err_t werr = i2s_channel_write(s_tx, buf, sizeof(buf), &bw, 200);
        if (first_block) {
            first_block = false;
            ESP_LOGI("audio", "bgm: first block err=%d bw=%u/%u", (int)werr,
                     (unsigned)bw, (unsigned)sizeof(buf));
        }
    }

    /* 收尾：补一段静音把 DMA 里残留的波形冲干净，再关功放，杜绝断电“啪”声 */
    memset(buf, 0, sizeof(buf));
    {
        size_t bw = 0;
        (void)i2s_channel_write(s_tx, buf, sizeof(buf), &bw, 100);
    }
    vTaskDelay(pdMS_TO_TICKS(8));

    pa_set(false);
    spk_set(false);
    s_bgm_run = false;
    s_bgm_stopped = true;
    s_bgm_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t sdgoods_audio_bgm_start(audio_bgm_theme_t theme)
{
    spk_hw_init();
    if (!s_tx) {
        return ESP_FAIL;
    }
    if (theme == AUDIO_BGM_THEME_PASTORAL_LOOP) {
        /* 录音版：不合成、不占 PSRAM，直接从 flash 播 */
        s_bgm_file = true;
        ESP_LOGI("audio", "bgm: file mode, pcm=%u bytes (%.2fs)",
                 (unsigned)(bgm_loop_pcm_end - bgm_loop_pcm_start),
                 (double)(bgm_loop_pcm_end - bgm_loop_pcm_start) / (2.0 * BGM_RATE));
    } else {
        s_bgm_file = false;
        if (gen_bgm(theme) != ESP_OK) {
            ESP_LOGE("audio", "bgm: gen_bgm FAILED (theme=%d)", (int)theme);
            return ESP_FAIL;
        }
        ESP_LOGI("audio", "bgm: gen ok theme=%d frames=%u bytes=%u", (int)theme,
                 (unsigned)s_bgm_frames, (unsigned)(s_bgm_frames * 4));
    }
    if (s_bgm_run) {
        return ESP_OK;
    }
    s_bgm_run = true;
    s_bgm_fade_req = false;
    s_bgm_stopped = false;
    s_sfx_rem = 0;
    s_sfx_idx = 0;
    s_sfx_ph = 0.0f;
    spk_set(true);
    /* 🔴 开机破音的消除顺序（2026-11-26 第二轮，40ms 静音那版还不够）：
     *    ① 先把 I2S 的 DMA **灌满静音 100ms**（比 DMA 缓冲 90ms 还长）：
     *       通道刚 enable 时描述符里可能是上一轮的残留波形，功放一开就放大出来；
     *    ② 再等 30ms 让 I2S 时钟/帧同步彻底稳定（BCLK/WS 起振瞬间也有瞬态）；
     *    ③ 才开功放 —— 这时输入端保证是 0；
     *    ④ 开完功放再等 60ms：功放本身有几十毫秒的上电建立（隔直电容充电），
     *       这段时间送任何信号都会"啵"。
     *    之后 bgm_task 还有 800ms 软件淡入，三保险。 */
    /* 这里只把 I2S 跑起来、先把 DMA 填上 0，**不在主线程开功放**：
     * 开 PA 的时机交给 bgm_task（它已经稳定地在喂数据），
     * 这样「I2S 时钟稳定」「功放上电建立」「音乐出声」三段互不重叠。 */
    write_silence_ms(60);
    /* 栈必须给足：块缓冲 2KB + ESP_LOG 的 vsnprintf；优先级 6 高于 LVGL 刷新，
     * 保证开机建界面时 BGM 也能按时喂 I2S（欠载会"咔"）。 */
    if (xTaskCreate(bgm_task, "bgm", 8192, NULL, 6, &s_bgm_task) != pdPASS) {
        ESP_LOGE("audio", "bgm: xTaskCreate FAILED");
        s_bgm_run = false;
        pa_set(false);
        spk_set(false);
        return ESP_FAIL;
    }
    ESP_LOGI("audio", "bgm: task started, pa=%d vol=%d", (int)(s_bgm_run && s_vol_pct > 0),
             (int)s_vol_pct);
    return ESP_OK;
}

void sdgoods_audio_bgm_stop(void)
{
    if (!s_bgm_run && !s_bgm_task) {
        if (s_spk_inited) {     /* 硬件未初始化时不要动 PA GPIO */
            pa_set(false);      /* 未在运行：确保功放/扬声器处于关闭态 */
            spk_set(false);
        }
        return;
    }
    s_bgm_fade_req = true;  /* 请求渐出，任务降到 0 后自行关功放并退出 */

    /* 等待任务真正退出（最长 500ms），保证返回后 I2S 发送通道空闲，
       录音/回放路径随后复用该通道不会发生竞争。用 vTaskDelay 让出 CPU。 */
    const TickType_t t0 = xTaskGetTickCount();
    while (!s_bgm_stopped && (xTaskGetTickCount() - t0) < pdMS_TO_TICKS(500)) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (!s_bgm_stopped) {
        s_bgm_run = false;              /* 超时兜底 */
        vTaskDelay(pdMS_TO_TICKS(40));
        pa_set(false);
        spk_set(false);
    }
    s_bgm_stopped = false;
}

/* 启动一条音效序列（仅在 BGM 运行时混音；BGM 没跑就没有输出通道） */
static void sfx_start(const sfx_note_t *seq, int n)
{
    if (!s_bgm_run || n <= 0) {
        return;
    }
    s_sfx_seq = seq;
    s_sfx_cnt = n;
    s_sfx_idx = 0;
    s_sfx_len = (int)((BGM_RATE * seq[0].ms) / 1000u);
    s_sfx_rem = s_sfx_len;
    s_sfx_ph = 0.0f;
}

void sdgoods_audio_sfx_flap(void)
{
    sfx_start(k_sfx_flap, (int)(sizeof(k_sfx_flap) / sizeof(k_sfx_flap[0])));
}

void sdgoods_audio_sfx_coin(void)
{
    sfx_start(k_sfx_coin, (int)(sizeof(k_sfx_coin) / sizeof(k_sfx_coin[0])));
}

void sdgoods_audio_sfx_plant(void)
{
    sfx_start(k_sfx_plant, (int)(sizeof(k_sfx_plant) / sizeof(k_sfx_plant[0])));
}

void sdgoods_audio_sfx_levelup(void)
{
    sfx_start(k_sfx_level, (int)(sizeof(k_sfx_level) / sizeof(k_sfx_level[0])));
}

/* 设置/读取全局音量（0~100）。背景音与拍翅音效都按此比例缩放；0 = 静音 */
void sdgoods_audio_set_volume(int pct)
{
    if (pct < 0) {
        pct = 0;
    }
    if (pct > 100) {
        pct = 100;
    }
    s_vol_pct = pct;
    pa_apply();   /* 音量归零立刻关功放，消除静音底噪；调大再开功放 */
    ESP_LOGI("audio", "volume=%d%% -> PA %s", pct, (s_bgm_run && pct > 0) ? "ON" : "OFF");
}

int sdgoods_audio_get_volume(void)
{
    return s_vol_pct;
}

/* 「运行时压限」：只改混音乘法，不碰用户音量（s_vol_pct）与 NVS。
 * pct=100 恢复原音量；静音仍由 set_volume(0) 负责（它会关功放）。
 * ⚠️ 不打日志：省电换档是 900ms 渐变（每 ~30ms 一次调用），一条一打会把串口刷满。
 *    档位的证据由调用方打（`farm: powersave: level=… audio=…`）。 */
void sdgoods_audio_set_duck(int pct)
{
    if (pct < 0) {
        pct = 0;
    }
    if (pct > 100) {
        pct = 100;
    }
    s_duck_pct = pct;
}

int sdgoods_audio_get_duck(void)
{
    return s_duck_pct;
}

esp_err_t sdgoods_audio_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    spk_hw_init();

    s_pcm = heap_caps_malloc(SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_pcm) {
        return ESP_ERR_NO_MEM;
    }
    memset(s_pcm, 0, SAMPLES * sizeof(int16_t));

    ESP_ERROR_CHECK(mic_ensure());
    s_rx_on = false;
    s_tx_on = false;

    s_ready = true;
    return ESP_OK;
}

void sdgoods_audio_abort(void)
{
    s_abort = true;
}

esp_err_t sdgoods_audio_record(void)
{
    if (!s_ready && sdgoods_audio_init() != ESP_OK) {
        return ESP_FAIL;
    }
    sdgoods_audio_bgm_stop();   /* 避免与游戏 BGM 抢占同一 I2S 发送通道 */
    s_abort = false;
    s_pcm_n = 0;

    pa_set(false);
    spk_set(false);
    rf_quiet_for_mic(true);
    mic_set(true);

    {
        const size_t drop = (RATE_HZ * WARMUP_MS) / 1000u;
        size_t got = 0;
        while (got < drop && !s_abort) {
            size_t br = 0;
            if (i2s_channel_read(s_rx, s_mic_raw, sizeof(s_mic_raw), &br, pdMS_TO_TICKS(500)) != ESP_OK || br == 0) {
                continue;
            }
            got += br / sizeof(int32_t);
        }
    }

    while (s_pcm_n < SAMPLES && !s_abort) {
        size_t br = 0;
        if (i2s_channel_read(s_rx, s_mic_raw, sizeof(s_mic_raw), &br, pdMS_TO_TICKS(1000)) != ESP_OK || br == 0) {
            continue;
        }
        const size_t n = br / sizeof(int32_t);
        for (size_t i = 0; i < n && s_pcm_n < SAMPLES; i++) {
            s_pcm[s_pcm_n++] = sat16(s_mic_raw[i] >> MIC_SHIFT);
        }
    }

    mic_set(false);
    rf_quiet_for_mic(false);
    if (s_abort) {
        return ESP_ERR_INVALID_STATE;
    }
    pcm_remove_dc();
    pcm_hpf();
    pcm_normalize_body();
    pcm_fade_in();
    pcm_fade_out();
    return ESP_OK;
}

esp_err_t sdgoods_audio_play(void)
{
    if (!s_ready || s_pcm_n == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    sdgoods_audio_bgm_stop();   /* 避免与游戏 BGM 抢占同一 I2S 发送通道 */
    s_abort = false;

    mic_set(false);
    
    spk_set(true);
    write_silence_ms(PREFILL_MS);
    pa_set(true);
    write_silence_ms(PA_SETTLE_MS);

    size_t off = 0;
    while (off < s_pcm_n && !s_abort) {
        size_t n = s_pcm_n - off;
        if (n > 256) {
            n = 256;
        }
        for (size_t i = 0; i < n; i++) {
            const int32_t s = ((int32_t)s_pcm[off + i] * PLAY_VOL) / 100;
            s_spk_stereo[i * 2] = (int16_t)s;
            s_spk_stereo[i * 2 + 1] = (int16_t)s;
        }
        const size_t need = n * 2 * sizeof(int16_t);
        size_t bw = 0;
        (void)i2s_channel_write(s_tx, s_spk_stereo, need, &bw, pdMS_TO_TICKS(500));
        off += n;
    }

    write_silence_ms(TAIL_MS);
    pa_set(false);
    write_silence_ms(20);
    spk_set(false);

    if (s_abort) {
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}
