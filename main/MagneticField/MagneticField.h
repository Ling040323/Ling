#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float    field_strength;   // 磁场强度 (Gs)，正=S极靠近，负=N极靠近
    float    voltage_mv;       // ADC 原始电压 (mV)
    uint64_t timestamp;        // 更新时间戳 (微秒)
} magnetic_field_data_t;

void mf_init(void);

void mf_init_with_handles(adc_oneshot_unit_handle_t adc_handle,
                          adc_cali_handle_t cali_handle);

magnetic_field_data_t mf_get_data(void);

bool mf_data_valid(void);

#ifdef __cplusplus
}
#endif
