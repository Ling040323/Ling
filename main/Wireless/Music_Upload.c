#include "Music_Upload.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>

#include "esp_log.h"
#include "esp_system.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_http_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "cJSON.h"
#include "mbedtls/sha256.h"

#include "SD_MMC.h"
#include "Wireless.h"

#define TAG "MUSIC_UPLOAD"

// ---- 音乐存储根路径 ----
#define MUSIC_DIR           "/sdcard/music"
#define MUSIC_USER_DIR      "/sdcard/music/user"
#define MUSIC_UPLOAD_DIR    "/sdcard/music/.uploads"

// ---- 单次上传最大文件 32 MB ----
#define MAX_FILE_SIZE       (32 * 1024 * 1024)

// ---- 上传会话超时 (10 分钟) ----
#define UPLOAD_TIMEOUT_MS   (10 * 60 * 1000)

// ---- 上传状态结构 ----
typedef struct {
    char     upload_id[32];          // "up_xxxxxxxxxxxx"
    char     file_name[128];         // 原始文件名 (只取 basename)
    char     part_path[256];         // .part 文件的完整路径
    char     final_path[256];        // 最终文件路径
    uint32_t size;                   // 期望总大小
    uint32_t offset;                 // 已写入字节数
    int64_t  last_activity_us;       // 最后活动时间 (us, 来自 esp_timer_get_time)
    uint8_t  sha256_expected[32];    // 客户端提供的 SHA-256 (若有)
    bool     has_expected_sha;       // 是否提供了客户端 SHA-256
    bool     active;
} upload_ctx_t;

// ---- 全局上传状态 + 互斥锁 ----
static upload_ctx_t  s_upload = {0};
static SemaphoreHandle_t s_upload_mutex = NULL;
static bool s_upload_dir_ready = false;

// ==================== 内部辅助函数 ====================

// ---- 获取或创建互斥锁 ----
static SemaphoreHandle_t get_mutex(void)
{
    if (s_upload_mutex == NULL) {
        s_upload_mutex = xSemaphoreCreateMutex();
    }
    return s_upload_mutex;
}

// ---- 带超时获取锁 (最多等待 5 秒) ----
static bool lock_upload(uint32_t timeout_ms)
{
    SemaphoreHandle_t m = get_mutex();
    if (!m) return false;
    return (xSemaphoreTake(m, pdMS_TO_TICKS(timeout_ms)) == pdTRUE);
}

// ---- 释放锁 ----
static void unlock_upload(void)
{
    if (s_upload_mutex) {
        xSemaphoreGive(s_upload_mutex);
    }
}

// ---- 安全清理当前上传 (调用方必须已持有锁) ----
static void reset_upload_locked(void)
{
    if (s_upload.active && strlen(s_upload.part_path) > 0) {
        unlink(s_upload.part_path);
    }
    memset(&s_upload, 0, sizeof(s_upload));
    s_upload.active = false;
    wireless_busy_end("music_upload");
}

// ---- 检查上传会话是否超时 (调用方必须已持有锁) ----
static bool is_upload_expired_locked(void)
{
    if (!s_upload.active) return false;
    int64_t now = esp_timer_get_time();
    int64_t elapsed_ms = (now - s_upload.last_activity_us) / 1000;
    return (elapsed_ms > UPLOAD_TIMEOUT_MS);
}

// ---- 更新活动时间戳 (调用方必须已持有锁) ----
static void touch_upload_locked(void)
{
    s_upload.last_activity_us = esp_timer_get_time();
}

// ---- 简易随机 ID 生成 (up_XXXXXXXXXXXX) ----
static void gen_upload_id(char *buf, size_t len)
{
    uint32_t a = esp_random();
    uint32_t b = esp_random();
    snprintf(buf, len, "up_%08lX%08lX",
             (unsigned long)a, (unsigned long)b);
}

// ---- 确保上传目录存在 ----
static esp_err_t ensure_upload_dir(void)
{
    if (s_upload_dir_ready) return ESP_OK;

    struct stat st;
    if (stat(MUSIC_UPLOAD_DIR, &st) != 0) {
        // 递归创建上传目录
        mkdir(MUSIC_DIR, 0755);
        mkdir(MUSIC_USER_DIR, 0755);
        if (mkdir(MUSIC_UPLOAD_DIR, 0755) != 0 && errno != EEXIST) {
            ESP_LOGE(TAG, "Failed to create upload dir: %s", strerror(errno));
            return ESP_FAIL;
        }
    }
    s_upload_dir_ready = true;
    return ESP_OK;
}

