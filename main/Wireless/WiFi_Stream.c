#include "WiFi_Stream.h"

#include <string.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/ringbuf.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "cJSON.h" 

#include "PCM5101.h"       
#include "MIC_Speech.h"   

#define TAG "WiFi_Stream"

#define STREAM_SAMPLE_RATE     44100
#define STREAM_BIT_WIDTH       I2S_DATA_BIT_WIDTH_16BIT
#define STREAM_CHANNEL_MODE    I2S_SLOT_MODE_STEREO

#define STREAM_RINGBUF_SIZE     (44100 * 4 * 2)    
#define STREAM_DMA_BUF_COUNT    4
#define STREAM_DMA_BUF_LEN      4096                 

typedef enum {
    STREAM_STATE_IDLE = 0,
    STREAM_STATE_BUFFERING,
    STREAM_STATE_PLAYING,
    STREAM_STATE_STOPPING,
} stream_state_t;

static RingbufHandle_t  s_stream_rb    = NULL;
static TaskHandle_t     s_stream_task  = NULL;
static SemaphoreHandle_t s_stream_mutex = NULL;
static volatile stream_state_t s_state = STREAM_STATE_IDLE;
static volatile bool    s_stop_request = false;
static uint32_t         s_total_bytes_received = 0;
static uint32_t         s_total_bytes_played   = 0;
static int64_t          s_stream_start_us = 0;

static uint8_t *s_dma_buf[STREAM_DMA_BUF_COUNT] = {NULL};
static void stream_playback_task(void *arg);

