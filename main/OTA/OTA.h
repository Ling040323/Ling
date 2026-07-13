#ifndef _OTA_H_
#define _OTA_H_

#include "esp_err.h"
#include "esp_app_desc.h"
#include <stdbool.h>
#include <stddef.h>
   
#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    OTA_EVENT_STARTED,          // OTA 开始
    OTA_EVENT_CONNECTED,        // 连接成功
    OTA_EVENT_PROGRESS,         // 下载进度
    OTA_EVENT_WRITTEN,          // 数据写入完成
    OTA_EVENT_VERIFY_PENDING,   // 等待验证新固件
    OTA_EVENT_COMPLETED,        // OTA 全部完成（已验证）
    OTA_EVENT_FAILED,           // OTA 失败
    OTA_EVENT_ROLLBACK,         // 已回滚
    OTA_EVENT_WAITING_CONFIRM,   // +++ 固件写入完成，等待外部确认
    OTA_EVENT_CONFIRMED,         // +++ 已确认升级
    OTA_EVENT_REJECTED,          // +++ 已拒绝升级（超时或主动拒绝）
} ota_event_t;

typedef enum {
    OTA_STATE_IDLE,             // 空闲
    OTA_STATE_DOWNLOADING,      // 下载中
    OTA_STATE_WRITING,          // 写入中
    OTA_STATE_FINISHED,         // 写入完成，待重启
    OTA_STATE_PENDING_VERIFY,   // 重启后待验证
    OTA_STATE_VERIFIED,         // 已验证有效
    OTA_STATE_FAILED,           // 失败
    OTA_STATE_WAITING_CONFIRM,   // +++ 等待确认
    OTA_STATE_REJECTED,          // +++ 已拒绝
} ota_state_t;

typedef void (*ota_event_callback_t)(ota_event_t event, int progress_percent, const char *message);

typedef struct {
    const char *url;                    // 固件下载地址（必须为 HTTPS）
    const char *cert_pem;               // CA 证书（PEM 格式）
    int timeout_ms;                     // HTTP 超时（默认 60000ms）
    bool skip_cert_verify;              // 是否跳过证书验证（仅测试用！）
    ota_event_callback_t event_cb;      // 事件回调
    int task_priority;                  // OTA 任务优先级（默认 5）
    int task_stack_size;                // OTA 任务栈大小（默认 8192）
    bool auto_reboot;                   // 下载完成后自动重启（默认 true）
    int reboot_delay_ms;                // 自动重启延迟（默认 3000ms）
    bool force_update;                  // 强制更新：跳过项目名称/安全版本验证（仅紧急恢复用，默认 false）
    bool require_confirmation;       // +++ 是否需要外部确认（默认 false）
    int  confirm_timeout_ms;         // +++ 确认超时（ms），0 表示无限等待
} ota_config_t;

typedef struct {
    ota_state_t state;
    char current_version[32];
    char target_version[32];
    int progress_percent;
    char last_error[128];
} ota_status_t;

/* ==================== 核心 API ==================== */

esp_err_t ota_start(const ota_config_t *config);

esp_err_t ota_abort(void);

ota_state_t ota_get_state(void);

esp_err_t ota_get_status(ota_status_t *status);

/* ==================== 固件验证与回滚 ==================== */

esp_err_t ota_mark_app_valid(void);

esp_err_t ota_rollback_and_reboot(void);

bool ota_is_pending_verify(void);

bool ota_can_rollback(void);

/* ==================== 用户确认/拒绝 OTA ==================== */
esp_err_t ota_confirm_update(void);
esp_err_t ota_reject_update(void);

/* ==================== 版本信息 ==================== */

esp_err_t ota_get_running_version(char *version, size_t version_len);

esp_err_t ota_get_running_app_desc(esp_app_desc_t *desc);

esp_err_t ota_get_next_partition_version(char *version, size_t version_len);

#ifdef __cplusplus
}
#endif

#endif /* _OTA_H_ */