// ---- 从路径提取安全文件名 ----
static bool safe_basename(const char *path, char *out, size_t out_size)
{
    if (!path || strlen(path) == 0) return false;

    // 找最后一个 '/'
    const char *base = strrchr(path, '/');
    if (base) base++; else base = path;

    // 拒绝 ".."、绝对路径
    if (strstr(base, "..") || base[0] == '/' || base[0] == '\\')
        return false;

    size_t len = strlen(base);
    if (len == 0 || len >= out_size) return false;

    strncpy(out, base, out_size - 1);
    out[out_size - 1] = '\0';
    return true;
}

// ---- 发送 JSON 错误响应 (非冲突型) ----
static esp_err_t send_json_error(httpd_req_t *req, int http_code,
                                  const char *error_code, const char *message,
                                  bool retryable, uint32_t current_offset)
{
    char buf[384];
    snprintf(buf, sizeof(buf),
             "{\"error\":\"%s\",\"message\":\"%s\",\"retryable\":%s,\"current_offset\":%lu}",
             error_code, message ? message : "",
             retryable ? "true" : "false",
             (unsigned long)current_offset);
    httpd_resp_set_type(req, "application/json");
    switch (http_code) {
        case 404: httpd_resp_set_status(req, "404 Not Found"); break;
        case 405: httpd_resp_set_status(req, "405 Method Not Allowed"); break;
        case 409: httpd_resp_set_status(req, "409 Conflict"); break;
        case 500: httpd_resp_set_status(req, "500 Internal Server Error"); break;
        case 413: httpd_resp_set_status(req, "413 Payload Too Large"); break;
        default:  httpd_resp_set_status(req, "400 Bad Request"); break;
    }
    httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

// ---- 循环接收 body (处理 httpd_req_recv 部分返回) ----
static int recv_all(httpd_req_t *req, char *buf, int total_len)
{
    int recv_total = 0;
    int64_t deadline = esp_timer_get_time() + 30 * 1000 * 1000;  // 30 秒超时

    while (recv_total < total_len) {
        int ret = httpd_req_recv(req, buf + recv_total, total_len - recv_total);
        if (ret <= 0) {
            // HTTPD_SOCK_ERR_TIMEOUT: 在 deadline 内继续重试
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
                if (esp_timer_get_time() < deadline) {
                    vTaskDelay(pdMS_TO_TICKS(50));
                    continue;
                }
            }
            // 其他错误或超时已到期: 连接关闭或错误
            return (recv_total > 0) ? recv_total : ret;
        }
        recv_total += ret;

        // 超时保护
        if (esp_timer_get_time() > deadline) {
            ESP_LOGW(TAG, "recv_all timed out after %d/%d bytes", recv_total, total_len);
            break;
        }
    }
    return recv_total;
}

// ---- 计算文件 SHA-256 ----
static esp_err_t file_sha256(const char *path, uint8_t hash_out[32])
{
    FILE *f = fopen(path, "rb");
    if (!f) return ESP_FAIL;

    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);  // 0 = SHA-256

    uint8_t buf[512];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        mbedtls_sha256_update(&ctx, buf, n);
    }
    fclose(f);
    mbedtls_sha256_finish(&ctx, hash_out);
    mbedtls_sha256_free(&ctx);
    return ESP_OK;
}

// ---- hex 编码 ----
static void hex_encode(const uint8_t *bin, size_t len, char *hex)
{
    for (size_t i = 0; i < len; i++)
        sprintf(hex + i * 2, "%02x", bin[i]);
}

// ---- 解析 hex 字符串到二进制  ----
static bool hex_decode(const char *hex, uint8_t *out, size_t out_len)
{
    if (!hex || strlen(hex) != out_len * 2) return false;
    for (size_t i = 0; i < out_len; i++) {
        unsigned int byte;
        if (sscanf(hex + i * 2, "%02x", &byte) != 1) return false;
        out[i] = (uint8_t)byte;
    }
    return true;
}

// ---- 从 URI 提取上传 ID (pattern: .../uploads/<id>[/complete]) ----
static bool extract_upload_id(const char *uri, char *out, size_t out_size)
{
    const char *prefix = "/api/v1/storage/uploads/";
    const char *id_start = strstr(uri, prefix);
    if (!id_start) return false;

    id_start += strlen(prefix);
    if (*id_start == '\0') return false;

    // 去掉尾部的 "/complete" 后缀
    const char *id_end = strstr(id_start, "/");
    size_t id_len = id_end ? (size_t)(id_end - id_start) : strlen(id_start);

    if (id_len == 0 || id_len >= out_size) return false;
    strncpy(out, id_start, id_len);
    out[id_len] = '\0';
    return true;
}

// ---- 校验文件扩展名是否在白名单内 ----
static bool is_audio_extension(const char *filename)
{
    const char *valid_exts[] = {
        ".mp3", ".wav", ".flac", ".aac", ".ogg",
        ".wma", ".m4a", ".aiff", ".opus", NULL
    };
    const char *ext = strrchr(filename, '.');
    if (!ext) return false;

    for (int i = 0; valid_exts[i] != NULL; i++) {
        if (strcasecmp(ext, valid_exts[i]) == 0) return true;
    }
    return false;
}


