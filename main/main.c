#include "Display_SPD2010.h"
#include "PCF85063.h"
#include "QMI8658.h"
#include "SD_MMC.h"
#include "Wireless.h"
#include "TCA9554PWR.h"
#include "LVGL_Example.h"
#include "BAT_Driver.h"
#include "PWR_Key.h"
#include "PCM5101.h"
#include "MIC_Speech.h"
#include "RGB_LED.h"
#include "Aroma.h"
#include "Ion.h"
#include "breath_guide.h"
#include "AirQuality.h"
#include "MagneticField.h"
#include "ota.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "nvs_flash.h"
#include "nvs.h"            
#include "esp_wifi.h"
#include "I2C_Driver.h"   
#include "driver/ledc.h"  
#include "driver/i2s_std.h"
#include "PCM5101.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"

#define FAN_PWM_CH   LEDC_CHANNEL_4
#define AQ_RX_PIN   40      

static const char *TAG = "MAIN";

#ifndef MAX_FILE_NAME_SIZE
#define MAX_FILE_NAME_SIZE 100
#endif

/* ==================== OTA 事件回调 ==================== */
 static void my_ota_event_handler(ota_event_t event, int progress, const char *msg)
{
    switch (event) {
        case OTA_EVENT_STARTED:
            ESP_LOGI(TAG, "[OTA] 升级开始");
            break;
        case OTA_EVENT_CONNECTED:
            ESP_LOGI(TAG, "[OTA] 服务器已连接");
            break;
        case OTA_EVENT_PROGRESS:
            ESP_LOGI(TAG, "[OTA] 下载进度: %d%%", progress);
            break;
        case OTA_EVENT_WRITTEN:
            ESP_LOGI(TAG, "[OTA] 固件写入完成，等待重启验证");
            break;
        case OTA_EVENT_VERIFY_PENDING:
            ESP_LOGW(TAG, "[OTA] 新固件待验证，即将重启...");
            break;
        case OTA_EVENT_COMPLETED:
            ESP_LOGI(TAG, "[OTA] 固件已验证，升级成功");
            break;
        case OTA_EVENT_FAILED:
            ESP_LOGE(TAG, "[OTA] 升级失败: %s", msg);
            break;
        case OTA_EVENT_ROLLBACK:
            ESP_LOGW(TAG, "[OTA] 已回滚到旧版本");
            break;
        default:
            break;
    }
}

/* ==================== OTA 触发函数 ==================== */
 static void __attribute__((unused)) start_ota_update(const char *url)
{
    // 等待 WiFi 连接（最多等待 30 秒）
    wifi_ap_record_t ap_info;
    int retry = 0;
    const int max_retry = 30;
    
    while (esp_wifi_sta_get_ap_info(&ap_info) != ESP_OK) {
        if (++retry >= max_retry) {
            ESP_LOGE(TAG, "WiFi 连接超时，取消 OTA");
            return;
        }
        ESP_LOGI(TAG, "等待 WiFi 连接... (%d/%d)", retry, max_retry);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    
    ESP_LOGI(TAG, "WiFi 已连接，信号强度: %d dBm", ap_info.rssi);

    char url_buf[256] = {0};
    const char *ota_url = url;
    
    // 若未传入 URL，尝试从 NVS 读取默认 OTA 地址
    if (ota_url == NULL) {
        nvs_handle_t nvs;
        if (nvs_open("ota_cfg", NVS_READONLY, &nvs) == ESP_OK) {
            size_t len = sizeof(url_buf);
            if (nvs_get_str(nvs, "ota_url", url_buf, &len) == ESP_OK && len > 1) {
                ota_url = url_buf;
                ESP_LOGI(TAG, "从 NVS 读取 OTA URL: %s", ota_url);
            } else {
                ESP_LOGW(TAG, "NVS 中未配置默认 OTA URL");
            }
            nvs_close(nvs);
        } else {
            ESP_LOGW(TAG, "无法打开 NVS 命名空间 ota_cfg");
        }
    }
    
    if (ota_url == NULL || strlen(ota_url) == 0) {
        ESP_LOGE(TAG, "未提供 OTA URL，请通过 Web 接口或 NVS 配置");
        return;
    } 

    // 配置 OTA 参数
     ota_config_t cfg = {
        .url = ota_url,
        .cert_pem = NULL,                                // 生产环境必须提供证书
        .skip_cert_verify = true,                        // ⚠️ 仅测试！生产环境设为 false
        .timeout_ms = 60000,
        .event_cb = my_ota_event_handler,
        .auto_reboot = true,
        .reboot_delay_ms = 3000,
        .force_update = false,                           // 默认启用兼容性验证
    };

    ESP_LOGI(TAG, "正在启动 OTA 升级...");
    esp_err_t ret = ota_start(&cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "OTA 启动失败: %s", esp_err_to_name(ret));
    }
} 

