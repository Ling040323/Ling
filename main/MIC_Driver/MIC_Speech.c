#include "MIC_Speech.h"
#include "PCM5101.h"
#include "Aroma.h"
#include "breath_guide.h"
#include "audio_player.h"
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "driver/i2s_tdm.h"
#include "soc/soc_caps.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_partition.h"  
#include "esp_task_wdt.h"

#include "esp_wn_iface.h"
#include "esp_wn_models.h"
#include "esp_afe_sr_models.h"
#include "esp_afe_config.h"
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"  
// #include "esp_tts.h"
// #include "esp_tts_voice_xiaole.h"

#include "freertos/queue.h"
#include "freertos/semphr.h"

#include "gcfg3a.h"
#include "al5uub.h"
#include "r1sxve.h"
#include "shlkw3.h"

#define I2S_CHANNEL_NUM 1

static const char *TAG = "App/Speech";

// static esp_tts_voice_t *g_tts_voice = NULL;
// static esp_tts_handle_t g_tts = NULL;
// static esp_partition_mmap_handle_t voice_mmap_handle = 0;
// static const void *voicedata_mapped = NULL;

static i2s_chan_handle_t rx_handle = NULL;
static AppSpeech MIC_Speech;
bool play_Music_Flag = 0;
uint8_t LCD_Backlight_original = 0;

extern uint8_t LCD_Backlight;
extern i2s_chan_handle_t i2s_tx_chan;   

/* ==================== 音频输出全局互斥锁 ==================== */
SemaphoreHandle_t audio_i2s_mutex = NULL;

/* ==================== 预置音频播放后是否自动恢复音乐 ==================== */
static bool s_auto_resume_music = true;

/* ==================== TTS 异步队列 ==================== */
// typedef struct {
//     char text[64];
// } tts_msg_t;
// static QueueHandle_t tts_queue = NULL;

// static void tts_say(const char *text);
static void tts_i2s_config(uint32_t sample_rate);
static void tts_i2s_restore(uint32_t sample_rate);

// static void tts_task(void *arg)
// {
//     tts_msg_t msg;
//     ESP_LOGI(TAG, "TTS task started, entering loop...");
//     
//     esp_err_t wdt_err = esp_task_wdt_add(NULL);
//     if (wdt_err != ESP_OK) {
//         ESP_LOGW(TAG, "Failed to add TTS task to WDT: %s", esp_err_to_name(wdt_err));
//     } else {
//         ESP_LOGI(TAG, "TTS task added to watchdog");
//     }
//     
//     while (1) {
//         if (xQueueReceive(tts_queue, &msg, pdMS_TO_TICKS(1000)) == pdPASS) {
//             ESP_LOGI(TAG, "TTS task RX: %s", msg.text);
//             if (xSemaphoreTake(audio_i2s_mutex, portMAX_DELAY) == pdTRUE) {
//                 tts_say(msg.text);
//                 xSemaphoreGive(audio_i2s_mutex);
//             } else {
//                 ESP_LOGE(TAG, "Failed to take mutex for TTS");
//             }
//             ESP_LOGI(TAG, "TTS task done");
//         }
//         esp_task_wdt_reset();
//     }
//     vTaskDelete(NULL);
// }
    //====================== TTS 播放初始化 ==================== 
/* static void tts_say_async(const char *text)
{
    if (!tts_queue) {
        ESP_LOGW(TAG, "TTS queue not ready");
        return;
    }
    tts_msg_t msg = {0};
    strncpy(msg.text, text, sizeof(msg.text) - 1);

    if (xQueueSend(tts_queue, &msg, pdMS_TO_TICKS(100)) != pdPASS) {
        tts_msg_t old;
        if (xQueueReceive(tts_queue, &old, 0) == pdPASS) {
            ESP_LOGW(TAG, "TTS queue full, evicted: %s", old.text);
            xQueueSend(tts_queue, &msg, 0);  
        } else {
            ESP_LOGW(TAG, "TTS queue full, dropped: %s", text);
        }
    } else {
        ESP_LOGI(TAG, "TTS queued: %s", text);
    }
} */

