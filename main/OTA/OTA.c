#include "ota.h"
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include <string.h>
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"   

static const char *TAG = "OTA";

/* 事件组位定义 */
#define OTA_EVT_STARTED         BIT0
#define OTA_EVT_COMPLETED       BIT1
#define OTA_EVT_FAILED          BIT2
#define OTA_EVT_ABORTED         BIT3
#define OTA_CONFIRM_OK_BIT      (1 << 0)
#define OTA_CONFIRM_REJECT_BIT  (1 << 1)

/* 默认配置 */
#define OTA_DEFAULT_TIMEOUT_MS          60000
#define OTA_DEFAULT_TASK_PRIORITY       5
#define OTA_DEFAULT_TASK_STACK_SIZE     2048 
#define OTA_DEFAULT_REBOOT_DELAY_MS     3000
#define OTA_HTTP_BUFFER_SIZE            2048
#define OTA_PROGRESS_MIN_INTERVAL_MS    500

/* 内部状态结构 */
typedef struct {
    ota_config_t        config;
    ota_state_t         state;
    TaskHandle_t        task_handle;
    EventGroupHandle_t  event_group;
    SemaphoreHandle_t   mutex;
    int                 last_reported_percent;
    char                target_version[32];
    char                last_error[128];
    esp_ota_handle_t    ota_handle;         // esp_ota_begin 返回的句柄
    const esp_partition_t *update_partition; // 目标更新分区
    char *config_url;       // 指向动态分配的 URL 副本
    char *config_cert_pem;  // 指向动态分配的证书副本
    EventGroupHandle_t  confirm_evt_group;   //  确认用事件组
} ota_internal_t;

static ota_internal_t s_ota = {
    .state = OTA_STATE_IDLE,
    .task_handle = NULL,
    .event_group = NULL,
    .mutex = NULL,
    .last_reported_percent = -1,
    .ota_handle = 0,
    .update_partition = NULL,
};

/* ==================== 内部辅助函数 ==================== */

/**
 * @brief 线程安全地更新状态
 */
static void ota_set_state(ota_state_t state)
{
    if (s_ota.mutex) {
        xSemaphoreTake(s_ota.mutex, portMAX_DELAY);
    }
    s_ota.state = state;
    if (s_ota.mutex) {
        xSemaphoreGive(s_ota.mutex);
    }
}

/**
 * @brief 发送事件通知
 */
static void ota_notify_event(ota_event_t event, int progress, const char *msg)
{
    // 保存错误信息
    if (event == OTA_EVENT_FAILED && msg != NULL) {
        strncpy(s_ota.last_error, msg, sizeof(s_ota.last_error) - 1);
        s_ota.last_error[sizeof(s_ota.last_error) - 1] = '\0';
    }
    
    // 调用用户回调
    if (s_ota.config.event_cb) {
        s_ota.config.event_cb(event, progress, msg);
    }
    
    // 日志输出
    switch (event) {
        case OTA_EVENT_STARTED:
            ESP_LOGI(TAG, "[OTA] 开始: %s", msg ? msg : "");
            break;
        case OTA_EVENT_CONNECTED:
            ESP_LOGI(TAG, "[OTA] 已连接: %s", msg ? msg : "");
            break;
        case OTA_EVENT_PROGRESS:
            if (progress % 10 == 0 || progress >= 100) {
                ESP_LOGI(TAG, "[OTA] 进度: %d%%", progress);
            }
            break;
        case OTA_EVENT_WRITTEN:
            ESP_LOGI(TAG, "[OTA] 固件写入完成，等待验证");
            break;
        case OTA_EVENT_VERIFY_PENDING:
            ESP_LOGW(TAG, "[OTA] 待验证: %s", msg ? msg : "");
            break;
        case OTA_EVENT_COMPLETED:
            ESP_LOGI(TAG, "[OTA] 完成: %s", msg ? msg : "");
            break;
        case OTA_EVENT_FAILED:
            ESP_LOGE(TAG, "[OTA] 失败: %s", msg ? msg : "unknown error");
            break;
        case OTA_EVENT_ROLLBACK:
            ESP_LOGW(TAG, "[OTA] 已回滚: %s", msg ? msg : "");
            break;
        // +++ 新增三个事件处理
        case OTA_EVENT_WAITING_CONFIRM:
            ESP_LOGW(TAG, "[OTA] 等待确认: %s", msg ? msg : "");
            break;
        case OTA_EVENT_CONFIRMED:
            ESP_LOGI(TAG, "[OTA] 用户已确认升级: %s", msg ? msg : "");
            break;
        case OTA_EVENT_REJECTED:
            ESP_LOGW(TAG, "[OTA] 用户已拒绝升级: %s", msg ? msg : "");
            break;
        default:
            ESP_LOGW(TAG, "[OTA] 未知事件: %d", event);
            break;
    }
}

