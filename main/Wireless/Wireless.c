#include "Wireless.h"
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <stdint.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <esp_log.h>
#include <esp_wifi.h>
#include <esp_netif.h>
#include <esp_event.h>
#include <nvs_flash.h>
#include <nvs.h>
#include <esp_bt.h>
#include <esp_bt_main.h>
#include <esp_gap_ble_api.h>
#include <esp_http_server.h>
#include <esp_ota_ops.h>
#include <esp_app_desc.h>
#include <cJSON.h>
#include "RGB_LED.h"
#include "Aroma.h"
#include "Ion.h"
#include "breath_guide.h"
#include "PCM5101.h"
#include "OTA.h"
#include "Music_Visualizer.h"
#include "PCF85063.h"
#include "esp_timer.h"
#include "PCM5101.h"
#include "WiFi_Stream.h"
#include "Music_Upload.h"
#include "esp_system.h"
#include "esp_mac.h"
#include "esp_heap_caps.h"
#include "BAT_Driver.h"
#include "audio_player.h"
#include "AirQuality.h"
#include "MagneticField.h"

uint16_t BLE_NUM = 0;
uint16_t WIFI_NUM = 0;
bool Scan_finish = 0;
bool WiFi_Scan_Finish = 0;
bool BLE_Scan_Finish = 0;

static SemaphoreHandle_t ble_scan_sem = NULL;
static bool ble_scan_in_progress = false;
static int64_t last_sync_time_us = 0;
static int wifi_sta_retry_count = 0;
static int wifi_last_disconnect_reason = 0;

#define TIME_SYNC_INTERVAL_US (12ULL * 3600ULL * 1000000ULL)
#define WIFI_MAX_STA_RETRY    5
#define TAG "Wireless"

#define WIFI_AP_SSID     "Robot_AP"
#define WIFI_AP_PASS     "12345678"

#define NVS_NAMESPACE    "storage"
#define NVS_KEY_SSID     "sta_ssid"
#define NVS_KEY_PASS     "sta_pass"
#define NVS_KEY_DEVICE_ID "device_id"
#define NVS_WIRELESS_MODE_KEY "wireless_mode"

#define BLE_DEVICE_NAME_PREFIX "YONPOSEN-"
static char ble_device_name[32] = {0};
static char g_device_id[32] = {0};
static bool gatts_reg_complete = false;   

// 配网流程状态
typedef enum {
    PROV_STATE_INIT = 0,       
    PROV_STATE_WAITING_IP,   
    PROV_STATE_GOT_IP,         
    PROV_STATE_CONFIRMED,      
} prov_state_t;

static prov_state_t g_prov_state = PROV_STATE_INIT;
static bool g_prov_credentials_received = false;
static char g_prov_pending_ssid[33] = {0};
static char g_prov_pending_pass[65] = {0};

esp_netif_t *wifi_sta_netif = NULL;
esp_netif_t *wifi_ap_netif = NULL;
static httpd_handle_t server = NULL;

static char current_sta_ssid[33] = {0};
static char current_sta_ip[16] = {0};
static bool sta_connected = false;

static bool need_restart = false;

static SemaphoreHandle_t s_busy_mutex = NULL;
static char s_busy_operation[32] = {0};
static int64_t s_busy_until_us = 0;

static SemaphoreHandle_t get_busy_mutex(void)
{
    if (s_busy_mutex == NULL) {
        s_busy_mutex = xSemaphoreCreateMutex();
    }
    return s_busy_mutex;
}

static bool busy_active_locked(int64_t now_us)
{
    if (s_busy_operation[0] == '\0') return false;
    if (s_busy_until_us > 0 && now_us > s_busy_until_us) {
        ESP_LOGW(TAG, "Busy operation %s expired, releasing", s_busy_operation);
        s_busy_operation[0] = '\0';
        s_busy_until_us = 0;
        return false;
    }
    return true;
}

bool wireless_busy_try_begin(const char *operation, uint32_t timeout_ms)
{
    SemaphoreHandle_t mutex = get_busy_mutex();
    if (!mutex || !operation || operation[0] == '\0') return false;
    if (xSemaphoreTake(mutex, pdMS_TO_TICKS(100)) != pdTRUE) return false;

    int64_t now_us = esp_timer_get_time();
    if (busy_active_locked(now_us)) {
        xSemaphoreGive(mutex);
        return false;
    }

    snprintf(s_busy_operation, sizeof(s_busy_operation), "%s", operation);
    s_busy_until_us = now_us + ((int64_t)(timeout_ms ? timeout_ms : 60000) * 1000);
    ESP_LOGI(TAG, "Busy begin: %s, timeout=%lu ms", s_busy_operation, (unsigned long)(timeout_ms ? timeout_ms : 60000));
    xSemaphoreGive(mutex);
    return true;
}

void wireless_busy_end(const char *operation)
{
    SemaphoreHandle_t mutex = get_busy_mutex();
    if (!mutex) return;
    if (xSemaphoreTake(mutex, pdMS_TO_TICKS(100)) != pdTRUE) return;

    if (s_busy_operation[0] != '\0' && (!operation || strcmp(operation, s_busy_operation) == 0)) {
        ESP_LOGI(TAG, "Busy end: %s", s_busy_operation);
        s_busy_operation[0] = '\0';
        s_busy_until_us = 0;
    }
    xSemaphoreGive(mutex);
}

static bool wireless_busy_snapshot(char *operation, size_t operation_size)
{
    bool active = false;
    if (operation && operation_size > 0) operation[0] = '\0';

    SemaphoreHandle_t mutex = get_busy_mutex();
    if (!mutex) return false;
    if (xSemaphoreTake(mutex, pdMS_TO_TICKS(100)) != pdTRUE) return false;

    if (busy_active_locked(esp_timer_get_time())) {
        active = true;
        if (operation && operation_size > 0) {
            snprintf(operation, operation_size, "%s", s_busy_operation);
        }
    }
    xSemaphoreGive(mutex);
    return active;
}

esp_err_t wireless_busy_send_conflict(httpd_req_t *req, const char *requested_operation)
{
    char current[32] = {0};
    wireless_busy_snapshot(current, sizeof(current));
    char resp[192];
    snprintf(resp, sizeof(resp),
             "{\"error\":\"device_busy\",\"message\":\"Device busy: %s\",\"busy\":true,"
             "\"operation\":\"%s\",\"requested\":\"%s\",\"retryable\":true}",
             current[0] ? current : "unknown",
             current[0] ? current : "unknown",
             requested_operation ? requested_operation : "");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_status(req, "409 Conflict");
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

// ==================== device_id 管理 ====================
void device_id_init(void)
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        size_t len = sizeof(g_device_id);
        if (nvs_get_str(nvs, NVS_KEY_DEVICE_ID, g_device_id, &len) == ESP_OK && g_device_id[0] != '\0') {
            nvs_close(nvs);
            ESP_LOGI(TAG, "device_id loaded from NVS: %s", g_device_id);
            return;
        }
        nvs_close(nvs);
    }

    // 从 eFuse MAC 生成 device_id
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(g_device_id, sizeof(g_device_id),
             "%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    ESP_LOGI(TAG, "device_id generated from MAC: %s", g_device_id);

    // 持久化到 NVS
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_str(nvs, NVS_KEY_DEVICE_ID, g_device_id);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

const char* device_id_get(void)
{
    return g_device_id;
}

// ==================== 无线模式 NVS 读写 ====================
static uint8_t get_wireless_mode(void) {
    nvs_handle_t nvs;
    uint8_t mode = 0;                                               
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        if (nvs_get_u8(nvs, NVS_WIRELESS_MODE_KEY, &mode) != ESP_OK) {
            mode = 0;
        }
        nvs_close(nvs);
    }
    return mode;
}

static void set_wireless_mode(uint8_t mode) {
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, NVS_WIRELESS_MODE_KEY, mode);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

// ==================== BLE 广播参数 ====================
static esp_ble_adv_params_t gatts_adv_params = {
    .adv_int_min        = 0x20,
    .adv_int_max        = 0x40,
    .adv_type           = ADV_TYPE_IND,
    .own_addr_type      = BLE_ADDR_TYPE_PUBLIC,
    .channel_map        = ADV_CHNL_ALL,
    .adv_filter_policy  = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
};

static uint8_t gatts_adv_raw[31] = {0};
static uint8_t gatts_adv_raw_len = 0;
static bool gatts_adv_configured = false;
static bool gatts_service_started = false;

// ==================== 网页控制函数 ====================
void car_stop()  { printf("STOP\n"); }
void car_forward() { printf("FORWARD\n"); }
void car_back() { printf("BACK\n"); }
void car_left() { printf("LEFT\n"); }
void car_right() { printf("RIGHT\n"); }

/* ==================== NVS 保存/读取 Wi-Fi 凭证 ==================== */
static void save_wifi_credentials(const char *ssid, const char *password) {
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        ESP_LOGE("NVS", "Failed to open NVS namespace");
        return;
    }
    err = nvs_set_str(nvs, NVS_KEY_SSID, ssid);
    if (err != ESP_OK) ESP_LOGE("NVS", "Failed to save SSID");
    err = nvs_set_str(nvs, NVS_KEY_PASS, password);
    if (err != ESP_OK) ESP_LOGE("NVS", "Failed to save password");
    nvs_commit(nvs);
    nvs_close(nvs);
    ESP_LOGI("NVS", "Wi-Fi credentials saved: SSID=%s", ssid);
}

static void clear_wifi_credentials(void) {
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_erase_key(nvs, NVS_KEY_SSID);
        nvs_erase_key(nvs, NVS_KEY_PASS);
        nvs_commit(nvs);
        nvs_close(nvs);
        ESP_LOGI("NVS", "Wi-Fi credentials cleared for re-provisioning");
    } else {
        ESP_LOGE("NVS", "Failed to open NVS for clearing credentials");
    }
}

void wireless_enter_provisioning_mode(void)
{
    clear_wifi_credentials();
    set_wireless_mode(0);
    wireless_busy_end(NULL);
    ESP_LOGI(TAG, "Physical key requested provisioning mode: wireless_mode=0, credentials cleared");
}

static bool load_wifi_credentials(char *ssid, size_t ssid_size, char *password, size_t pass_size) {
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs);
    if (err != ESP_OK) return false;
    err = nvs_get_str(nvs, NVS_KEY_SSID, ssid, &ssid_size);
    if (err != ESP_OK) {
        nvs_close(nvs);
        return false;
    }
    err = nvs_get_str(nvs, NVS_KEY_PASS, password, &pass_size);
    nvs_close(nvs);
    if (err != ESP_OK) return false;
    ESP_LOGI("NVS", "Loaded credentials: SSID=%s", ssid);
    return true;
}

/* ==================== Wi-Fi 扫描并返回 JSON ==================== */
static esp_err_t wifi_scan_handler(httpd_req_t *req) {
    wifi_scan_config_t scan_config = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };
    esp_err_t err = esp_wifi_scan_start(&scan_config, true);
    if (err != ESP_OK) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_send(req, "Scan failed", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);
    if (ap_num == 0) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "[]", 2);
        return ESP_OK;
    }

    wifi_ap_record_t *ap_list = malloc(sizeof(wifi_ap_record_t) * ap_num);
    if (!ap_list) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_send(req, "Memory error", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }
    esp_wifi_scan_get_ap_records(&ap_num, ap_list);

    cJSON *root = cJSON_CreateArray();
    for (int i = 0; i < ap_num; i++) {
        cJSON *ap = cJSON_CreateObject();
        cJSON_AddStringToObject(ap, "ssid", (char*)ap_list[i].ssid);
        cJSON_AddNumberToObject(ap, "rssi", ap_list[i].rssi);
        cJSON_AddNumberToObject(ap, "authmode", ap_list[i].authmode);
        cJSON_AddItemToArray(root, ap);
    }
    char *response = cJSON_Print(root);
    cJSON_Delete(root);
    free(ap_list);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, response, strlen(response));
    free(response);
    return ESP_OK;
}

