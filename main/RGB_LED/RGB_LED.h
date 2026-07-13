#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// RGB LED 模式定义
typedef enum {
    RGB_MODE_STATIC = 1,    // 常亮
    RGB_MODE_BREATH ,       // 呼吸
    RGB_MODE_PULSE,         // 脉动
    RGB_MODE_SUNRISE        // 日出唤醒
} rgb_mode_t;


void rgb_led_init(void);

void rgb_led_set_switch(bool on);

void rgb_led_set_mode(uint8_t mode);

void rgb_led_set_brightness(uint8_t brightness);

void rgb_led_set_color(uint8_t r, uint8_t g, uint8_t b);

void rgb_led_stop_effect(void);

void rgb_led_set_spectrum(const float *levels, int num_bands);

rgb_mode_t get_rgb_mode(void);

bool rgb_led_is_on(void);
uint8_t rgb_led_get_brightness(void);
uint8_t rgb_led_get_r(void);
uint8_t rgb_led_get_g(void);
uint8_t rgb_led_get_b(void);

/**
 * @brief 直接设置 LED 颜色与亮度（绕过效果任务，用于呼吸引导等精细控制）
 * @param r 红色分量 (0-255)
 * @param g 绿色分量 (0-255)
 * @param b 蓝色分量 (0-255)
 * @param brightness 亮度百分比 (0-100)，直接写入硬件
 */
void rgb_led_direct_set(uint8_t r, uint8_t g, uint8_t b, uint8_t brightness);


#ifdef __cplusplus
}
#endif
