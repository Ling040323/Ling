// rgb_led.c
// 基于 ESP32-S3 RMT (led_strip) 的 RGB LED 驱动
// 硬件要求：WS2812 或兼容 LED，数据引脚连接至 GPIO_NUM_2（可修改）
// 支持多颗灯珠同步控制

#include "rgb_led.h"
#include "led_strip.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "Music_Visualizer.h"

static const char *TAG = "RGB_LED";

// ========== 硬件引脚配置 ==========
#define RGB_LED_STRIP_GPIO  0           // WS2812 数据引脚
#define LED_STRIP_LED_NUM   8          // 灯珠数量，可自由修改

// RMT 驱动配置
#define RMT_RESOLUTION_HZ   10000000    // 10 MHz
#define RMT_MAX_TX_LEN      200         // 传输缓冲区大小

// 当前状态
static bool rgb_switch_on = false;
static uint8_t rgb_brightness = 100;   
static uint8_t rgb_r = 255;
static uint8_t rgb_g = 255;
static uint8_t rgb_b = 255;
static rgb_mode_t rgb_mode = RGB_MODE_STATIC;

// LED strip 句柄
static led_strip_handle_t led_strip = NULL;

// 互斥锁，保护 strip 的并发访问
static SemaphoreHandle_t strip_mutex = NULL;

// 效果任务句柄
static TaskHandle_t effect_task_handle = NULL;

// 内部函数声明
static void rgb_led_update_output(void);
static void rgb_led_write_scaled(uint8_t brightness_percent);
static void effect_task(void *arg);
static void start_effect_task(void);
static void stop_effect_task(void);

// ========== 初始化 ==========
void rgb_led_init(void)
{
    // 创建互斥锁
    strip_mutex = xSemaphoreCreateMutex();
    if (!strip_mutex) {
        ESP_LOGE(TAG, "Failed to create mutex");
        return;
    }

    // 配置 LED strip（RMT 后端）
    led_strip_config_t strip_config = {
        .strip_gpio_num = RGB_LED_STRIP_GPIO,
        .max_leds = LED_STRIP_LED_NUM,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,  // 显式指定 GRB
        .flags.invert_out = false,
    };

    led_strip_rmt_config_t rmt_config = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = RMT_RESOLUTION_HZ,
        .mem_block_symbols = 0,      // 自动分配
        .flags.with_dma = false,     // 多颗 LED 需要 DMA
    };

    esp_err_t ret = led_strip_new_rmt_device(&strip_config, &rmt_config, &led_strip);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create RMT LED strip: %s", esp_err_to_name(ret));
        return;
    }

    // 初始状态：关闭所有 LED
    led_strip_clear(led_strip);
    led_strip_refresh(led_strip);
    rgb_switch_on = false;
    ESP_LOGI(TAG, "RGB LED initialized (RMT led_strip) on GPIO %d, %d LEDs", RGB_LED_STRIP_GPIO, LED_STRIP_LED_NUM);
}


// ========== 控制接口 ==========
void rgb_led_set_switch(bool on)
{
    rgb_switch_on = on;
    if (!on) {
        // 关闭效果任务并熄灭所有 LED
        stop_effect_task();
        if (strip_mutex && led_strip) {
            if (xSemaphoreTake(strip_mutex, portMAX_DELAY) == pdTRUE) {
                led_strip_clear(led_strip);
                
                for (int i = 0; i < LED_STRIP_LED_NUM; i++) {
                    led_strip_set_pixel(led_strip, i, 0, 0, 0);
                }
                led_strip_refresh(led_strip);
                
                vTaskDelay(pdMS_TO_TICKS(2));
                xSemaphoreGive(strip_mutex);
            }
        }
    } else {
        rgb_led_update_output();
        start_effect_task();
    }
    ESP_LOGI(TAG, "Switch: %s", on ? "ON" : "OFF");
}



void rgb_led_set_mode(uint8_t mode)
{
    if (mode >= 1 && mode <= 4) {
        rgb_mode = (rgb_mode_t)mode;

        Music_Visualizer_Stop();       

        if (rgb_mode == RGB_MODE_STATIC) {
            // 静态模式不需要任何动画任务
            stop_effect_task();
            rgb_led_update_output();   
        } else {
            // 呼吸、脉动、日出模式：启动效果任务
            start_effect_task();
        }
        ESP_LOGI(TAG, "Mode set to %d", mode);
    }
}