/* ==================== 获取当前 STA 状态 ==================== */
static int get_battery_pack_mv(void)
{
    float sum = 0.0f;
    int samples = 16;
    for (int i = 0; i < samples; i++) {
        sum += BAT_Get_Volts();
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    float avg_volts = sum / (float)samples;
    return (int)(avg_volts * 1000.0f + 0.5f);
}

static int scaled_float_i(float value, int scale)
{
    return (int)(value * (float)scale + (value >= 0.0f ? 0.5f : -0.5f));
}

/* ==================== 构建通用 status JSON 字符串 ==================== */
static int build_status_json(char *buf, size_t buf_size, int request_id,
                             bool connected, const char *ip,
                             bool need_time_sync, int reason,
                             int pack_mv, long long uptime_s)
{
    const esp_app_desc_t *app_desc = esp_app_get_description();
    const char *firmware_version = app_desc ? app_desc->version : "";

    // ---- light 对象 ----
    bool light_on = rgb_led_is_on();
    uint8_t light_mode = (uint8_t)get_rgb_mode();
    uint8_t light_bri = rgb_led_get_brightness();
    uint8_t light_r = rgb_led_get_r();
    uint8_t light_g = rgb_led_get_g();
    uint8_t light_b = rgb_led_get_b();

    // ---- aroma 对象 ----
    aroma_mode_t aroma_m = aroma_get_mode();
    bool aroma_on = (aroma_m != AROMA_MODE_OFF);
    const char *aroma_mode_str = "off";
    if (aroma_m == AROMA_MODE_ALWAYS_ON) aroma_mode_str = "always_on";
    else if (aroma_m == AROMA_MODE_LIGHT) aroma_mode_str = "light";
    else if (aroma_m == AROMA_MODE_STRONG) aroma_mode_str = "strong";

    // ---- ion 对象 ----
    bool ion_on = ion_is_on();
    uint8_t ion_lv = ion_get_level();
    const char *ion_level_str = "off";
    if (ion_on) {
        if (ion_lv == 1) ion_level_str = "silent";
        else if (ion_lv == 2) ion_level_str = "standard";
        else if (ion_lv == 3) ion_level_str = "strong";
    }

    // ---- breath 对象 (呼吸引导) ----
    bool breath_running = breath_guide_is_running();
    int breath_phase = (int)breath_guide_get_phase();
    int breath_round = breath_guide_get_current_round();

    // ---- music 对象 ----
    audio_player_state_t music_st = audio_player_get_state();
    const char *music_state_str = "idle";
    if (music_st == AUDIO_PLAYER_STATE_PLAYING) music_state_str = "playing";
    else if (music_st == AUDIO_PLAYER_STATE_PAUSE) music_state_str = "paused";
    uint32_t music_elapsed = 0;
    uint32_t music_duration = 0;
    uint16_t music_energy = 0;
    uint8_t music_volume = Volume;
    const char *music_file = Music_Current_File();
    const char *music_category = Music_Current_Category();
    uint16_t music_index = Music_Current_Index();
    uint16_t music_count = Music_Current_Count();

    bool wifi_stream_playing = wifi_stream_is_playing();
    const char *music_source = wifi_stream_playing ? "stream" : "local";
    char busy_operation[32] = {0};
    bool busy_active = wireless_busy_snapshot(busy_operation, sizeof(busy_operation));

    air_quality_data_t aq = aq_get_data();
    bool aq_valid = aq_data_valid();
    int aq_tvoc_milli = scaled_float_i(aq.tvoc, 1000);
    int aq_hcho_milli = scaled_float_i(aq.hcho, 1000);
    int aq_temp_tenth = scaled_float_i(aq.temp, 10);
    int aq_humidity_tenth = scaled_float_i(aq.humidity, 10);

    magnetic_field_data_t mf = mf_get_data();
    bool mf_valid = mf_data_valid();
    int mf_field_tenth = scaled_float_i(mf.field_strength, 10);
    int mf_voltage_tenth = scaled_float_i(mf.voltage_mv, 10);

    int written = snprintf(buf, buf_size,
        "{"
        "\"protocol_version\":1,"
        "\"request_id\":%d,"
        "\"device_id\":\"%s\","
        "\"device_name\":\"%s\","
        "\"model\":\"YONPOSEN\","
        "\"firmware_version\":\"%s\","
        "\"connected\":%s,"
        "\"ip\":\"%s\","
        "\"sta_ip\":\"%s\","
        "\"phone_bind_limit\":0,"
        "\"busy\":{\"active\":%s,\"operation\":\"%s\"},"
        "\"need_time_sync\":%s,"
        "\"reason\":%d,"
        "\"battery\":{\"pack_voltage_mv\":%d,\"cell_count\":6,\"chemistry\":\"li_ion\"},"
        "\"uptime_s\":%lld,"
        "\"air_quality\":{"
            "\"valid\":%s,\"aqi\":%u,"
            "\"tvoc_mg_m3\":%d.%03d,\"hcho_mg_m3\":%d.%03d,"
            "\"co2_ppm\":%u,\"temp_c\":%d.%01d,\"humidity_rh\":%d.%01d,"
            "\"updated_ms\":%lu"
        "},"
        "\"magnetic_field\":{"
            "\"valid\":%s,\"field_gs\":%s%d.%01d,\"voltage_mv\":%d.%01d,"
            "\"updated_ms\":%lu"
        "},"
        "\"light\":{"
            "\"switch\":%s,\"mode\":%d,\"brightness\":%d,"
            "\"r\":%d,\"g\":%d,\"b\":%d"
        "},"
        "\"aroma\":{"
            "\"switch\":%s,\"mode\":\"%s\""
        "},"
        "\"ion\":{"
            "\"switch\":%s,\"level\":\"%s\""
        "},"
        "\"breath\":{"
            "\"running\":%s,\"phase\":%d,\"round\":%d"
        "},"
        "\"music\":{"
            "\"state\":\"%s\",\"playing\":%s,\"source\":\"%s\","
            "\"file\":\"%s\",\"category\":\"%s\",\"index\":%u,\"count\":%u,"
            "\"elapsed_s\":%lu,\"duration_s\":%lu,\"energy\":%u,\"volume\":%u"
        "}"
        "}",
        request_id,
        g_device_id,
        ble_device_name,
        firmware_version,
        connected ? "true" : "false",
        ip,
        ip,
        busy_active ? "true" : "false",
        busy_operation,
        need_time_sync ? "true" : "false",
        reason,
        pack_mv,
        uptime_s,
        aq_valid ? "true" : "false", (unsigned)aq.aqi,
        aq_tvoc_milli / 1000, abs(aq_tvoc_milli % 1000),
        aq_hcho_milli / 1000, abs(aq_hcho_milli % 1000),
        (unsigned)aq.co2,
        aq_temp_tenth / 10, abs(aq_temp_tenth % 10),
        aq_humidity_tenth / 10, abs(aq_humidity_tenth % 10),
        (unsigned long)aq.timestamp,
        mf_valid ? "true" : "false",
        mf_field_tenth < 0 ? "-" : "", abs(mf_field_tenth / 10), abs(mf_field_tenth % 10),
        mf_voltage_tenth / 10, abs(mf_voltage_tenth % 10),
        (unsigned long)mf.timestamp,
        light_on ? "true" : "false", (int)light_mode, (int)light_bri,
        (int)light_r, (int)light_g, (int)light_b,
        aroma_on ? "true" : "false", aroma_mode_str,
        ion_on ? "true" : "false", ion_level_str,
        breath_running ? "true" : "false", breath_phase, breath_round,
        music_state_str, (music_st == AUDIO_PLAYER_STATE_PLAYING) ? "true" : "false", music_source,
        music_file ? music_file : "", music_category ? music_category : "other",
        (unsigned)music_index, (unsigned)music_count,
        (unsigned long)music_elapsed, (unsigned long)music_duration,
        (unsigned)music_energy, (unsigned)music_volume
    );

    return written;
}

static esp_err_t get_status_handler(httpd_req_t *req) {
    char response[2048];
    memset(response, 0, sizeof(response));

    datetime_t current_time;
    //PCF85063_Read_Time(&current_time);

    int64_t now_us = esp_timer_get_time();
    bool need_time_sync = false;

    //if (current_time.year < 2024) {
    //    need_time_sync = true;
    //}
    //else if (last_sync_time_us == 0 || (now_us - last_sync_time_us) > TIME_SYNC_INTERVAL_US) {
    //    need_time_sync = true;
    //}

    // 读取电池电压
    int pack_mv = get_battery_pack_mv();

    long long uptime_s = (long long)(esp_timer_get_time() / 1000000);

    build_status_json(response, sizeof(response), 0,
                      sta_connected,
                      sta_connected ? current_sta_ip : "192.168.4.1",
                      need_time_sync,
                      wifi_last_disconnect_reason,
                      pack_mv,
                      uptime_s);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, response, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t discovery_handler(httpd_req_t *req) {
    char response[512];
    const esp_app_desc_t *app_desc = esp_app_get_description();
    const char *firmware_version = app_desc ? app_desc->version : "";
    const char *ip = sta_connected ? current_sta_ip : "192.168.4.1";

    snprintf(response, sizeof(response),
        "{"
        "\"type\":\"discovery\","
        "\"protocol_version\":1,"
        "\"device_id\":\"%s\","
        "\"device_name\":\"%s\","
        "\"model\":\"YONPOSEN\","
        "\"firmware_version\":\"%s\","
        "\"connected\":%s,"
        "\"ip\":\"%s\","
        "\"sta_ip\":\"%s\","
        "\"wireless_mode\":\"wifi\","
        "\"phone_bind_limit\":0,"
        "\"phone_bind_policy\":\"same_wifi_unlimited\""
        "}",
        g_device_id,
        ble_device_name,
        firmware_version,
        sta_connected ? "true" : "false",
        ip,
        ip
    );

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, response, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}


/* ==================== 设置 STA 配置并重连 ==================== */
static void update_sta_and_connect(const char *ssid, const char *password) {
    wifi_config_t sta_cfg;
    memset(&sta_cfg, 0, sizeof(sta_cfg));
    strncpy((char*)sta_cfg.sta.ssid, ssid, sizeof(sta_cfg.sta.ssid) - 1);
    strncpy((char*)sta_cfg.sta.password, password, sizeof(sta_cfg.sta.password) - 1);
    sta_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    wifi_sta_retry_count = 0;  
    esp_wifi_disconnect();
    esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
    esp_wifi_connect();
    ESP_LOGI("WiFi", "Attempting to connect to SSID: %s", ssid);
}

/* ==================== 设置 Wi-Fi 凭证  ==================== */
static esp_err_t set_wifi_handler(httpd_req_t *req) {
    char content_type[64];
    esp_err_t err = httpd_req_get_hdr_value_str(req, "Content-Type", content_type, sizeof(content_type));
    if (err != ESP_OK) {
        ESP_LOGE("SET_WIFI", "No Content-Type header");
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Content-Type header required");
        return ESP_FAIL;
    }
    if (strstr(content_type, "application/json") == NULL) {
        ESP_LOGE("SET_WIFI", "Invalid Content-Type: %s", content_type);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Content-Type must be application/json");
        return ESP_FAIL;
    }

    int total_len = req->content_len;
    if (total_len <= 0 || total_len > 1024) {
        ESP_LOGE("SET_WIFI", "Invalid Content-Length: %d", total_len);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid Content-Length (0 < len <= 1024)");
        return ESP_FAIL;
    }

    char *buf = malloc(total_len + 1);
    if (!buf) {
        ESP_LOGE("SET_WIFI", "Memory allocation failed");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Memory error");
        return ESP_FAIL;
    }
    memset(buf, 0, total_len + 1);

    int remaining = total_len;
    int offset = 0;
    int retry_count = 0;
    const int MAX_RETRIES = 5;
    esp_err_t recv_err = ESP_OK;

    while (remaining > 0) {
        int ret = httpd_req_recv(req, buf + offset, remaining);
        if (ret < 0) {
            if (ret == HTTPD_SOCK_ERR_TIMEOUT && retry_count < MAX_RETRIES) {
                retry_count++;
                ESP_LOGW("SET_WIFI", "Recv timeout, retry %d/%d", retry_count, MAX_RETRIES);
                continue;
            }
            ESP_LOGE("SET_WIFI", "Recv error: %d", ret);
            recv_err = ESP_FAIL;
            break;
        } else if (ret == 0) {
            ESP_LOGE("SET_WIFI", "Connection closed prematurely");
            recv_err = ESP_FAIL;
            break;
        }
        offset += ret;
        remaining -= ret;
        retry_count = 0;
    }

    if (recv_err != ESP_OK) {
        free(buf);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to read request body");
        return ESP_FAIL;
    }

    ESP_LOGI("SET_WIFI", "Received %d bytes", total_len);
    ESP_LOG_BUFFER_HEXDUMP("SET_WIFI", buf, total_len, ESP_LOG_INFO);
    ESP_LOGI("SET_WIFI", "Raw string: %s", buf);

    int len = strlen(buf);
    while (len > 0 && isspace((unsigned char)buf[len - 1])) {
        buf[len - 1] = '\0';
        len--;
    }
    if (len == 0) {
        ESP_LOGE("SET_WIFI", "Empty body after trimming");
        free(buf);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty request body");
        return ESP_FAIL;
    }

    ESP_LOGI("SET_WIFI", "Received %s", buf);

    cJSON *root = cJSON_Parse(buf);
    free(buf);

    if (!root) {
        const char *error_ptr = cJSON_GetErrorPtr();
        ESP_LOGE("SET_WIFI", "JSON parse error at: %s", error_ptr ? error_ptr : "unknown position");
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON format");
        return ESP_FAIL;
    }

    cJSON *ssid_json = cJSON_GetObjectItem(root, "ssid");
    cJSON *pass_json = cJSON_GetObjectItem(root, "password");

    if (!ssid_json || !cJSON_IsString(ssid_json) || ssid_json->valuestring == NULL || strlen(ssid_json->valuestring) == 0) {
        ESP_LOGE("SET_WIFI", "Invalid SSID (missing/empty/non-string)");
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "SSID must be non-empty string");
        return ESP_FAIL;
    }

    const char *ssid = ssid_json->valuestring;
    const char *password = (pass_json && cJSON_IsString(pass_json) && pass_json->valuestring) ? pass_json->valuestring : "";

    if (!wireless_busy_try_begin("wifi_config", 180000)) {
        cJSON_Delete(root);
        return wireless_busy_send_conflict(req, "wifi_config");
    }

    // ===== 配网模式: 只接收不保存，发起连接尝试 =====
    wifi_last_disconnect_reason = 0;
    wifi_sta_retry_count = 0;
    sta_connected = false;
    current_sta_ssid[0] = '\0';
    current_sta_ip[0] = '\0';
    strncpy(g_prov_pending_ssid, ssid, sizeof(g_prov_pending_ssid) - 1);
    g_prov_pending_ssid[sizeof(g_prov_pending_ssid) - 1] = '\0';
    strncpy(g_prov_pending_pass, password, sizeof(g_prov_pending_pass) - 1);
    g_prov_pending_pass[sizeof(g_prov_pending_pass) - 1] = '\0';
    g_prov_credentials_received = true;
    g_prov_state = PROV_STATE_WAITING_IP;

    // 发起 Wi-Fi 连接尝试，但不保存到 NVS
    update_sta_and_connect(ssid, password);

    cJSON_Delete(root);

    // 返回当前状态
    char resp[256];
    snprintf(resp, sizeof(resp),
        "{\"status\":\"ok\",\"prov_state\":\"waiting_ip\",\"message\":\"SSID received, connecting...\"}");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* ==================== 配网确认: App 确认连接成功后关闭 AP 并保存 ==================== */
esp_err_t confirm_wifi_handler(httpd_req_t *req)
{
    ESP_LOGI("PROV", "/confirm_wifi called, state=%d", (int)g_prov_state);

    if (g_prov_state != PROV_STATE_GOT_IP) {
        char resp[128];
        snprintf(resp, sizeof(resp),
            "{\"status\":\"error\",\"message\":\"Not in GOT_IP state, current=%d\"}", (int)g_prov_state);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    // 保存 Wi-Fi 凭证到 NVS
    if (g_prov_credentials_received) {
        save_wifi_credentials(g_prov_pending_ssid, g_prov_pending_pass);
        ESP_LOGI("PROV", "Credentials saved: SSID=%s", g_prov_pending_ssid);
    }

    // 设置无线模式为 STA 模式
    set_wireless_mode(1);

    // 进入已确认状态
    g_prov_state = PROV_STATE_CONFIRMED;

    // 返回成功，通知 App 即将关闭 AP
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req,
        "{\"status\":\"confirmed\",\"message\":\"Wi-Fi saved, AP will close. Device will reboot.\"}",
        HTTPD_RESP_USE_STRLEN);

    // 给 HTTP 响应一点时间发送出去，然后重启
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
    return ESP_OK;
}

/* ==================== 查询配网状态 ==================== */
static esp_err_t prov_state_handler(httpd_req_t *req)
{
    const char *state_str = "init";
    switch (g_prov_state) {
        case PROV_STATE_WAITING_IP: state_str = "waiting_ip"; break;
        case PROV_STATE_GOT_IP:     state_str = "got_ip";     break;
        case PROV_STATE_CONFIRMED:  state_str = "confirmed";  break;
        default: break;
    }

    char resp[256];
    snprintf(resp, sizeof(resp),
        "{\"prov_state\":\"%s\",\"ssid\":\"%s\"}",
        state_str,
        g_prov_state >= PROV_STATE_WAITING_IP ? g_prov_pending_ssid : "");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* ==================== 共用控制 JSON 解析 ==================== */
void process_control_json(const char *json_str, int len)
{
    if (!json_str || len <= 0 || len > 2048) return;

    char *buf = malloc(len + 1);
    if (!buf) return;
    memcpy(buf, json_str, len);
    buf[len] = '\0';

    ESP_LOGI("JSON", "receive = %s" , buf);

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) { ESP_LOGE("CTRL_JSON", "JSON parse failed"); return; }

    // ---------- 无线模式切换 ----------
    cJSON *wireless = cJSON_GetObjectItem(root, "wireless");
    if (wireless && cJSON_IsString(wireless)) {
        uint8_t new_mode = 0;
        bool valid_wireless_cmd = false;
        bool need_reset = false;
        bool has_sta_credentials = false;

        if (strcmp(wireless->valuestring, "wifi") == 0) {
            char sta_ssid[33] = {0};
            char sta_pass[65] = {0};
            has_sta_credentials = load_wifi_credentials(sta_ssid, sizeof(sta_ssid),
                                                        sta_pass, sizeof(sta_pass));
            if (has_sta_credentials) {
                new_mode = 1;
            } else {
                new_mode = 0;
                ESP_LOGW("CTRL_JSON", "No STA credentials for WiFi mode, rebooting into AP provisioning");
            }
            valid_wireless_cmd = true;
        } else if (strcmp(wireless->valuestring, "ble") == 0) {
            new_mode = 2;              
            valid_wireless_cmd = true;
        } else if (strcmp(wireless->valuestring, "reset") == 0 || strcmp(wireless->valuestring, "ap") == 0) {
            need_reset = true;         
            clear_wifi_credentials();   
            new_mode = 0;
            valid_wireless_cmd = true;
        }

        if (valid_wireless_cmd) {
            uint8_t current = get_wireless_mode();
            if (current != new_mode || need_reset) {
                set_wireless_mode(new_mode);
                //uint8_t current_mode = get_wireless_mode();
                //while(current_mode != 0)
                //{
                //    vTaskDelay(pdMS_TO_TICKS(1000));
                //}
                need_restart = true;
                ESP_LOGI("CTRL_JSON", "Wireless mode set to %u by command %s, device will restart",
                         (unsigned)new_mode, wireless->valuestring);
            } else {
                ESP_LOGI("CTRL_JSON", "Wireless mode already %s", wireless->valuestring);
            }
        }
    }


      // ---------- 控制字段 ----------
    cJSON *light = cJSON_GetObjectItem(root, "light");
    if (light && cJSON_IsObject(light)) {
        cJSON *sw   = cJSON_GetObjectItem(light, "switch");
        cJSON *mode = cJSON_GetObjectItem(light, "mode");
        cJSON *bri  = cJSON_GetObjectItem(light, "brightness");
        cJSON *r = cJSON_GetObjectItem(light, "r");
        cJSON *g = cJSON_GetObjectItem(light, "g");
        cJSON *b = cJSON_GetObjectItem(light, "b");
        if (sw) {
            bool on = cJSON_IsTrue(sw) || (cJSON_IsNumber(sw) && sw->valueint != 0);
            rgb_led_set_switch(on);
        }
        if (!sw || (cJSON_IsNumber(sw) && sw->valueint != 0) || cJSON_IsTrue(sw)) {
            if (mode && cJSON_IsNumber(mode)) { Music_Visualizer_Stop(); rgb_led_set_mode(mode->valueint); }
            if (bri  && cJSON_IsNumber(bri))   rgb_led_set_brightness(bri->valueint);
            if (r && g && b && cJSON_IsNumber(r) && cJSON_IsNumber(g) && cJSON_IsNumber(b))
                rgb_led_set_color(r->valueint, g->valueint, b->valueint);
        }
    }

    cJSON *aroma = cJSON_GetObjectItem(root, "aroma");
    if (aroma && cJSON_IsObject(aroma)) {
        cJSON *sw   = cJSON_GetObjectItem(aroma, "switch");
        cJSON *mode = cJSON_GetObjectItem(aroma, "mode");
        cJSON *ch   = cJSON_GetObjectItem(aroma, "ch");
        int aroma_ch = (ch && cJSON_IsNumber(ch)) ? ch->valueint : 0;
        bool valid_aroma_ch = (aroma_ch >= 0 && aroma_ch < AROMA_CH_COUNT);
        if (sw) {
            bool on = false;
            if (cJSON_IsTrue(sw)) on = true;
            else if (cJSON_IsNumber(sw)) on = (sw->valueint != 0);
            else if (cJSON_IsString(sw) && sw->valuestring)
                on = (strcmp(sw->valuestring,"true")==0 || strcmp(sw->valuestring,"1")==0);
            if (valid_aroma_ch) {
                aroma_set_switch_ch((uint8_t)aroma_ch, on);
            } else {
                ESP_LOGW("CTRL_JSON", "Ignore unsupported aroma channel: %d", aroma_ch);
            }
        }
        if (mode && cJSON_IsString(mode) && valid_aroma_ch) {
            if      (strcmp(mode->valuestring,"strong")==0) aroma_set_mode_ch((uint8_t)aroma_ch, AROMA_MODE_STRONG);
            else if (strcmp(mode->valuestring,"light")==0)  aroma_set_mode_ch((uint8_t)aroma_ch, AROMA_MODE_LIGHT);
            else if (strcmp(mode->valuestring,"on")==0 ||
                     strcmp(mode->valuestring,"always_on")==0) aroma_set_mode_ch((uint8_t)aroma_ch, AROMA_MODE_ALWAYS_ON);
        }
    }

    cJSON *ion = cJSON_GetObjectItem(root, "ion");
    if (ion && cJSON_IsObject(ion)) {
        cJSON *sw = cJSON_GetObjectItem(ion, "switch");
        cJSON *lv = cJSON_GetObjectItem(ion, "level");
        if (sw) ion_set_switch(sw->valueint != 0);
        if (lv) ion_set_level(lv->valueint);
    }

    cJSON *breath = cJSON_GetObjectItem(root, "breath");
    if (breath && cJSON_IsObject(breath)) {
        cJSON *act = cJSON_GetObjectItem(breath, "action");
        cJSON *dur = cJSON_GetObjectItem(breath, "duration");
        if (act && cJSON_IsString(act)) {
            if (strcmp(act->valuestring,"start")==0) {
                int m = (dur && cJSON_IsNumber(dur)) ? dur->valueint : 5;
                if (m < 1) m = 1;
                if (m > 30) m = 30;
                breath_guide_config_t cfg = BREATH_GUIDE_CONFIG_DEFAULT();
                int rds = (m*60)/(cfg.inhale_sec+cfg.hold_sec+cfg.exhale_sec);
                if (rds<1) rds=1;
                cfg.total_rounds = rds;
                breath_guide_start_with_config(&cfg);
            } else if (strcmp(act->valuestring,"stop")==0) {
                breath_guide_stop();
            }
        }
    }

    cJSON *music = cJSON_GetObjectItem(root, "music");
    if (music && cJSON_IsObject(music)) {
        cJSON *act = cJSON_GetObjectItem(music, "action");
        cJSON *file= cJSON_GetObjectItem(music, "file");
        cJSON *vol = cJSON_GetObjectItem(music, "volume");
        cJSON *cat = cJSON_GetObjectItem(music, "category");
        const char *category = (cat && cJSON_IsString(cat)) ? cat->valuestring : NULL;
        if (vol && cJSON_IsNumber(vol)) Volume_adjustment(vol->valueint);
        if (act && cJSON_IsString(act)) {
            if      (strcmp(act->valuestring,"play")==0  && file && cJSON_IsString(file)) Music_Play_App_File(file->valuestring, category);
            else if (strcmp(act->valuestring,"pause")==0)  {
                Music_pause();
                wireless_music_state_notify("paused", Music_Current_File(), Music_Current_Category(), false);
            }
            else if (strcmp(act->valuestring,"resume")==0) {
                Music_resume();
                wireless_music_state_notify("playing", Music_Current_File(), Music_Current_Category(), false);
            }
            else if (strcmp(act->valuestring,"vol")==0) {
                wireless_music_state_notify(audio_player_get_state() == AUDIO_PLAYER_STATE_PLAYING ? "playing" : "idle",
                                            Music_Current_File(), Music_Current_Category(), false);
            }
        }
    }

    cJSON *t = cJSON_GetObjectItem(root, "time");
    if (t && cJSON_IsObject(t)) {
        cJSON *yy=cJSON_GetObjectItem(t,"year"),*mm=cJSON_GetObjectItem(t,"month");
        cJSON *dd=cJSON_GetObjectItem(t,"day"),*hh=cJSON_GetObjectItem(t,"hour");
        cJSON *mi=cJSON_GetObjectItem(t,"minute"),*ss=cJSON_GetObjectItem(t,"second");
        if (yy&&mm&&dd&&hh&&mi&&ss) {
            //datetime_t nt = {.year=yy->valueint,.month=mm->valueint,.day=dd->valueint,
            //                 .hour=hh->valueint,.minute=mi->valueint,.second=ss->valueint,.dotw=0};
            //PCF85063_Set_All(nt);
            last_sync_time_us = esp_timer_get_time();
        }
    }

    cJSON_Delete(root);
    ESP_LOGI("CTRL_JSON", "Control JSON processed");
}

static bool control_json_requests_restart(const char *json_str)
{
    bool restart = false;
    cJSON *root = cJSON_Parse(json_str);
    if (!root) return false;
    cJSON *wireless = cJSON_GetObjectItem(root, "wireless");
    if (wireless && cJSON_IsString(wireless) && wireless->valuestring) {
        if (strcmp(wireless->valuestring, "wifi") == 0 ||
            strcmp(wireless->valuestring, "ble") == 0 ||
            strcmp(wireless->valuestring, "reset") == 0 ||
            strcmp(wireless->valuestring, "ap") == 0) {
            restart = true;
        }
    }
    cJSON_Delete(root);
    return restart;
}

/* ==================== HTTP /control 接口 ==================== */
static esp_err_t control_handler(httpd_req_t *req)
{
    ESP_LOGI("CTRL", "=== /control handler called, method=%d, content_len=%d ===", 
             req->method, req->content_len);

    /* 1. 检查 Content-Type */
    char content_type[64] = {0};
    if (httpd_req_get_hdr_value_str(req, "Content-Type", content_type, sizeof(content_type)) == ESP_OK) {
        ESP_LOGI("CTRL", "Content-Type: %s", content_type);
    } else {
        ESP_LOGW("CTRL", "No Content-Type header, continuing anyway");
    }

    /* 2. 读取 Content-Length */
    int total_len = req->content_len;
    ESP_LOGI("CTRL", "Content-Length: %d", total_len);
    
    if (total_len <= 0) {
        ESP_LOGE("CTRL", "No body data (content_len=%d)", total_len);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No body data");
        return ESP_FAIL;
    }
    if (total_len > 2048) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Body too large");
        return ESP_FAIL;
    }

    /* 3. 分配缓冲区并接收数据 */
    char *buf = malloc(total_len + 1);
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Memory error");
        return ESP_FAIL;
    }
    memset(buf, 0, total_len + 1);

    int remaining = total_len;
    int offset = 0;
    int retry_count = 0;
    const int MAX_RECV_RETRIES = 10;

    while (remaining > 0 && retry_count < MAX_RECV_RETRIES) {
        int ret = httpd_req_recv(req, buf + offset, remaining);
        ESP_LOGI("CTRL", "httpd_req_recv ret=%d, remaining=%d", ret, remaining);
        
        if (ret > 0) {
            offset += ret;
            remaining -= ret;
            retry_count = 0;  
        } else if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
            retry_count++;
            ESP_LOGW("CTRL", "Recv timeout, retry %d/%d", retry_count, MAX_RECV_RETRIES);
            vTaskDelay(pdMS_TO_TICKS(50));  
        } else {
            ESP_LOGE("CTRL", "Recv error: %d", ret);
            break;
        }
    }

    if (offset <= 0) {
        ESP_LOGE("CTRL", "Failed to receive any data");
        free(buf);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to read body");
        return ESP_FAIL;
    }

    ESP_LOGI("CTRL", "Received %d bytes: %s", offset, buf);

    bool reboot_lock_started = false;
    if (control_json_requests_restart(buf)) {
        if (!wireless_busy_try_begin("reboot", 30000)) {
            free(buf);
            return wireless_busy_send_conflict(req, "reboot");
        }
        reboot_lock_started = true;
    }

    /* 4. 解析 JSON */
    process_control_json(buf, offset);
    free(buf);

    /* 5. 返回响应 */
    if (need_restart) {
        need_restart = false;
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_status(req, "202 Accepted");
        httpd_resp_send(req, "{\"accepted\":true,\"restart\":true,\"restart_in_ms\":500}", HTTPD_RESP_USE_STRLEN);
        // 给 HTTP 响应一个机会发送出去，再重启
        vTaskDelay(pdMS_TO_TICKS(500));
        
        esp_restart();
        return ESP_OK;
    } else {
        if (reboot_lock_started) {
            wireless_busy_end("reboot");
        }
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }
}

