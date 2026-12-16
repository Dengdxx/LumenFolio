#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef int httpd_method_t;
#define HTTP_GET 0
#define HTTP_POST 1

typedef struct httpd_req {
    httpd_method_t method;
    size_t content_len;
    const char *host_body;
    size_t host_body_size;
    size_t host_body_offset;
    int host_trusted_ble;
    const char *host_query;
} httpd_req_t;

typedef esp_err_t (*httpd_uri_handler_t)(httpd_req_t *request);

typedef struct {
    const char *uri;
    httpd_method_t method;
    httpd_uri_handler_t handler;
    void *user_ctx;
} httpd_uri_t;

typedef enum {
    HTTPD_200_OK = 200,
    HTTPD_400_BAD_REQUEST = 400,
    HTTPD_404_NOT_FOUND = 404,
    HTTPD_500_INTERNAL_SERVER_ERROR = 500,
} httpd_err_code_t;

typedef enum {
    HTTPD_SOCK_ERR_FAIL = -1,
    HTTPD_SOCK_ERR_INVALID_ARG = -2,
    HTTPD_SOCK_ERR_TIMEOUT = -3,
} httpd_sock_err_t;

int httpd_req_get_hdr_value_len(httpd_req_t *request, const char *field);
int httpd_req_recv(httpd_req_t *request, char *buffer, size_t length);
esp_err_t httpd_req_get_url_query_str(httpd_req_t *request, char *buffer, size_t length);
esp_err_t httpd_query_key_value(const char *query, const char *key, char *value, size_t length);
esp_err_t httpd_resp_set_status(httpd_req_t *request, const char *status);
esp_err_t httpd_resp_set_type(httpd_req_t *request, const char *type);
esp_err_t httpd_resp_set_hdr(httpd_req_t *request, const char *field, const char *value);
esp_err_t httpd_resp_send(httpd_req_t *request, const char *buffer, int length);
esp_err_t httpd_resp_sendstr(httpd_req_t *request, const char *buffer);
esp_err_t httpd_resp_send_err(httpd_req_t *request, httpd_err_code_t error, const char *message);

#ifdef __cplusplus
}
#endif