// ==================== POST /api/v1/storage/uploads ====================
esp_err_t music_upload_init_handler(httpd_req_t *req)
{
    ESP_LOGI(TAG, ">>> upload_init");

    // 确保 SD 卡和目录就绪
    if (ensure_upload_dir() != ESP_OK) {
        return send_json_error(req, 500, "storage_unavailable",
                               "SD card not ready", false, 0);
    }

    // 读 body (限制 2048 字节)
    int total_len = req->content_len;
    if (total_len <= 0 || total_len > 2048) {
        return send_json_error(req, 400, "invalid_request",
                               "Invalid or too large body", false, 0);
    }

    char *body = calloc(1, total_len + 1);
    if (!body) {
        return send_json_error(req, 500, "storage_unavailable",
                               "Memory error", false, 0);
    }

    int recv = recv_all(req, body, total_len);
    if (recv <= 0) { free(body); return send_json_error(req, 400, "invalid_request", "Empty body", false, 0); }

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        return send_json_error(req, 400, "invalid_request", "Invalid JSON", false, 0);
    }

    // 解析字段
    cJSON *cat    = cJSON_GetObjectItem(root, "category");
    cJSON *fname  = cJSON_GetObjectItem(root, "file_name");
    cJSON *fsize  = cJSON_GetObjectItem(root, "size");
    cJSON *fsha   = cJSON_GetObjectItem(root, "sha256");
    (void)cJSON_GetObjectItem(root, "mime_type");  // 预留字段

    // 检查 category
    if (!cat || !cJSON_IsString(cat) ||
        (strcmp(cat->valuestring, "music") != 0 &&
         strcmp(cat->valuestring, "music_pack") != 0)) {
        cJSON_Delete(root);
        return send_json_error(req, 400, "unsupported_media",
                               "Only 'music' and 'music_pack' categories supported", false, 0);
    }

    // 检查 file_name
    if (!fname || !cJSON_IsString(fname) || strlen(fname->valuestring) == 0) {
        cJSON_Delete(root);
        return send_json_error(req, 400, "invalid_request",
                               "file_name required", false, 0);
    }

    char safe_name[128];
    if (!safe_basename(fname->valuestring, safe_name, sizeof(safe_name))) {
        cJSON_Delete(root);
        return send_json_error(req, 400, "invalid_request",
                               "Invalid file name (path traversal denied)", false, 0);
    }

    // 校验文件扩展名
    if (!is_audio_extension(safe_name)) {
        cJSON_Delete(root);
        return send_json_error(req, 400, "invalid_request",
                               "Unsupported audio format", false, 0);
    }

    // 检查 size
    uint32_t fsize_val = 0;
    if (fsize && cJSON_IsNumber(fsize)) {
        fsize_val = (uint32_t)fsize->valuedouble;
    }
    if (fsize_val == 0 || fsize_val > MAX_FILE_SIZE) {
        cJSON_Delete(root);
        return send_json_error(req, 400, "invalid_request",
                               "Invalid or too large file size", false, 0);
    }

    // 检查 sha256 
    const char *client_sha = NULL;
    if (fsha && cJSON_IsString(fsha) && strlen(fsha->valuestring) == 64) {
        client_sha = fsha->valuestring;
    }

    // ---- 获取上传锁 ----
    if (!lock_upload(5000)) {
        cJSON_Delete(root);
        return send_json_error(req, 503, "storage_unavailable",
                               "Server busy, try again later", true, 0);
    }

    // ---- 如果当前有活跃上传，检查是否过期 ----
    if (s_upload.active && is_upload_expired_locked()) {
        ESP_LOGW(TAG, "Previous upload %s expired, cleaning up", s_upload.upload_id);
        reset_upload_locked();
    }

    // ---- 如果有活跃上传且未过期，拒绝新上传 ----
    if (s_upload.active) {
        char resp[320];
        snprintf(resp, sizeof(resp),
                 "{\"error\":\"upload_in_progress\",\"message\":\"Another upload is active\","
                 "\"existing_upload_id\":\"%s\",\"retryable\":true,\"current_offset\":0}",
                 s_upload.upload_id);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
        unlock_upload();
        cJSON_Delete(root);
        return ESP_OK;
    }

    // ---- 检查 SD 卡剩余空间 ----
    FATFS *fs = NULL;
    DWORD free_clusters = 0;
    if (f_getfree("0:", &free_clusters, &fs) == FR_OK && fs) {
        uint64_t free_kb = ((uint64_t)free_clusters * fs->csize * 512) / 1024;
        if (fsize_val / 1024 > free_kb) {
            cJSON_Delete(root);
            unlock_upload();
            return send_json_error(req, 400, "storage_full",
                                   "Not enough SD card space", false, 0);
        }
    }

    // ---- 检查同文件名的 .part 或最终文件是否已存在 ----
    char part_path[256];
    snprintf(part_path, sizeof(part_path), MUSIC_UPLOAD_DIR "/%s.part", safe_name);

    char final_path_check[256];
    snprintf(final_path_check, sizeof(final_path_check), MUSIC_USER_DIR "/%s", safe_name);

    struct stat final_st;
    if (stat(final_path_check, &final_st) == 0) {
        cJSON_Delete(root);
        unlock_upload();
        return send_json_error(req, 409, "file_exists",
                               "File already exists in music library", false, 0);
    }

    if (!wireless_busy_try_begin("music_upload", UPLOAD_TIMEOUT_MS + 60000)) {
        cJSON_Delete(root);
        unlock_upload();
        return wireless_busy_send_conflict(req, "music_upload");
    }

    // 检查断点续传的 .part 文件
    uint32_t resume_offset = 0;
    struct stat part_st;
    if (stat(part_path, &part_st) == 0) {
        // 有之前的 .part 文件 — 只有客户端提供 SHA-256 且部分大小小于总大小时才续传
        if (client_sha && (uint32_t)part_st.st_size < fsize_val) {
            resume_offset = (uint32_t)part_st.st_size;
            ESP_LOGI(TAG, "Resume upload from offset %lu", (unsigned long)resume_offset);
        } else {
            // 否则删除旧 .part，重新开始
            unlink(part_path);
            ESP_LOGI(TAG, "Removed stale .part file, starting fresh");
        }
    }

    // ---- 创建上传上下文 ----
    // 清理旧状态
    memset(&s_upload, 0, sizeof(s_upload));
    strncpy(s_upload.file_name, safe_name, sizeof(s_upload.file_name) - 1);
    snprintf(s_upload.part_path, sizeof(s_upload.part_path), "%s", part_path);
    snprintf(s_upload.final_path, sizeof(s_upload.final_path),
             MUSIC_USER_DIR "/%s", safe_name);
    s_upload.size   = fsize_val;
    s_upload.offset = resume_offset;
    s_upload.active = true;
    s_upload.last_activity_us = esp_timer_get_time();
    gen_upload_id(s_upload.upload_id, sizeof(s_upload.upload_id));

    // 存储客户端 SHA-256 (用于最终校验)
    if (client_sha) {
        s_upload.has_expected_sha = hex_decode(client_sha, s_upload.sha256_expected, 32);
    } else {
        s_upload.has_expected_sha = false;
    }

    cJSON_Delete(root);

    // 成功响应
    char resp[256];
    snprintf(resp, sizeof(resp),
             "{\"upload_id\":\"%s\",\"offset\":%lu,\"chunk_size\":32768}",
             s_upload.upload_id, (unsigned long)s_upload.offset);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    ESP_LOGI(TAG, "upload_init: id=%s offset=%lu size=%lu",
             s_upload.upload_id, (unsigned long)s_upload.offset, (unsigned long)s_upload.size);

    unlock_upload();
    return ESP_OK;
}