//============= OTA 相关接口 =============//
static esp_err_t confirm_ota_handler(httpd_req_t *req) {
    esp_err_t ret = ota_confirm_update();
    if (ret == ESP_OK) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"status\":\"confirmed\"}", HTTPD_RESP_USE_STRLEN);
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No OTA waiting for confirmation");
    }
    return ESP_OK;
}

static esp_err_t reject_ota_handler(httpd_req_t *req) {
    esp_err_t ret = ota_reject_update();
    if (ret == ESP_OK) {
        wireless_busy_end("ota");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"status\":\"rejected\"}", HTTPD_RESP_USE_STRLEN);
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No OTA waiting for rejection");
    }
    return ESP_OK;
}

static esp_err_t ota_status_handler(httpd_req_t *req) {
    ota_status_t status;
    if (ota_get_status(&status) == ESP_OK) {
        char resp_str[256];
        snprintf(resp_str, sizeof(resp_str), 
                 "{\"state\":%d, \"progress\":%d, \"error\":\"%s\"}", 
                 status.state, status.progress_percent, status.last_error);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, resp_str, strlen(resp_str));
    } else {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to get status");
    }
    return ESP_OK;
}

/* ========== OTA 事件回调 ========== */
static void ota_event_callback(ota_event_t event, int progress, const char *msg)
{
    switch (event) {
        case OTA_EVENT_STARTED:
            ESP_LOGI("OTA_HTTP", "OTA started: %s", msg);
            break;
        case OTA_EVENT_CONNECTED:
            ESP_LOGI("OTA_HTTP", "OTA connected to server");
            break;
        case OTA_EVENT_PROGRESS:
            ESP_LOGI("OTA_HTTP", "OTA progress: %d%%", progress);
            break;
        case OTA_EVENT_WRITTEN:
            ESP_LOGI("OTA_HTTP", "OTA written and verified");
            break;
        case OTA_EVENT_VERIFY_PENDING:
            ESP_LOGW("OTA_HTTP", "OTA verify pending after reboot");
            break;
        case OTA_EVENT_COMPLETED:
            ESP_LOGI("OTA_HTTP", "OTA completed");
            break;
        case OTA_EVENT_FAILED:
            ESP_LOGE("OTA_HTTP", "OTA failed: %s", msg);
            wireless_busy_end("ota");
            break;
        case OTA_EVENT_ROLLBACK:
            ESP_LOGW("OTA_HTTP", "OTA rollback: %s", msg);
            break;
        case OTA_EVENT_WAITING_CONFIRM:           
            ESP_LOGW("OTA_HTTP", "OTA waiting for user confirmation: %s", msg);
            break;
        case OTA_EVENT_CONFIRMED:                  
            ESP_LOGI("OTA_HTTP", "OTA confirmed by user, rebooting...");
            break;
        case OTA_EVENT_REJECTED:                    
            ESP_LOGW("OTA_HTTP", "OTA rejected: %s", msg);
            wireless_busy_end("ota");
            break;
        default:
            ESP_LOGW("OTA_HTTP", "Unknown OTA event: %d", event);
            break;
    }
}