/* ========== wifi_stream 初始化 ========== */
void wifi_stream_init(void)
{
    if (s_stream_mutex == NULL) {
        s_stream_mutex = xSemaphoreCreateMutex();
    }

    /* 在 PSRAM 中创建大环形缓冲区 */
    size_t rb_size = STREAM_RINGBUF_SIZE;
    StaticRingbuffer_t *rb_struct = heap_caps_malloc(sizeof(StaticRingbuffer_t),
                                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *rb_buf = heap_caps_malloc(rb_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (rb_struct && rb_buf) {
        s_stream_rb = xRingbufferCreateStatic(rb_size, RINGBUF_TYPE_BYTEBUF, rb_buf, rb_struct);
    } else {
        s_stream_rb = xRingbufferCreate(rb_size, RINGBUF_TYPE_BYTEBUF);
    }

    if (s_stream_rb) {
        ESP_LOGI(TAG, "Stream ringbuf created (%u bytes)", (unsigned)rb_size);
    } else {
        ESP_LOGE(TAG, "Failed to create stream ringbuf!");
    }

    /* 预分配 DMA 缓冲 (PSRAM) */
    for (int i = 0; i < STREAM_DMA_BUF_COUNT; i++) {
        s_dma_buf[i] = heap_caps_malloc(STREAM_DMA_BUF_LEN,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }

    /* 创建流播放任务 */
    xTaskCreatePinnedToCore(stream_playback_task, "WiFi_Stream",
                            4096, NULL, 4, &s_stream_task, 1);

    ESP_LOGI(TAG, "WiFi stream module initialized");
}

/* ========== 注册 HTTP 端点 ========== */
void wifi_stream_register_http_handlers(httpd_handle_t server)
{
    httpd_uri_t uri_stream = {
        .uri      = "/audio_stream",
        .method   = HTTP_POST,
        .handler  = wifi_stream_upload_handler,
        .user_ctx = NULL,
    };
    httpd_uri_t uri_stop = {
        .uri      = "/audio_stop",
        .method   = HTTP_POST,
        .handler  = wifi_stream_stop_handler,
        .user_ctx = NULL,
    };
    httpd_uri_t uri_status = {
        .uri      = "/stream_status",
        .method   = HTTP_GET,
        .handler  = wifi_stream_status_handler,
        .user_ctx = NULL,
    };

    httpd_register_uri_handler(server, &uri_stream);
    httpd_register_uri_handler(server, &uri_stop);
    httpd_register_uri_handler(server, &uri_status);

    ESP_LOGI(TAG, "Stream HTTP endpoints registered");
}

/* ========== 接收音频数据块 ========== */
esp_err_t wifi_stream_upload_handler(httpd_req_t *req)
{
    if (s_state == STREAM_STATE_STOPPING) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Stream stopping");
        return ESP_FAIL;
    }

    /* 首次接收时切换到缓冲状态 */
    if (s_state == STREAM_STATE_IDLE) {
        /* 重置统计 */
        s_total_bytes_received = 0;
        s_total_bytes_played   = 0;
        s_stop_request = false;
        s_stream_start_us = esp_timer_get_time();

        /* 清空环形缓冲区 */
        if (s_stream_rb) {
            size_t item_size;
            uint8_t *item = (uint8_t *)xRingbufferReceive(s_stream_rb, &item_size, 0);
            if (item) vRingbufferReturnItem(s_stream_rb, (void *)item);
        }

        s_state = STREAM_STATE_BUFFERING;
        ESP_LOGI(TAG, "Stream starting, buffering...");
    }

    /* 接收 POST body 逐块写入环形缓冲区 */
    int total_len = req->content_len;
    int remaining = total_len;
    char *chunk_buf = malloc(STREAM_DMA_BUF_LEN);
    if (!chunk_buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }

    while (remaining > 0 && !s_stop_request) {
        int recv_len = (remaining > STREAM_DMA_BUF_LEN) ? STREAM_DMA_BUF_LEN : remaining;
        int ret = httpd_req_recv(req, chunk_buf, recv_len);
        if (ret <= 0) {
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            ESP_LOGE(TAG, "httpd_req_recv error: %d", ret);
            break;
        }

    /* 写入环形缓冲区 */
        if (s_stream_rb) {
            BaseType_t done = xRingbufferSend(s_stream_rb, chunk_buf, ret, pdMS_TO_TICKS(5000));
            if (done != pdTRUE) {
                ESP_LOGW(TAG, "Ringbuf full, dropping %d bytes", ret);
            }
        }

        s_total_bytes_received += ret;
        remaining -= ret;
    }
    free(chunk_buf);

    /* 缓冲足够后切换到播放 */
    if (s_state == STREAM_STATE_BUFFERING && s_stream_rb) {
        size_t avail = 0;
        vRingbufferGetInfo(s_stream_rb, NULL, NULL, NULL, NULL, &avail);
        if (avail >= (STREAM_SAMPLE_RATE * 4 / 10)) {   
            s_state = STREAM_STATE_PLAYING;
            ESP_LOGI(TAG, "Buffering done, playing (avail=%u)", (unsigned)avail);
        }
    }

    /* 返回成功 */
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);

    ESP_LOGD(TAG, "Chunk rx: total=%u remaining=%d", (unsigned)s_total_bytes_received, remaining);
    return ESP_OK;
}

/* ========== 停止流 ========== */
esp_err_t wifi_stream_stop_handler(httpd_req_t *req)
{
    wifi_stream_stop();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"status\":\"stopped\"}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* ========== 查询状态 ========== */
esp_err_t wifi_stream_status_handler(httpd_req_t *req)
{
    char resp[256];
    size_t avail = 0;
    if (s_stream_rb) {
        vRingbufferGetInfo(s_stream_rb, NULL, NULL, NULL, NULL, &avail);
    }

    const char *state_str = "idle";
    switch (s_state) {
        case STREAM_STATE_BUFFERING: state_str = "buffering"; break;
        case STREAM_STATE_PLAYING:   state_str = "playing";   break;
        case STREAM_STATE_STOPPING:  state_str = "stopping";  break;
        default: break;
    }

    snprintf(resp, sizeof(resp),
        "{\"state\":\"%s\",\"recv_bytes\":%u,\"played_bytes\":%u,\"buf_avail\":%u,\"elapsed_ms\":%lld}",
        state_str,
        (unsigned)s_total_bytes_received,
        (unsigned)s_total_bytes_played,
        (unsigned)avail,
        s_stream_start_us ? (long long)((esp_timer_get_time() - s_stream_start_us) / 1000) : 0LL);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* ========== 停止播放 ========== */
void wifi_stream_stop(void)
{
    ESP_LOGI(TAG, "Stop requested, recv=%u played=%u",
             (unsigned)s_total_bytes_received, (unsigned)s_total_bytes_played);

    s_stop_request = true;
    s_state = STREAM_STATE_STOPPING;

    /* 清空环形缓冲区 */
    if (s_stream_rb) {
        size_t item_sz;
        uint8_t *item = (uint8_t *)xRingbufferReceive(s_stream_rb, &item_sz, 0);
        if (item) vRingbufferReturnItem(s_stream_rb, (void *)item);
    }

    /* 等待播放任务确认 */
    vTaskDelay(pdMS_TO_TICKS(100));
    s_state = STREAM_STATE_IDLE;
}

/* ========== 状态查询 ========== */
bool wifi_stream_is_playing(void)
{
    return (s_state == STREAM_STATE_PLAYING || s_state == STREAM_STATE_BUFFERING);
}

/* ========== 音频播放任务 ========== */
static void stream_playback_task(void *arg)
{
    ESP_LOGI(TAG, "Playback task started");

    /* 预先配置 I2S 为 44.1kHz 立体声 */
    bsp_i2s_reconfig_clk(STREAM_SAMPLE_RATE, STREAM_BIT_WIDTH, STREAM_CHANNEL_MODE);

    while (1) {
        /* 等待播放状态 */
        if (s_state != STREAM_STATE_PLAYING) {
            /* 等待 100ms 重试 */
            vTaskDelay(pdMS_TO_TICKS(100));
            if (s_state == STREAM_STATE_STOPPING) {
                ESP_LOGI(TAG, "Playback task: stopping");
                s_state = STREAM_STATE_IDLE;
            }
            continue;
        }

        /* 从环形缓冲区取出数据 */
        size_t item_size;
        uint8_t *data = (uint8_t *)xRingbufferReceiveUpTo(
            s_stream_rb, &item_size, pdMS_TO_TICKS(100), STREAM_DMA_BUF_LEN);

        if (data == NULL) {
            /* 没有数据，短暂等待 */
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        /* 通过 I2S 播放 */
        if (item_size > 0) {
            size_t written = 0;
            esp_err_t err = i2s_channel_write(i2s_tx_chan, data, item_size,
                                               &written, pdMS_TO_TICKS(100));
            if (err == ESP_OK) {
                s_total_bytes_played += written;
            } else if (err == ESP_ERR_TIMEOUT) {
                ESP_LOGW(TAG, "I2S write timeout");
            } else {
                ESP_LOGE(TAG, "I2S write error: %s", esp_err_to_name(err));
            }
        }

        vRingbufferReturnItem(s_stream_rb, (void *)data);
    }
}