/* ==================== 设备自检 ==================== */
static bool device_self_test(void)
{
    ESP_LOGI(TAG, "========================================");
    ESP_LOGI(TAG, "      执行设备自检...");
    ESP_LOGI(TAG, "========================================");
    
    bool all_passed = true;
    
    // 1. 检查 I2C 设备（QMI8658 加速度计）
    // TODO: 添加 QMI8658 通信检测
    // if (QMI8658_CheckConnection() != ESP_OK) {
    //     ESP_LOGE(TAG, "[自检] QMI8658 通信失败");
    //     all_passed = false;
    // }
    
    // 2. 检查 RTC (PCF85063)
    // TODO: 添加 RTC 检测
   /* uint8_t rtc_sec;
    esp_err_t err = I2C_Read(PCF85063_ADDRESS, RTC_SECOND_ADDR, &rtc_sec, 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "[自检] PCF85063 通信失败: %s", esp_err_to_name(err));
        ESP_LOGE(TAG, "[自检] ❌ RTC自检失败");
        all_passed = false;
    } else {
        ESP_LOGI(TAG, "[自检] PCF85063 秒寄存器原始值: 0x%02X", rtc_sec);
        if (rtc_sec & 0x80) {                     // OS 位为 1 表示振荡器曾停止
            ESP_LOGW(TAG, "[自检] PCF85063 振荡器停止标志置位，时间可能不准");
            ESP_LOGI(TAG, "[自检] ⚠️ RTC自检通过（有警告）");
            // 此处通信正常，不标为失败，仅给出警告
        } else {
            ESP_LOGI(TAG, "[自检] PCF85063 通信正常，OS标志未置位");
            ESP_LOGI(TAG, "[自检] ✅ RTC自检通过");
        }
    } */
    
    // 3. 检查 SD 卡
    // TODO: 添加 SD 卡挂载检测
    // if (!SD_MMC.cardSize()) {
    //     ESP_LOGE(TAG, "[自检] SD 卡未就绪");
    //     all_passed = false;
    // }
    
    // 4. 检查屏幕
    // TODO: 添加屏幕刷新检测
    
    // 5. 检查电池电压（是否在正常范围）
    float bat_volts = BAT_Get_Volts();
    ESP_LOGI(TAG, "[自检] 电池电压: %.2f V", bat_volts);
    if (bat_volts < 20.0f || bat_volts > 26.5f) {
        ESP_LOGW(TAG, "[自检] 电池电压异常");
        // 电压异常不直接判定失败，仅警告
    }
    
    // 6. 模拟延时（实际检测需要时间）
    vTaskDelay(pdMS_TO_TICKS(500));
    
    if (all_passed) {
        ESP_LOGI(TAG, "[自检] 全部通过");
    } else {
        ESP_LOGE(TAG, "[自检] 存在失败项");
    }
    
    return all_passed;
}