/**
 * @brief 上报进度（带节流）
 */
static void ota_report_progress(int downloaded, int total)
{
    if (total <= 0) return;
    
    int percent = (downloaded * 100) / total;
    
    // 避免频繁上报
    if (percent != s_ota.last_reported_percent || percent >= 100) {
        s_ota.last_reported_percent = percent;
        ota_notify_event(OTA_EVENT_PROGRESS, percent, NULL);
    }
}

/**
 * @brief 验证 URL 安全性
 */
static esp_err_t ota_validate_url(const char *url)
{
    if (url == NULL || strlen(url) == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    
    // 强制 HTTPS
    //if (strncasecmp(url, "https://", 8) != 0) {
       // ESP_LOGE(TAG, "URL 必须使用 HTTPS 协议: %s", url);
       // return ESP_ERR_INVALID_ARG;
   // }
    
    return ESP_OK;
}

/**
 * @brief 验证固件兼容性
 */
static esp_err_t ota_verify_firmware_desc(const esp_app_desc_t *new_desc)
{
    const esp_app_desc_t *running_desc = esp_app_get_description();
    
    if (running_desc == NULL || new_desc == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    
    // 保存目标版本号
    strncpy(s_ota.target_version, new_desc->version, sizeof(s_ota.target_version) - 1);
    s_ota.target_version[sizeof(s_ota.target_version) - 1] = '\0';
    
    // 检查项目名称匹配（防止刷入错误固件）
    if (strncmp(running_desc->project_name, new_desc->project_name,
                sizeof(running_desc->project_name)) != 0) {
        ESP_LOGE(TAG, "项目名称不匹配! 当前: %s, 新固件: %s",
                 running_desc->project_name, new_desc->project_name);
        return ESP_FAIL;
    }
    
    // 检查安全版本（防回滚）
    if (new_desc->secure_version < running_desc->secure_version) {
       ESP_LOGE(TAG, "安全版本过低! 当前: %u, 新固件: %u",
                (unsigned int)running_desc->secure_version,
                (unsigned int)new_desc->secure_version);
        return ESP_ERR_OTA_SMALL_SEC_VER;
    }
    
    ESP_LOGI(TAG, "当前版本: %s", running_desc->version);
    ESP_LOGI(TAG, "目标版本: %s", new_desc->version);
    ESP_LOGI(TAG, "安全版本: %u -> %u",
             (unsigned int)running_desc->secure_version,
             (unsigned int)new_desc->secure_version);
    
    return ESP_OK;
}

/* ==================== OTA 核心流程 ==================== */

/**
 * @brief 步骤 1: 获取更新分区并擦除（esp_ota_begin）
 */
static esp_err_t ota_step_begin(esp_ota_handle_t *out_handle, 
                                 const esp_partition_t **out_partition)
{
    // 获取下一个可更新的 OTA 分区
    const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);
    if (update_partition == NULL) {
        ESP_LOGE(TAG, "未找到可用的 OTA 更新分区");
        return ESP_ERR_NOT_FOUND;
    }
    
    ESP_LOGI(TAG, "目标分区: %s, 地址: 0x%x, 大小: %d",
             update_partition->label, 
             (unsigned)update_partition->address,
             (int)update_partition->size);
    
    // 检查是否正在运行该分区
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running && running->address == update_partition->address) {
        ESP_LOGE(TAG, "不能更新当前运行中的分区");
        return ESP_ERR_OTA_PARTITION_CONFLICT;
    }
    
    // 检查回滚状态
    if (esp_ota_check_rollback_is_possible() == false) {
        esp_ota_img_states_t running_state;
        if (esp_ota_get_state_partition(running, &running_state) == ESP_OK &&
            running_state == ESP_OTA_IMG_PENDING_VERIFY) {
            ESP_LOGE(TAG, "当前固件未验证，禁止升级");
            return ESP_ERR_OTA_ROLLBACK_INVALID_STATE;
        }
    }
    
    // 开始 OTA（擦除整个分区）
    esp_err_t ret = esp_ota_begin(update_partition, OTA_SIZE_UNKNOWN, out_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin 失败: %s", esp_err_to_name(ret));
        return ret;
    }
    
    *out_partition = update_partition;
    ESP_LOGI(TAG, "OTA 开始成功，分区已擦除");
    return ESP_OK;
}

