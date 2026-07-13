#pragma once

#include "esp_log.h"  
#include "audio_player.h" 
#include "driver/gpio.h" 
#include "driver/i2s_std.h"
#include "freertos/ringbuf.h"

#include "SD_MMC.h"

#define CONFIG_BSP_I2S_NUM 0

void pcm5101_mute(void);
void pcm5101_unmute(void);

extern i2s_chan_handle_t i2s_tx_chan;
extern i2s_chan_handle_t i2s_rx_chan;

#define PCM5101A_XSMT          (GPIO_NUM_13) 

#define BSP_I2S_SCLK          (GPIO_NUM_48) 
#define BSP_I2S_MCLK          (GPIO_NUM_NC) 
#define BSP_I2S_LCLK          (GPIO_NUM_38) 
#define BSP_I2S_DOUT          (GPIO_NUM_47) 
#define BSP_I2S_DSIN          (GPIO_NUM_NC) 

#define BSP_I2S_GPIO_CFG       \
    {                          \
        .mclk = BSP_I2S_MCLK,  \
        .bclk = BSP_I2S_SCLK,  \
        .ws = BSP_I2S_LCLK,    \
        .dout = BSP_I2S_DOUT,  \
        .din = BSP_I2S_DSIN,   \
        .invert_flags = {      \
            .mclk_inv = false, \
            .bclk_inv = false, \
            .ws_inv = false,   \
        },                     \
    }

#define BSP_I2S_DUPLEX_STEREO_CFG(_sample_rate)                                                         \
    {                                                                                                   \
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(_sample_rate),                                            \
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO), \
        .gpio_cfg = BSP_I2S_GPIO_CFG,                                                                   \
    }

#define Volume_MAX  100

extern bool Music_Next_Flag;
extern uint8_t Volume;

void Audio_Init(void);
void Play_Music(const char* directory, const char* fileName);
void Music_Play_App_File(const char *fileName, const char *category);
const char *Music_Current_File(void);
const char *Music_Current_Category(void);
uint16_t Music_Current_Index(void);
uint16_t Music_Current_Count(void);
void Music_resume(void);
void Music_pause(void);
RingbufHandle_t get_audio_ringbuf(void);
void Music_Visualizer_Init(void);
void Music_Visualizer_Start(void);
void Music_Visualizer_Stop(void);

/* 静音控制 */
void audio_send_silence(void);
void audio_send_silence_locked(void);

uint32_t Music_Duration(void);
uint32_t Music_Elapsed(void);
uint16_t Music_Energy(void);
void Volume_adjustment(uint8_t Volume);
uint32_t Get_Current_SampleRate(void);

void Play_Music_With_Debounce(const char* directory, const char* filename);
esp_err_t bsp_i2s_reconfig_clk(uint32_t rate, uint32_t bits_cfg, i2s_slot_mode_t ch);
esp_err_t bsp_i2s_write(void *audio_buffer, size_t len, size_t *bytes_written, uint32_t timeout_ms);
