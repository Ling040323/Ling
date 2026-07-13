#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include <stdio.h>
#include <string.h>
#include "esp_system.h"
#include "esp_bt.h"
#include "esp_gap_ble_api.h"
#include "esp_gatts_api.h"
#include "esp_bt_main.h"
#include "esp_http_server.h"

// 全局变量声明
extern uint16_t BLE_NUM;
extern uint16_t WIFI_NUM;
extern bool Scan_finish;
extern bool WiFi_Scan_Finish;
extern bool BLE_Scan_Finish;

// device_id 接口
const char* device_id_get(void);
void device_id_init(void);

// 函数声明
void Wireless_Init(void);
void Provisioning_Task(void *arg);
void WIFI_Init_STA(void *arg);
uint16_t WIFI_Scan(void);
void BLE_Init(void *arg);
uint16_t BLE_Scan(void);
void wireless_enter_provisioning_mode(void);

// Web 控制函数声明
void start_webserver(void);
void car_stop(void);
void car_forward(void);
void car_back(void);
void car_left(void);
void car_right(void);

// BLE GATT Server 共存函数声明
void ble_gatts_init(void);
void process_control_json(const char *json_str, int len);  // 解析控制 JSON
void wireless_music_state_notify(const char *state, const char *file,
                                 const char *category, bool auto_next);

// 跨手机/跨接口关键操作锁：普通控制不加锁，上传/OTA/配网/重启使用。
bool wireless_busy_try_begin(const char *operation, uint32_t timeout_ms);
void wireless_busy_end(const char *operation);
esp_err_t wireless_busy_send_conflict(httpd_req_t *req, const char *requested_operation);

// 配网流程确认接口
esp_err_t confirm_wifi_handler(httpd_req_t *req);  

// ==================== 音乐上传 API ====================
esp_err_t music_upload_init_handler(httpd_req_t *req);  
esp_err_t music_upload_chunk_handler(httpd_req_t *req);      
esp_err_t music_upload_complete_handler(httpd_req_t *req);  
esp_err_t music_tracks_handler(httpd_req_t *req);            
          