/* ========== OTA 触发接口 ========== */
static esp_err_t ota_start_handler(httpd_req_t *req) {
    int total_len = req->content_len;
    if (total_len <= 0 || total_len > 512) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body length");
        return ESP_FAIL;
    }

    char *buf = malloc(total_len + 1);
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Memory allocation failed");
        return ESP_FAIL;
    }
    memset(buf, 0, total_len + 1);

    int ret = httpd_req_recv(req, buf, total_len);
    if (ret <= 0) {
        free(buf);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to read body");
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    cJSON *url_json = cJSON_GetObjectItem(root, "url");
    if (!cJSON_IsString(url_json) || !url_json->valuestring) {
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing or invalid 'url' field");
        return ESP_FAIL;
    }

    const char *ota_url = url_json->valuestring;
    size_t url_len = strlen(ota_url);
    if (url_len >= 256) {
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "URL too long (max 255 chars)");
        return ESP_FAIL;
    }

    if (!wireless_busy_try_begin("ota", 15 * 60 * 1000)) {
        cJSON_Delete(root);
        return wireless_busy_send_conflict(req, "ota");
    }

    ESP_LOGI("OTA_HTTP", "Triggered OTA, URL: %s", ota_url);

    ESP_LOGI("OTA_HTTP", "Free heap: %lu bytes", (unsigned long)esp_get_free_heap_size());
    ESP_LOGI("OTA_HTTP", "Largest free block (Internal): %lu bytes", 
         (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

    extern i2s_chan_handle_t i2s_tx_chan;
    extern i2s_chan_handle_t i2s_rx_chan;
    if (i2s_tx_chan) {
        i2s_channel_disable(i2s_tx_chan);
        i2s_del_channel(i2s_tx_chan);
        i2s_tx_chan = NULL;
        ESP_LOGI("OTA_HTTP", "I2S TX released");
    }
    if (i2s_rx_chan) {
        i2s_channel_disable(i2s_rx_chan);
        i2s_del_channel(i2s_rx_chan);
        i2s_rx_chan = NULL;
        ESP_LOGI("OTA_HTTP", "I2S RX released");
    }

    ota_config_t ota_cfg = {
        .url = ota_url,
        .cert_pem = NULL,
        .timeout_ms = 60000,
        .skip_cert_verify = true,
        .event_cb = ota_event_callback,
        .task_priority = 5,
        .task_stack_size = 4096,        
        .force_update = false,
        .auto_reboot = true,
        .require_confirmation = true,
        .confirm_timeout_ms = 60000,
    };
    
    esp_err_t ota_ret = ota_start(&ota_cfg);
    cJSON_Delete(root);  
    
    if (ota_ret != ESP_OK) {
        ESP_LOGE("OTA_HTTP", "ota_start failed: %s", esp_err_to_name(ota_ret));
        wireless_busy_end("ota");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to start OTA");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"status\":\"started\",\"message\":\"OTA started, device will reboot on success\"}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* ==================== 配置页面 ==================== */
static esp_err_t config_handler(httpd_req_t *req) {
    const char *html =
        "<!DOCTYPE html>"
        "<html>"
        "<head>"
        "<meta charset='UTF-8'>"
        "<meta name='viewport' content='width=device-width, initial-scale=1'>"
        "<title>Wi-Fi 配置</title>"
        "<style>"
        "body { font-family: Arial; text-align: center; margin-top: 50px; }"
        ".container { max-width: 400px; margin: auto; padding: 20px; border: 1px solid #ccc; border-radius: 10px; }"
        "select, input, button { width: 100%; padding: 10px; margin: 8px 0; box-sizing: border-box; }"
        "button { background-color: #4CAF50; color: white; border: none; cursor: pointer; }"
        "button:disabled { background-color: #ccc; }"
        ".status { margin-top: 20px; padding: 10px; border-radius: 5px; }"
        ".loading { color: blue; }"
        ".success { color: green; }"
        ".error { color: red; }"
        "</style>"
        "</head>"
        "<body>"
        "<div class='container'>"
        "<h2>配置 STA Wi-Fi</h2>"
        "<div>"
        "<label>选择网络:</label>"
        "<select id='ssid' onchange='manualSsid.value=\"\";'>"
        "<option value=''>-- 扫描中... --</option>"
        "</select>"
        "</div>"
        "<div>"
        "<label>或手动输入 SSID:</label>"
        "<input type='text' id='manualSsid' placeholder='输入 Wi-Fi 名称'>"
        "</div>"
        "<div>"
        "<label>密码:</label>"
        "<input type='password' id='password' placeholder='Wi-Fi 密码（开放网络留空）'>"
        "</div>"
        "<button id='submitBtn' onclick='submitWifi()'>连接</button>"
        "<div id='status' class='status'></div>"
        "<hr>"
        "<p><a href='/'>返回控制页面</a></p>"
        "</div>"
        "<script>"
        "async function scanWifi() {"
        "   const select = document.getElementById('ssid');"
        "   select.innerHTML = '<option value=\"\">-- 扫描中... --</option>';"
        "   try {"
        "       const resp = await fetch('/wifi_scan');"
        "       const networks = await resp.json();"
        "       select.innerHTML = '<option value=\"\">-- 选择网络 --</option>';"
        "       networks.forEach(net => {"
        "           if(net.ssid && net.ssid.trim()) {"
        "               const option = document.createElement('option');"
        "               option.value = net.ssid;"
        "               option.textContent = net.ssid + ' (' + net.rssi + ' dBm)';"
        "               select.appendChild(option);"
        "           }"
        "       });"
        "       if(select.options.length === 1) {"
        "           select.innerHTML = '<option value=\"\">未发现网络</option>';"
        "       }"
        "   } catch(e) {"
        "       select.innerHTML = '<option value=\"\">扫描失败</option>';"
        "       console.error(e);"
        "   }"
        "}"
        "async function submitWifi() {"
        "   const select = document.getElementById('ssid');"
        "   const manual = document.getElementById('manualSsid').value.trim();"
        "   let ssid = select.value;"
        "   if(manual !== '') ssid = manual;"
        "   const password = document.getElementById('password').value;"
        "   if(!ssid) { alert('请选择或输入 SSID'); return; }"
        "   const statusDiv = document.getElementById('status');"
        "   const btn = document.getElementById('submitBtn');"
        "   btn.disabled = true;"
        "   statusDiv.innerHTML = '<div class=\"loading\">正在连接，请稍候...</div>';"
        "   try {"
        "       const resp = await fetch('/set_wifi', {"
        "           method: 'POST',"
        "           headers: { 'Content-Type': 'application/json' },"
        "           body: JSON.stringify({ ssid: ssid, password: password })"
        "       });"
        "       const result = await resp.json();"
        "       if(result.status === 'ok') {"
        "           statusDiv.innerHTML = '<div class=\"success\">配置已保存，ESP32 正在连接。请稍后查看状态。</div>';"
        "           setTimeout(checkStatus, 3000);"
        "       } else {"
        "           statusDiv.innerHTML = '<div class=\"error\">配置失败: ' + (result.message || '未知错误') + '</div>';"
        "           btn.disabled = false;"
        "       }"
        "   } catch(e) {"
        "       statusDiv.innerHTML = '<div class=\"error\">请求失败: ' + e.message + '</div>';"
        "       btn.disabled = false;"
        "   }"
        "}"
        "async function checkStatus() {"
        "   try {"
        "       const resp = await fetch('/get_status');"
        "       const data = await resp.json();"
        "       const statusDiv = document.getElementById('status');"
        "       if(data.connected) {"
        "           statusDiv.innerHTML = '<div class=\"success\">已成功连接到 ' + data.ssid + '，IP: ' + data.ip + '</div>';"
        "           document.getElementById('submitBtn').disabled = false;"
        "       } else {"
        "           statusDiv.innerHTML = '<div class=\"loading\">未连接，请确保密码正确，ESP32 会自动重试...</div>';"
        "           setTimeout(checkStatus, 5000);"
        "       }"
        "   } catch(e) {"
        "       console.error(e);"
        "   }"
        "}"
        "window.onload = function() {"
        "   scanWifi();"
        "   checkStatus();"
        "};"
        "</script>"
        "</body>"
        "</html>";
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, html, strlen(html));
    return ESP_OK;
}

/* ==================== 原有 Web 控制页面 ==================== */
static esp_err_t root_handler(httpd_req_t *req) {
    const char *html =
        "<html><body style='text-align:center'><h1>Robot Control</h1>"
        "<p><a href='/forward' style='font-size:28px'>Forward</a></p>"
        "<p><a href='/left' style='font-size:28px'>Left</a> <a href='/stop' style='font-size:28px'>Stop</a> <a href='/right' style='font-size:28px'>Right</a></p>"
        "<p><a href='/back' style='font-size:28px'>Back</a></p>"
        "<hr><p><a href='/config' style='font-size:20px'>⚙ 配置 Wi-Fi (STA)</a></p>"
        "</body></html>";
    httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t forward_handler(httpd_req_t *req) {
    car_forward();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}
static esp_err_t back_handler(httpd_req_t *req) {
    car_back();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}
static esp_err_t left_handler(httpd_req_t *req) {
    car_left();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}
static esp_err_t right_handler(httpd_req_t *req) {
    car_right();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}
static esp_err_t stop_handler(httpd_req_t *req) {
    car_stop();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}
static esp_err_t favicon_handler(httpd_req_t *req) 
{
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

/* ==================== 启动 Web 服务器 ==================== */
void start_webserver(void) {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 40;
    config.stack_size = 16384;
    config.task_priority = 5;
    config.server_port = 80;
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.recv_wait_timeout = 30;
    config.send_wait_timeout = 30;

    ESP_LOGI(TAG, "Free heap before httpd_start: internal=%lu, PSRAM=%lu",
             (unsigned long)esp_get_free_internal_heap_size(),
             (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    esp_err_t err = httpd_start(&server, &config);
    if (err == ESP_OK) {
        httpd_uri_t root_uri  = { .uri = "/", .method = HTTP_GET, .handler = root_handler };
        httpd_uri_t fwd_uri   = { .uri = "/forward", .method = HTTP_GET, .handler = forward_handler };
        httpd_uri_t bk_uri    = { .uri = "/back", .method = HTTP_GET, .handler = back_handler };
        httpd_uri_t l_uri     = { .uri = "/left", .method = HTTP_GET, .handler = left_handler };
        httpd_uri_t r_uri     = { .uri = "/right", .method = HTTP_GET, .handler = right_handler };
        httpd_uri_t st_uri    = { .uri = "/stop", .method = HTTP_GET, .handler = stop_handler };
        httpd_uri_t favicon_uri = { .uri = "/favicon.ico", .method = HTTP_GET, .handler = favicon_handler };
        httpd_uri_t scan_uri  = { .uri = "/wifi_scan", .method = HTTP_GET, .handler = wifi_scan_handler };
        httpd_uri_t set_uri   = { .uri = "/set_wifi", .method = HTTP_POST, .handler = set_wifi_handler };
        httpd_uri_t status_uri = { .uri = "/get_status", .method = HTTP_GET, .handler = get_status_handler };
        httpd_uri_t discovery_uri = { .uri = "/api/v1/discovery", .method = HTTP_GET, .handler = discovery_handler };
        httpd_uri_t config_uri = { .uri = "/config", .method = HTTP_GET, .handler = config_handler };
        httpd_uri_t control_uri = { .uri = "/control", .method = HTTP_POST, .handler = control_handler };
        httpd_uri_t confirm_wifi_uri = { .uri = "/confirm_wifi", .method = HTTP_POST, .handler = confirm_wifi_handler };
        httpd_uri_t prov_state_uri = { .uri = "/prov_state", .method = HTTP_GET, .handler = prov_state_handler };
        httpd_uri_t confirm_ota_uri = { .uri = "/confirm_ota", .method = HTTP_POST, .handler = confirm_ota_handler };
        httpd_uri_t reject_ota_uri  = { .uri = "/reject_ota", .method = HTTP_POST, .handler = reject_ota_handler };
        httpd_uri_t ota_status_uri = { .uri = "/ota_status", .method = HTTP_GET, .handler = ota_status_handler };
        httpd_uri_t ota_uri = {
            .uri      = "/start_ota",
            .method   = HTTP_POST,
            .handler  = ota_start_handler,
            .user_ctx = NULL
        };

        #define REG_URI(u) do { \
            esp_err_t _e = httpd_register_uri_handler(server, &(u)); \
            if (_e != ESP_OK) { \
                ESP_LOGE(TAG, "Failed to register URI %s %s: 0x%x", #u, (u).uri, _e); \
            } \
        } while(0)

        REG_URI(root_uri);
        REG_URI(fwd_uri);
        REG_URI(bk_uri);
        REG_URI(l_uri);
        REG_URI(r_uri);
        REG_URI(st_uri);
        REG_URI(favicon_uri);
        REG_URI(scan_uri);
        REG_URI(set_uri);
        REG_URI(status_uri);
        REG_URI(discovery_uri);
        REG_URI(config_uri);
        REG_URI(control_uri);
        REG_URI(confirm_wifi_uri);
        REG_URI(prov_state_uri);
        REG_URI(ota_uri);
        REG_URI(confirm_ota_uri);
        REG_URI(reject_ota_uri);
        REG_URI(ota_status_uri);

        #undef REG_URI

        wifi_stream_register_http_handlers(server);

    // =====  音乐上传 API 路由  =====
        httpd_uri_t upload_init_uri = {
            .uri = "/api/v1/storage/uploads", .method = HTTP_POST,
            .handler = music_upload_init_handler, .user_ctx = NULL };
        httpd_uri_t upload_status_uri = {
            .uri = "/api/v1/storage/uploads/status", .method = HTTP_GET,
            .handler = music_upload_status_handler, .user_ctx = NULL };
        httpd_uri_t tracks_get_uri = {
            .uri = "/api/v1/music/tracks", .method = HTTP_GET,
            .handler = music_tracks_handler, .user_ctx = NULL };
        httpd_uri_t tracks_delete_uri = {
            .uri = "/api/v1/music/tracks", .method = HTTP_DELETE,
            .handler = music_track_delete_handler, .user_ctx = NULL };

        // POST 子路径统一走分发 handler，避免 "/uploads/*/complete" 中间 wildcard 不稳定
        httpd_uri_t upload_complete_uri = {
            .uri = "/api/v1/storage/uploads/*", .method = HTTP_POST,
            .handler = music_upload_post_dispatch_handler, .user_ctx = NULL };

        // 最宽泛的 wildcard 放最后
        httpd_uri_t upload_chunk_uri = {
            .uri = "/api/v1/storage/uploads/*", .method = HTTP_PUT,
            .handler = music_upload_chunk_handler, .user_ctx = NULL };
        httpd_uri_t upload_cancel_uri = {
            .uri = "/api/v1/storage/uploads/*", .method = HTTP_DELETE,
            .handler = music_upload_cancel_handler, .user_ctx = NULL };

        // 1. 精确路径
        httpd_register_uri_handler(server, &upload_init_uri);
        httpd_register_uri_handler(server, &upload_status_uri);
        httpd_register_uri_handler(server, &tracks_get_uri);
        httpd_register_uri_handler(server, &tracks_delete_uri);

        // 2. POST wildcard，必须在 PUT/DELETE wildcard 之前
        httpd_register_uri_handler(server, &upload_complete_uri);

        // 3. 最宽泛的 wildcard 放最后
        httpd_register_uri_handler(server, &upload_chunk_uri);
        httpd_register_uri_handler(server, &upload_cancel_uri);

        ESP_LOGI(TAG, "Web server started successfully on port 80");
        printf("Web server started with %d URI handlers\n", config.max_uri_handlers);
    } else {
        ESP_LOGE(TAG, "httpd_start failed: %s (0x%x)", esp_err_to_name(err), err);
        printf("Failed to start web server: %s\n", esp_err_to_name(err));
    }
}

/* ==================== Wi-Fi 事件处理 ==================== */
static TimerHandle_t sta_reconnect_timer = NULL;

static void wifi_sta_reconnect_timer_cb(TimerHandle_t xTimer)
{
    if (wifi_sta_retry_count < WIFI_MAX_STA_RETRY) {
        ESP_LOGI("WiFi", "Retry connect (%d/%d)", wifi_sta_retry_count + 1, WIFI_MAX_STA_RETRY);
        esp_wifi_connect();
    } else {
        ESP_LOGW("WiFi", "Max retries reached, STA stopped. Please reconfigure Wi-Fi.");
    }
}

static const char *wifi_disconnect_reason_str(uint16_t r)
{
    switch (r) {
        case 1:   return "UNSPECIFIED";
        case 2:   return "AUTH_EXPIRE";
        case 3:   return "AUTH_LEAVE";
        case 4:   return "ASSOC_EXPIRE";
        case 5:   return "ASSOC_TOOMANY";
        case 14:  return "MIC_FAILURE(wrong password)";
        case 15:  return "4WAY_HANDSHAKE_TIMEOUT(wrong password?)";
        case 200: return "BEACON_TIMEOUT(AP too far?)";
        case 201: return "NO_AP_FOUND";
        case 202: return "AUTH_FAIL";
        case 203: return "ASSOC_FAIL";
        case 205: return "HANDSHAKE_TIMEOUT(wrong password?)";
        default:  return "see esp_wifi_types.h";
    }
}

static void wifi_event_handler(void* arg, esp_event_base_t base, int32_t id, void* data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_AP_START) {
        ESP_LOGI("WiFi", "AP started successfully! SSID: %s", WIFI_AP_SSID);
    }
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        wifi_sta_retry_count = 0;
        esp_wifi_connect();
    }
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t*)data;
        printf("Router IP: " IPSTR "\n", IP2STR(&event->ip_info.ip));
        sta_connected = true;
        wifi_sta_retry_count = 0;
        wifi_last_disconnect_reason = 0;
        snprintf(current_sta_ip, sizeof(current_sta_ip), IPSTR, IP2STR(&event->ip_info.ip));
        wifi_config_t sta_cfg;
        if (esp_wifi_get_config(WIFI_IF_STA, &sta_cfg) == ESP_OK) {
            strncpy(current_sta_ssid, (char*)sta_cfg.sta.ssid, sizeof(current_sta_ssid)-1);
        }

        // ===== 配网状态机: 进入 GOT_IP 状态，等待 App 确认 =====
        if (g_prov_state == PROV_STATE_WAITING_IP) {
            g_prov_state = PROV_STATE_GOT_IP;
            ESP_LOGI("PROV", "Provisioning: GOT_IP for %s, waiting for App confirm",
                     current_sta_ssid);
        }
    }
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disconn = (wifi_event_sta_disconnected_t *)data;
        sta_connected = false;
        current_sta_ssid[0] = '\0';
        current_sta_ip[0] = '\0';

        wifi_last_disconnect_reason = disconn->reason; 

        ESP_LOGW("WiFi", "STA disconnected, reason=%d (%s)", disconn->reason, wifi_disconnect_reason_str(disconn->reason));

        wifi_sta_retry_count++;
        if (wifi_sta_retry_count >= WIFI_MAX_STA_RETRY) {
            ESP_LOGW("WiFi", "STA max reconnect attempts reached (%d)", WIFI_MAX_STA_RETRY);
            if (g_prov_state == PROV_STATE_WAITING_IP) {
                wireless_busy_end("wifi_config");
            }
            return;
        }

        if (sta_reconnect_timer == NULL) {
            sta_reconnect_timer = xTimerCreate("sta_retry",
                pdMS_TO_TICKS(3000), pdFALSE, NULL, wifi_sta_reconnect_timer_cb);
        }
        if (sta_reconnect_timer) {
            xTimerStart(sta_reconnect_timer, 0);
        }
    }
}

/* ==================== Wi-Fi 初始化 ==================== */
void wifi_init_ap_sta(void) {
    esp_netif_init();
    esp_event_loop_create_default();

    wifi_sta_netif = esp_netif_create_default_wifi_sta();
    wifi_ap_netif = esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&cfg);

    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL);

    wifi_config_t ap_config = {
        .ap = {
            .ssid = WIFI_AP_SSID,
            .password = WIFI_AP_PASS,
            .ssid_len = strlen(WIFI_AP_SSID),
            .max_connection = 4,
            .authmode = WIFI_AUTH_WPA2_PSK
        }
    };

    wifi_config_t sta_config = { 0 };
    char sta_ssid[33] = {0};
    char sta_pass[65] = {0};
    if (load_wifi_credentials(sta_ssid, sizeof(sta_ssid), sta_pass, sizeof(sta_pass))) {
        strncpy((char*)sta_config.sta.ssid, sta_ssid, sizeof(sta_config.sta.ssid) - 1);
        strncpy((char*)sta_config.sta.password, sta_pass, sizeof(sta_config.sta.password) - 1);
        strncpy(current_sta_ssid, sta_ssid, sizeof(current_sta_ssid)-1);
    } else {
        ESP_LOGW("WiFi", "No saved STA credentials. Please configure via /config page.");
        sta_config.sta.ssid[0] = '\0';
        sta_config.sta.password[0] = '\0';
    }

    esp_wifi_set_mode(WIFI_MODE_APSTA);
    esp_wifi_set_config(WIFI_IF_AP, &ap_config);
    esp_wifi_set_config(WIFI_IF_STA, &sta_config);
    esp_wifi_start();

    printf("AP: %s PASS: %s\n", WIFI_AP_SSID, WIFI_AP_PASS);
    printf("AP IP: 192.168.4.1\n");
    if (sta_config.sta.ssid[0] != '\0') {
        printf("STA will attempt to connect to saved SSID: %s\n", sta_config.sta.ssid);
    } else {
        printf("STA not configured, waiting for user configuration.\n");
    }
}