// ==================== PUT /api/v1/storage/uploads/{id} ====================
esp_err_t music_upload_chunk_handler(httpd_req_t *req)
{
    ESP_LOGD(TAG, ">>> upload_chunk");

    // 提取 upload_id
    char upload_id[32] = {0};
    if (!extract_upload_id(req->uri, upload_id, sizeof(upload_id))) {
        return send_json_error(req, 400, "invalid_request",
                               "Missing upload ID in URL", false, 0);
    }

    // ---- 获取锁 ----
    if (!lock_upload(5000)) {
        return send_json_error(req, 503, "storage_unavailable",
                               "Server busy", true, 0);
    }

    // 验证上传状态
    if (!s_upload.active) {
        unlock_upload();
        return send_json_error(req, 404, "upload_not_found",
                               "No active upload session", false, 0);
    }

    // 检查过期
    if (is_upload_expired_locked()) {
        ESP_LOGW(TAG, "Upload %s expired during chunk upload", s_upload.upload_id);
        reset_upload_locked();
        unlock_upload();
        return send_json_error(req, 410, "upload_expired",
                               "Upload session expired", false, 0);
    }

    if (strcmp(upload_id, s_upload.upload_id) != 0) {
        unlock_upload();
        return send_json_error(req, 404, "upload_not_found",
                               "Upload ID not found", false, 0);
    }

    // 解析 Content-Range: bytes START-END/TOTAL 
    uint32_t range_start = 0, range_end = 0, range_total = 0;
    bool has_range = false;
    char range_hdr[128] = {0};
    if (httpd_req_get_hdr_value_str(req, "Content-Range", range_hdr, sizeof(range_hdr)) == ESP_OK) {
        if (sscanf(range_hdr, "bytes %lu-%lu/%lu",
                   (unsigned long *)&range_start,
                   (unsigned long *)&range_end,
                   (unsigned long *)&range_total) == 3) {
            has_range = true;
        }
    }

    // 校验偏移一致性 
    if (has_range && range_start != s_upload.offset) {
        char resp[128];
        snprintf(resp, sizeof(resp),
                 "{\"error\":\"offset_mismatch\",\"message\":\"Expected offset %lu\","
                 "\"retryable\":true,\"current_offset\":%lu}",
                 (unsigned long)s_upload.offset, (unsigned long)s_upload.offset);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
        unlock_upload();
        return ESP_OK;
    }

    // 接收二进制数据 
    int data_len = req->content_len;
    if (data_len <= 0) {
        unlock_upload();
        return send_json_error(req, 400, "invalid_request",
                               "Empty chunk", true, s_upload.offset);
    }

    // 校验该 chunk 不会超出总大小
    if (s_upload.offset + (uint32_t)data_len > s_upload.size) {
        ESP_LOGW(TAG, "Chunk would exceed total size: offset=%lu + chunk=%d > size=%lu",
                 (unsigned long)s_upload.offset, data_len, (unsigned long)s_upload.size);
        unlock_upload();
        return send_json_error(req, 400, "invalid_request",
                               "Chunk exceeds declared file size", true, s_upload.offset);
    }

    char *data = malloc(data_len);
    if (!data) {
        unlock_upload();
        return send_json_error(req, 500, "write_failed",
                               "Memory error", true, s_upload.offset);
    }

    int recv = recv_all(req, data, data_len);
    if (recv != data_len) {
        ESP_LOGE(TAG, "Incomplete chunk: expected %d, got %d", data_len, recv);
        free(data);
        unlock_upload();
        return send_json_error(req, 400, "invalid_request",
                               "Incomplete chunk data", true, s_upload.offset);
    }

    // 写入 .part 文件 
    const char *mode = (s_upload.offset == 0) ? "wb" : "ab";
    FILE *f = fopen(s_upload.part_path, mode);
    if (!f) {
        ESP_LOGE(TAG, "Cannot open part file: %s (errno=%d)", s_upload.part_path, errno);
        free(data);
        unlock_upload();
        return send_json_error(req, 500, "write_failed",
                               "Cannot open part file for writing", true, s_upload.offset);
    }

    size_t written = fwrite(data, 1, recv, f);
    int flush_ret = fflush(f);
    int close_ret = fclose(f);
    free(data);

    // 检查写入完整性
    if (written != (size_t)recv) {
        ESP_LOGE(TAG, "SD write incomplete: wrote %u/%u bytes", (unsigned)written, recv);
        unlock_upload();
        return send_json_error(req, 500, "write_failed",
                               "SD card write incomplete", true, s_upload.offset);
    }

    if (flush_ret != 0 || close_ret != 0) {
        ESP_LOGE(TAG, "SD flush/close failed: flush=%d close=%d", flush_ret, close_ret);
        unlock_upload();
        return send_json_error(req, 500, "write_failed",
                               "SD card sync failed", true, s_upload.offset);
    }

    // 更新偏移和时间戳
    s_upload.offset += written;
    touch_upload_locked();

    // 幂等返回 —— 告诉客户端下一个期望的偏移
    char resp[96];
    snprintf(resp, sizeof(resp),
             "{\"next_offset\":%lu,\"received\":%u}",
             (unsigned long)s_upload.offset, (unsigned)recv);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    ESP_LOGD(TAG, "upload_chunk: offset %lu/%lu",
             (unsigned long)s_upload.offset, (unsigned long)s_upload.size);

    unlock_upload();
    return ESP_OK;
}