/**
 * @brief 步骤 2: 下载并写入固件（esp_ota_write）
 */
static esp_err_t ota_step_download_and_write(esp_http_client_handle_t client,
                                              esp_ota_handle_t ota_handle)
{
    char *buffer = malloc(OTA_HTTP_BUFFER_SIZE);
    if (buffer == NULL) {
        ESP_LOGI(TAG, "ESP_ERR_NO_MEM 12");
        return ESP_ERR_NO_MEM;
    }
    
    esp_err_t ret = ESP_OK;
    int total_len = esp_http_client_get_content_length(client);
    int downloaded = 0;
    int written = 0;
    
    ESP_LOGI(TAG, "固件大小: %d bytes", total_len);
    s_ota.last_reported_percent = -1;
    
    while (1) {
        // 读取 HTTP 数据
        int read_len = esp_http_client_read(client, buffer, OTA_HTTP_BUFFER_SIZE);
        if (read_len < 0) {
            ESP_LOGE(TAG, "HTTP 读取失败");
            ret = ESP_FAIL;
            goto cleanup;
        }
        if (read_len == 0) {
            break;  // 下载完成
        }
        
        downloaded += read_len;
        
        // 写入 Flash
        ret = esp_ota_write(ota_handle, buffer, read_len);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Flash 写入失败: %s", esp_err_to_name(ret));
            goto cleanup;
        }
        written += read_len;
        
        // 上报进度
        ota_report_progress(downloaded, total_len);
    }
    
    ESP_LOGI(TAG, "下载完成: %d bytes, 写入: %d bytes", downloaded, written);
    
cleanup:
    free(buffer);
    return ret;
}

/**
 * @brief 步骤 3: 完成写入并验证（esp_ota_end）
 */
static esp_err_t ota_step_finish(esp_ota_handle_t ota_handle,
                                  const esp_partition_t *partition)
{
    // 完成 OTA 写入并验证固件完整性
    esp_err_t ret = esp_ota_end(ota_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "固件验证失败: %s", esp_err_to_name(ret));
        return ret;
    }
    
    ESP_LOGI(TAG, "固件完整性验证通过");
    ota_notify_event(OTA_EVENT_WRITTEN, 100, "Firmware written and verified");
    
    // 获取新固件描述信息并进行兼容性验证
    esp_app_desc_t new_app_info;
    ret = esp_ota_get_partition_description(partition, &new_app_info);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "无法读取新固件描述: %s", esp_err_to_name(ret));
        return ret;
    }
    
    ESP_LOGI(TAG, "新固件版本: %s", new_app_info.version);
    
    // 验证固件描述（项目名称、安全版本等），除非强制更新
    if (!s_ota.config.force_update) {
        ret = ota_verify_firmware_desc(&new_app_info);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "固件兼容性验证失败: %s", esp_err_to_name(ret));
            return ret;
        }
        ESP_LOGI(TAG, "固件兼容性验证通过");
    } else {
        ESP_LOGW(TAG, "强制更新模式：跳过兼容性验证");
        // 即使跳过验证，也保存目标版本号供状态查询
        strncpy(s_ota.target_version, new_app_info.version, sizeof(s_ota.target_version) - 1);
        s_ota.target_version[sizeof(s_ota.target_version) - 1] = '\0';
    }
    
    return ESP_OK;
}