/* ==================== 主动扫描一次 ==================== */
uint16_t WIFI_Scan(void) {
    uint16_t ap_count = 0;
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_err_t err = esp_wifi_scan_start(NULL, true);
    if (err == ESP_ERR_WIFI_NOT_INIT || err == ESP_ERR_WIFI_NOT_STARTED) {
        ESP_LOGE("WiFi", "Scan failed: Wi-Fi not ready");
        return 0;
    }
    ESP_LOGI("WiFi", "Scan Success");
    esp_wifi_scan_get_ap_num(&ap_count);
    WiFi_Scan_Finish = 1;
    if (BLE_Scan_Finish) 
        Scan_finish = 1;
    return ap_count;
}

/* ==================== BLE 相关代码 ==================== */
#define GATTC_TAG "GATTC"
#define SCAN_DURATION 3
#define MAX_DISCOVERED_DEVICES 100

typedef struct { uint8_t address[6]; bool is_valid; } discovered_device_t;
static discovered_device_t discovered_devices[MAX_DISCOVERED_DEVICES];
static size_t num_discovered_devices = 0;

static bool is_device_discovered(const uint8_t *addr) {
    for (size_t i=0;i<num_discovered_devices;i++) if (memcmp(discovered_devices[i].address, addr,6)==0) return true;
    return false;
}