void rgb_led_set_brightness(uint8_t brightness)
{
    if (brightness > 100) brightness = 100;
    rgb_brightness = brightness;
    if (rgb_switch_on && rgb_mode == RGB_MODE_STATIC) {
        rgb_led_update_output();
    }
    ESP_LOGI(TAG, "Brightness: %d%%", brightness);
}

void rgb_led_set_color(uint8_t r, uint8_t g, uint8_t b)
{
    rgb_r = r;
    rgb_g = g;
    rgb_b = b;
    if (rgb_switch_on && rgb_mode == RGB_MODE_STATIC) 
    {
        rgb_led_update_output();
    }
    ESP_LOGI(TAG, "Color: R=%d G=%d B=%d", r, g, b);
}

void rgb_led_stop_effect(void)
{
    stop_effect_task();
}

void rgb_led_set_spectrum(const float *levels, int num_bands)
{
    if (!rgb_switch_on) return;                     
    if (!led_strip || !strip_mutex) return;
    if (num_bands > LED_STRIP_LED_NUM) {
        num_bands = LED_STRIP_LED_NUM;              // 防止越界
    }

    if (xSemaphoreTake(strip_mutex, pdMS_TO_TICKS(10)) != pdTRUE) {
        return;                                    
    }

    // 预计算用户设置的全局亮度因子
    float brightness_factor = rgb_brightness / 100.0f;

    for (int i = 0; i < LED_STRIP_LED_NUM; i++) {
        if (i < num_bands) {
            // 限制 levels[i] 到 [0.0, 1.0]
            float lv = levels[i];
            if (lv < 0.0f) lv = 0.0f;
            if (lv > 1.0f) lv = 1.0f;

            // 最终颜色 = 用户设定颜色 × 全局亮度 × 频谱强度
            float factor = lv * brightness_factor;
            uint8_t r = (uint8_t)(rgb_r * factor);
            uint8_t g = (uint8_t)(rgb_g * factor);
            uint8_t b = (uint8_t)(rgb_b * factor);

            led_strip_set_pixel(led_strip, i, r, g, b);
        } else {
            // 清除超出频谱范围的灯珠
            led_strip_set_pixel(led_strip, i, 0, 0, 0);
        }
    }

    led_strip_refresh(led_strip);
    vTaskDelay(pdMS_TO_TICKS(2));                  
    xSemaphoreGive(strip_mutex);
}


// ========== 内部实现 ==========
static void rgb_led_update_output(void)
{
    if (!rgb_switch_on) return;
    if (!led_strip || !strip_mutex) return;

    // 计算亮度系数并应用到 RGB 分量
    float factor = rgb_brightness / 100.0f;
    uint8_t r_adj = (uint8_t)(rgb_r * factor);
    uint8_t g_adj = (uint8_t)(rgb_g * factor);
    uint8_t b_adj = (uint8_t)(rgb_b * factor);

    if (xSemaphoreTake(strip_mutex, portMAX_DELAY) == pdTRUE) {
        
        for (int i = 0; i < LED_STRIP_LED_NUM; i++) {
            led_strip_set_pixel(led_strip, i, r_adj, g_adj, b_adj);
        }
        
        led_strip_refresh(led_strip);
        
        vTaskDelay(pdMS_TO_TICKS(2)); 
        
        xSemaphoreGive(strip_mutex);
    }
}

static void rgb_led_write_scaled(uint8_t brightness_percent)
{
    if (!rgb_switch_on) return;
    if (!led_strip || !strip_mutex) return;

    if (brightness_percent > 100) brightness_percent = 100;
    float factor = (rgb_brightness / 100.0f) * (brightness_percent / 100.0f);
    uint8_t r_adj = (uint8_t)(rgb_r * factor);
    uint8_t g_adj = (uint8_t)(rgb_g * factor);
    uint8_t b_adj = (uint8_t)(rgb_b * factor);

    if (xSemaphoreTake(strip_mutex, portMAX_DELAY) == pdTRUE) {
        for (int i = 0; i < LED_STRIP_LED_NUM; i++) {
            led_strip_set_pixel(led_strip, i, r_adj, g_adj, b_adj);
        }
        led_strip_refresh(led_strip);
        vTaskDelay(pdMS_TO_TICKS(2));
        xSemaphoreGive(strip_mutex);
    }
}

