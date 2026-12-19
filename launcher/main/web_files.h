// TomatOS Wireless SD Card Server: Web File Manager + Online Editor + Full Read-Write WebDAV (RFC 4918)
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t web_files_start(void);
void      web_files_stop(void);
bool      web_files_is_running(void);
void      web_files_get_status(char *last_op, size_t len, uint32_t *req_count);