static void add_device_to_list(const uint8_t *addr) {
    if (num_discovered_devices < MAX_DISCOVERED_DEVICES) {
        memcpy(discovered_devices[num_discovered_devices].address, addr,6);
        discovered_devices[num_discovered_devices].is_valid = true;
        num_discovered_devices++;
    }
}

static bool extract_device_name(const uint8_t *adv_data, uint8_t len, char *name, size_t max) {
    size_t o=0;
    while(o<len) {
        uint8_t l=adv_data[o]; if(l==0||o+l+1>len) break;
        uint8_t t=adv_data[o+1];
        if(t==ESP_BLE_AD_TYPE_NAME_CMPL||t==ESP_BLE_AD_TYPE_NAME_SHORT) {
            if(l-1<max) { memcpy(name,&adv_data[o+2],l-1); name[l-1]=0; return true; }
            return false;
        }
        o+=l+1;
    }
    return false;
}

static void gatts_start_advertising_if_ready(void);

static void esp_gap_cb(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    static char device_name[100];

    switch (event) {
        case ESP_GAP_BLE_ADV_DATA_RAW_SET_COMPLETE_EVT:
            ESP_LOGI("BLE_GAP", "Raw advertising data configured");
            gatts_adv_configured = true;
            gatts_start_advertising_if_ready();
            break;

        case ESP_GAP_BLE_SCAN_RESULT_EVT:
            if (param->scan_rst.search_evt == ESP_GAP_SEARCH_INQ_RES_EVT) {
                if (!is_device_discovered(param->scan_rst.bda)) {
                    add_device_to_list(param->scan_rst.bda);
                    BLE_NUM++;
                    extract_device_name(param->scan_rst.ble_adv,
                                        param->scan_rst.adv_data_len,
                                        device_name, sizeof(device_name));
                }
            }
            break;

        case ESP_GAP_BLE_SCAN_STOP_COMPLETE_EVT:
        case ESP_GAP_SEARCH_INQ_CMPL_EVT:
            if (ble_scan_in_progress) {
                ble_scan_in_progress = false;
                if (ble_scan_sem) {
                    xSemaphoreGive(ble_scan_sem);
                }
            }
            break;

        case ESP_GAP_BLE_SEC_REQ_EVT:
            ESP_LOGI("BLE_GAP", "Security request from " ESP_BD_ADDR_STR,
                     ESP_BD_ADDR_HEX(param->ble_security.ble_req.bd_addr));
            esp_ble_gap_security_rsp(param->ble_security.ble_req.bd_addr, true);
            break;

        case ESP_GAP_BLE_AUTH_CMPL_EVT:
            if (param->ble_security.auth_cmpl.success) {
                ESP_LOGI("BLE_GAP", "Pairing success with " ESP_BD_ADDR_STR,
                         ESP_BD_ADDR_HEX(param->ble_security.auth_cmpl.bd_addr));
            } else {
                ESP_LOGE("BLE_GAP", "Pairing failed, reason=0x%x",
                         param->ble_security.auth_cmpl.fail_reason);
            }
            break;

        default:
            break;
    }
}

uint16_t BLE_Scan(void) {
    BLE_NUM = 0;
    num_discovered_devices = 0;
    ble_scan_in_progress = false;

    if(ble_scan_sem == NULL) ble_scan_sem = xSemaphoreCreateBinary();
    xSemaphoreTake(ble_scan_sem, 0);

    esp_ble_scan_params_t scan_params = {
        .scan_type = BLE_SCAN_TYPE_ACTIVE,
        .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
        .scan_filter_policy = BLE_SCAN_FILTER_ALLOW_ALL,
        .scan_interval = 0x50,
        .scan_window = 0x30,
        .scan_duplicate = BLE_SCAN_DUPLICATE_DISABLE
    };
    esp_ble_gap_set_scan_params(&scan_params);

    ble_scan_in_progress = true;
    esp_ble_gap_start_scanning(SCAN_DURATION);
    xSemaphoreTake(ble_scan_sem, pdMS_TO_TICKS(SCAN_DURATION * 1000 + 1000));

    ble_scan_in_progress = false;

    BLE_Scan_Finish = 1;
    if(WiFi_Scan_Finish) Scan_finish = 1;

    gatts_start_advertising_if_ready();

    return BLE_NUM;
}

/* ====================  BLE GATT Server ==================== */
#define GATTS_TAG               "BLE_GATTS"
#define GATTS_SERVICE_UUID      0x00FF
#define GATTS_CHAR_CONTROL_UUID 0xFF01
#define GATTS_CHAR_CCCD_UUID    0x2902    

static uint16_t gatts_conn_id          = 0;
static uint16_t gatts_ctrl_handle      = 0;
static uint16_t gatts_cccd_handle      = 0;
static esp_gatt_if_t gatts_if          = ESP_GATT_IF_NONE;
static bool gatts_connected            = false;
static bool gatts_notify_enabled       = false;

static uint8_t gatts_control_buf[1024];
static esp_attr_value_t gatts_control_attr_val = {
    .attr_max_len = sizeof(gatts_control_buf),
    .attr_len = 1,
    .attr_value = gatts_control_buf,
};

static void gatts_send_notify(const char *json_str);

// ── BLE 重任务处理 —— 前向声明 ──
static bool gatts_try_handle_status_get(const char *json_str, int len);
static void schedule_ble_restart(int delay_ms);

// ── BLE 重任务处理队列 ──
static QueueHandle_t ble_process_queue = NULL;
static bool ble_process_task_started = false;

#define BLE_PROCESS_STACK_SIZE 12288

static void ble_handle_json_payload(char *json_str)
{
    if (!json_str) {
        return;
    }

    int len = strlen(json_str);
    if (!gatts_try_handle_status_get(json_str, len)) {
        process_control_json(json_str, len);
        if (need_restart) {
            need_restart = false;
            gatts_send_notify("{\"accepted\":true,\"restart\":true,\"restart_in_ms\":600}");
            schedule_ble_restart(600);
        } else {
            gatts_send_notify("{\"status\":\"ok\"}");
        }
    }
    free(json_str);
}

static void ble_process_task(void *arg)
{
    while (1) {
        char *json_str = NULL;
        if (xQueueReceive(ble_process_queue, &json_str, portMAX_DELAY) == pdTRUE) {
            ble_handle_json_payload(json_str);
        }
    }
    vTaskDelete(NULL);
}

static void ble_process_once_task(void *arg)
{
    ble_handle_json_payload((char *)arg);
    vTaskDelete(NULL);
}

