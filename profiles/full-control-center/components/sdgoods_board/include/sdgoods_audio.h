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

#include "esp_err.h"

#define AUDIO_RECPLAY_SEC  5u

esp_err_t sdgoods_audio_init(void);

esp_err_t sdgoods_audio_record(void);

esp_err_t sdgoods_audio_play(void);

void sdgoods_audio_abort(void);

/* ---------------------------------------------------------------------------
 * 游戏音频：背景音乐（BGM）循环 + 拍翅音效（SFX）
 * 复用本模块已初始化的 I2S 发送通道（s_tx），避免重复占用 I2S0。
 * ------------------------------------------------------------------------- */
typedef enum {
    AUDIO_BGM_THEME_FLAPPY = 0,   /* 欢快 C 大调 */
    AUDIO_BGM_THEME_PLANE,        /* 激昂上行 */
    AUDIO_BGM_THEME_TETRIS,       /* 经典俄方块旋律 */
    AUDIO_BGM_THEME_FARM,         /* 田园轻快（谷仓牧场） */
    AUDIO_BGM_THEME_PASTORAL,     /* 田园舒缓：慢速纯正弦、低幅度（运行时合成） */
    AUDIO_BGM_THEME_PASTORAL_LOOP,/* 田园舒缓·录音版：播放 bgm_loop.pcm（flash 里的 32.6s 无缝循环） */
    AUDIO_BGM_THEME_DEFAULT = AUDIO_BGM_THEME_FLAPPY,
} audio_bgm_theme_t;

esp_err_t sdgoods_audio_bgm_start(audio_bgm_theme_t theme);   /* 启动指定主题 BGM（同时打开功放） */
void      sdgoods_audio_bgm_stop(void);    /* 停止 BGM 任务并关闭功放 */
void      sdgoods_audio_sfx_flap(void);    /* 触发一次“拍翅”音效（仅在 BGM 运行时混合输出） */
void      sdgoods_audio_sfx_coin(void);    /* 金币入袋：两段上行清脆音 */
void      sdgoods_audio_sfx_plant(void);   /* 播种：一记闷响 */
void      sdgoods_audio_sfx_levelup(void); /* 升级/购买：三音上行 */
void      sdgoods_audio_set_volume(int pct); /* 设置全局音量（0~100），背景音与音效同步缩放 */
int       sdgoods_audio_get_volume(void);    /* 读取当前音量（0~100） */

/* 「运行时压限」：在**用户音量之上**再乘一个比例（0~100，100=不压）。
 *
 * 为什么需要它（而不是直接 set_volume）：省电策略要求「30s 没点屏就把声音降 30%」，
 * 但控制中心落盘存的是 `sdgoods_audio_get_volume()` 的瞬时值（见 cc_settings_save）。
 * 如果省电直接改用户音量，关机/退出时就会把**压暗后的音量**当成用户偏好写进 NVS
 * ⇒ 下次开机音量莫名变小（与亮度那条「瞬时值当偏好」是同一个坑）。
 * 压限只参与混音乘法，不碰 s_vol_pct ⇒ 用户音量与 NVS 完全不受影响。 */
void      sdgoods_audio_set_duck(int pct);
int       sdgoods_audio_get_duck(void);
