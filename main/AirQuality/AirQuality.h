#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float    tvoc;       // 总有机挥发物 (mg/m³)
    float    hcho;       // 甲醛 (mg/m³)
    uint16_t co2;        // 二氧化碳 (ppm, 等效值)
    uint8_t  aqi;        // 空气质量指数 (1~6)
    float    temp;       // 温度 (℃)
    float    humidity;   // 湿度 (%RH)
    uint64_t timestamp;  // 最后更新时间戳 (微秒)
} air_quality_data_t;

void aq_init(uint8_t tx_pin, uint8_t rx_pin);
air_quality_data_t aq_get_data(void);
bool aq_data_valid(void);
void aq_start(void);
void aq_stop(void);

#ifdef __cplusplus
}
#endif
