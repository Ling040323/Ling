#include "PCM5101.h"
#include "freertos/ringbuf.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "MIC_Speech.h"
#include "esp_timer.h"

static const char *TAG = "AUDIO PCM5101";
#define ENABLE_MUSIC_VISUALIZER 0
#define AUDIO_VIZ_RINGBUF_BYTES (16 * 1024)

i2s_chan_handle_t i2s_tx_chan = NULL;
i2s_chan_handle_t i2s_rx_chan = NULL;
static RingbufHandle_t audio_ringbuf = NULL;
static uint32_t current_sample_rate = 44100;
uint8_t Volume = 50;
bool Music_Next_Flag = false;

typedef enum {
    AUDIO_CMD_PLAY,
    AUDIO_CMD_PAUSE,
    AUDIO_CMD_RESUME,
    AUDIO_CMD_STOP,
} audio_cmd_t;

typedef struct {
    audio_cmd_t cmd;
    char path[128];
} audio_msg_t;

static QueueHandle_t audio_cmd_queue = NULL;
static TaskHandle_t audio_task_handle = NULL;
static QueueHandle_t event_queue = NULL;
static audio_player_callback_event_t expected_event;
static volatile int64_t ignore_idle_until_us = 0;

void pcm5101_mute(void) {
    gpio_set_level(PCM5101A_XSMT, 0);  // 低电平 = 静音
}
void pcm5101_unmute(void) {
    vTaskDelay(pdMS_TO_TICKS(10));        // 等待 I2S 时钟稳定
    gpio_set_level(PCM5101A_XSMT, 1);  // 高电平 = 正常输出
}

/* ==================== 全局静音缓冲区 ==================== */
#define SILENCE_SAMPLES 2048
static int16_t silence_buf[SILENCE_SAMPLES] = {0};

/** 已持有 audio_i2s_mutex 时直接发送静音 */
void audio_send_silence_locked(void) {
    if (!i2s_tx_chan) return;
    size_t bytes_written;
    for (int i = 0; i < 4; i++) {   
        i2s_channel_write(i2s_tx_chan, silence_buf, sizeof(silence_buf),
                          &bytes_written, pdMS_TO_TICKS(50));
    }
}

void audio_send_silence(void) {
    if (audio_i2s_mutex && xSemaphoreTake(audio_i2s_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        audio_send_silence_locked();
        xSemaphoreGive(audio_i2s_mutex);
    }
}

// ========================= I2S 写入 =========================
esp_err_t bsp_i2s_write(void *audio_buffer, size_t len, size_t *bytes_written, uint32_t timeout_ms) {
    int16_t *samples = (int16_t *)audio_buffer;
    size_t sample_count = len / sizeof(int16_t);
    float vol = Volume / 100.0f;

    for (size_t i = 0; i < sample_count; i++) {
        samples[i] *= vol;
    }

#if ENABLE_MUSIC_VISUALIZER
    if (audio_ringbuf) {
        xRingbufferSend(audio_ringbuf, samples, len, 0);
    }
#endif

    // 获取全局音频互斥锁
    esp_err_t ret = ESP_FAIL;
    if (audio_i2s_mutex && xSemaphoreTake(audio_i2s_mutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
        ret = i2s_channel_write(i2s_tx_chan, audio_buffer, len, bytes_written, timeout_ms);
        xSemaphoreGive(audio_i2s_mutex);
    } else {
        ESP_LOGE(TAG, "Failed to take audio mutex for I2S write");
        ret = ESP_ERR_TIMEOUT;
    }
    return ret;
}

// ========================= 重新配置时钟 =========================
esp_err_t bsp_i2s_reconfig_clk(uint32_t rate, uint32_t bits_cfg, i2s_slot_mode_t ch) {
    if (!audio_i2s_mutex) {
        ESP_LOGW(TAG, "audio_i2s_mutex not ready");
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(audio_i2s_mutex, pdMS_TO_TICKS(3000)) != pdTRUE) {
        ESP_LOGE(TAG, "I2S reconfig mutex timeout");
        return ESP_ERR_TIMEOUT;
    }

    if (i2s_tx_chan == NULL) {
        ESP_LOGE(TAG, "bsp_i2s_reconfig_clk: tx_chan is NULL");
        xSemaphoreGive(audio_i2s_mutex);
        return ESP_ERR_INVALID_STATE;
    }

    // 确保通道处于禁用状态：如果已经禁用则先启用再禁用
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
        xSemaphoreGive(audio_i2s_mutex);
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(50)); 

    // 重配置时钟
    i2s_std_clk_config_t clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate);
    err = i2s_channel_reconfig_std_clock(i2s_tx_chan, &clk_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "reconfig clock failed: %s", esp_err_to_name(err));
        // 尝试重新启用通道
        i2s_channel_enable(i2s_tx_chan);
        xSemaphoreGive(audio_i2s_mutex);
        return err;
    }

    // 重配置槽位
    i2s_std_slot_config_t slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(
        (i2s_data_bit_width_t)bits_cfg, ch);
    err = i2s_channel_reconfig_std_slot(i2s_tx_chan, &slot_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "reconfig slot failed: %s", esp_err_to_name(err));
        i2s_channel_enable(i2s_tx_chan);
        xSemaphoreGive(audio_i2s_mutex);
        return err;
    }

    // 重新启用通道
    err = i2s_channel_enable(i2s_tx_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "re-enable I2S channel failed: %s", esp_err_to_name(err));
    } else {
        current_sample_rate = rate;
    }

    xSemaphoreGive(audio_i2s_mutex);
    return err;
}

