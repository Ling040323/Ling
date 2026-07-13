#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BREATH_PHASE_INHALE = 0,   /**< 吸气，灯光缓慢变亮            */
    BREATH_PHASE_HOLD,         /**< 屏息，灯光保持最亮            */
    BREATH_PHASE_EXHALE,       /**< 呼气，灯光缓慢变暗至熄灭      */
    BREATH_PHASE_IDLE          /**< 空闲 / 未启动                 */
} breath_phase_t;

typedef void (*breath_bgm_cb_t)(void);

typedef struct {
    int  inhale_sec;            /**< 吸气秒数，默认 4   */
    int  hold_sec;              /**< 屏息秒数，默认 7   */
    int  exhale_sec;            /**< 呼气秒数，默认 8   */
    int  total_rounds;          /**< 总轮数，默认 6     */
    bool enable_aroma;          /**< 是否联动香薰                   */
    bool enable_ion;            /**< 是否联动负离子                  */
    uint8_t led_red;            /**< LED 颜色 R（0-255）            */
    uint8_t led_green;          /**< LED 颜色 G（0-255）            */
    uint8_t led_blue;           /**< LED 颜色 B（0-255）            */
    uint8_t led_max_brightness; /**< LED 最大亮度 %%（1-100）        */
    breath_bgm_cb_t  bgm_start_cb; /**< 背景音乐回调     */
} breath_guide_config_t;

/* ==================== 默认配置 ==================== */
/** 默认雾蓝光（柔和助眠），6 轮，全联动 */
#define BREATH_GUIDE_CONFIG_DEFAULT() { \
    .inhale_sec = 4,                    \
    .hold_sec   = 7,                    \
    .exhale_sec = 8,                    \
    .total_rounds = 6,                  \
    .enable_aroma = true,               \
    .enable_ion   = true,               \
    .led_red   = 150,                   \
    .led_green = 190,                   \
    .led_blue  = 220,                   \
    .led_max_brightness = 100,          \
    .bgm_start_cb = NULL,               \
}

/* ==================== 生命周期 API ==================== */
void breath_guide_init(void);

void breath_guide_start(void);

void breath_guide_start_with_config(const breath_guide_config_t *cfg);

void breath_guide_stop(void);

/* ==================== 状态查询 API ==================== */
bool             breath_guide_is_running(void);
breath_phase_t   breath_guide_get_phase(void);
int              breath_guide_get_current_round(void);

#ifdef __cplusplus
}
#endif