// ==================== POST /api/v1/storage/uploads/* 分发 ====================
// 说明：
// ESP-IDF 的 wildcard 路由对 "/uploads/*/complete" 这类中间星号匹配不够稳。
// 因此 POST 子路径统一注册为 "/api/v1/storage/uploads/*"，再在这里按后缀分发。
esp_err_t music_upload_post_dispatch_handler(httpd_req_t *req)
{
    const char *suffix = "/complete";
    size_t uri_len = strlen(req->uri);
    size_t suffix_len = strlen(suffix);

    if (uri_len > suffix_len &&
        strcmp(req->uri + uri_len - suffix_len, suffix) == 0) {
        return music_upload_complete_handler(req);
    }

    return send_json_error(req, 405, "method_not_allowed",
                           "Unsupported upload POST resource", false, 0);
}

// ==================== POST /api/v1/storage/uploads/{id}/complete ====================
esp_err_t music_upload_complete_handler(httpd_req_t *req)
{
    ESP_LOGI(TAG, ">>> upload_complete");

    // 提取 upload_id
    char upload_id[32] = {0};
    if (!extract_upload_id(req->uri, upload_id, sizeof(upload_id))) {
        return send_json_error(req, 400, "invalid_request",
                               "Missing upload ID in URL", false, 0);
    }

    // ---- 获取锁 ----
    if (!lock_upload(10000)) {
        return send_json_error(req, 503, "storage_unavailable",
                               "Server busy", true, 0);
    }

    if (!s_upload.active) {
        unlock_upload();
        return send_json_error(req, 404, "upload_not_found",
                               "No active upload session", false, 0);
    }

    if (strcmp(upload_id, s_upload.upload_id) != 0) {
        unlock_upload();
        return send_json_error(req, 404, "upload_not_found",
                               "Upload ID not found or already completed", false, 0);
    }

    // 读 body 
    int total_len = req->content_len;
    char *body = NULL;
    cJSON *root = NULL;

    if (total_len > 0 && total_len <= 1024) {
        body = calloc(1, total_len + 1);
        if (body) {
            recv_all(req, body, total_len);
            root = cJSON_Parse(body);
            free(body);
        }
    }

    cJSON *fsha = root ? cJSON_GetObjectItem(root, "sha256") : NULL;

    // 1. 检查文件大小
    struct stat st;
    if (stat(s_upload.part_path, &st) != 0) {
        if (root) cJSON_Delete(root);
        reset_upload_locked();
        unlock_upload();
        return send_json_error(req, 500, "write_failed",
                               "Part file missing", false, 0);
    }

    if ((uint32_t)st.st_size != s_upload.size) {
        if (root) cJSON_Delete(root);
        uint32_t actual = (uint32_t)st.st_size;
        unlock_upload();
        return send_json_error(req, 400, "invalid_request",
                               "File size mismatch", false, actual);
    }

    // 2. 计算最终 SHA-256
    uint8_t file_hash[32];
    if (file_sha256(s_upload.part_path, file_hash) != ESP_OK) {
        if (root) cJSON_Delete(root);
        unlock_upload();
        return send_json_error(req, 500, "write_failed",
                               "Hash computation failed", true, s_upload.offset);
    }

    char hex_hash[65];
    hex_encode(file_hash, 32, hex_hash);

    // 3. 校验 SHA-256
    //    优先级: 请求 body 中的 > init 时提供的
    if (fsha && cJSON_IsString(fsha) && strlen(fsha->valuestring) == 64) {
        if (strcasecmp(hex_hash, fsha->valuestring) != 0) {
            ESP_LOGE(TAG, "SHA-256 mismatch (from complete): expected=%s got=%s",
                     fsha->valuestring, hex_hash);
            if (root) cJSON_Delete(root);
            reset_upload_locked();
            unlock_upload();
            return send_json_error(req, 400, "hash_mismatch",
                                   "SHA-256 verification failed", true, 0);
        }
    } else if (s_upload.has_expected_sha) {
        // 使用 init 时提供的 SHA-256
        char expected_hex[65];
        hex_encode(s_upload.sha256_expected, 32, expected_hex);
        if (strcasecmp(hex_hash, expected_hex) != 0) {
            ESP_LOGE(TAG, "SHA-256 mismatch (from init): expected=%s got=%s",
                     expected_hex, hex_hash);
            if (root) cJSON_Delete(root);
            reset_upload_locked();
            unlock_upload();
            return send_json_error(req, 400, "hash_mismatch",
                                   "SHA-256 verification failed", true, 0);
        }
    }

    // 4. 确保目标目录存在
    struct stat dir_st;
    if (stat(MUSIC_USER_DIR, &dir_st) != 0) {
        mkdir(MUSIC_USER_DIR, 0755);
    }

    // 5. 处理可能已存在的同名文件 (重命名为 .bak)
    if (stat(s_upload.final_path, &st) == 0) {
        char bak_path[280];
        snprintf(bak_path, sizeof(bak_path), "%s.%lu.bak",
                 s_upload.final_path, (unsigned long)esp_timer_get_time() / 1000000);
        ESP_LOGW(TAG, "Target file exists, renaming to %s", bak_path);
        rename(s_upload.final_path, bak_path);
    }

    // 6. 原子重命名 .part → 最终文件
    if (rename(s_upload.part_path, s_upload.final_path) != 0) {
        ESP_LOGE(TAG, "Failed to rename %s -> %s (errno=%d)",
                 s_upload.part_path, s_upload.final_path, errno);
        if (root) cJSON_Delete(root);
        unlock_upload();
        return send_json_error(req, 500, "write_failed",
                               "Failed to finalize upload", true, s_upload.offset);
    }

    if (root) cJSON_Delete(root);

    // 成功响应
    char final_rel_path[256];
    snprintf(final_rel_path, sizeof(final_rel_path), "music/user/%s", s_upload.file_name);

    char resp[384];
    snprintf(resp, sizeof(resp),
             "{\"success\":true,\"file\":\"%s\",\"size\":%lu,\"sha256\":\"%s\"}",
             final_rel_path, (unsigned long)s_upload.size, hex_hash);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);

    ESP_LOGI(TAG, "Upload completed: %s (%lu bytes, sha256=%s)",
             final_rel_path, (unsigned long)s_upload.size, hex_hash);

    // 清理会话
    s_upload.active = false;
    memset(s_upload.upload_id, 0, sizeof(s_upload.upload_id));
    wireless_busy_end("music_upload");
    unlock_upload();
    return ESP_OK;
}

