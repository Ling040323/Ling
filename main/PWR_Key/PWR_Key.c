#include "PWR_Key.h"
#include "RGB_LED.h"
#include "Wireless.h"
#include <stdbool.h>
#include <stdint.h>
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "mc06le.h"
#include "MIC_Speech.h"

static const char *TAG = "PWR_KEY";

static uint8_t BAT_State = 0;
static bool key_was_pressed = false;
static bool key_action_handled = false;
static int64_t key_press_start_us = 0;

static uint32_t key_pressed_duration_ms(void)
{
    if (!key_was_pressed || key_press_start_us <= 0) return 0;
    return (uint32_t)((esp_timer_get_time() - key_press_start_us) / 1000);
}

void PWR_Loop(void)
{
    if (!BAT_State) return;

    bool pressed = (gpio_get_level(PWR_KEY_Input_PIN) == 0);
    if (pressed) {
        if (!key_was_pressed) {
            key_was_pressed = true;
            key_action_handled = false;
            key_press_start_us = esp_timer_get_time();
        }
        if (!key_action_handled && key_pressed_duration_ms() >= Device_Shutdown_Time_MS) {
            key_action_handled = true;
            Shutdown();
        }
        return;
    }

    if (key_was_pressed) {
        uint32_t held_ms = key_pressed_duration_ms();
        key_was_pressed = false;
        key_press_start_us = 0;

        ESP_LOGI(TAG, "KEY_BAT released after %lu ms", (unsigned long)held_ms);
        if (!key_action_handled && held_ms >= Device_Restart_Time_MS && held_ms < Device_Shutdown_Time_MS) {
            key_action_handled = true;
            Restart();
        }
    }
}

void Fall_Asleep(void)
{

}

void Restart(void)                              
{
    ESP_LOGW(TAG, "Long press 3s: enter AP provisioning mode and restart");
    wireless_enter_provisioning_mode();
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_restart();
}

static void blink_shutdown_hint(void)
{
    rgb_led_stop_effect();
    for (int i = 0; i < 3; i++) {
        rgb_led_direct_set(255, 255, 255, 100);
        vTaskDelay(pdMS_TO_TICKS(180));
        rgb_led_direct_set(0, 0, 0, 0);
        vTaskDelay(pdMS_TO_TICKS(180));
    }
}

void Shutdown(void)
{
  ESP_LOGW(TAG, "Long press 6s: shutdown");

//关机语音
play_predefined_audio(mc_fs_data, 80674);

  blink_shutdown_hint();
  gpio_set_level(PWR_Control_PIN, false);
  LCD_Backlight = 0;        
}

void configure_GPIO(int pin, gpio_mode_t Mode)
{
    gpio_reset_pin(pin);                                     
    gpio_set_direction(pin, Mode);
    if (Mode == GPIO_MODE_INPUT) {
        gpio_set_pull_mode(pin, GPIO_PULLUP_ONLY);
    }
}

void PWR_Init(void) {
  configure_GPIO(PWR_KEY_Input_PIN, GPIO_MODE_INPUT);    
  configure_GPIO(PWR_Control_PIN, GPIO_MODE_OUTPUT);
  gpio_set_level(PWR_Control_PIN, false);
  vTaskDelay(pdMS_TO_TICKS(100));

  BAT_State = 1;               
  gpio_set_level(PWR_Control_PIN, true);
  key_was_pressed = false;
  key_action_handled = false;
  key_press_start_us = 0;
  ESP_LOGI(TAG, "PWR key initialized on GPIO%d, control GPIO%d", PWR_KEY_Input_PIN, PWR_Control_PIN);
}
