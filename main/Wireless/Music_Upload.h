#pragma once

#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t music_upload_init_handler(httpd_req_t *req);
esp_err_t music_upload_chunk_handler(httpd_req_t *req);
esp_err_t music_upload_post_dispatch_handler(httpd_req_t *req);
esp_err_t music_upload_complete_handler(httpd_req_t *req);
esp_err_t music_upload_cancel_handler(httpd_req_t *req);
esp_err_t music_upload_status_handler(httpd_req_t *req);
esp_err_t music_tracks_handler(httpd_req_t *req);
esp_err_t music_track_delete_handler(httpd_req_t *req);

#ifdef __cplusplus
}
#endif