// ==================== DELETE /api/v1/storage/uploads/{id} ====================
esp_err_t music_upload_cancel_handler(httpd_req_t *req)
{
    ESP_LOGI(TAG, ">>> upload_cancel");

    char upload_id[32] = {0};
    if (!extract_upload_id(req->uri, upload_id, sizeof(upload_id))) {
        return send_json_error(req, 400, "invalid_request",
                               "Missing upload ID in URL", false, 0);
    }

    if (!lock_upload(5000)) {
        return send_json_error(req, 503, "storage_unavailable",
                               "Server busy", true, 0);
    }

    if (!s_upload.active || strcmp(upload_id, s_upload.upload_id) != 0) {
        unlock_upload();
        return send_json_error(req, 404, "upload_not_found",
                               "Upload ID not found", false, 0);
    }

    // 删除 .part 文件，释放状态
    ESP_LOGI(TAG, "Cancelling upload %s, removing %s", upload_id, s_upload.part_path);
    unlink(s_upload.part_path);
    memset(&s_upload, 0, sizeof(s_upload));
    s_upload.active = false;
    wireless_busy_end("music_upload");

    const char *resp = "{\"cancelled\":true}";
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);

    unlock_upload();
    return ESP_OK;
}

// ==================== GET /api/v1/storage/uploads/status ====================
esp_err_t music_upload_status_handler(httpd_req_t *req)
{
    char resp[320];

    if (!lock_upload(5000)) {
        return send_json_error(req, 503, "storage_unavailable",
                               "Server busy", true, 0);
    }

    if (!s_upload.active || is_upload_expired_locked()) {
        if (s_upload.active) {
            reset_upload_locked();
        }
        unlock_upload();
        snprintf(resp, sizeof(resp),
                 "{\"active\":false,\"message\":\"No active upload\"}");
    } else {
        snprintf(resp, sizeof(resp),
                 "{\"active\":true,\"upload_id\":\"%s\",\"file_name\":\"%s\","
                 "\"size\":%lu,\"offset\":%lu,\"chunk_size\":32768}",
                 s_upload.upload_id, s_upload.file_name,
                 (unsigned long)s_upload.size, (unsigned long)s_upload.offset);
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    unlock_upload();
    return ESP_OK;
}


// ==================== GET /api/v1/music/tracks ====================
esp_err_t music_tracks_handler(httpd_req_t *req)
{
    ESP_LOGI(TAG, ">>> music_tracks");

    // 使用动态分配替代栈上的 5KB 数组
    #define MAX_TRACKS 50
    #define TRACK_NAME_LEN 100

    char (*file_list)[TRACK_NAME_LEN] = calloc(MAX_TRACKS, TRACK_NAME_LEN);
    char (*user_list)[TRACK_NAME_LEN] = calloc(MAX_TRACKS, TRACK_NAME_LEN);
    if (!file_list || !user_list) {
        free(file_list);
        free(user_list);
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_send(req, "{}", HTTPD_RESP_USE_STRLEN);
        return ESP_FAIL;
    }

    uint16_t count = Folder_retrieval(MUSIC_DIR, ".mp3", file_list, MAX_TRACKS);
    uint16_t user_count = Folder_retrieval(MUSIC_USER_DIR, ".mp3", user_list, MAX_TRACKS);

    cJSON *root = cJSON_CreateObject();
    cJSON *tracks = cJSON_CreateArray();
    cJSON_AddItemToObject(root, "tracks", tracks);

    // 添加根目录下的文件
    for (int i = 0; i < count && i < MAX_TRACKS; i++) {
        cJSON *track = cJSON_CreateObject();
        char path[256], name_only[TRACK_NAME_LEN];
        snprintf(path, sizeof(path), "music/%s", file_list[i]);
        strncpy(name_only, file_list[i], sizeof(name_only) - 1);
        char *dot = strrchr(name_only, '.');
        if (dot) *dot = '\0';

        cJSON_AddStringToObject(track, "file", path);
        cJSON_AddStringToObject(track, "name", name_only);
        cJSON_AddNumberToObject(track, "size", 0);
        cJSON_AddStringToObject(track, "mime_type", "audio/mpeg");
        cJSON_AddItemToArray(tracks, track);
    }

    // 添加 user 子目录下的文件
    for (int i = 0; i < user_count && i < MAX_TRACKS; i++) {
        cJSON *track = cJSON_CreateObject();
        char path[256], name_only[TRACK_NAME_LEN];
        snprintf(path, sizeof(path), "music/user/%s", user_list[i]);
        strncpy(name_only, user_list[i], sizeof(name_only) - 1);
        char *dot = strrchr(name_only, '.');
        if (dot) *dot = '\0';

        cJSON_AddStringToObject(track, "file", path);
        cJSON_AddStringToObject(track, "name", name_only);
        cJSON_AddNumberToObject(track, "size", 0);
        cJSON_AddStringToObject(track, "mime_type", "audio/mpeg");
        cJSON_AddItemToArray(tracks, track);
    }

    char *resp_str = cJSON_Print(root);
    cJSON_Delete(root);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp_str, HTTPD_RESP_USE_STRLEN);
    free(resp_str);
    free(file_list);
    free(user_list);
    return ESP_OK;
}

