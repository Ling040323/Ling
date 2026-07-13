#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_afe_sr_iface.h"
#include "esp_process_sdkconfig.h"
#include "model_path.h"
#include "Display_SPD2010.h"
#include "LVGL_Music.h"

#include "freertos/semphr.h"   

#define I2S_CONFIG_DEFAULT(sample_rate, channel_fmt, bits_per_chan) { \
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate), \
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(bits_per_chan, channel_fmt), \
        .gpio_cfg = { \
            .mclk = GPIO_NUM_NC, \
            .bclk = GPIO_NUM_15, \
            .ws   = GPIO_NUM_2, \
            .dout = GPIO_NUM_NC, \
            .din  = GPIO_NUM_39, \
            .invert_flags = { \
                .mclk_inv = false, \
                .bclk_inv = false, \
                .ws_inv   = false, \
            }, \
        }, \
    }

typedef enum {
    COMMAND_TIMEOUT = -2,
    COMMAND_NOT_DETECTED = -1,

    // 唤醒后命令ID 
    CMD_AROMA_ON = 0,
    CMD_AROMA_OFF,
    CMD_LIGHT_ON,
    CMD_LIGHT_OFF,
    CMD_LIGHT_BRIGHT_UP,
    CMD_LIGHT_BRIGHT_DOWN,
    CMD_LIGHT_MODE_1,
    CMD_LIGHT_MODE_2,
    CMD_LIGHT_MODE_3,
    CMD_LIGHT_MODE_4,
    CMD_LIGHT_COLOR_RED,
    CMD_LIGHT_COLOR_GREEN,
    CMD_LIGHT_COLOR_BLUE,
    CMD_NEGATIVE_ON,
    CMD_NEGATIVE_OFF,
    CMD_MUSIC_PLAY,
    CMD_MUSIC_PAUSE,
    CMD_MUSIC_PREV,
    CMD_MUSIC_NEXT,
    CMD_AROMA_LIGHT,     
    CMD_AROMA_STRONG,    
    CMD_BREATH_GUIDE_START,
    CMD_BREATH_GUIDE_STOP,
} command_word_t;

typedef struct {
    const esp_afe_sr_iface_t *afe_handle;
    esp_afe_sr_data_t *afe_data;
    srmodel_list_t *models;
    bool detected;
    command_word_t command;
} AppSpeech;

void MIC_Speech_init(void);

/** 播放预置二进制音频（16kHz 16bit 单声道 PCM/WAV） */
void play_predefined_audio(const uint8_t *data, size_t len);

// 用户需要实现的硬件控制函数
void aroma_set(bool on);
void light_set_brightness(uint8_t percent);
void light_set_mode(int mode_id);
void light_set_color(const char *color);
void negative_ion_set(bool on);
void music_play_pause(bool play);
void music_prev(void);
void music_next(void);

extern SemaphoreHandle_t audio_i2s_mutex;