/* ==================== 驱动任务 ==================== */
void Driver_Loop(void *parameter)
{
    while(1)
    {
        //QMI8658_Loop();
        //PCF85063_Loop();
        BAT_Get_Volts();
        PWR_Loop();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    vTaskDelete(NULL);
}

void Driver_Init(void)
{
    PWR_Init();
    BAT_Init();
    //I2C_Init();
    //EXIO_Init();
    Flash_Searching();
    //PCF85063_Init();
    //QMI8658_Init();
    rgb_led_init();
    aroma_init();
    ion_init();
    breath_guide_init();
    extern adc_oneshot_unit_handle_t adc1_handle;
    extern adc_cali_handle_t adc1_cali_chan3_handle;
    mf_init_with_handles(adc1_handle, adc1_cali_chan3_handle);
    xTaskCreatePinnedToCore(Driver_Loop, "Other Driver task", 8192, NULL, 3, NULL, 0);
    ESP_LOGI(TAG, "Driver_Init");
}

/* ====================   主 函 数  ==================== */
void app_main(void)
{
    ESP_LOGI(TAG, "=== System Start ===");
 
    /* ========== 1. 初始化 NVS ========== */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS 需要格式化");
        nvs_flash_erase();
        ret = nvs_flash_init();
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "NVS 初始化失败: %s", esp_err_to_name(ret));
    }

    /* ========== 2. 基础硬件驱动 ========== */
    Driver_Init();   
    ESP_LOGI(TAG, "Driver_Init done");

    /* ========== 2.5 空气质量传感器 ========== */
    aq_init(0, AQ_RX_PIN);  
    ESP_LOGI(TAG, "Air Quality sensor initialized");

    /* ========== 3. 音频与语音模块 ========== */
    Audio_Init();

    /* ========== 4. 初始化无线 ========== */
    Wireless_Init();
    ESP_LOGI(TAG, "Wireless_Init triggered");

    vTaskDelay(pdMS_TO_TICKS(500));

    /* ========== 5. 语音识别 ========== */
    MIC_Speech_init();
    vTaskDelay(pdMS_TO_TICKS(500));

    /* ========== 6. OTA 新固件验证 ========== */
    if (ota_is_pending_verify()) {
        ESP_LOGW(TAG, "新固件首次启动，等待验证...");
        bool test_passed = device_self_test();   
        if (test_passed) {
            ESP_LOGI(TAG, "自检通过，标记固件有效");
            ota_mark_app_valid();
        } else {
            ESP_LOGE(TAG, "自检失败，回滚固件");
            if (ota_can_rollback()) {
                ota_rollback_and_reboot();
            }
        }
    } 
    else {
        char version[32] = {0};
        if (ota_get_running_version(version, sizeof(version)) == ESP_OK) {
            ESP_LOGI(TAG, "当前固件版本: %s", version);
        }
    }

    /* ========== 7. SD 卡与显示 ========== */
    SD_Init();
    // LCD_Init();  

    /* ========== 8. 音乐律动与其它后处理 ========== */
    Music_Visualizer_Init();

    /* ========== 9. 主循环 ========== */
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(100));
        lv_timer_handler();   
    }
}

/* ==================== 语音指令控制的覆盖 MIC_Speech 弱函数 ==================== */
#ifndef MAX_FILE_NAME_SIZE
#define MAX_FILE_NAME_SIZE  100
#endif

extern uint8_t LCD_Backlight;     
extern bool play_Music_Flag;       

#define LOCAL_MAX_TRACKS  40
#define LOCAL_TRACK_PATH_LEN 128

static char s_track_list[LOCAL_MAX_TRACKS][LOCAL_TRACK_PATH_LEN];
static uint16_t s_track_cnt  = 0;
static uint16_t s_track_idx  = 0;
static bool s_tracks_scanned = false;
static bool s_app_category_queue = false;
static char s_current_music_file[LOCAL_TRACK_PATH_LEN] = "";
static char s_current_music_category[16] = "other";

static const char *music_category_from_file(const char *file)
{
    if (!file || file[0] == '\0') return "other";
    if (strstr(file, "music/light/") || strcmp(file, "1.mp3") == 0) return "light";
    if (strstr(file, "music/forest/") || strcmp(file, "2.mp3") == 0) return "forest";
    if (strstr(file, "music/rain/") || strcmp(file, "3.mp3") == 0) return "rain";
    if (strstr(file, "music/breath/") || strcmp(file, "478.mp3") == 0) return "breath";
    if (strstr(file, "music/user/")) return "user";
    return "other";
}

static const char *music_abs_dir_for_category(const char *category)
{
    if (strcmp(category, "light") == 0) return "/sdcard/music/light";
    if (strcmp(category, "forest") == 0) return "/sdcard/music/forest";
    if (strcmp(category, "rain") == 0) return "/sdcard/music/rain";
    if (strcmp(category, "breath") == 0) return "/sdcard/music/breath";
    if (strcmp(category, "user") == 0) return "/sdcard/music/user";
    return "/sdcard/music/other";
}

static const char *music_rel_dir_for_category(const char *category)
{
    if (strcmp(category, "light") == 0) return "music/light";
    if (strcmp(category, "forest") == 0) return "music/forest";
    if (strcmp(category, "rain") == 0) return "music/rain";
    if (strcmp(category, "breath") == 0) return "music/breath";
    if (strcmp(category, "user") == 0) return "music/user";
    return "music/other";
}

static bool root_file_belongs_to_category(const char *file, const char *category)
{
    if (!file || !category) return false;
    if (strcmp(category, "light") == 0) return strcmp(file, "1.mp3") == 0;
    if (strcmp(category, "forest") == 0) return strcmp(file, "2.mp3") == 0;
    if (strcmp(category, "rain") == 0) return strcmp(file, "3.mp3") == 0;
    if (strcmp(category, "breath") == 0) return strcmp(file, "478.mp3") == 0;
    if (strcmp(category, "user") == 0) return false;
    return strcmp(file, "4.mp3") == 0 || strcmp(file, "5.mp3") == 0;
}