// 效果任务：实现呼吸、脉动、日出模式
static void effect_task(void *arg)
{
    uint8_t step = 2;               // 呼吸渐变步长

    while (1) {
        switch (rgb_mode) {
            case RGB_MODE_STATIC:
                // 常亮模式：无需额外操作，颜色已由外部或 update_output 保持
                vTaskDelay(pdMS_TO_TICKS(1000));
                break;

            case RGB_MODE_BREATH:
                // 呼吸效果：亮度从 0 -> 100 -> 0 循环渐变
                for (int i = 0; i <= 100; i += step) {
                    rgb_led_write_scaled((uint8_t)i);
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
                for (int i = 100; i >= 0; i -= step) {
                    rgb_led_write_scaled((uint8_t)i);
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
                break;

            case RGB_MODE_PULSE:
                // 脉动效果：交替亮灭
                {
                    // 亮（所有灯珠）
                    rgb_led_write_scaled(100);
                    vTaskDelay(pdMS_TO_TICKS(300));

                    // 灭（所有灯珠）
                    if (strip_mutex && led_strip) {
                        if (xSemaphoreTake(strip_mutex, portMAX_DELAY) == pdTRUE) {
                            for (int i = 0; i < LED_STRIP_LED_NUM; i++) {
                                led_strip_set_pixel(led_strip, i, 0, 0, 0);
                            }
                            led_strip_refresh(led_strip);
                            xSemaphoreGive(strip_mutex);
                        }
                    }
                    vTaskDelay(pdMS_TO_TICKS(300));
                }
                break;

            case RGB_MODE_SUNRISE:
                // 日出唤醒：亮度从 0 线性上升到当前设定值
                for (int i = 0; i <= 100; i++) {
                    rgb_led_write_scaled((uint8_t)i);
                    vTaskDelay(pdMS_TO_TICKS(50));
                }
                // 完成后切换回常亮模式
                rgb_mode = RGB_MODE_STATIC;
                rgb_led_update_output();
                break;
        }
    }
}

static void start_effect_task(void)
{
    stop_effect_task(); 
    if (rgb_switch_on && rgb_mode != RGB_MODE_STATIC) {
        xTaskCreate(effect_task, "rgb_effect", 4096, NULL, 2, &effect_task_handle);
    }
}

static void stop_effect_task(void)
{
    if (effect_task_handle) {
        if (strip_mutex) {
            xSemaphoreTake(strip_mutex, portMAX_DELAY);
        }
        
        vTaskDelete(effect_task_handle);
        effect_task_handle = NULL;
        
        if (strip_mutex) {
            xSemaphoreGive(strip_mutex);
        }
    }
}

// ========== 模式查询接口 ==========
rgb_mode_t get_rgb_mode(void)
{
    return rgb_mode;
}

bool rgb_led_is_on(void)
{
    return rgb_switch_on;
}

uint8_t rgb_led_get_brightness(void)
{
    return rgb_brightness;
}

uint8_t rgb_led_get_r(void)
{
    return rgb_r;
}

uint8_t rgb_led_get_g(void)
{
    return rgb_g;
}

uint8_t rgb_led_get_b(void)
{
    return rgb_b;
}

// ========== 呼吸引导直接控制 ==========
// 绕过效果任务与全局状态，直接写入硬件，避免与 breath_guide 的状态互相覆盖
void rgb_led_direct_set(uint8_t r, uint8_t g, uint8_t b, uint8_t brightness)
{
    if (!led_strip || !strip_mutex) return;

    uint8_t brt = (brightness > 100) ? 100 : brightness;
    float factor = brt / 100.0f;

    uint8_t r_adj = (uint8_t)(r * factor);
    uint8_t g_adj = (uint8_t)(g * factor);
    uint8_t b_adj = (uint8_t)(b * factor);

    if (xSemaphoreTake(strip_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        for (int i = 0; i < LED_STRIP_LED_NUM; i++) {
            led_strip_set_pixel(led_strip, i, r_adj, g_adj, b_adj);
        }
        led_strip_refresh(led_strip);
        xSemaphoreGive(strip_mutex);
    }
}
