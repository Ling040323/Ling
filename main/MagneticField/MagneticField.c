#include "MagneticField.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "MAG_FIELD";

#define MF_ADC_CHANNEL      ADC_CHANNEL_2           // GPIO3
#define MF_ADC_ATTEN        ADC_ATTEN_DB_12         // 0~3.1V 范围
#define MF_SENSOR_VDD       3.3f                    // 传感器供电电压
#define MF_SENSITIVITY      1.4f                    // 灵敏度 (mV/Gs)
#define MF_DATA_STALE_MS    5000                    // 数据超时时间 (毫秒)

static magnetic_field_data_t g_mf_data = {0};
static SemaphoreHandle_t     g_mf_mutex = NULL;

static adc_oneshot_unit_handle_t s_adc_handle = NULL;
static adc_cali_handle_t         s_cali_handle = NULL;

/* ==================== 初始化函数 ==================== */
void mf_init(void)
{
    // 依赖外部全局变量（声明为 extern）
    extern adc_oneshot_unit_handle_t adc1_handle;
    extern adc_cali_handle_t adc1_cali_chan3_handle;

    ESP_LOGW(TAG, "Using deprecated mf_init() without explicit handles.");
    ESP_LOGW(TAG, "Please migrate to mf_init_with_handles() for robustness.");

    mf_init_with_handles(adc1_handle, adc1_cali_chan3_handle);
}

void mf_init_with_handles(adc_oneshot_unit_handle_t adc_handle,
                          adc_cali_handle_t cali_handle)
{
    // 1. 创建互斥锁
    if (g_mf_mutex == NULL) {
        g_mf_mutex = xSemaphoreCreateMutex();
        if (g_mf_mutex == NULL) {
            ESP_LOGE(TAG, "Failed to create mutex");
            return;
        }
    }

    // 2. 检查 ADC 句柄是否有效
    if (adc_handle == NULL) {
        ESP_LOGE(TAG, "ADC handle is NULL, initialization aborted");
        return;
    }
    s_adc_handle = adc_handle;
    s_cali_handle = cali_handle;  // 可为 NULL

    // 3. 配置 ADC 通道
    adc_oneshot_chan_cfg_t chan_cfg = {
        .atten    = MF_ADC_ATTEN,
        .bitwidth = ADC_BITWIDTH_DEFAULT,  // 12bit
    };
    esp_err_t ret = adc_oneshot_config_channel(s_adc_handle, MF_ADC_CHANNEL, &chan_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "ADC channel config failed: %s", esp_err_to_name(ret));
        return;
    }

    ESP_LOGI(TAG, "Magnetic field sensor initialized on ADC1 CH%d (GPIO3)", MF_ADC_CHANNEL);
}

/* ==================== 数据读取 ==================== */
magnetic_field_data_t mf_get_data(void)
{
    magnetic_field_data_t data = {0};
    int raw = 0;
    int voltage_mv = 0;

    // 1. 多次采样取平均
    long raw_sum = 0;
    const int samples = 8;
    for (int i = 0; i < samples; i++) {
        int r = 0;
        if (s_adc_handle == NULL) {
            ESP_LOGE(TAG, "ADC handle not initialized");
            return data;
        }
        adc_oneshot_read(s_adc_handle, MF_ADC_CHANNEL, &r);
        raw_sum += r;
    }
    raw = raw_sum / samples;

    // 2. 校准 → 电压(mV)
    if (s_cali_handle != NULL) {
        adc_cali_raw_to_voltage(s_cali_handle, raw, &voltage_mv);
    } else {
        // 无校准时手动换算（12bit, 11dB衰减, 参考电压~3.1V）
        voltage_mv = (int)(raw * 3100.0f / 4095.0f);
    }

    // 3. 电压 → 磁场强度（高斯）
    float v_zero = MF_SENSOR_VDD / 2.0f * 1000.0f;  // 1650 mV
    float field_gs = (voltage_mv - v_zero) / MF_SENSITIVITY;

    // 4. 填充并原子更新全局数据
    data.field_strength = field_gs;
    data.voltage_mv     = (float)voltage_mv;
    data.timestamp      = esp_timer_get_time();   // 微秒

    if (g_mf_mutex && xSemaphoreTake(g_mf_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        g_mf_data = data;
        xSemaphoreGive(g_mf_mutex);
    }

    return data;
}

bool mf_data_valid(void)
{
    bool valid = false;
    if (g_mf_mutex && xSemaphoreTake(g_mf_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        uint64_t now_us = esp_timer_get_time();
        uint64_t age_us = now_us - g_mf_data.timestamp;
        valid = (g_mf_data.timestamp > 0) && (age_us < (MF_DATA_STALE_MS * 1000ULL));
        xSemaphoreGive(g_mf_mutex);
    }
    return valid;
}