static void ble_restart_task(void *arg)
{
    int delay_ms = arg ? (int)(intptr_t)arg : 600;
    vTaskDelay(pdMS_TO_TICKS(delay_ms));
    esp_restart();
    vTaskDelete(NULL);
}

static void schedule_ble_restart(int delay_ms)
{
    if (xTaskCreate(ble_restart_task, "ble_restart", 3072,
                    (void *)(intptr_t)delay_ms, 5, NULL) != pdPASS) {
        ESP_LOGE(GATTS_TAG, "Failed to create BLE restart task, restarting immediately");
        esp_restart();
    }
}

static void gatts_send_status_notify(int request_id)
{
    char response[768];
    int pack_mv = get_battery_pack_mv();
    long long uptime_s = (long long)(esp_timer_get_time() / 1000000);
    audio_player_state_t music_st = audio_player_get_state();
    const char *music_state = "idle";
    if (music_st == AUDIO_PLAYER_STATE_PLAYING) music_state = "playing";
    else if (music_st == AUDIO_PLAYER_STATE_PAUSE) music_state = "paused";

    air_quality_data_t aq = aq_get_data();
    bool aq_valid = aq_data_valid();
    int aq_tvoc_milli = scaled_float_i(aq.tvoc, 1000);
    int aq_hcho_milli = scaled_float_i(aq.hcho, 1000);
    int aq_temp_tenth = scaled_float_i(aq.temp, 10);
    int aq_humidity_tenth = scaled_float_i(aq.humidity, 10);

    magnetic_field_data_t mf = mf_get_data();
    bool mf_valid = mf_data_valid();
    int mf_field_tenth = scaled_float_i(mf.field_strength, 10);
    int mf_voltage_tenth = scaled_float_i(mf.voltage_mv, 10);

    snprintf(response, sizeof(response),
             "{"
             "\"type\":\"status\","
             "\"protocol_version\":1,"
             "\"request_id\":%d,"
             "\"device_id\":\"%s\","
             "\"connected\":true,"
             "\"wireless\":\"ble\","
             "\"battery\":{\"pack_voltage_mv\":%d},"
             "\"uptime_s\":%lld,"
             "\"air_quality\":{\"valid\":%s,\"aqi\":%u,\"tvoc_mg_m3\":%d.%03d,\"hcho_mg_m3\":%d.%03d,"
             "\"co2_ppm\":%u,\"temp_c\":%d.%01d,\"humidity_rh\":%d.%01d,\"updated_ms\":%lu},"
             "\"magnetic_field\":{\"valid\":%s,\"field_gs\":%s%d.%01d,\"voltage_mv\":%d.%01d,\"updated_ms\":%lu},"
             "\"music\":{\"state\":\"%s\",\"playing\":%s,\"volume\":%u}"
             "}",
             request_id,
             g_device_id,
             pack_mv,
             uptime_s,
             aq_valid ? "true" : "false", (unsigned)aq.aqi,
             aq_tvoc_milli / 1000, abs(aq_tvoc_milli % 1000),
             aq_hcho_milli / 1000, abs(aq_hcho_milli % 1000),
             (unsigned)aq.co2,
             aq_temp_tenth / 10, abs(aq_temp_tenth % 10),
             aq_humidity_tenth / 10, abs(aq_humidity_tenth % 10),
             (unsigned long)aq.timestamp,
             mf_valid ? "true" : "false",
             mf_field_tenth < 0 ? "-" : "", abs(mf_field_tenth / 10), abs(mf_field_tenth % 10),
             mf_voltage_tenth / 10, abs(mf_voltage_tenth % 10),
             (unsigned long)mf.timestamp,
             music_state,
             (music_st == AUDIO_PLAYER_STATE_PLAYING) ? "true" : "false",
             (unsigned)Volume);

    gatts_send_notify(response);
}

static bool gatts_try_handle_status_get(const char *json_str, int len)
{
    bool handled = false;
    int request_id = 0;

    cJSON *root = cJSON_Parse(json_str);
    if (!root) {
        return false;
    }

    cJSON *type = cJSON_GetObjectItem(root, "type");
    if (type && cJSON_IsString(type) && strcmp(type->valuestring, "status_get") == 0) {
        cJSON *rid = cJSON_GetObjectItem(root, "request_id");
        if (rid && cJSON_IsNumber(rid)) {
            request_id = rid->valueint;
        }
        gatts_send_status_notify(request_id);
        handled = true;
    }

    cJSON_Delete(root);
    return handled;
}

static void gatts_handle_control_write(const uint8_t *value, uint16_t len)
{
    if (!value || len == 0 || len > 2048) {
        return;
    }

    // 在回调中只复制数据，通过队列传递给处理任务
    char *buf = malloc(len + 1);
    if (!buf) {
        ESP_LOGE(GATTS_TAG, "No memory for BLE write payload");
        return;
    }
    memcpy(buf, value, len);
    buf[len] = '\0';

    if (ble_process_queue && ble_process_task_started) {
        if (xQueueSend(ble_process_queue, &buf, pdMS_TO_TICKS(10)) != pdPASS) {
            ESP_LOGW(GATTS_TAG, "BLE process queue full, dropping data");
            free(buf);
        }
    } else {
        ESP_LOGW(GATTS_TAG, "BLE process task not ready, using one-shot handler");
        if (xTaskCreate(ble_process_once_task, "ble_once", BLE_PROCESS_STACK_SIZE,
                        buf, 10, NULL) != pdPASS) {
            ESP_LOGE(GATTS_TAG, "Failed to create BLE one-shot task, handling inline");
            ble_handle_json_payload(buf);
        }
    }
}

static void gatts_start_advertising_if_ready(void)
{
    if (!gatts_service_started || !gatts_adv_configured) {
        ESP_LOGI(GATTS_TAG, "Advertising wait: service=%d adv_config=%d",
                 gatts_service_started, gatts_adv_configured);
        return;
    }
    esp_err_t ret = esp_ble_gap_start_advertising(&gatts_adv_params);
    if (ret != ESP_OK) {
        ESP_LOGE(GATTS_TAG, "Start advertising failed: %s", esp_err_to_name(ret));
    } else {
        ESP_LOGI(GATTS_TAG, "Advertising started: %s", ble_device_name);
    }
}

// ========== GATT 事件处理 ==========
static void generate_ble_device_name(void)
{
    size_t id_len = strlen(g_device_id);
    const char *id_suffix = g_device_id;
    if (id_len > 4) {
        id_suffix = g_device_id + id_len - 4;
    }
    int prefix_len = (int)strlen(BLE_DEVICE_NAME_PREFIX);
    int suffix_len = (int)strlen(id_suffix);
    int max_suffix_len = (int)sizeof(ble_device_name) - 1 - prefix_len;
    if (max_suffix_len < 0) max_suffix_len = 0;
    if (suffix_len > max_suffix_len) suffix_len = max_suffix_len;
    int total = prefix_len + suffix_len;
    memcpy(ble_device_name, BLE_DEVICE_NAME_PREFIX, prefix_len);
    memcpy(ble_device_name + prefix_len, id_suffix, suffix_len);
    ble_device_name[total] = '\0';
    ESP_LOGI("BLE", "Device name generated: %s", ble_device_name);
}

static void gatts_event_handler(esp_gatts_cb_event_t event, esp_gatt_if_t gatt_if, esp_ble_gatts_cb_param_t *param)
{
    switch (event) {
        case ESP_GATTS_REG_EVT: {
            ESP_LOGI(GATTS_TAG, "GATT Server registered, app_id=%d", param->reg.app_id);
            gatts_if = gatt_if;
            gatts_reg_complete = true;   // 通知任务注册完成
            break;
        }
        case ESP_GATTS_CREATE_EVT: {
            ESP_LOGI(GATTS_TAG, "Service created, adding characteristic with Notify...");
            // 添加特征
            esp_bt_uuid_t char_uuid = { .len = ESP_UUID_LEN_16, .uuid = { .uuid16 = GATTS_CHAR_CONTROL_UUID } };
            esp_gatt_perm_t perm = ESP_GATT_PERM_WRITE | ESP_GATT_PERM_READ;
            esp_gatt_char_prop_t char_prop = ESP_GATT_CHAR_PROP_BIT_WRITE 
                                           | ESP_GATT_CHAR_PROP_BIT_READ
                                           | ESP_GATT_CHAR_PROP_BIT_NOTIFY;
            esp_err_t ret = esp_ble_gatts_add_char(param->create.service_handle, &char_uuid, perm,
                                                   char_prop, &gatts_control_attr_val, NULL);
            if (ret) { ESP_LOGE(GATTS_TAG, "Add char failed: %s", esp_err_to_name(ret)); }
            break;
        }
        case ESP_GATTS_ADD_CHAR_EVT:
            ESP_LOGI(GATTS_TAG, "Characteristic added, adding CCCD descriptor...");
            gatts_ctrl_handle = param->add_char.attr_handle;
            // 添加 CCCD
            esp_bt_uuid_t cccd_uuid = { .len = ESP_UUID_LEN_16, .uuid = { .uuid16 = GATTS_CHAR_CCCD_UUID } };
            esp_gatt_perm_t cccd_perm = ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE;
            esp_err_t cccd_ret = esp_ble_gatts_add_char_descr(
                param->add_char.service_handle,
                &cccd_uuid,
                cccd_perm,
                NULL, NULL);
            if (cccd_ret != ESP_OK) {
                ESP_LOGE(GATTS_TAG, "Add CCCD failed: %s, starting service without CCCD", esp_err_to_name(cccd_ret));
                esp_ble_gatts_start_service(param->add_char.service_handle);
            }
            break;
        case ESP_GATTS_ADD_CHAR_DESCR_EVT:
            if (param->add_char_descr.descr_uuid.uuid.uuid16 == GATTS_CHAR_CCCD_UUID) {
                gatts_cccd_handle = param->add_char_descr.attr_handle;
                ESP_LOGI(GATTS_TAG, "CCCD descriptor added, handle=%d, starting service...", gatts_cccd_handle);
            }
            esp_ble_gatts_start_service(param->add_char_descr.service_handle);
            break;
        case ESP_GATTS_START_EVT:
            ESP_LOGI(GATTS_TAG, "Service started, begin advertising as \"%s\" (Notify enabled)", ble_device_name);
            gatts_service_started = true;
            gatts_start_advertising_if_ready();
            break;
        case ESP_GATTS_CONNECT_EVT: {
            ESP_LOGI(GATTS_TAG, "Client connected, conn_id=%d", param->connect.conn_id);
            gatts_conn_id = param->connect.conn_id;
            gatts_connected = true;
            // 更新连接参数
            esp_ble_conn_update_params_t conn_params;
            memcpy(conn_params.bda, param->connect.remote_bda, sizeof(conn_params.bda));
            conn_params.min_int = 0x10;
            conn_params.max_int = 0x20;
            conn_params.latency = 0;
            conn_params.timeout = 400;
            esp_ble_gap_update_conn_params(&conn_params);
            break;
        }
        case ESP_GATTS_DISCONNECT_EVT:
            ESP_LOGI(GATTS_TAG, "Client disconnected, restart advertising");
            gatts_connected = false;
            gatts_conn_id = 0;
            gatts_notify_enabled = false;
            gatts_start_advertising_if_ready();
            break;
        case ESP_GATTS_WRITE_EVT: {
            ESP_LOGI(GATTS_TAG, "Write event: handle=%d len=%d need_rsp=%d is_prep=%d",
                     param->write.handle, param->write.len,
                     param->write.need_rsp, param->write.is_prep);

            if (param->write.need_rsp) {
                esp_ble_gatts_send_response(gatt_if, param->write.conn_id,
                                            param->write.trans_id, ESP_GATT_OK, NULL);
            }

            if (param->write.is_prep) {
                ESP_LOGW(GATTS_TAG, "Prepared writes are not supported yet");
                break;
            }

            if (param->write.handle == gatts_cccd_handle) {
                if (param->write.len >= 2 && param->write.value) {
                    uint16_t descr_value = param->write.value[0] | (param->write.value[1] << 8);
                    gatts_notify_enabled = (descr_value & 0x0001) != 0;
                    ESP_LOGI(GATTS_TAG, "Notify %s by CCCD value=0x%04x",
                             gatts_notify_enabled ? "enabled" : "disabled", descr_value);
                    if (gatts_notify_enabled) {
                        gatts_send_status_notify(0);
                    }
                }
            } else if (param->write.handle == gatts_ctrl_handle) {
                gatts_handle_control_write(param->write.value, param->write.len);
            } else {
                ESP_LOGW(GATTS_TAG, "Unknown write handle=%d", param->write.handle);
            }
            break;
        }
        default:
            break;
    }
}