/**
 * @brief 步骤 4: 设置启动分区（esp_ota_set_boot_partition）
 */
static esp_err_t ota_step_set_boot(const esp_partition_t *partition)
{
    esp_err_t ret = esp_ota_set_boot_partition(partition);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "设置启动分区失败: %s", esp_err_to_name(ret));
        return ret;
    }
    
    ESP_LOGI(TAG, "启动分区已设置为: %s", partition->label);
    return ESP_OK;
}

/* ==================== OTA 主任务 ==================== */

static void ota_task(void *pvParameter)
{
    (void)pvParameter;
    ota_config_t *config = &s_ota.config;
    esp_err_t ret = ESP_FAIL;
    char err_msg[256] = {0};  // 增大缓冲区，防止复杂错误信息截断
    esp_http_client_handle_t client = NULL;

    // ===== 增加 HTTP 客户端详细日志 =====
    esp_log_level_set("HTTP_CLIENT", ESP_LOG_VERBOSE);
    
    ESP_LOGI(TAG, "================ OTA 任务启动 ================");
    ESP_LOGI(TAG, "URL: %s", config->url);
    
    ota_set_state(OTA_STATE_DOWNLOADING);
    ota_notify_event(OTA_EVENT_STARTED, 0, config->url);
    
    /* ========== 步骤 0: 配置 HTTP 客户端 ========== */
   esp_http_client_config_t http_cfg = {
        .url = config->url,
        .timeout_ms = config->timeout_ms > 0 ? config->timeout_ms : OTA_DEFAULT_TIMEOUT_MS,
        .cert_pem = config->cert_pem,
        .skip_cert_common_name_check = config->skip_cert_verify,
        .keep_alive_enable =  true,
        .crt_bundle_attach = (config->cert_pem == NULL) ? esp_crt_bundle_attach : NULL,
        .buffer_size = 4096,           // 增大接收缓冲区
        .buffer_size_tx = 1024,        // 发送缓冲区
    };
    
    // 证书验证
    if (http_cfg.cert_pem == NULL && !config->skip_cert_verify) {
        snprintf(err_msg, sizeof(err_msg), "未提供 CA 证书且未跳过验证");
        ESP_LOGE(TAG, "%s", err_msg);
        goto ota_failed;
    }
    
    client = esp_http_client_init(&http_cfg);
    if (client == NULL) {
        snprintf(err_msg, sizeof(err_msg), "HTTP 客户端初始化失败");
        goto ota_failed;
    }
    
    /* ========== 步骤 1: 开始 OTA（擦除分区） ========== */
    ret = ota_step_begin(&s_ota.ota_handle, &s_ota.update_partition);
    if (ret != ESP_OK) {
        snprintf(err_msg, sizeof(err_msg), "OTA 开始失败: %s", esp_err_to_name(ret));
        goto ota_cleanup;
    }
    
    /* ========== 连接服务器并获取固件 ========== */
    ret = esp_http_client_open(client, 0);
    if (ret != ESP_OK) {
        snprintf(err_msg, sizeof(err_msg), "连接服务器失败: %s", esp_err_to_name(ret));
        goto ota_cleanup;
    }

    ESP_LOGI(TAG, "等待服务器响应头...");

    ret = esp_http_client_fetch_headers(client);
        if (ret < 0) {
        snprintf(err_msg, sizeof(err_msg), "获取响应头失败: %s", esp_err_to_name(ret));
        esp_http_client_close(client);
        goto ota_cleanup;
    }
    if (ret == 0) {
        snprintf(err_msg, sizeof(err_msg), "服务器提前关闭连接（无响应数据）");
        esp_http_client_close(client);
        goto ota_cleanup;
    }

    int status_code = esp_http_client_get_status_code(client);
    if (status_code == 0) {
        snprintf(err_msg, sizeof(err_msg), "无效的 HTTP 响应");
        esp_http_client_close(client);
        goto ota_cleanup;
    }
    if (status_code != 200) {
        snprintf(err_msg, sizeof(err_msg), "HTTP 错误 %d", status_code);
        esp_http_client_close(client);
        goto ota_cleanup;
    }

    ota_notify_event(OTA_EVENT_CONNECTED, 0, "Server connected");
    ESP_LOGI(TAG, "HTTP 响应: %d, Content-Length: %lld",
         status_code,
         (long long)esp_http_client_get_content_length(client));
    
    /* ========== 步骤 2: 下载并写入固件 ========== */
    ota_set_state(OTA_STATE_WRITING);
    ret = ota_step_download_and_write(client, s_ota.ota_handle);
    esp_http_client_close(client);
    client = NULL;
    
    if (ret != ESP_OK) {
        snprintf(err_msg, sizeof(err_msg), "下载或写入失败");
        goto ota_cleanup;
    }
    
    /* ========== 步骤 3: 完成并验证固件 ========== */
    ret = ota_step_finish(s_ota.ota_handle, s_ota.update_partition);
    s_ota.ota_handle = 0; // 句柄已失效
    
    if (ret != ESP_OK) {
        snprintf(err_msg, sizeof(err_msg), "固件验证失败");
        goto ota_cleanup;
    }
    
    /* ========== 步骤 3.5:  外部确认 ========== */
    if (config->require_confirmation) {
        ota_set_state(OTA_STATE_WAITING_CONFIRM);
        ota_notify_event(OTA_EVENT_WAITING_CONFIRM, 100, 
                        "Firmware ready, waiting for user confirmation");
        
        // 创建确认事件组（若未创建）
        if (s_ota.confirm_evt_group == NULL) {
            s_ota.confirm_evt_group = xEventGroupCreate();
        }
        // 等待确认或超时
        TickType_t timeout = (config->confirm_timeout_ms > 0) ? 
                            pdMS_TO_TICKS(config->confirm_timeout_ms) : portMAX_DELAY;
        EventBits_t bits = xEventGroupWaitBits(
            s_ota.confirm_evt_group,
            OTA_CONFIRM_OK_BIT | OTA_CONFIRM_REJECT_BIT,
            pdTRUE, pdFALSE, timeout);
        
        if (bits & OTA_CONFIRM_OK_BIT) {
            ota_notify_event(OTA_EVENT_CONFIRMED, 100, "Update confirmed");
            ESP_LOGI(TAG, "用户已确认升级");
        } else {
            // 超时或主动拒绝
            ota_notify_event(OTA_EVENT_REJECTED, 100, "Update rejected or timeout");
            ESP_LOGW(TAG, "OTA 升级被拒绝/超时，不切换固件");
            // 清理事件组
            vEventGroupDelete(s_ota.confirm_evt_group);
            s_ota.confirm_evt_group = NULL;
            // 结束任务，不设置启动分区
            ota_set_state(OTA_STATE_REJECTED);
            s_ota.task_handle = NULL;
            vTaskDelete(NULL);
            return;
        }
        // 确认后清理事件组
        vEventGroupDelete(s_ota.confirm_evt_group);
        s_ota.confirm_evt_group = NULL;
    }

    /* ========== 步骤 4: 设置启动分区 ========== */
    ret = ota_step_set_boot(s_ota.update_partition);
    if (ret != ESP_OK) {
        snprintf(err_msg, sizeof(err_msg), "设置启动分区失败");
        goto ota_cleanup;
    }
    
    /* ========== 步骤 5: 通知并重启 ========== */
    ota_set_state(OTA_STATE_FINISHED);
    ota_notify_event(OTA_EVENT_VERIFY_PENDING, 100, 
                    "Rebooting to new firmware...");
    
    int reboot_delay = config->reboot_delay_ms > 0 ? 
                       config->reboot_delay_ms : OTA_DEFAULT_REBOOT_DELAY_MS;
    
    if (config->auto_reboot) {
        ESP_LOGI(TAG, "%d ms 后重启...", reboot_delay);
        vTaskDelay(reboot_delay / portTICK_PERIOD_MS);
        esp_restart();
    } else {
        ESP_LOGI(TAG, "自动重启已禁用，请手动重启");
    }
    
    // 清理（如果未重启）
    s_ota.task_handle = NULL;
    vTaskDelete(NULL);
    return;
    
ota_cleanup:
    // 清理资源
    if (s_ota.ota_handle != 0) {
        esp_ota_abort(s_ota.ota_handle);
        s_ota.ota_handle = 0;
    }
    if (client != NULL) {
        esp_http_client_cleanup(client);
    }
    
ota_failed:
    ota_set_state(OTA_STATE_FAILED);
    ota_notify_event(OTA_EVENT_FAILED, s_ota.last_reported_percent, err_msg);
    ESP_LOGE(TAG, "OTA 失败: %s", err_msg);
    
    if (s_ota.event_group) {
        xEventGroupSetBits(s_ota.event_group, OTA_EVT_FAILED);
    }
    
    s_ota.task_handle = NULL;
    vTaskDelete(NULL);
}

