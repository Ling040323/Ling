#include "breath_guide.h"
#include "RGB_LED.h"
#include "Aroma.h"
#include "Ion.h"
#include "MIC_Speech.h"

//#include "rmiofo.h"
//#include "aqmcoa.h"
//#include "aeuphb.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

static const char *TAG = "BreathGuide";

static TaskHandle_t      s_bg_task_handle = NULL;
static volatile bool     s_running         = false;
static volatile breath_phase_t s_phase     = BREATH_PHASE_IDLE;
static volatile int      s_round           = 0;

static breath_guide_config_t s_cfg;

/* ==================== 单步亮度渐变 ==================== */
static void led_ramp(uint8_t r, uint8_t g, uint8_t b,
                     uint8_t from_brt, uint8_t to_brt,
                     uint32_t duration_ms)
{
    if (duration_ms == 0) {
        rgb_led_direct_set(r, g, b, to_brt);
        return;
    }

    const uint32_t step_ms   = 30;   
    const uint32_t steps     = duration_ms / step_ms;
    if (steps == 0) {
        rgb_led_direct_set(r, g, b, to_brt);
        return;
    }

    float delta = (float)((int)to_brt - (int)from_brt) / (float)steps;

    for (uint32_t i = 0; i < steps; i++) {
        if (!s_running) return;  

        uint8_t cur = (uint8_t)((float)from_brt + delta * (float)(i + 1));
        rgb_led_direct_set(r, g, b, cur);
        vTaskDelay(pdMS_TO_TICKS(step_ms));
    }

    // 确保最终值精确
    rgb_led_direct_set(r, g, b, to_brt);
}

/* ==================== 呼吸引导任务 ==================== */
static void breath_guide_task(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "======== 4-7-8 呼吸引导启动 ========");
    ESP_LOGI(TAG, "配置: 吸气%ds / 屏息%ds / 呼气%ds × %d 轮",
             s_cfg.inhale_sec, s_cfg.hold_sec, s_cfg.exhale_sec, s_cfg.total_rounds);

    uint8_t r         = s_cfg.led_red;
    uint8_t g         = s_cfg.led_green;
    uint8_t b         = s_cfg.led_blue;
    uint8_t max_brt   = s_cfg.led_max_brightness;
    uint8_t low_brt   = (uint8_t)((uint16_t)max_brt * 5 / 100);  

    // ---- 第一阶段：三句预置语音 ----
    ESP_LOGI(TAG, "=== 语音引导阶段 ===");

    // 句1
    ESP_LOGI(TAG, "播放语音: 放松身体");
    // play_predefined_audio(rm_fs_data, 128034);
    if (!s_running) goto cleanup;

    // 句2
    ESP_LOGI(TAG, "播放语音: 跟随音乐互动");
    // play_predefined_audio(aq_fs_data, 126754);
    if (!s_running) goto cleanup;

    // 句3
    ESP_LOGI(TAG, "播放语音: 鼻子吸气%d秒，屏住呼吸%d秒，嘴巴吐气%d秒",
             s_cfg.inhale_sec, s_cfg.hold_sec, s_cfg.exhale_sec);
    // play_predefined_audio(ae_fs_data, 194594);
    if (!s_running) goto cleanup;

    // ---- 联动初始化 ----
    rgb_led_set_switch(true);
    rgb_led_set_color(r, g, b);
    // 先设定为深雾蓝最低亮度，避免闪亮
    rgb_led_direct_set(r, g, b, low_brt);

    if (s_cfg.enable_aroma) {
        aroma_set_mode(AROMA_MODE_ALWAYS_ON);
        ESP_LOGI(TAG, "香薰已联动开启");
    }
    if (s_cfg.enable_ion) {
        ion_set_switch(true);
        ion_set_level(ION_LEVEL_SILENT);
        ESP_LOGI(TAG, "负离子已联动开启（静音档）");
    }

    // ---- 第二阶段：主循环逐轮执行 ----
    for (int round = 0; round < s_cfg.total_rounds; round++) {
        if (!s_running) break;
        s_round = round + 1;
        ESP_LOGI(TAG, "--- 第 %d/%d 轮 ---", s_round, s_cfg.total_rounds);

        // ===== 阶段 1：吸气（深雾蓝→浅雾蓝） =====
        s_phase = BREATH_PHASE_INHALE;
        ESP_LOGI(TAG, "▶ 吸气 %d 秒（深雾蓝→浅雾蓝）", s_cfg.inhale_sec);
        led_ramp(r, g, b, low_brt, max_brt, (uint32_t)s_cfg.inhale_sec * 1000);
        if (!s_running) break;

        // ===== 阶段 2：屏息（固定浅雾蓝最高亮度） =====
        s_phase = BREATH_PHASE_HOLD;
        ESP_LOGI(TAG, "⏸ 屏息 %d 秒（浅雾蓝保持）", s_cfg.hold_sec);
        vTaskDelay(pdMS_TO_TICKS((uint32_t)s_cfg.hold_sec * 1000));
        if (!s_running) break;

        // ===== 阶段 3：呼气（浅雾蓝→深雾蓝，直至熄灭） =====
        s_phase = BREATH_PHASE_EXHALE;
        ESP_LOGI(TAG, "◀ 呼气 %d 秒（浅雾蓝→深雾蓝→熄灭）", s_cfg.exhale_sec);
        led_ramp(r, g, b, max_brt, low_brt, (uint32_t)s_cfg.exhale_sec * 1000);
        if (!s_running) break;
    }

    // 最终熄灭
    rgb_led_direct_set(r, g, b, 0);

    // ---- 第三阶段：引导结束，回调播放背景音乐 ----
    if (s_cfg.bgm_start_cb) {
        ESP_LOGI(TAG, "呼吸引导完成，回调播放背景音乐");
        s_cfg.bgm_start_cb();
    }