void ble_gatts_init(void)
{
    esp_ble_gatts_register_callback(gatts_event_handler);
    esp_ble_gatts_app_register(0);
    ESP_LOGI(GATTS_TAG, "BLE GATT Server initializing: \"%s\" (UUID: 0x%04X, Char: 0x%04X)",
             ble_device_name, GATTS_SERVICE_UUID, GATTS_CHAR_CONTROL_UUID);
}

/* ==================== BLE Notify 发送 ==================== */
static void gatts_send_notify(const char *json_str)
{
    if (!gatts_connected || !gatts_notify_enabled) {
        ESP_LOGW(GATTS_TAG, "Notify skipped: connected=%d notify_en=%d", gatts_connected, gatts_notify_enabled);
        return;
    }
    if (!json_str || strlen(json_str) == 0) return;

    size_t len = strlen(json_str);
    if (len > sizeof(gatts_control_buf)) {
        ESP_LOGE(GATTS_TAG, "Notify data too long: %u > %u", (unsigned)len, (unsigned)sizeof(gatts_control_buf));
        return;
    }

    // 尝试通过 MTU 协商适配
    esp_ble_gatts_send_indicate(gatts_if, gatts_conn_id, gatts_ctrl_handle,
                                len, (uint8_t *)json_str, false);
    ESP_LOGI(GATTS_TAG, "Notify sent (%u bytes): %s", (unsigned)len, json_str);
}

void wireless_music_state_notify(const char *state, const char *file,
                                 const char *category, bool auto_next)
{
    char response[384];
    snprintf(response, sizeof(response),
             "{"
             "\"type\":\"music_state\","
             "\"music\":{"
             "\"state\":\"%s\","
             "\"playing\":%s,"
             "\"file\":\"%s\","
             "\"category\":\"%s\","
             "\"index\":%u,"
             "\"count\":%u,"
             "\"volume\":%u,"
             "\"auto_next\":%s"
             "}"
             "}",
             state ? state : "idle",
             (state && strcmp(state, "playing") == 0) ? "true" : "false",
             file ? file : "",
             category ? category : "other",
             (unsigned)Music_Current_Index(),
             (unsigned)Music_Current_Count(),
             (unsigned)Volume,
             auto_next ? "true" : "false");

    gatts_send_notify(response);
}

/* ==================== BLE 初始化任务 ==================== */
void BLE_Init(void *arg) {
    ESP_LOGI(TAG, "Starting BLE Mode");

    // ── 创建 BLE 重任务处理队列和任务 ──
    if (ble_process_queue == NULL) {
        ble_process_queue = xQueueCreate(8, sizeof(char *));
    }
    if (!ble_process_queue) {
        ESP_LOGE(TAG, "Failed to create BLE process queue; BLE writes will use one-shot fallback");
    } else if (!ble_process_task_started) {
        static StackType_t   *ble_proc_stack = NULL;
        static StaticTask_t   ble_proc_tcb;
        if (ble_proc_stack == NULL) {
            ble_proc_stack = heap_caps_malloc(BLE_PROCESS_STACK_SIZE,
                                              MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
        if (ble_proc_stack) {
            TaskHandle_t handle = xTaskCreateStaticPinnedToCore(ble_process_task, "ble_proc",
                                                                BLE_PROCESS_STACK_SIZE, NULL, 10,
                                                                ble_proc_stack, &ble_proc_tcb,
                                                                tskNO_AFFINITY);
            if (handle) {
                ble_process_task_started = true;
                ESP_LOGI(TAG, "BLE process task created (static, %u bytes stack)",
                         (unsigned)BLE_PROCESS_STACK_SIZE);
            }
        }

        if (!ble_process_task_started) {
            ESP_LOGW(TAG, "Static BLE process task failed, trying dynamic task");
            if (xTaskCreatePinnedToCore(ble_process_task, "ble_proc",
                                        BLE_PROCESS_STACK_SIZE, NULL, 10,
                                        NULL, tskNO_AFFINITY) == pdPASS) {
                ble_process_task_started = true;
                ESP_LOGI(TAG, "BLE process task created (dynamic, %u bytes stack)",
                         (unsigned)BLE_PROCESS_STACK_SIZE);
            } else {
                ESP_LOGE(TAG, "BLE process task not started; BLE writes will use one-shot fallback");
            }
        }
    } else {
        ESP_LOGI(TAG, "BLE process task already running");
    }
    
    // --- 关闭 Wi-Fi，释放资源 ---
    esp_wifi_stop();
    esp_wifi_deinit();

    // --- 初始化蓝牙控制器 ---
    esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT);
    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    esp_bt_controller_init(&bt_cfg);
    esp_bt_controller_enable(ESP_BT_MODE_BLE);

    // --- 初始化 Bluedroid ---
    esp_bluedroid_init();
    esp_bluedroid_enable();

    // --- 生成设备名 ---
    generate_ble_device_name();

    // --- 设置安全参数 ---
    esp_ble_auth_req_t auth_req = ESP_LE_AUTH_NO_BOND;
    esp_ble_io_cap_t iocap = ESP_IO_CAP_NONE;
    uint8_t key_size = 16;
    uint8_t init_key = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    uint8_t resp_key = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    esp_ble_gap_set_security_param(ESP_BLE_SM_AUTHEN_REQ_MODE, &auth_req, sizeof(auth_req));
    esp_ble_gap_set_security_param(ESP_BLE_SM_IOCAP_MODE, &iocap, sizeof(iocap));
    esp_ble_gap_set_security_param(ESP_BLE_SM_MAX_KEY_SIZE, &key_size, sizeof(key_size));
    esp_ble_gap_set_security_param(ESP_BLE_SM_SET_INIT_KEY, &init_key, sizeof(init_key));
    esp_ble_gap_set_security_param(ESP_BLE_SM_SET_RSP_KEY, &resp_key, sizeof(resp_key));

    // --- 注册 GAP 和 GATT 回调 ---
    esp_ble_gap_register_callback(esp_gap_cb);
    esp_ble_gatts_register_callback(gatts_event_handler);
    esp_ble_gatts_app_register(0);   

    // --- 等待 GATT 注册完成（超时保护） ---
    int timeout = 100; // 5秒 (50ms * 100)
    while (!gatts_reg_complete && timeout--) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (!gatts_reg_complete) {
        ESP_LOGE(TAG, "GATT registration timeout!");
        vTaskDelete(NULL);
        return;
    }

    // ========== 以下在任务上下文中执行 BLE 配置 ==========

    // 1. 设置设备名称
    esp_ble_gap_set_device_name(ble_device_name);

    // 2. 构建广播原始数据
    memset(gatts_adv_raw, 0, sizeof(gatts_adv_raw));
    int idx = 0;
    gatts_adv_raw[idx++] = 0x02;
    gatts_adv_raw[idx++] = 0x01;
    gatts_adv_raw[idx++] = 0x06;   

    int name_len = strlen(ble_device_name);
    int max_name_len = (int)sizeof(gatts_adv_raw) - idx - 2 - 4; 
    if (max_name_len < 0) max_name_len = 0;
    if (name_len > max_name_len) name_len = max_name_len;
    gatts_adv_raw[idx++] = name_len + 1;
    gatts_adv_raw[idx++] = 0x09;   
    memcpy(gatts_adv_raw + idx, ble_device_name, name_len);
    idx += name_len;

    gatts_adv_raw[idx++] = 0x03;   // Service UUID (16-bit) list
    gatts_adv_raw[idx++] = 0x03;   // Length
    gatts_adv_raw[idx++] = 0xFF;   // UUID Low byte (0x00FF)
    gatts_adv_raw[idx++] = 0x00;   // UUID High byte
    gatts_adv_raw_len = (uint8_t)idx;

    // 3. 配置广播数据
    esp_err_t adv_ret = esp_ble_gap_config_adv_data_raw(gatts_adv_raw, gatts_adv_raw_len);
    if (adv_ret != ESP_OK) {
        ESP_LOGE(GATTS_TAG, "Config adv raw failed: %s", esp_err_to_name(adv_ret));
    } else {
        ESP_LOGI(GATTS_TAG, "Advertising data config initiated");
    }

    // 4. 创建 GATT 服务
    esp_bt_uuid_t svc_uuid = { .len = ESP_UUID_LEN_16, .uuid = { .uuid16 = GATTS_SERVICE_UUID } };
    esp_gatt_srvc_id_t srvc_id = { .is_primary = true, .id = { .uuid = svc_uuid, .inst_id = 0 } };
    esp_err_t ret = esp_ble_gatts_create_service(gatts_if, &srvc_id, 8);
    if (ret != ESP_OK) {
        ESP_LOGE(GATTS_TAG, "Create service failed: %s", esp_err_to_name(ret));
    } else {
        ESP_LOGI(GATTS_TAG, "Service creation initiated");
    }
    vTaskDelete(NULL);
}

/* ==================== STA 模式初始化任务 ==================== */
void WIFI_Init_STA(void *arg) {
    ESP_LOGI(TAG, "Starting WiFi STA Mode");
    esp_netif_init();
    esp_event_loop_create_default();
    wifi_sta_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&cfg);

    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL);

    wifi_config_t sta_config = { 0 };
    char sta_ssid[33] = {0};
    char sta_pass[65] = {0};
    if (load_wifi_credentials(sta_ssid, sizeof(sta_ssid), sta_pass, sizeof(sta_pass))) {
        strncpy((char*)sta_config.sta.ssid, sta_ssid, sizeof(sta_config.sta.ssid) - 1);
        strncpy((char*)sta_config.sta.password, sta_pass, sizeof(sta_config.sta.password) - 1);
        strncpy(current_sta_ssid, sta_ssid, sizeof(current_sta_ssid)-1);
    } else {
        ESP_LOGW(TAG, "No STA credentials. Switching to Provisioning mode.");
        set_wireless_mode(0); 

        //uint8_t current_mode = get_wireless_mode();
        //while(current_mode != 0)
        //{
        //    vTaskDelay(pdMS_TO_TICKS(1000));
       // }

        esp_restart();
        return;
    }

    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &sta_config);
    esp_wifi_start();

    // 初始化STA模式后，启动控制服务
    start_webserver();
    wifi_stream_init();

    vTaskDelete(NULL);
}

/* ==================== AP 配网初始化任务 ==================== */
void Provisioning_Task(void *arg) {
    ESP_LOGI(TAG, "Starting Provisioning (AP+STA Mode)");
    esp_netif_init();
    esp_event_loop_create_default();
    
    // 创建 AP 和 STA 网络接口
    wifi_ap_netif = esp_netif_create_default_wifi_ap();
    wifi_sta_netif = esp_netif_create_default_wifi_sta();   

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&cfg);

    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL);

    wifi_config_t ap_config = {
        .ap = {
            .ssid = WIFI_AP_SSID,
            .password = WIFI_AP_PASS,
            .ssid_len = strlen(WIFI_AP_SSID),
            .max_connection = 4,
            .authmode = WIFI_AUTH_WPA2_PSK
        }
    };

    wifi_config_t sta_config = { 0 };

    esp_wifi_set_mode(WIFI_MODE_APSTA);
    esp_wifi_set_config(WIFI_IF_AP, &ap_config);
    esp_wifi_set_config(WIFI_IF_STA, &sta_config);   
    esp_wifi_start();

    // 开启 Web 服务器
    start_webserver();
    vTaskDelete(NULL);
}

/* ==================== 无线模块总初始化 ==================== */
void Wireless_Init(void) {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        ret = nvs_flash_init();
    }

    // 初始化 device_id 
    device_id_init();

    uint8_t mode = get_wireless_mode();
    ESP_LOGI(TAG, "Device startup wireless mode: %d (0:AP配网/1:STA/2:BLE)", mode);

    BaseType_t task_ret = pdFAIL;
    if (mode == 1) {
        task_ret = xTaskCreatePinnedToCore(WIFI_Init_STA, "WIFI_STA", 10*1024, NULL, 1, NULL, 0);
        if (task_ret != pdPASS) {
            ESP_LOGE(TAG, "Failed to create WIFI_STA task");
        }
    } else if (mode == 2) {
        task_ret = xTaskCreatePinnedToCore(BLE_Init, "BLE", 8192, NULL, 2, NULL, 0);
        if (task_ret != pdPASS) {
            ESP_LOGE(TAG, "Failed to create BLE task");
        }
    } else {
        task_ret = xTaskCreatePinnedToCore(Provisioning_Task, "PROV_AP", 8192, NULL, 1, NULL, 0);
        if (task_ret != pdPASS) {
            ESP_LOGE(TAG, "Failed to create PROV_AP task");
        }
    }
}