/* ==================== 对外 API 实现 ==================== */
void diagnose_memory_before_task_creation(void) {
    // 获取内部SRAM(DRAM)的堆信息，任务必须从这里分配内存
    multi_heap_info_t info;
    heap_caps_get_info(&info, MALLOC_CAP_INTERNAL);
    
    ESP_LOGI("MEM", "=== Memory Diagnosis Before OTA Task Creation ===");
    ESP_LOGI("MEM", "Total free bytes (Internal SRAM): %lu", (unsigned long)info.total_free_bytes);
    ESP_LOGI("MEM", "Largest free block (Internal SRAM): %lu", (unsigned long)info.largest_free_block);
    
    // 打印总空闲量，检查是否内存碎片严重
    ESP_LOGI("MEM", "Free heap size (overall): %lu", (unsigned long)esp_get_free_heap_size());
    
    // 如果碎片严重，largest_free_block 会远小于 total_free_bytes
    if (info.largest_free_block < 4096) { 
        ESP_LOGW("MEM", "Potential fragmentation detected! = %d", info.largest_free_block);
    }
}

esp_err_t ota_start(const ota_config_t *config)
{
    if (config == NULL || config->url == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    
    if (s_ota.task_handle != NULL) {
        ESP_LOGW(TAG, "OTA 任务已在运行");
        return ESP_ERR_INVALID_STATE;
    }
    
    esp_err_t ret = ota_validate_url(config->url);
    if (ret != ESP_OK) {
        ESP_LOGE("OTA1", "Failed to start OTA: %s", esp_err_to_name(ret));
        return ret;
    }
    
    if (s_ota.mutex == NULL) {
        s_ota.mutex = xSemaphoreCreateMutex();
        if (s_ota.mutex == NULL) return ESP_ERR_NO_MEM;
    }
    
    if (s_ota.event_group == NULL) {
        s_ota.event_group = xEventGroupCreate();
        if (s_ota.event_group == NULL) return ESP_ERR_NO_MEM;
    }
    xEventGroupClearBits(s_ota.event_group, 0xFF);
    
    // 释放旧字符串副本
    if (s_ota.config_url) { free(s_ota.config_url); s_ota.config_url = NULL; }
    if (s_ota.config_cert_pem) { free(s_ota.config_cert_pem); s_ota.config_cert_pem = NULL; }
    
    s_ota.config_url = strdup(config->url);
    if (!s_ota.config_url) return ESP_ERR_NO_MEM;
    
    if (config->cert_pem) {
        s_ota.config_cert_pem = strdup(config->cert_pem);
        if (!s_ota.config_cert_pem) {
            free(s_ota.config_url);
            return ESP_ERR_NO_MEM;
        }
    }
    
    memcpy(&s_ota.config, config, sizeof(ota_config_t));
    s_ota.config.url = s_ota.config_url;
    s_ota.config.cert_pem = s_ota.config_cert_pem;
    
    s_ota.last_reported_percent = -1;
    memset(s_ota.target_version, 0, sizeof(s_ota.target_version));
    memset(s_ota.last_error, 0, sizeof(s_ota.last_error));
    s_ota.confirm_evt_group = NULL;
    

    int stack_size = config->task_stack_size > 0 ? config->task_stack_size : 2560;
    int priority = config->task_priority > 0 ? config->task_priority : OTA_DEFAULT_TASK_PRIORITY;
    
    diagnose_memory_before_task_creation();
    
    BaseType_t task_ret = xTaskCreatePinnedToCore(
        ota_task,
        "ota_task",
        stack_size,
        NULL,
        priority,
        &s_ota.task_handle,
        tskNO_AFFINITY
    );
    
    diagnose_memory_before_task_creation();
    
    if (task_ret != pdPASS) {
        free(s_ota.config_url);
        s_ota.config_url = NULL;
        free(s_ota.config_cert_pem);
        s_ota.config_cert_pem = NULL;
        s_ota.task_handle = NULL;
        ESP_LOGE("OTA1", "OTA 任务创建失败 (内部 SRAM 不足或碎片化)");
        return ESP_ERR_NO_MEM;
    }
    
    return ESP_OK;
}

esp_err_t ota_abort(void)
{
    if (s_ota.task_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    
    ESP_LOGW(TAG, "正在中止 OTA 任务");

    // 如果存在确认事件组，设置拒绝位唤醒任务
    if (s_ota.confirm_evt_group) {
        xEventGroupSetBits(s_ota.confirm_evt_group, OTA_CONFIRM_REJECT_BIT);
    }

    // 删除任务（资源清理在任务退出时处理）
    vTaskDelete(s_ota.task_handle);
    s_ota.task_handle = NULL;
    
    // 强制清理 OTA 句柄
    if (s_ota.ota_handle != 0) {
        esp_ota_abort(s_ota.ota_handle);
        s_ota.ota_handle = 0;
    }
    
    // ===== 释放字符串副本，重置状态 =====
    if (s_ota.config_url) {
        free(s_ota.config_url);
        s_ota.config_url = NULL;
    }
    if (s_ota.config_cert_pem) {
        free(s_ota.config_cert_pem);
        s_ota.config_cert_pem = NULL;
    }
    
    ota_set_state(OTA_STATE_IDLE);
    
    if (s_ota.event_group) {
        xEventGroupSetBits(s_ota.event_group, OTA_EVT_ABORTED);
    }
    
    return ESP_OK;
}

ota_state_t ota_get_state(void)
{
    ota_state_t state;
    if (s_ota.mutex) {
        xSemaphoreTake(s_ota.mutex, portMAX_DELAY);
    }
    state = s_ota.state;
    if (s_ota.mutex) {
        xSemaphoreGive(s_ota.mutex);
    }
    return state;
}

esp_err_t ota_get_status(ota_status_t *status)
{
    if (status == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    
    memset(status, 0, sizeof(ota_status_t));
    
    if (s_ota.mutex) {
        xSemaphoreTake(s_ota.mutex, portMAX_DELAY);
    }
    
    status->state = s_ota.state;
    status->progress_percent = s_ota.last_reported_percent;
    strncpy(status->last_error, s_ota.last_error, sizeof(status->last_error) - 1);
    strncpy(status->target_version, s_ota.target_version, sizeof(status->target_version) - 1);
    
    const esp_app_desc_t *desc = esp_app_get_description();
    if (desc) {
        strncpy(status->current_version, desc->version, sizeof(status->current_version) - 1);
    }
    
    if (s_ota.mutex) {
        xSemaphoreGive(s_ota.mutex);
    }
    
    return ESP_OK;
}
esp_err_t ota_confirm_update(void)
{
    if (s_ota.confirm_evt_group == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xEventGroupSetBits(s_ota.confirm_evt_group, OTA_CONFIRM_OK_BIT);
    return ESP_OK;
}

esp_err_t ota_reject_update(void)
{
    if (s_ota.confirm_evt_group == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xEventGroupSetBits(s_ota.confirm_evt_group, OTA_CONFIRM_REJECT_BIT);
    return ESP_OK;
}

/* ==================== 验证与回滚 ==================== */

esp_err_t ota_mark_app_valid(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state;
    
    esp_err_t ret = esp_ota_get_state_partition(running, &ota_state);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "获取分区状态失败: %s", esp_err_to_name(ret));
        return ret;
    }
    
    if (ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
        ret = esp_ota_mark_app_valid_cancel_rollback();
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "新固件已标记为有效");
            ota_notify_event(OTA_EVENT_COMPLETED, 100, "Firmware verified and valid");
        } else {
            ESP_LOGE(TAG, "标记固件有效失败: %s", esp_err_to_name(ret));
        }
        return ret;
    }
    
    ESP_LOGI(TAG, "无需验证");
    return ESP_OK;
}

esp_err_t ota_rollback_and_reboot(void)
{
    ESP_LOGW(TAG, "执行回滚...");
    
    esp_err_t ret = esp_ota_mark_app_invalid_rollback_and_reboot();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "回滚失败: %s", esp_err_to_name(ret));
    }
    return ret;
}

