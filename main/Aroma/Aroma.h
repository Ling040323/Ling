#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "driver/gpio.h"

#ifdef __cplusplus
extern "C" {
#endif

// 香薰模式
typedef enum {
    AROMA_MODE_OFF = 0,        // 关闭
    AROMA_MODE_ALWAYS_ON,      // 常开：持续喷
    AROMA_MODE_LIGHT,          // 淡香：每7分钟喷5秒
    AROMA_MODE_STRONG          // 浓香：每5分钟喷5秒
} aroma_mode_t;

#define AROMA_CH_COUNT          4
#define AROMA_GPIO_CH0          GPIO_NUM_46        // 默认
#define AROMA_GPIO_CH1          GPIO_NUM_5   
#define AROMA_GPIO_CH2          GPIO_NUM_4    
#define AROMA_GPIO_CH3          GPIO_NUM_1

void aroma_init(void);

void aroma_set_mode(aroma_mode_t mode);
void aroma_set_switch(bool on);
aroma_mode_t aroma_get_mode(void);

void aroma_set_mode_ch(uint8_t ch, aroma_mode_t mode);
void aroma_set_switch_ch(uint8_t ch, bool on);
aroma_mode_t aroma_get_mode_ch(uint8_t ch);

#ifdef __cplusplus
}
#endif
