#include "AirQuality.h"
#include <string.h>
#include "esp_log.h"
#include "driver/uart.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "AirQuality";

#define AQ_UART_NUM         UART_NUM_2
#define AQ_UART_BAUDRATE    9600
#define AQ_UART_BUF_SIZE    (256)       
#define AQ_TASK_STACK_SIZE  4096
#define AQ_TASK_PRIORITY    2

static air_quality_data_t g_aq_data = {0};
static SemaphoreHandle_t  g_aq_mutex = NULL;
static TaskHandle_t       g_aq_task_handle = NULL;
static bool               g_aq_running = false;

/* ==================== 帧解析 ==================== */
static bool aq_parse_frame(const uint8_t *buf, air_quality_data_t *out)
{
    // 1. 帧头检查
    if (buf[0] != 0x2C || buf[1] != 0xE4) {
        return false;
    }

    // 2. 校验和验证
    uint8_t sum = 0;
    for (int i = 0; i < 13; i++) {
        sum += buf[i];
    }
    if ((sum & 0xFF) != buf[13]) {
        return false;
    }

    // 3. 提取数据
    out->tvoc     = (buf[3] * 256 + buf[2]) * 0.001f;
    out->hcho     = (buf[5] * 256 + buf[4]) * 0.001f;
    out->co2      = buf[7] * 256 + buf[6];
    out->aqi      = buf[8];
    out->temp     = buf[10] + buf[9] / 10.0f;
    out->humidity = buf[12] + buf[11] / 10.0f;
    out->timestamp = xTaskGetTickCount() * portTICK_PERIOD_MS;

    return true;
}

/* ==================== UART 接收任务 ==================== */
static void aq_uart_task(void *pvParameters)
{
    uint8_t buf[AQ_UART_BUF_SIZE];

    while (1) {
        // 同步查找帧头 0x2C 0xE4
        int synced = 0;
        while (synced < 2) {
            uint8_t byte;
            int len = uart_read_bytes(AQ_UART_NUM, &byte, 1, pdMS_TO_TICKS(200));
            if (len <= 0) {
                break;
            }
            if (synced == 0) {
                if (byte == 0x2C) {
                    synced = 1;
                }
            } else {
                if (byte == 0xE4) {
                    synced = 2;
                } else if (byte != 0x2C) {
                    synced = 0;
                }
                // else byte == 0x2C, keep synced = 1
            }
        }

        if (synced != 2) {
            continue;
        }

        // 读取后续 12 字节
        int len = uart_read_bytes(AQ_UART_NUM, buf, 12, pdMS_TO_TICKS(100));
        if (len < 12) {
            ESP_LOGW(TAG, "Incomplete frame: got %d/12 bytes", len);
            continue;
        }

        // 构造完整帧用于解析和校验（帧头 + 12字节）
        uint8_t frame[14];
        frame[0] = 0x2C;
        frame[1] = 0xE4;
        memcpy(&frame[2], buf, 12);

        air_quality_data_t parsed;
        if (aq_parse_frame(frame, &parsed)) {
            if (xSemaphoreTake(g_aq_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                g_aq_data = parsed;
                xSemaphoreGive(g_aq_mutex);
            }
        }
    }
}

/* ==================== 公共接口实现 ==================== */

void aq_init(uint8_t tx_pin, uint8_t rx_pin)
{
    // 创建互斥锁
    g_aq_mutex = xSemaphoreCreateMutex();
    if (g_aq_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create mutex");
        return;
    }

    // UART 配置
    uart_config_t uart_cfg = {
        .baud_rate  = AQ_UART_BAUDRATE,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    esp_err_t ret = uart_param_config(AQ_UART_NUM, &uart_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "UART param config failed: %s", esp_err_to_name(ret));
        return;
    }

    ret = uart_set_pin(AQ_UART_NUM, UART_PIN_NO_CHANGE, rx_pin,
                        UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "UART set pin failed: %s", esp_err_to_name(ret));
        return;
    }

    ret = uart_driver_install(AQ_UART_NUM, AQ_UART_BUF_SIZE, 0, 0, NULL, 0);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "UART driver install failed: %s", esp_err_to_name(ret));
        return;
    }

    ESP_LOGI(TAG, "UART initialized: RX=%d, baud=%d",
             rx_pin, AQ_UART_BAUDRATE);

    // 启动接收任务
    g_aq_running = true;
    BaseType_t task_ret = xTaskCreate(aq_uart_task, "AQ_UART_Task",
                                       AQ_TASK_STACK_SIZE, NULL,
                                       AQ_TASK_PRIORITY, &g_aq_task_handle);
    if (task_ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create AQ UART task");
        g_aq_running = false;
    } else {
        ESP_LOGI(TAG, "AQ UART task started");
    }
}

air_quality_data_t aq_get_data(void)
{
    air_quality_data_t copy = {0};
    if (g_aq_mutex && xSemaphoreTake(g_aq_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        copy = g_aq_data;
        xSemaphoreGive(g_aq_mutex);
    }
    return copy;
}

bool aq_data_valid(void)
{
    if (g_aq_mutex && xSemaphoreTake(g_aq_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        bool valid = (g_aq_data.timestamp > 0);
        xSemaphoreGive(g_aq_mutex);
        return valid;
    }
    return false;
}

void aq_start(void)
{
    if (!g_aq_running && g_aq_task_handle == NULL) {
        g_aq_running = true;
        xTaskCreate(aq_uart_task, "AQ_UART_Task",
                    AQ_TASK_STACK_SIZE, NULL,
                    AQ_TASK_PRIORITY, &g_aq_task_handle);
        ESP_LOGI(TAG, "AQ task started");
    }
}

void aq_stop(void)
{
    if (g_aq_running && g_aq_task_handle != NULL) {
        vTaskDelete(g_aq_task_handle);
        g_aq_task_handle = NULL;
        g_aq_running = false;
        ESP_LOGI(TAG, "AQ task stopped");
    }
}