cleanup:
    s_phase = BREATH_PHASE_IDLE;
    s_running = false;

    rgb_led_set_switch(false);

    if (s_cfg.enable_aroma) {
        aroma_set_mode(AROMA_MODE_OFF);
        ESP_LOGI(TAG, "香薰已关闭");
    }
    if (s_cfg.enable_ion) {
        ion_set_switch(false);
        ESP_LOGI(TAG, "负离子已关闭");
    }

    ESP_LOGI(TAG, "======== 4-7-8 呼吸引导结束 ========");
    s_bg_task_handle = NULL;
    vTaskDelete(NULL);
}

/* ==================== 生命周期 API ==================== */
void breath_guide_init(void)
{
    ESP_LOGI(TAG, "Breath Guide module initialized");
}

void breath_guide_start(void)
{
    breath_guide_config_t default_cfg = BREATH_GUIDE_CONFIG_DEFAULT();
    breath_guide_start_with_config(&default_cfg);
}

void breath_guide_start_with_config(const breath_guide_config_t *cfg)
{
    if (s_running) {
        ESP_LOGW(TAG, "呼吸引导已在运行中，先停止当前引导");
        breath_guide_stop();
        vTaskDelay(pdMS_TO_TICKS(200));  
    }

    if (cfg == NULL) {
        s_cfg = (breath_guide_config_t)BREATH_GUIDE_CONFIG_DEFAULT();
    } else {
        s_cfg = *cfg;
    }

    // 参数合法性限制
    if (s_cfg.inhale_sec  < 2)  s_cfg.inhale_sec  = 2;
    if (s_cfg.inhale_sec  > 10) s_cfg.inhale_sec  = 10;
    if (s_cfg.hold_sec    < 2)  s_cfg.hold_sec    = 2;
    if (s_cfg.hold_sec    > 15) s_cfg.hold_sec    = 15;
    if (s_cfg.exhale_sec  < 2)  s_cfg.exhale_sec  = 2;
    if (s_cfg.exhale_sec  > 20) s_cfg.exhale_sec  = 20;
    if (s_cfg.total_rounds < 1) s_cfg.total_rounds = 1;
    if (s_cfg.total_rounds > 20) s_cfg.total_rounds = 20;
    if (s_cfg.led_max_brightness > 100) s_cfg.led_max_brightness = 100;

    s_running = true;
    s_phase   = BREATH_PHASE_IDLE;

    BaseType_t ret = xTaskCreatePinnedToCore(
        breath_guide_task,
        "BreathGuide",
        4 * 1024,
        NULL,
        4,
        &s_bg_task_handle,
        1                       // 在 Core 1 上运行，避免与音频任务冲突
    );

    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create BreathGuide task");
        s_running = false;
    }
}

void breath_guide_stop(void)
{
    s_running = false;
    if (s_bg_task_handle) {
        // 等待任务自行退出
        uint32_t timeout = 2000;
        while (s_bg_task_handle && timeout > 0) {
            vTaskDelay(pdMS_TO_TICKS(50));
            timeout -= 50;
        }
        if (s_bg_task_handle) {
            vTaskDelete(s_bg_task_handle);
            s_bg_task_handle = NULL;
        }
    }
    s_phase = BREATH_PHASE_IDLE;
}

/* ==================== 状态查询 ==================== */
bool breath_guide_is_running(void)
{
    return s_running;
}

breath_phase_t breath_guide_get_phase(void)
{
    return s_phase;
}

int breath_guide_get_current_round(void)
{
    return s_round;
}