/* ==========  I2S 配置函数 ========== */
static void tts_i2s_config(uint32_t sample_rate)
{
    if (!i2s_tx_chan) {
        ESP_LOGE(TAG, "i2s_tx_chan is NULL");
        return;
    }

    esp_err_t err = i2s_channel_disable(i2s_tx_chan);
    if (err == ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "I2S channel not enabled, force enabling then disabling");
        if (i2s_channel_enable(i2s_tx_chan) == ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(20));
            err = i2s_channel_disable(i2s_tx_chan);
        }
    }
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Failed to disable I2S channel: %s", esp_err_to_name(err));
        return;
    }

    vTaskDelay(pdMS_TO_TICKS(20));

    i2s_std_clk_config_t clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate);
    err = i2s_channel_reconfig_std_clock(i2s_tx_chan, &clk_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "TTS I2S clock reconfig failed: %s", esp_err_to_name(err));
        i2s_channel_enable(i2s_tx_chan);
        return;
    }

    i2s_std_slot_config_t slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
        I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
    err = i2s_channel_reconfig_std_slot(i2s_tx_chan, &slot_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "TTS I2S slot reconfig failed: %s", esp_err_to_name(err));
        i2s_channel_enable(i2s_tx_chan);
        return;
    }

    err = i2s_channel_enable(i2s_tx_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "TTS I2S Enable Failed: %s", esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "TTS I2S configured: %" PRIu32 " Hz, 16bit stereo", sample_rate);
}

static void tts_i2s_restore(uint32_t sample_rate)
{
    if (!i2s_tx_chan) {
        ESP_LOGE(TAG, "i2s_tx_chan is NULL");
        return;
    }

    esp_err_t err = i2s_channel_disable(i2s_tx_chan);
    if (err == ESP_ERR_INVALID_STATE) {
        if (i2s_channel_enable(i2s_tx_chan) == ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(20));
            err = i2s_channel_disable(i2s_tx_chan);
        }
    }
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Failed to disable I2S Channel For Restore: %s", esp_err_to_name(err));
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(20));

    i2s_std_clk_config_t clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate);
    err = i2s_channel_reconfig_std_clock(i2s_tx_chan, &clk_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Restore I2S Clock Failed: %s", esp_err_to_name(err));
        i2s_channel_enable(i2s_tx_chan);
        return;
    }

    i2s_std_slot_config_t slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
        I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
    err = i2s_channel_reconfig_std_slot(i2s_tx_chan, &slot_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Restore I2S Slot Failed: %s", esp_err_to_name(err));
        i2s_channel_enable(i2s_tx_chan);
        return;
    }

    err = i2s_channel_enable(i2s_tx_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Restore I2S enable failed: %s", esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "I2S restored: %" PRIu32 " Hz, 16bit stereo", sample_rate);
}