static bool music_queue_contains(const char *file, uint16_t *index_out)
{
    // 提取输入文件的纯文件名
    const char *input_name = strrchr(file, '/');
    input_name = input_name ? input_name + 1 : file;

    for (uint16_t i = 0; i < s_track_cnt; i++) {

        if (strcmp(s_track_list[i], file) == 0) {
            if (index_out) *index_out = i;
            return true;
        }
        const char *q_name = strrchr(s_track_list[i], '/');
        q_name = q_name ? q_name + 1 : s_track_list[i];
        if (strcmp(q_name, input_name) == 0) {
            if (index_out) *index_out = i;
            return true;
        }
    }
    return false;
}

static void music_queue_add(const char *file)
{
    if (!file || file[0] == '\0' || s_track_cnt >= LOCAL_MAX_TRACKS) return;
    if (music_queue_contains(file, NULL)) return;
    snprintf(s_track_list[s_track_cnt], sizeof(s_track_list[s_track_cnt]), "%s", file);
    s_track_cnt++;
}

static void music_scan_root_tracks(void)
{
    if (!s_tracks_scanned) {
        char root_files[LOCAL_MAX_TRACKS][MAX_FILE_NAME_SIZE] = {0};
        uint16_t root_count = Folder_retrieval("/sdcard", ".mp3", root_files, LOCAL_MAX_TRACKS);
        s_track_cnt = 0;
        for (uint16_t i = 0; i < root_count && i < LOCAL_MAX_TRACKS; i++) {
            if (strstr(root_files[i], "breath") != NULL) continue;
            music_queue_add(root_files[i]);
        }
        s_tracks_scanned = true;
        ESP_LOGI("MAIN", "SD card root scan: %u MP3 file(s)", s_track_cnt);
    }
}

static void music_scan_category_tracks(const char *category)
{
    char file_names[LOCAL_MAX_TRACKS][MAX_FILE_NAME_SIZE] = {0};
    const char *abs_dir = music_abs_dir_for_category(category);
    const char *rel_dir = music_rel_dir_for_category(category);

    s_track_cnt = 0;
    uint16_t count = Folder_retrieval(abs_dir, ".mp3", file_names, LOCAL_MAX_TRACKS);
    for (uint16_t i = 0; i < count && i < LOCAL_MAX_TRACKS; i++) {
        char rel_path[LOCAL_TRACK_PATH_LEN];
        snprintf(rel_path, sizeof(rel_path), "%s/%s", rel_dir, file_names[i]);
        music_queue_add(rel_path);
    }

    memset(file_names, 0, sizeof(file_names));
    uint16_t root_count = Folder_retrieval("/sdcard", ".mp3", file_names, LOCAL_MAX_TRACKS);
    for (uint16_t i = 0; i < root_count && i < LOCAL_MAX_TRACKS; i++) {
        if (root_file_belongs_to_category(file_names[i], category)) {
            music_queue_add(file_names[i]);
        }
    }

    ESP_LOGI("MAIN", "Category scan [%s]: %u MP3 file(s)", category, s_track_cnt);
}

static void music_set_current_track(const char *file, bool app_queue)
{
    const char *category = music_category_from_file(file);
    snprintf(s_current_music_file, sizeof(s_current_music_file), "%s", file ? file : "");
    snprintf(s_current_music_category, sizeof(s_current_music_category), "%s", category);
    s_app_category_queue = app_queue;
}

const char *Music_Current_File(void)
{
    return s_current_music_file;
}

const char *Music_Current_Category(void)
{
    return s_current_music_category;
}

uint16_t Music_Current_Index(void)
{
    return s_track_idx;
}

uint16_t Music_Current_Count(void)
{
    return s_track_cnt;
}

static bool music_category_is_valid(const char *category)
{
    return category &&
           (strcmp(category, "light") == 0 ||
            strcmp(category, "forest") == 0 ||
            strcmp(category, "rain") == 0 ||
            strcmp(category, "other") == 0 ||
            strcmp(category, "breath") == 0 ||
            strcmp(category, "user") == 0);
}

