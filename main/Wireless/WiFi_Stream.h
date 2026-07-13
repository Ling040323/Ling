#pragma once
 
#include "esp_err.h"
#include "esp_http_server.h"
#include "esp_timer.h"

#ifdef __cplusplus
extern "C" {
#endif

void wifi_stream_init(void);
void wifi_stream_register_http_handlers(httpd_handle_t server);

esp_err_t wifi_stream_upload_handler(httpd_req_t *req);
esp_err_t wifi_stream_stop_handler(httpd_req_t *req);
esp_err_t wifi_stream_status_handler(httpd_req_t *req);

void wifi_stream_stop(void);
bool wifi_stream_is_playing(void);

#ifdef __cplusplus
}
#endif
