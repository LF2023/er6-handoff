#ifndef ER6_TEST_ESP_HTTP_SERVER_H
#define ER6_TEST_ESP_HTTP_SERVER_H
#include <stddef.h>
#include "esp_err.h"
typedef void *httpd_handle_t;
typedef enum { HTTP_GET = 1, HTTP_POST = 2 } httpd_method_t;
struct httpd_req;
typedef esp_err_t (*httpd_uri_handler_t)(struct httpd_req *req);
#define ER6_TEST_RESP_CAP 32768
typedef struct httpd_req {
    const char *uri;
    size_t content_len;
    const char *test_body;
    size_t test_body_len;
    size_t test_body_pos;
    int test_has_auth;
    char test_req_type[128];
    char test_status[64];
    char test_resp[ER6_TEST_RESP_CAP];
    size_t test_resp_len;
    struct httpd_req *test_orig;
} httpd_req_t;
typedef struct { int stack_size; int max_uri_handlers; int lru_purge_enable; } httpd_config_t;
#define HTTPD_DEFAULT_CONFIG() {0}
typedef struct { const char *uri; httpd_method_t method; httpd_uri_handler_t handler; } httpd_uri_t;
#define HTTPD_SOCK_ERR_TIMEOUT (-1)
esp_err_t httpd_start(httpd_handle_t *srv, const httpd_config_t *cfg);
esp_err_t httpd_register_uri_handler(httpd_handle_t srv, const httpd_uri_t *uri);
esp_err_t httpd_resp_set_type(httpd_req_t *req, const char *type);
esp_err_t httpd_resp_set_status(httpd_req_t *req, const char *status);
esp_err_t httpd_resp_set_hdr(httpd_req_t *req, const char *field, const char *value);
esp_err_t httpd_resp_send(httpd_req_t *req, const char *buf, size_t buf_len);
esp_err_t httpd_resp_sendstr(httpd_req_t *req, const char *str);
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *req, const char *field, char *val, size_t val_size);
int httpd_req_recv(httpd_req_t *req, char *buf, size_t buf_len);
esp_err_t httpd_query_key_value(const char *qry, const char *key, char *val, size_t val_size);
esp_err_t httpd_req_async_handler_begin(httpd_req_t *r, httpd_req_t **out);
esp_err_t httpd_req_async_handler_complete(httpd_req_t *r);
#endif