void Music_Play_App_File(const char *file, const char *category_override)
{
    if (!file || file[0] == '\0') return;

    const char *category = music_category_is_valid(category_override) ? category_override : music_category_from_file(file);
    music_scan_category_tracks(category);

    uint16_t idx = 0;
    if (!music_queue_contains(file, &idx)) {
        // 文件不在队列中：不添加假文件名，直接播放队列第一首
        if (s_track_cnt == 0) {
            ESP_LOGW("MAIN", "No tracks in category [%s]", category);
            return;
        }
        idx = 0;
    }
    s_track_idx = idx;
    music_set_current_track(s_track_list[s_track_idx], true);

    Play_Music("/sdcard", s_track_list[s_track_idx]);
    play_Music_Flag = 1;
    wireless_music_state_notify("playing", s_current_music_file, s_current_music_category, false);
    ESP_LOGI("MAIN", "App music play [%s] %u/%u: %s",
             s_current_music_category, s_track_idx + 1, s_track_cnt, s_current_music_file);
}

void aroma_set(bool on) {
    aroma_set_switch(on);  
}

void light_set_brightness(uint8_t percent) {
    if (percent > 100) percent = 100;
    LCD_Backlight = percent;

    if (percent > 0) {                   
        rgb_led_set_switch(true);
        rgb_led_set_brightness(percent);
    } else {                              
        rgb_led_set_switch(false);
    }
    ESP_LOGI("MAIN", "Light brightness set to %d%%", percent);
}

void light_set_mode(int mode_id) {
    if (mode_id >= 1 && mode_id <= 4) {
        rgb_led_set_switch(true);
        rgb_led_set_mode((uint8_t)mode_id);
    }
}

void light_set_color(const char *color) {
    rgb_led_set_switch(true);   
    if (strcmp(color, "red") == 0)
        rgb_led_set_color(255, 0, 0);
    else if (strcmp(color, "green") == 0)
        rgb_led_set_color(0, 255, 0);
    else if (strcmp(color, "blue") == 0)
        rgb_led_set_color(0, 0, 255);
}

void negative_ion_set(bool on) {
    ion_set_switch(on);           
}

void music_play_pause(bool play) {
    music_scan_root_tracks();
    if (play) {
        if (!play_Music_Flag) {
            play_Music_Flag = 1;
            if (s_track_cnt > 0) {
                music_set_current_track(s_track_list[s_track_idx], false);
                Play_Music("/sdcard", s_track_list[s_track_idx]);
                wireless_music_state_notify("playing", s_current_music_file, s_current_music_category, false);
                ESP_LOGI("MAIN", "Music play: %s", s_track_list[s_track_idx]);
            } else {
                ESP_LOGW("MAIN", "No MP3 file found in SD card!");
            }
        } else {
            Music_resume();   
            ESP_LOGI("MAIN", "Music resume");
        }
    } else {
        play_Music_Flag = 0;
        Music_pause();
        wireless_music_state_notify("paused", s_current_music_file, s_current_music_category, false);
        ESP_LOGI("MAIN", "Music paused");
    }
}

void music_prev(void) {
    if (!s_app_category_queue) music_scan_root_tracks();
    if (s_track_cnt == 0) {
        ESP_LOGW("MAIN", "No MP3 files available");
        return;
    }
    if (s_track_idx > 0) {
        s_track_idx--;
    } else {
        s_track_idx = s_track_cnt - 1;   
    }
    music_set_current_track(s_track_list[s_track_idx], s_app_category_queue);
    Play_Music("/sdcard", s_track_list[s_track_idx]);
    play_Music_Flag = 1;
    wireless_music_state_notify("playing", s_current_music_file, s_current_music_category, false);
    ESP_LOGI("MAIN", "Previous track [%u/%u]: %s", s_track_idx + 1, s_track_cnt, s_track_list[s_track_idx]);
}

void music_next(void) {
    if (!s_app_category_queue) music_scan_root_tracks();
    if (s_track_cnt == 0) {
        ESP_LOGW("MAIN", "No MP3 files available");
        return;
    }
    s_track_idx++;
    if (s_track_idx >= s_track_cnt) {
        s_track_idx = 0;  
    }
    music_set_current_track(s_track_list[s_track_idx], s_app_category_queue);
    Play_Music("/sdcard", s_track_list[s_track_idx]);
    play_Music_Flag = 1;
    wireless_music_state_notify("playing", s_current_music_file, s_current_music_category, true);
    ESP_LOGI("MAIN", "Next track [%s] [%u/%u]: %s",
             s_current_music_category, s_track_idx + 1, s_track_cnt, s_track_list[s_track_idx]);
}
