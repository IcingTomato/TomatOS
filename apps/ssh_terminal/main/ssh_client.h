#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char name[40];
    char host[64];
    int  port;
    char user[32];
    char password[64];
    char key_path[96]; // optional RSA/ECDSA private key on SD card (e.g. /sdcard/keys/id_rsa)
} ssh_profile_t;

typedef struct ssh_conn ssh_conn_t;

void        ssh_client_global_init(void);
ssh_conn_t *ssh_client_connect(const ssh_profile_t *prof, int cols, int rows,
                               char *err_buf, size_t err_len,
                               void (*status_cb)(const char *msg));
int         ssh_client_read(ssh_conn_t *c, uint8_t *buf, size_t max_len);
int         ssh_client_write(ssh_conn_t *c, const void *buf, size_t len);
void        ssh_client_resize(ssh_conn_t *c, int cols, int rows);
bool        ssh_client_is_eof(ssh_conn_t *c);
void        ssh_client_keepalive(ssh_conn_t *c);
void        ssh_client_close(ssh_conn_t *c);
