#pragma once
// Only what push_reply.cpp uses. The behaviour is in test_push_reply.cpp.
#include <sys/types.h>

#include "esp_err.h"

struct httpd_req_t;
enum httpd_err_code_t { HTTPD_403_FORBIDDEN };
#define HTTPD_TYPE_TEXT "text/plain"
#define HTTPD_RESP_USE_STRLEN -1

int httpd_send(httpd_req_t* req, const char* data, size_t length);
esp_err_t httpd_resp_set_status(httpd_req_t* req, const char* status);
esp_err_t httpd_resp_set_type(httpd_req_t* req, const char* type);
esp_err_t httpd_resp_send(httpd_req_t* req, const char* body, ssize_t length);
esp_err_t httpd_resp_send_err(httpd_req_t* req, httpd_err_code_t error,
                              const char* message);