bool ota_is_pending_verify(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state;
    
    if (esp_ota_get_state_partition(running, &ota_state) != ESP_OK) {
        return false;
    }
    
    bool pending = (ota_state == ESP_OTA_IMG_PENDING_VERIFY);
    if (pending) {
        ota_set_state(OTA_STATE_PENDING_VERIFY);
    }
    return pending;
}

bool ota_can_rollback(void)
{
    return esp_ota_check_rollback_is_possible();
}

/* ==================== 版本信息 ==================== */

esp_err_t ota_get_running_version(char *version, size_t version_len)
{
    if (version == NULL || version_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    
    const esp_app_desc_t *desc = esp_app_get_description();
    if (desc == NULL) {
        return ESP_FAIL;
    }
    
    strncpy(version, desc->version, version_len - 1);
    version[version_len - 1] = '\0';
    return ESP_OK;
}

esp_err_t ota_get_running_app_desc(esp_app_desc_t *desc)
{
    if (desc == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    
    const esp_app_desc_t *running = esp_app_get_description();
    if (running == NULL) {
        return ESP_FAIL;
    }
    
    memcpy(desc, running, sizeof(esp_app_desc_t));
    return ESP_OK;
}

esp_err_t ota_get_next_partition_version(char *version, size_t version_len)
{
    if (version == NULL || version_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    if (next == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    
    esp_app_desc_t desc;
    esp_err_t ret = esp_ota_get_partition_description(next, &desc);
    if (ret != ESP_OK) {
        return ret;
    }
    
    strncpy(version, desc.version, version_len - 1);
    version[version_len - 1] = '\0';
    return ESP_OK;
}