// ==================== DELETE /api/v1/music/tracks?file=... ====================
#include <ctype.h>

// ---- 简易 URL decode ----
static void url_decode(const char *src, char *dst, size_t dst_size)
{
    if (!src || !dst || dst_size == 0) return;
    char *out = dst;
    const char *in = src;
    while (*in && (size_t)(out - dst) < dst_size - 1) {
        if (*in == '%' && isxdigit((unsigned char)in[1]) && isxdigit((unsigned char)in[2])) {
            unsigned int val;
            sscanf(in + 1, "%02x", &val);
            *out++ = (char)val;
            in += 3;
        } else if (*in == '+') {
            *out++ = ' ';
            in++;
        } else {
            *out++ = *in++;
        }
    }
    *out = '\0';
}

// ---- 路径安全检查: 只允许 music/user/ 下的文件 ----
static bool is_safe_user_track_path(const char *decoded_file, char *full_path, size_t full_size)
{
    if (!decoded_file || strlen(decoded_file) == 0) return false;
    if (decoded_file[0] == '/' || decoded_file[0] == '\\') return false;
    if (strstr(decoded_file, "..")) return false;

    // 必须匹配 music/user/xxxxxxxx 格式
    const char *prefix = "music/user/";
    size_t prefix_len = strlen(prefix);
    if (strncmp(decoded_file, prefix, prefix_len) != 0) return false;
    if (strlen(decoded_file) <= prefix_len) return false;   // 只有目录名没有文件名

    snprintf(full_path, full_size, "/sdcard/%s", decoded_file);
    return true;
}