static esp_err_t audio_mute_function(AUDIO_PLAYER_MUTE_SETTING setting) {
    if (setting == AUDIO_PLAYER_MUTE) {
        pcm5101_mute();
    } else if (setting == AUDIO_PLAYER_UNMUTE) {
        pcm5101_unmute();
    }
    return ESP_OK;
}

// ========================= I2S 初始化 =========================
static esp_err_t bsp_audio_init(const i2s_std_config_t *i2s_config, i2s_chan_handle_t *tx, i2s_chan_handle_t *rx) {
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(CONFIG_BSP_I2S_NUM, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    chan_cfg.dma_desc_num = 3;
    chan_cfg.dma_frame_num = 256;

    esp_err_t err = i2s_new_channel(&chan_cfg, tx, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel failed: %s", esp_err_to_name(err));
        if (tx) *tx = NULL;
        if (rx) *rx = NULL;
        return err;
    }
    if (rx) *rx = NULL;

    const i2s_std_config_t def = BSP_I2S_DUPLEX_STEREO_CFG(44100);
    const i2s_std_config_t *c = i2s_config ? i2s_config : &def;

    if (*tx) { i2s_channel_init_std_mode(*tx, c); i2s_channel_enable(*tx); }
    return ESP_OK;
}

// ========================= 播放器回调 =========================
extern void music_next(void);  

static void audio_player_callback(audio_player_cb_ctx_t *ctx) {
    if (ctx->audio_event == AUDIO_PLAYER_CALLBACK_EVENT_IDLE) {
        if (esp_timer_get_time() < ignore_idle_until_us) {
            ESP_LOGI(TAG, "Ignore IDLE caused by internal track switch");
            return;
        }
        Music_Next_Flag = true;
        music_next();
        audio_send_silence();
    }

    if (ctx->audio_event == expected_event && event_queue) {
        xQueueSend(event_queue, &ctx->audio_event, 0);
    }
}

// ========================= 音频任务 =========================
static void audio_task(void *arg) {
    audio_msg_t msg;
    while (1) {
        if (xQueueReceive(audio_cmd_queue, &msg, portMAX_DELAY)) {
            switch (msg.cmd) {
                case AUDIO_CMD_PLAY: {
                    // 停止现有
                    if (audio_player_get_state() != AUDIO_PLAYER_STATE_IDLE) {
                        ignore_idle_until_us = esp_timer_get_time() + 1000 * 1000;
                        audio_player_stop();
                        vTaskDelay(pdMS_TO_TICKS(50));
                    }

                    ESP_LOGI(TAG, "Before play heap: internal=%u dma=%u dma_max=%u psram=%u",
                             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
                             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
                             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

                    FILE *f = fopen(msg.path, "rb");
                    if (!f) {
                        ESP_LOGE(TAG, "open fail %s", msg.path);
                        break;
                    }
                    ESP_LOGI(TAG, "play: %s", msg.path);

                    expected_event = AUDIO_PLAYER_CALLBACK_EVENT_PLAYING;
                    audio_player_play(f);
                    break;
                }

                case AUDIO_CMD_STOP:
                    if (audio_player_get_state() != AUDIO_PLAYER_STATE_IDLE) {
                        ignore_idle_until_us = esp_timer_get_time() + 1000 * 1000;
                        audio_player_stop();
                        vTaskDelay(pdMS_TO_TICKS(50));
                    }
                    Music_Visualizer_Stop();
                    break;

                case AUDIO_CMD_PAUSE:
                    if (audio_player_get_state() == AUDIO_PLAYER_STATE_PLAYING) {
                        audio_player_pause();
                        Music_Visualizer_Stop();
                    }
                    break;

                case AUDIO_CMD_RESUME:
                    if (audio_player_get_state() == AUDIO_PLAYER_STATE_PAUSE) {
                        audio_player_resume();
                    }
                    break;
            }
        }
    }
}

// ========================= 音频初始化 =========================
void Audio_Init(void) {
// 初始化XMST
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << PCM5101A_XSMT),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,  // 默认下拉，上电就是静音状态
    };
    gpio_config(&io_conf);
    
    // 初始状态：静音
    gpio_set_level(PCM5101A_XSMT, 1);
    ESP_LOGI(TAG, "PCM5101 XSMT pin (GPIO%d) initialized, default MUTED", PCM5101A_XSMT);
    audio_cmd_queue = xQueueCreate(3, sizeof(audio_msg_t));
    event_queue = xQueueCreate(1, sizeof(audio_player_callback_event_t));

    // 创建全局音频互斥锁
    if (audio_i2s_mutex == NULL) {
        audio_i2s_mutex = xSemaphoreCreateMutex();
        ESP_LOGI(TAG, "Created global audio I2S mutex");
    }

    i2s_std_config_t cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(44100),
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = BSP_I2S_GPIO_CFG,
    };

    bsp_audio_init(&cfg, &i2s_tx_chan, &i2s_rx_chan);

    audio_player_config_t config = {
        .mute_fn = audio_mute_function,
        .write_fn = bsp_i2s_write,
        .clk_set_fn = bsp_i2s_reconfig_clk,
        .priority = 3, .coreID = 1
    };
    audio_player_new(config);
    audio_player_callback_register(audio_player_callback, NULL);

    xTaskCreatePinnedToCore(audio_task, "audio_task", 4096, NULL, 5, &audio_task_handle, 1);

    audio_send_silence();   

    ESP_LOGI(TAG, "Audio Init OK");
}