/* ==================== 播放预置音频 ==================== */
void play_predefined_audio(const uint8_t *data, size_t len)
{
    if (!data || len == 0) {
        ESP_LOGW(TAG, "Invalid audio data");
        return;
    }

    if (!i2s_tx_chan) {
        ESP_LOGW(TAG, "i2s_tx_chan not ready yet, skip audio");
        return;
    }

    if (!audio_i2s_mutex) {
        ESP_LOGW(TAG, "audio_i2s_mutex not ready, skip predefined audio");
        return;
    }

    bool music_was_playing = (audio_player_get_state() == AUDIO_PLAYER_STATE_PLAYING);
    if (music_was_playing) {
        audio_player_pause();
        ESP_LOGI(TAG, "Music paused for predefined audio");
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    if (xSemaphoreTake(audio_i2s_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
        ESP_LOGE(TAG, "Failed to take audio mutex for predefined audio");
        if (music_was_playing) {
            audio_player_resume();
        }
        return;
    }

    // 静音
    pcm5101_mute();
    vTaskDelay(pdMS_TO_TICKS(10));

    tts_i2s_config(16000);

    pcm5101_unmute();
    vTaskDelay(pdMS_TO_TICKS(50));

    /* ========== 淡入处理 ========== */
    int16_t *buf = (int16_t *)malloc(len);
    if (!buf) {
        ESP_LOGE(TAG, "Failed to allocate buffer for fade-in");
        // 恢复现场并退出
        pcm5101_mute();
        tts_i2s_restore(44100);
        if (s_auto_resume_music && music_was_playing) {
            audio_player_resume();
            pcm5101_unmute();
        }
        xSemaphoreGive(audio_i2s_mutex);
        return;
    }
    memcpy(buf, data, len);

    size_t total_frames = len / 4;          // 每帧 4 字节（2 声道 × 2 字节）
    size_t fade_frames = 160;               // 10ms
    if (fade_frames > total_frames) {
        fade_frames = total_frames;         // 防止音频过短
    }

    for (size_t i = 0; i < fade_frames; i++) {
        float factor = (float)i / fade_frames;
        // 左右声道
        buf[2 * i]     = (int16_t)(buf[2 * i]     * factor);
        buf[2 * i + 1] = (int16_t)(buf[2 * i + 1] * factor);
    }

    size_t bytes_written = 0;
    esp_err_t err = i2s_channel_write(i2s_tx_chan, (uint8_t *)buf, len,
                                      &bytes_written, pdMS_TO_TICKS(500));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to write predefined audio: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "Predefined audio played, %zu bytes", bytes_written);
    }

    free(buf);   

    /* ---- 尾随静音：确保数据全部输出后再切采样率，避免截断爆音 ---- */
    {
        const int   trail_samples = 320;                              // 20ms @ 16kHz 立体声
        int16_t    *silence = (int16_t *)calloc(trail_samples * 2, sizeof(int16_t));
        if (silence) {
            size_t dummy;
            i2s_channel_write(i2s_tx_chan, silence, trail_samples * 2 * sizeof(int16_t),
                              &dummy, pdMS_TO_TICKS(100));
            free(silence);
        }
    }

    pcm5101_mute();
    vTaskDelay(pdMS_TO_TICKS(10));
    tts_i2s_restore(44100);

    if (s_auto_resume_music && music_was_playing) {
        audio_player_resume();
        ESP_LOGI(TAG, "Music resumed after predefined audio (auto)");
        
        pcm5101_unmute();
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    /* 若音乐未恢复，发送静音消除 DAC 残留噪声 */
    if (audio_player_get_state() == AUDIO_PLAYER_STATE_IDLE) {
        audio_send_silence_locked();
    }

    xSemaphoreGive(audio_i2s_mutex);
}

/* ==================== TTS 核心播放函数 ==================== */
// static void tts_say(const char *text)
// {
//     ESP_LOGI(TAG, "======== TTS say start: %s ========", text);
// 
//     bool music_was_playing = (audio_player_get_state() == AUDIO_PLAYER_STATE_PLAYING);
//     if (music_was_playing) {
//         audio_player_pause();
//         ESP_LOGI(TAG, "Music paused for TTS");
//         vTaskDelay(pdMS_TO_TICKS(50));
//     }
// 
//     if (!g_tts_voice) {
//         ESP_LOGI(TAG, "TTS voice init...");
// 
//         const esp_partition_t *part = esp_partition_find_first(
//             ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "voice_data");
//         if (part == NULL) {
//             ESP_LOGE(TAG, "voice_data partition NOT FOUND!");
//             if (music_was_playing) audio_player_resume();
//             return;
//         }
//         
//         esp_err_t err = esp_partition_mmap(
//             part, 0, part->size, ESP_PARTITION_MMAP_DATA, 
//             &voicedata_mapped, &voice_mmap_handle);
//         if (err != ESP_OK) {
//             ESP_LOGE(TAG, "voice_data mmap failed: %s", esp_err_to_name(err));
//             if (music_was_playing) audio_player_resume();
//             return;
//         }
//         ESP_LOGI(TAG, "voice_data mmap OK");
// 
//         g_tts_voice = esp_tts_voice_set_init(&esp_tts_voice_xiaole, (int16_t *)voicedata_mapped);
//         if (!g_tts_voice) { 
//             ESP_LOGE(TAG, "TTS voice init failed!"); 
//             esp_partition_munmap(voice_mmap_handle);
//             voice_mmap_handle = 0;
//             if (music_was_playing) audio_player_resume();
//             return; 
//         }
//         ESP_LOGI(TAG, "TTS voice init OK");
// 
//         g_tts = esp_tts_create(g_tts_voice);
//         if (!g_tts) { 
//             ESP_LOGE(TAG, "TTS create failed"); 
//             esp_tts_voice_set_free(g_tts_voice);
//             g_tts_voice = NULL;
//             esp_partition_munmap(voice_mmap_handle);
//             voice_mmap_handle = 0;
//             if (music_was_playing) audio_player_resume();
//             return; 
//         }
//         ESP_LOGI(TAG, "TTS create OK");
//     }
//     
//     if (esp_tts_parse_chinese(g_tts, text) != 1) {
//         ESP_LOGE(TAG, "TTS parse failed");
//         if (music_was_playing) audio_player_resume();
//         return;
//     }
//     ESP_LOGI(TAG, "TTS parse OK");
// 
//     tts_i2s_config(16000);
// 
//     int len = 0;
//     int frame_cnt = 0;
//     static short stereo_buf[2560];
// 
//     while (1) {
//         short *pcm = esp_tts_stream_play(g_tts, &len, 4);
//         if (pcm == NULL || len <= 0) break;
//         esp_task_wdt_reset();
// 
//         int stereo_samples = len * 2;
//         for (int i = 0; i < len; i++) {
//             stereo_buf[i * 2] = pcm[i];
//             stereo_buf[i * 2 + 1] = pcm[i];
//         }
// 
//         size_t bytes = stereo_samples * sizeof(short);
//         size_t bytes_written = 0;
//         esp_err_t err = ESP_FAIL;
//         int retry = 0;
//         while (retry++ < 3 && err != ESP_OK) {
//             err = i2s_channel_write(i2s_tx_chan, stereo_buf, bytes, &bytes_written, pdMS_TO_TICKS(500));   
//             esp_task_wdt_reset();   
//             if (err == ESP_ERR_TIMEOUT) {
//                 ESP_LOGW(TAG, "I2S write timeout, retry %d", retry);
//                 vTaskDelay(pdMS_TO_TICKS(10));
//             } else if (err != ESP_OK) {
//                 ESP_LOGE(TAG, "I2S write error: %s", esp_err_to_name(err));
//                 break;
//             }
//         }
//         if (err != ESP_OK) break;
// 
//         frame_cnt++;
//         if (frame_cnt % 20 == 0) {
//             ESP_LOGI(TAG, "TTS frame %d", frame_cnt);
//         }
//     }
// 
//     ESP_LOGI(TAG, "TTS total frames: %d", frame_cnt);
//     vTaskDelay(pdMS_TO_TICKS(200));
//     tts_i2s_restore(44100);
//     esp_tts_stream_reset(g_tts);
// 
//     if (music_was_playing) {
//         audio_player_resume();
//         ESP_LOGI(TAG, "Music resumed after TTS");
//     }
// 
//     ESP_LOGI(TAG, "======== TTS say end ========");
// }

/* ========== 命令映射与处理 ========== */
static command_word_t match_command_by_command_id(int command_id) {
    switch (command_id) {
        case 1:  return CMD_AROMA_ON;
        case 2:  return CMD_AROMA_OFF;
        case 3:  return CMD_LIGHT_ON;
        case 4:  return CMD_LIGHT_OFF;
        case 5:  return CMD_LIGHT_BRIGHT_UP;
        case 6:  return CMD_LIGHT_BRIGHT_DOWN;
        case 7:  return CMD_LIGHT_MODE_1;
        case 8:  return CMD_LIGHT_MODE_2;
        case 9:  return CMD_LIGHT_MODE_3;
        case 10: return CMD_LIGHT_COLOR_RED;
        case 11: return CMD_LIGHT_COLOR_GREEN;
        case 12: return CMD_LIGHT_COLOR_BLUE;
        case 13: return CMD_NEGATIVE_ON;
        case 14: return CMD_NEGATIVE_OFF;
        case 15: return CMD_MUSIC_PLAY;
        case 16: return CMD_MUSIC_PAUSE;
        case 17: return CMD_MUSIC_PREV;
        case 18: return CMD_MUSIC_NEXT;
        case 19: return CMD_LIGHT_MODE_4;
        case 20: return CMD_AROMA_LIGHT;
        case 21: return CMD_AROMA_STRONG;
        case 22: return CMD_BREATH_GUIDE_START;
        case 23: return CMD_BREATH_GUIDE_STOP;
        default: return COMMAND_NOT_DETECTED;                                  
    }
}

static void detect_hander(AppSpeech *self)
{
    esp_afe_sr_data_t *afe_data = self->afe_data;
    (void) self->afe_handle->get_fetch_chunksize(afe_data);

#if defined(CONFIG_SR_MN_CN_MULTINET5_RECOGNITION_QUANT8) || defined(CONFIG_SR_MN_CN_MULTINET6_QUANT) || defined(CONFIG_SR_MN_CN_MULTINET6_AC_QUANT) || defined(CONFIG_SR_MN_CN_MULTINET7_QUANT) || defined(CONFIG_SR_MN_CN_MULTINET7_AC_QUANT)
    char *mn_name = esp_srmodel_filter(self->models, ESP_MN_PREFIX, ESP_MN_CHINESE);
#else
    char *mn_name = esp_srmodel_filter(self->models, ESP_MN_PREFIX, ESP_MN_ENGLISH);
#endif
    if (mn_name == NULL) {
        ESP_LOGE(TAG, "No multinet model found in partition");
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "multinet:%s\n", mn_name);
    ESP_LOGI(TAG, "Before multinet create: internal free=%u (max block=%u), DMA free=%u, PSRAM free=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    esp_mn_iface_t *multinet = esp_mn_handle_from_name(mn_name);
    if (multinet == NULL) {
        ESP_LOGE(TAG, "Failed to get multinet handle for: %s", mn_name);
        vTaskDelete(NULL);
        return;
    }
    model_iface_data_t *model_data = multinet->create(mn_name, 6000);
    if (model_data == NULL) {
        ESP_LOGE(TAG, "Failed to create multinet model: %s", mn_name);
        vTaskDelete(NULL);
        return;
    }

    esp_mn_commands_clear();
    
    esp_mn_commands_add(1, "da kai xiang xun");     // 打开香薰
    esp_mn_commands_add(2, "guan bi xiang xun");    // 关闭香薰
    esp_mn_commands_add(3, "da kai deng guang");    // 打开灯光
    esp_mn_commands_add(4, "guan bi deng guang");   // 关闭灯光
    esp_mn_commands_add(5, "liang du da yi dian");  // 亮度大一点
    esp_mn_commands_add(6, "liang du xiao yi dian");// 亮度小一点
    esp_mn_commands_add(7, "mo shi yi");            //模式一
    esp_mn_commands_add(8, "mo shi er");            //模式二
    esp_mn_commands_add(9, "mo shi san");           //模式三   
    esp_mn_commands_add(10, "hong se");             //红色
    esp_mn_commands_add(11, "lv se");               //绿色
    esp_mn_commands_add(12, "lan se");              //蓝色
    esp_mn_commands_add(13, "da kai fu yang li zi");//打开负氧离子
    esp_mn_commands_add(14, "guan bi fu yang li zi");//关闭负氧离子
    esp_mn_commands_add(15, "da kai yin yue");      //打开音乐
    esp_mn_commands_add(16, "guan bi yin yue");     //关闭音乐
    esp_mn_commands_add(17, "shang yi shou");       // 上一首
    esp_mn_commands_add(18, "xia yi shou");         // 下一首
    esp_mn_commands_add(19, "mo shi si");           // 模式四
    esp_mn_commands_add(20, "dan xiang mo shi");    // 淡香模式
    esp_mn_commands_add(21, "nong xiang mo shi");   // 浓香模式
    esp_mn_commands_add(22, "kai shi hu xi yin dao"); // 开始呼吸引导
    esp_mn_commands_add(23, "ting zhi hu xi yin dao");// 停止呼吸引导
    
    esp_mn_error_t *cmd_err = esp_mn_commands_update();
    if (cmd_err != NULL) {
        ESP_LOGE(TAG, "Commands update failed");
    }
    
    multinet->print_active_speech_commands(model_data);

    ESP_LOGI(TAG, "Ready (command matching by command_id)");

    self->detected = false;

    // 用于记录唤醒前的音乐播放状态
    static bool music_was_playing_before_wake = false;

    while (true) {
        afe_fetch_result_t* res = self->afe_handle->fetch(afe_data);
        if (!res || res->ret_value == ESP_FAIL) {
            ESP_LOGE(TAG, "fetch error!\n");
            break;
        }

        if (res->wakeup_state == WAKENET_DETECTED) {
            ESP_LOGI(TAG, "WAKEWORD DETECTED\n");
            multinet->clean(model_data);
            LCD_Backlight_original = LCD_Backlight;

            music_was_playing_before_wake = (audio_player_get_state() == AUDIO_PLAYER_STATE_PLAYING);

            s_auto_resume_music = false;
play_predefined_audio(gc_fs_data, 81954);

        self->detected = true;
        self->afe_handle->disable_wakenet(afe_data);
        LCD_Backlight = 35;
        ESP_LOGI(TAG, ">>> Say your command <<<");

        } else if (res->wakeup_state == WAKENET_CHANNEL_VERIFIED) {
            ESP_LOGI(TAG, "AFE_FETCH_CHANNEL_VERIFIED, channel index: %d\n", res->trigger_channel_id);
            multinet->clean(model_data);
            ESP_LOGI(TAG, ">>> Say your command <<<");
            self->detected = true;
            self->afe_handle->disable_wakenet(afe_data);
            LCD_Backlight = 35;
        }

        if (self->detected) {
            esp_mn_state_t mn_state = multinet->detect(model_data, res->data);

            if (mn_state == ESP_MN_STATE_DETECTING) {
                continue;
            } else if (mn_state == ESP_MN_STATE_DETECTED) {
                esp_mn_results_t *mn_result = multinet->get_results(model_data);
                
                int top_command_id = mn_result->command_id[0];
                float top_prob = mn_result->prob[0];
                ESP_LOGI(TAG, "Detected command_id: %d, prob: %f", top_command_id, top_prob);
                ESP_LOGI(TAG, "Recognized string: %s", mn_result->string);
                
                command_word_t cmd = match_command_by_command_id(top_command_id);
                if (cmd == COMMAND_NOT_DETECTED) {
                    ESP_LOGW(TAG, "Unknown command_id: %d", top_command_id);
                } else {
                    ESP_LOGI(TAG, "Matched command ID: %d", cmd);
                    // 执行硬件控制命令
                    switch (cmd) {
                        case CMD_AROMA_ON:
                            aroma_set(true);
                            break;
                        case CMD_AROMA_OFF:
                            aroma_set(false);
                            break;
                        case CMD_AROMA_LIGHT:
                            if (aroma_get_mode() == AROMA_MODE_OFF) {
                                aroma_set_mode(AROMA_MODE_LIGHT);
                            } else {
                                aroma_set_mode(AROMA_MODE_LIGHT);
                            }
                            break;
                        case CMD_AROMA_STRONG:
                            if (aroma_get_mode() == AROMA_MODE_OFF) {
                                aroma_set_mode(AROMA_MODE_STRONG);
                            } else {
                                aroma_set_mode(AROMA_MODE_STRONG);
                            }
                            break;    
                        case CMD_LIGHT_ON:
                            light_set_brightness(LCD_Backlight_original ? LCD_Backlight_original : 80);
                            break;
                        case CMD_LIGHT_OFF:
                            light_set_brightness(0);
                            break;
                        case CMD_LIGHT_BRIGHT_UP: {
                            uint8_t new_bright = LCD_Backlight + 10;
                            if (new_bright > 100) new_bright = 100;
                            light_set_brightness(new_bright);
                            break;
                        }
                        case CMD_LIGHT_BRIGHT_DOWN: {
                            uint8_t new_bright = (LCD_Backlight >= 10) ? LCD_Backlight - 10 : 0;
                            light_set_brightness(new_bright);
                            break;
                        }
                        case CMD_LIGHT_MODE_1:
                            light_set_mode(1);
                            break;
                        case CMD_LIGHT_MODE_2:
                            light_set_mode(2);
                            break;
                        case CMD_LIGHT_MODE_3:
                            light_set_mode(3);
                            break;
                        case CMD_LIGHT_MODE_4:
                            light_set_mode(4);
                            break;
                        case CMD_LIGHT_COLOR_RED:
                            light_set_color("red");
                            break;
                        case CMD_LIGHT_COLOR_GREEN:
                            light_set_color("green");
                            break;
                        case CMD_LIGHT_COLOR_BLUE:
                            light_set_color("blue");
                            break;
                        case CMD_NEGATIVE_ON:
                            negative_ion_set(true);
                            break;
                        case CMD_NEGATIVE_OFF:
                            negative_ion_set(false);
                            break;
                        case CMD_MUSIC_PLAY:
                            music_play_pause(true);
                            break;
                        case CMD_MUSIC_PAUSE:
                            music_play_pause(false);
                            break;
                        case CMD_MUSIC_PREV:
                            music_prev();
                            break;
                        case CMD_MUSIC_NEXT:
                            music_next();
                            break;
                        case CMD_BREATH_GUIDE_START:
                            breath_guide_start();
                            break;
                        case CMD_BREATH_GUIDE_STOP:
                            breath_guide_stop();
                            break;
                        default:
                            break;
                    }
                    s_auto_resume_music = false;
play_predefined_audio(al_fs_data, 66594);

                     // 若非音乐控制命令且唤醒前音乐在播放，则手动恢复音乐
                    bool music_control_cmd = (cmd == CMD_MUSIC_PLAY || cmd == CMD_MUSIC_PAUSE ||
                                               cmd == CMD_MUSIC_PREV || cmd == CMD_MUSIC_NEXT);
                    if (music_was_playing_before_wake && !music_control_cmd) {
                        audio_player_resume();
                        ESP_LOGI(TAG, "Music resumed after command (non-music control)");
                    } 
                }
                multinet->clean(model_data);
                ESP_LOGI(TAG, ">>> Say your command <<<");
            } else if (mn_state == ESP_MN_STATE_TIMEOUT) {
                esp_mn_results_t *mn_result = multinet->get_results(model_data);
                ESP_LOGI(TAG, "Command timeout, string: %s", mn_result->string);
                self->command = COMMAND_TIMEOUT;
                self->afe_handle->enable_wakenet(afe_data);
                self->detected = false;
                ESP_LOGI(TAG, ">>> Waiting to be waken up <<<");
                LCD_Backlight = LCD_Backlight_original;

                s_auto_resume_music = true;
play_predefined_audio(sh_fs_data, 142114);
            }
        }
    }

    if (model_data) {
        multinet->destroy(model_data);
        model_data = NULL;
    }  
    self->afe_handle->destroy(afe_data);
    vTaskDelete(NULL);
}

/* ========== 麦克风输入初始化 ========== */
static esp_err_t i2s_init(i2s_port_t i2s_num, uint32_t sample_rate, int channel_format, int bits_per_chan)
{
    esp_err_t ret_val = ESP_OK;
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(i2s_num, I2S_ROLE_MASTER);
    ret_val |= i2s_new_channel(&chan_cfg, NULL, &rx_handle);
    i2s_std_config_t std_cfg = I2S_CONFIG_DEFAULT(16000, I2S_SLOT_MODE_MONO, I2S_DATA_BIT_WIDTH_32BIT);
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
    ret_val |= i2s_channel_init_std_mode(rx_handle, &std_cfg);
    ret_val |= i2s_channel_enable(rx_handle);
    return ret_val;
}

static void feed_handler(AppSpeech *self)
{
    esp_afe_sr_data_t *afe_data = self->afe_data;
    int audio_chunksize = self->afe_handle->get_feed_chunksize(afe_data);
    int nch = self->afe_handle->get_feed_channel_num(afe_data);
    
    size_t samp_len = audio_chunksize;
    size_t samp_len_bytes = samp_len * I2S_CHANNEL_NUM * sizeof(int32_t);
    
    int32_t *i2s_buff = (int32_t *)heap_caps_malloc(samp_len_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *feed_buff = (int16_t *)heap_caps_malloc(samp_len * nch * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    
    if (!i2s_buff || !feed_buff) {
        ESP_LOGE(TAG, "Feed buffer alloc failed");
        vTaskDelete(NULL);
        return;
    }
    
    size_t bytes_read;
    ESP_LOGI(TAG, "Feed start: chunksize=%d, nch=%d", audio_chunksize, nch);

    while (true) {
        if (i2s_channel_read(rx_handle, i2s_buff, samp_len_bytes, &bytes_read, portMAX_DELAY) == ESP_OK) {
            for (int i = 0; i < samp_len; ++i) {
                int16_t sample = (int16_t)(i2s_buff[i] >> 16);
                feed_buff[i * nch] = sample;
                for (int c = 1; c < nch; c++) {
                    feed_buff[i * nch + c] = 0;
                }
            }
            self->afe_handle->feed(afe_data, feed_buff);
        }
    }
    
    self->afe_handle->destroy(afe_data);
    heap_caps_free(i2s_buff);
    heap_caps_free(feed_buff);
    vTaskDelete(NULL);
}

/* ========== 对外初始化函数 ========== */
void MIC_Speech_init()
{
    MIC_Speech.detected = false;
    MIC_Speech.command = COMMAND_TIMEOUT;
    MIC_Speech.models = esp_srmodel_init("model");
    
    if (MIC_Speech.models == NULL) {
        ESP_LOGE(TAG, "SR model init failed!");
        return;
    }
    
    i2s_init(I2S_NUM_1, 16000, 2, 32);

    afe_config_t *afe_config = afe_config_init("M", MIC_Speech.models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
    if (afe_config == NULL) {
        ESP_LOGE(TAG, "AFE config init failed!");
        return;
    }

    // 按需修改配置参数
    afe_config->aec_init = false;
    afe_config->se_init = false;
    afe_config->vad_init = true;
    afe_config->wakenet_init = true;
    afe_config->vad_mode = VAD_MODE_2;
    afe_config->wakenet_model_name = esp_srmodel_filter(MIC_Speech.models, ESP_WN_PREFIX, NULL);
    afe_config->wakenet_model_name_2 = NULL;
    afe_config->wakenet_mode = DET_MODE_90;
    afe_config->afe_mode = SR_MODE_LOW_COST;
    afe_config->afe_perferred_core = 0;
    afe_config->afe_perferred_priority = 6;
    afe_config->afe_ringbuf_size = 85;
    afe_config->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;
    afe_config->afe_linear_gain = 2.0;
    afe_config->agc_mode = AFE_MN_PEAK_AGC_MODE_2;
    afe_config->pcm_config.total_ch_num = 1;
    afe_config->pcm_config.mic_num = 1;
    afe_config->pcm_config.ref_num = 0;
    afe_config->pcm_config.sample_rate = 16000;
    afe_config->debug_init = false;

    // 诊断：创建 AFE 前打印堆内存状态
    ESP_LOGI(TAG, "Before AFE create: internal free=%u (max block=%u), DMA free=%u (max block=%u), PSRAM free=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    // 获取 AFE 接口句柄
    MIC_Speech.afe_handle = esp_afe_handle_from_config(afe_config);
    if (MIC_Speech.afe_handle == NULL) {
        ESP_LOGE(TAG, "AFE handle creation failed!");
        afe_config_free(afe_config);
        return;
    }

    // 创建 AFE 运行实例
    MIC_Speech.afe_data = MIC_Speech.afe_handle->create_from_config(afe_config);
    
    afe_config_free(afe_config);
    
    if (MIC_Speech.afe_data == NULL) {
        ESP_LOGE(TAG, "AFE create failed!");
        return;
    }

    xTaskCreatePinnedToCore((TaskFunction_t)feed_handler,  "App/SR/Feed",   4 * 1024, &MIC_Speech, 6, NULL, 0);
    xTaskCreatePinnedToCore((TaskFunction_t)detect_hander, "App/SR/Detect", 12 * 1024, &MIC_Speech, 6, NULL, 0);

    // tts_queue = xQueueCreate(4, sizeof(tts_msg_t));
    
    if (audio_i2s_mutex == NULL) {
        audio_i2s_mutex = xSemaphoreCreateMutex();
        ESP_LOGI(TAG, "Created global audio I2S mutex (fallback)");
    }

    // 开机语音
    play_predefined_audio(r1_fs_data, 230434);
    
    // if (tts_queue && audio_i2s_mutex) {
    //     BaseType_t ret = xTaskCreatePinnedToCore(
    //         tts_task, "TTS_Task", 8 * 1024, NULL, 5, NULL, 1);
    //     
    //     if (ret != pdPASS) {
    //         ESP_LOGE(TAG, "TTS task creation FAILED! free internal RAM: %d bytes",
    //                  heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    //     } else {
    //         ESP_LOGI(TAG, "TTS async task created OK");
    //     }
    // } else {
    //     ESP_LOGE(TAG, "TTS queue/mutex create failed");
    // }
}
