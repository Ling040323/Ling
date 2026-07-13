#include "Music_Visualizer.h"
#include "PCM5101.h"
#include "RGB_LED.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_dsp.h"
#include <math.h>
#include <string.h>

static const char *TAG = "MusicViz";

#define FFT_SIZE         512      
#define NUM_BANDS        8        
#define UPDATE_MS        30

static TaskHandle_t viz_task_handle = NULL;
static bool viz_running = false;
static bool led_was_on = false;

static float window[FFT_SIZE];
static float fft_input[FFT_SIZE * 2];
static float fft_output[FFT_SIZE];

static void viz_task(void *arg) {
    RingbufHandle_t ringbuf = get_audio_ringbuf();
    if (ringbuf == NULL) {
        ESP_LOGE(TAG, "Ring buffer is NULL, visualizer task cannot start");
        viz_task_handle = NULL;  
        vTaskDelete(NULL);      
    }

    const int samples_needed = FFT_SIZE;
    int16_t *collect_buf = malloc(samples_needed * sizeof(int16_t));
    if (!collect_buf) {
        ESP_LOGE(TAG, "Failed to allocate collect buffer");
        viz_task_handle = NULL;
        vTaskDelete(NULL);      
    }
    size_t collected = 0;

    // 汉宁窗
    dsps_wind_hann_f32(window, FFT_SIZE);
    const int band_size = (FFT_SIZE / 2) / NUM_BANDS;

    float levels[NUM_BANDS] = {0};
    TickType_t last_wake_time = xTaskGetTickCount();
    int no_data_count = 0;
    const int MAX_NO_DATA = 50;

    while (viz_running) {
        size_t samples_short = samples_needed - collected;
        size_t max_bytes = samples_short * 2 * sizeof(int16_t);

        size_t item_size;
        uint8_t *item = (uint8_t *)xRingbufferReceiveUpTo(ringbuf, &item_size, pdMS_TO_TICKS(500), max_bytes);

        if (item) {
            no_data_count = 0;
            int16_t *src = (int16_t *)item;
            size_t stereo_samples = item_size / sizeof(int16_t);
            size_t left_samples = stereo_samples / 2;
            // 左右声道取平均（混音）
        for (size_t i = 0; i < left_samples && collected < samples_needed; i++) {
            int32_t left = src[i * 2];
            int32_t right = src[i * 2 + 1];
            collect_buf[collected++] = (int16_t)((left + right) / 2);
        }
            vRingbufferReturnItem(ringbuf, item);

            // 凑满后执行 FFT
            if (collected >= samples_needed) {
                for (int i = 0; i < FFT_SIZE; i++) {
                    fft_input[i * 2] = (float)collect_buf[i] * window[i];
                    fft_input[i * 2 + 1] = 0.0f;
                }

                dsps_fft2r_fc32(fft_input, FFT_SIZE);
                dsps_bit_rev_fc32(fft_input, FFT_SIZE);

                // 计算振幅
                for (int i = 0; i < FFT_SIZE / 2; i++) {
                    float real = fft_input[i * 2];
                    float imag = fft_input[i * 2 + 1];
                    fft_output[i] = sqrtf(real * real + imag * imag) / FFT_SIZE;
                }

                // 分频段计算
                float max_level = 0.0f;
                for (int b = 0; b < NUM_BANDS; b++) {
                    float sum = 0;
                    int start = b * band_size;
                    int end = (b == NUM_BANDS - 1) ? (FFT_SIZE / 2) : ((b + 1) * band_size);
                    for (int k = start; k < end; k++) {
                        sum += fft_output[k];
                    }
                    levels[b] = sum;
                    if (sum > max_level) max_level = sum;
                }

                // 归一化
                if (max_level > 0.001f) {
                    for (int b = 0; b < NUM_BANDS; b++) {
                        levels[b] /= max_level;
                        levels[b] = (levels[b] > 1.0f) ? 1.0f : levels[b];
                    }
                } else {
                    memset(levels, 0, sizeof(levels));
                }

                rgb_led_set_spectrum(levels, NUM_BANDS);
                led_was_on = true;
                collected = 0;
            }
        } else {
            no_data_count++;
            if (led_was_on && no_data_count >= MAX_NO_DATA) {
                rgb_led_set_switch(false);
                led_was_on = false;
                no_data_count = 0;
            }
        }
        vTaskDelayUntil(&last_wake_time, pdMS_TO_TICKS(UPDATE_MS));
    }

    // 任务退出清理
    free(collect_buf);
    rgb_led_set_switch(false);
    viz_task_handle = NULL;  
    vTaskDelete(NULL);      
}

void Music_Visualizer_Start(void) {
    rgb_led_stop_effect();
    if (viz_task_handle != NULL) return;

    viz_running = true;
    rgb_led_set_switch(true);
    dsps_fft2r_init_fc32(NULL, FFT_SIZE);

    xTaskCreate(viz_task, "viz_task", 8192, NULL, 5, &viz_task_handle);
    ESP_LOGI(TAG, "Visualizer started");
}

void Music_Visualizer_Stop(void) {
    if (viz_task_handle == NULL) return;

    // 通知任务退出循环
    viz_running = false;

    // 等待任务自我删除
    for (int i = 0; i < 100 && viz_task_handle != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    // 强制兜底
    if (viz_task_handle != NULL) {
        vTaskDelete(viz_task_handle);
        viz_task_handle = NULL;
    }

    ESP_LOGI(TAG, "Visualizer stopped");
}

void Music_Visualizer_SetColor(uint8_t r, uint8_t g, uint8_t b)
{
    // 调用驱动更新全局颜色变量
    rgb_led_set_color(r, g, b);
    ESP_LOGI(TAG, "Visualizer color updated to R:%d G:%d B:%d", r, g, b);
}
bool Music_Visualizer_IsRunning(void) {
    return viz_running;
}  