// ========================= 外部接口 =========================
void Play_Music(const char* dir, const char* fn) {
    if (audio_cmd_queue == NULL) {
        ESP_LOGE("PCM5101", "Audio command queue not initialized! Cannot play: %s/%s", dir, fn);
        return;
    }

    audio_msg_t msg = {.cmd = AUDIO_CMD_PLAY};
    if (strcmp(dir, "/") == 0)
        snprintf(msg.path, sizeof(msg.path), "%s%s", dir, fn);
    else
        snprintf(msg.path, sizeof(msg.path), "%s/%s", dir, fn);

    if (xQueueSend(audio_cmd_queue, &msg, pdMS_TO_TICKS(100)) != pdPASS) {
        ESP_LOGW("PCM5101", "Failed to send play command to audio queue");
    }
}

void Music_pause(void) {
    audio_msg_t m = {.cmd = AUDIO_CMD_PAUSE};
    xQueueSend(audio_cmd_queue, &m, 0);
    audio_send_silence();
}

void Music_resume(void) {
    audio_msg_t m = {.cmd = AUDIO_CMD_RESUME};
    xQueueSend(audio_cmd_queue, &m, 0);
}

void Volume_adjustment(uint8_t vol) {
    if (vol > 100) return;
    Volume = vol;
}

// ========================= 音频可视化初始化 =========================
void Music_Visualizer_Init(void) {
#if ENABLE_MUSIC_VISUALIZER
    size_t sz = AUDIO_VIZ_RINGBUF_BYTES;
    StaticRingbuffer_t *rb = heap_caps_malloc(sizeof(StaticRingbuffer_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    void *buf = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (rb && buf) audio_ringbuf = xRingbufferCreateStatic(sz, RINGBUF_TYPE_BYTEBUF, buf, rb);
#else
    audio_ringbuf = NULL;
    ESP_LOGI(TAG, "Music visualizer disabled to preserve DMA/internal heap");
#endif
}

RingbufHandle_t get_audio_ringbuf(void) { return audio_ringbuf; }
uint32_t Get_Current_SampleRate(void) { return current_sample_rate; }