esp_err_t music_track_delete_handler(httpd_req_t *req)
{
    ESP_LOGI(TAG, ">>> music_track_delete");

    // ---- 1. 读取 query string ----
    char query[256] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return send_json_error(req, 400, "invalid_request",
                               "Missing query parameter", false, 0);
    }

    // ---- 2. 提取 file 参数 ----
    char file_encoded[256] = {0};
    if (httpd_query_key_value(query, "file", file_encoded, sizeof(file_encoded)) != ESP_OK) {
        return send_json_error(req, 400, "invalid_request",
                               "Missing 'file' query parameter", false, 0);
    }

    // ---- 3. URL decode ----
    char file_decoded[256] = {0};
    url_decode(file_encoded, file_decoded, sizeof(file_decoded));

    // ---- 4. 路径安全检查 ----
    char full_path[288] = {0};
    if (!is_safe_user_track_path(file_decoded, full_path, sizeof(full_path))) {
        char resp[128];
        snprintf(resp, sizeof(resp),
                 "{\"error\":\"invalid_path\",\"message\":\"Only music/user files can be deleted\",\"retryable\":false}");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    // ---- 5. 检查文件是否存在 ----
    struct stat st;
    if (stat(full_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        char resp[192];
        snprintf(resp, sizeof(resp),
                 "{\"error\":\"file_not_found\",\"message\":\"Track not found\",\"retryable\":false}");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_status(req, "404 Not Found");
        httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    // ---- 6. 执行删除 ----
    ESP_LOGI(TAG, "Deleting track: %s", full_path);
    if (unlink(full_path) != 0) {
        ESP_LOGE(TAG, "Failed to unlink %s: %s", full_path, strerror(errno));
        return send_json_error(req, 500, "delete_failed",
                               "Failed to delete file", false, 0);
    }

    // ---- 7. 成功响应 ----
    char resp[384];
    snprintf(resp, sizeof(resp),
             "{\"success\":true,\"file\":\"%s\"}",
             file_decoded);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);

    ESP_LOGI(TAG, "Track deleted: %s", file_decoded);
    return ESP_OK;
}
