#include "ion.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_log.h"

static const char *TAG = "ION";

// ========== 硬件引脚配置 ==========
#define ION_EN_GPIO         21      // 负离子+风扇 共用使能引脚（高电平同时启动）
#define FAN_PWM_GPIO        18      // 风扇 PWM 调速引脚

// ========== PWM 配置（仅用于风扇调速） ==========
#define FAN_PWM_TIMER       LEDC_TIMER_2
#define FAN_PWM_CH          LEDC_CHANNEL_4
#define FAN_PWM_FREQ        25000              // 25 kHz
#define FAN_PWM_RES         LEDC_TIMER_8_BIT   // 8位分辨率，占空比0~255

static bool ion_switch_on = false;
static ion_level_t ion_level = ION_LEVEL_STANDARD;

static void ion_set_hardware(bool on, ion_level_t level);
static void ion_update_output(void);

// ========== 初始化 ==========
void ion_init(void)
{
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << ION_EN_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    gpio_config(&io_conf);
    gpio_set_level(ION_EN_GPIO, 0);  

    // ========== 风扇 PWM 初始化 ==========
    ledc_timer_config_t fan_timer_conf = {
        .speed_mode       = LEDC_LOW_SPEED_MODE,
        .timer_num        = FAN_PWM_TIMER,
        .duty_resolution  = FAN_PWM_RES,
        .freq_hz          = FAN_PWM_FREQ,
        .clk_cfg          = LEDC_AUTO_CLK
    };
    ESP_ERROR_CHECK(ledc_timer_config(&fan_timer_conf));

    ledc_channel_config_t fan_ch_conf = {
        .gpio_num       = FAN_PWM_GPIO,
        .speed_mode     = LEDC_LOW_SPEED_MODE,
        .channel        = FAN_PWM_CH,
        .intr_type      = LEDC_INTR_DISABLE,
        .timer_sel      = FAN_PWM_TIMER,
        .duty           = 0,
        .hpoint         = 0
    };
    ESP_ERROR_CHECK(ledc_channel_config(&fan_ch_conf));
    ESP_LOGI(TAG, "Ion generator + Fan initialized (Shared EN on GPIO%d, Fan PWM on GPIO%d)", ION_EN_GPIO, FAN_PWM_GPIO);
}

// ========== 硬件控制 ==========
static void ion_set_hardware(bool on, ion_level_t level)
{
    if (on) {
        gpio_set_level(ION_EN_GPIO, 1);  

        // 根据档位设置风扇转速（PWM 占空比）
        uint32_t fan_duty = 0;
        switch (level) {
            case ION_LEVEL_SILENT:   fan_duty = 85;  break;   // 静音档：风扇低速
            case ION_LEVEL_STANDARD: fan_duty = 170; break;   // 标准档：中速
            case ION_LEVEL_STRONG:   fan_duty = 255; break;   // 强劲档：风扇全速
            default:                 fan_duty = 0;   break;
        }
        ledc_set_duty(LEDC_LOW_SPEED_MODE, FAN_PWM_CH, fan_duty);
        ledc_update_duty(LEDC_LOW_SPEED_MODE, FAN_PWM_CH);
        ESP_LOGD(TAG, "Hardware ON (Ion+Fan), level=%d, fan_duty=%u", level, (unsigned int)fan_duty);
    } else {
        gpio_set_level(ION_EN_GPIO, 0);  // 同时关闭：负离子模块 + 风扇
        ledc_set_duty(LEDC_LOW_SPEED_MODE, FAN_PWM_CH, 0);
        ledc_update_duty(LEDC_LOW_SPEED_MODE, FAN_PWM_CH);
        ESP_LOGD(TAG, "Hardware OFF (Ion+Fan)");
    }
}

static void ion_update_output(void)
{
    ion_set_hardware(ion_switch_on, ion_level);
}

// ========== 控制接口 ==========
void ion_set_switch(bool on)
{
    ion_switch_on = on;
    ion_update_output();
    ESP_LOGI(TAG, "Switch: %s (Ion+Fan)", on ? "ON" : "OFF");
}

void ion_set_level(uint8_t level)
{
    if (level >= 1 && level <= 3) {
        ion_level = (ion_level_t)level;
        if (ion_switch_on) {
            ion_update_output();
        }
        ESP_LOGI(TAG, "Level set to %d (Fan PWM adjusted)", level);
    }
}

bool ion_is_on(void)
{
    return ion_switch_on;
}

uint8_t ion_get_level(void)
{
    return (uint8_t)ion_level;
}
