#include "Aroma.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include <stdlib.h>
#include <string.h>

static const char *TAG = "Aroma";

// 模式参数
typedef struct {
    uint32_t interval_ms;   
    uint32_t pulse_ms;     
} aroma_params_t;

static const aroma_params_t mode_params[] = {
    [AROMA_MODE_OFF]        = { .interval_ms = 0,        .pulse_ms = 0 },
    [AROMA_MODE_ALWAYS_ON]  = { .interval_ms = 0,        .pulse_ms = 0 },
    [AROMA_MODE_LIGHT]      = { .interval_ms = 7 * 60 * 1000, .pulse_ms = 5000 },
    [AROMA_MODE_STRONG]     = { .interval_ms = 5 * 60 * 1000, .pulse_ms = 5000 }
};

typedef struct aroma_ctx {
    gpio_num_t gpio;
    esp_timer_handle_t periodic_timer;   
    esp_timer_handle_t pulse_off_timer;  
    aroma_mode_t mode;
} aroma_ctx_t;

static aroma_ctx_t *ctx_array[AROMA_CH_COUNT] = {0};

// ---------- 静态辅助函数 ----------
static void pulse_off_timer_cb(void *arg)
{
    aroma_ctx_t *ctx = (aroma_ctx_t *)arg;
    gpio_set_level(ctx->gpio, 0);
    ESP_LOGD(TAG, "Pulse off on GPIO %d", ctx->gpio);
}

static void do_pulse(aroma_ctx_t *ctx, uint32_t pulse_ms)
{
    if (ctx->pulse_off_timer) {
        esp_timer_stop(ctx->pulse_off_timer);
    }
    gpio_set_level(ctx->gpio, 1);
    ESP_LOGD(TAG, "Pulse on GPIO %d, off after %lu ms", ctx->gpio, pulse_ms);
    esp_timer_start_once(ctx->pulse_off_timer, pulse_ms * 1000);
}

static void aroma_periodic_timer_cb(void *arg)
{
    aroma_ctx_t *ctx = (aroma_ctx_t *)arg;
    if (ctx->mode != AROMA_MODE_LIGHT && ctx->mode != AROMA_MODE_STRONG) {
        return;
    }
    uint32_t pulse_ms = mode_params[ctx->mode].pulse_ms;
    if (pulse_ms > 0) {
        do_pulse(ctx, pulse_ms);
    }
}

static aroma_ctx_t* aroma_create(gpio_num_t gpio)
{
    aroma_ctx_t *ctx = calloc(1, sizeof(aroma_ctx_t));
    if (!ctx) {
        ESP_LOGE(TAG, "Failed to allocate context for GPIO %d", gpio);
        return NULL;
    }
    ctx->gpio = gpio;
    ctx->mode = AROMA_MODE_OFF;

    // 配置GPIO为输出，默认低电平
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << gpio),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    esp_err_t err = gpio_config(&io_conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GPIO %d config failed", gpio);
        free(ctx);
        return NULL;
    }
    gpio_set_level(gpio, 0);

    // 创建周期性定时器
    esp_timer_create_args_t periodic_args = {
        .callback = aroma_periodic_timer_cb,
        .arg = ctx,
        .name = "aroma_periodic"
    };
    err = esp_timer_create(&periodic_args, &ctx->periodic_timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create periodic timer for GPIO %d", gpio);
        free(ctx);
        return NULL;
    }

    // 创建脉冲关断一次性定时器
    esp_timer_create_args_t off_args = {
        .callback = pulse_off_timer_cb,
        .arg = ctx,
        .name = "aroma_pulse_off"
    };
    err = esp_timer_create(&off_args, &ctx->pulse_off_timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create pulse-off timer for GPIO %d", gpio);
        esp_timer_delete(ctx->periodic_timer);
        free(ctx);
        return NULL;
    }

    ESP_LOGI(TAG, "Aroma instance created on GPIO %d", gpio);
    return ctx;
}

// ---------- 接口实现 ----------
void aroma_init(void)
{
    gpio_num_t gpios[] = {AROMA_GPIO_CH0, AROMA_GPIO_CH1, AROMA_GPIO_CH2, AROMA_GPIO_CH3};
    for (int i = 0; i < AROMA_CH_COUNT; i++) {
        if (ctx_array[i] == NULL) {
            ctx_array[i] = aroma_create(gpios[i]);
            if (!ctx_array[i]) {
                ESP_LOGE(TAG, "Failed to init aroma channel %d", i);
            }
        } else {
            ESP_LOGW(TAG, "Channel %d already initialized", i);
        }
    }
}

// 设置指定通道的模式
static void set_mode_internal(aroma_ctx_t *ctx, aroma_mode_t mode)
{
    if (!ctx) return;
    if (mode > AROMA_MODE_STRONG) {
        ESP_LOGE(TAG, "Invalid mode %d", mode);
        return;
    }

    // 停止所有定时器
    if (ctx->periodic_timer) {
        esp_timer_stop(ctx->periodic_timer);
    }
    if (ctx->pulse_off_timer) {
        esp_timer_stop(ctx->pulse_off_timer);
    }

    ctx->mode = mode;

    // 根据模式设置GPIO和定时器
    if (mode == AROMA_MODE_OFF) {
        gpio_set_level(ctx->gpio, 0);
    } else if (mode == AROMA_MODE_ALWAYS_ON) {
        gpio_set_level(ctx->gpio, 1);
    } else { 
        gpio_set_level(ctx->gpio, 0);
        uint32_t interval_ms = mode_params[mode].interval_ms;
        if (interval_ms > 0) {
            esp_timer_start_periodic(ctx->periodic_timer, interval_ms * 1000);
            ESP_LOGI(TAG, "GPIO %d: Timer started, interval=%lu ms", ctx->gpio, interval_ms);
        }
    }

    const char *mode_str = (mode == AROMA_MODE_ALWAYS_ON) ? "ALWAYS_ON" :
                           (mode == AROMA_MODE_LIGHT) ? "LIGHT" :
                           (mode == AROMA_MODE_STRONG) ? "STRONG" : "OFF";
    ESP_LOGI(TAG, "GPIO %d mode set to %s", ctx->gpio, mode_str);
}

// 索引接口
void aroma_set_mode_ch(uint8_t ch, aroma_mode_t mode)
{
    if (ch >= AROMA_CH_COUNT) {
        ESP_LOGE(TAG, "Invalid channel %d", ch);
        return;
    }
    if (!ctx_array[ch]) {
        ESP_LOGE(TAG, "Channel %d not initialized", ch);
        return;
    }
    set_mode_internal(ctx_array[ch], mode);
}

void aroma_set_switch_ch(uint8_t ch, bool on)
{
    if (ch >= AROMA_CH_COUNT || !ctx_array[ch]) {
        ESP_LOGE(TAG, "Invalid or uninitialized channel %d", ch);
        return;
    }
    aroma_set_mode_ch(ch, on ? AROMA_MODE_ALWAYS_ON : AROMA_MODE_OFF);
}

aroma_mode_t aroma_get_mode_ch(uint8_t ch)
{
    if (ch >= AROMA_CH_COUNT || !ctx_array[ch]) {
        return AROMA_MODE_OFF;
    }
    return ctx_array[ch]->mode;
}

void aroma_set_mode(aroma_mode_t mode)
{
    aroma_set_mode_ch(0, mode);
}

void aroma_set_switch(bool on)
{
    aroma_set_switch_ch(0, on);
}

aroma_mode_t aroma_get_mode(void)
{
    return aroma_get_mode_ch(0);
}
