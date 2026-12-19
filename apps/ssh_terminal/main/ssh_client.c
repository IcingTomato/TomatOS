// Interactive SSH-2 Client over libssh2 + mbedTLS (PSRAM-backed so Wi-Fi + BLE stay rock-solid)

#include "ssh_client.h"
#include <errno.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "libssh2.h"

static const char *TAG = "ssh_client";

struct ssh_conn {
    int sock;
    LIBSSH2_SESSION *session;
    LIBSSH2_CHANNEL *channel;
    bool eof;
};

static bool s_inited = false;
static const char *s_kbd_int_pass = NULL;

static void *ssh_malloc(size_t n, void **abstract) {
    (void)abstract;
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(n);
}

static void ssh_free(void *ptr, void **abstract) {
    (void)abstract;
    free(ptr);
}

static void *ssh_realloc(void *ptr, size_t n, void **abstract) {
    (void)abstract;
    void *p = heap_caps_realloc(ptr, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : realloc(ptr, n);
}

static void kbd_interactive_cb(const char *name, int name_len,
                               const char *instruction, int instruction_len,
                               int num_prompts,
                               const LIBSSH2_USERAUTH_KBDINT_PROMPT *prompts,
                               LIBSSH2_USERAUTH_KBDINT_RESPONSE *responses,
                               void **abstract) {
    (void)name; (void)name_len; (void)instruction; (void)instruction_len;
    (void)prompts; (void)abstract;
    if (num_prompts >= 1 && s_kbd_int_pass) {
        size_t len = strlen(s_kbd_int_pass);
        responses[0].text = ssh_malloc(len + 1, NULL);
        if (responses[0].text) {
            memcpy(responses[0].text, s_kbd_int_pass, len + 1);
            responses[0].length = (unsigned int)len;
        }
    }
}

void ssh_client_global_init(void) {
    if (s_inited) return;
    if (libssh2_init(0) == 0) {
        s_inited = true;
        ESP_LOGI(TAG, "libssh2 %s initialized", libssh2_version(0));
    }
}

static int tcp_connect_host(const char *host, int port, char *err_buf, size_t err_len) {
    char pstr[16];
    snprintf(pstr, sizeof(pstr), "%d", port > 0 ? port : 22);

    struct addrinfo hints = {0};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host, pstr, &hints, &res);
    if (gai != 0 || !res) {
        if (err_buf) snprintf(err_buf, err_len, "DNS lookup failed: %s", host);
        return -1;
    }

    int sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (sock < 0) {
        freeaddrinfo(res);
        if (err_buf) snprintf(err_buf, err_len, "socket() failed");
        return -1;
    }

    struct timeval tv = {.tv_sec = 12, .tv_usec = 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    int nodelay = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    if (connect(sock, res->ai_addr, res->ai_addrlen) != 0) {
        int e = errno;
        close(sock);
        freeaddrinfo(res);
        if (err_buf) snprintf(err_buf, err_len, "TCP connect failed (err %d)", e);
        return -1;
    }
    freeaddrinfo(res);
    return sock;
}

static bool file_exists(const char *path) {
    if (!path || !path[0]) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

ssh_conn_t *ssh_client_connect(const ssh_profile_t *prof, int cols, int rows,
                               char *err_buf, size_t err_len,
                               void (*status_cb)(const char *msg)) {
    if (err_buf && err_len) err_buf[0] = 0;
    ssh_client_global_init();

    if (status_cb) status_cb("Resolving & connecting TCP...");
    int sock = tcp_connect_host(prof->host, prof->port, err_buf, err_len);
    if (sock < 0) return NULL;

    LIBSSH2_SESSION *session = libssh2_session_init_ex(ssh_malloc, ssh_free, ssh_realloc, NULL);
    if (!session) {
        close(sock);
        if (err_buf) snprintf(err_buf, err_len, "libssh2 out of memory");
        return NULL;
    }
    libssh2_session_set_blocking(session, 1);

    if (status_cb) status_cb("SSH-2 handshake (crypto)...");
    int rc = libssh2_session_handshake(session, sock);
    if (rc != 0) {
        char *msg = NULL;
        libssh2_session_last_error(session, &msg, NULL, 0);
        if (err_buf) snprintf(err_buf, err_len, "Handshake: %.45s", msg ? msg : "failed");
        libssh2_session_free(session);
        close(sock);
        return NULL;
    }

    if (status_cb) status_cb("Authenticating...");
    bool authed = false;

    // 1. Try public key auth if key file exists on SD card (RSA / ECDSA)
    if (file_exists(prof->key_path)) {
        char pub_path[104];
        snprintf(pub_path, sizeof(pub_path), "%s.pub", prof->key_path);
        const char *pub = file_exists(pub_path) ? pub_path : NULL;
        const char *pass = prof->password[0] ? prof->password : NULL;
        if (libssh2_userauth_publickey_fromfile(session, prof->user, pub, prof->key_path, pass) == 0) {
            authed = true;
        }
    }

    // 2. Try password auth
    if (!authed && prof->password[0]) {
        if (libssh2_userauth_password(session, prof->user, prof->password) == 0) {
            authed = true;
        }
    }

    // 3. Fallback to keyboard-interactive (used by macOS & many Linux PAM configs!)
    if (!authed && prof->password[0]) {
        s_kbd_int_pass = prof->password;
        if (libssh2_userauth_keyboard_interactive(session, prof->user, kbd_interactive_cb) == 0) {
            authed = true;
        }
        s_kbd_int_pass = NULL;
    }

    // 4. Try empty password (some embedded/dev targets)
    if (!authed && !prof->password[0]) {
        if (libssh2_userauth_password(session, prof->user, "") == 0) {
            authed = true;
        }
    }

    if (!authed) {
        char *msg = NULL;
        libssh2_session_last_error(session, &msg, NULL, 0);
        if (err_buf) snprintf(err_buf, err_len, "Auth failed: %.42s", msg ? msg : "rejected");
        libssh2_session_disconnect(session, "auth failed");
        libssh2_session_free(session);
        close(sock);
        return NULL;
    }

    if (status_cb) status_cb("Opening PTY & shell...");
    LIBSSH2_CHANNEL *channel = libssh2_channel_open_session(session);
    if (!channel) {
        if (err_buf) snprintf(err_buf, err_len, "Cannot open SSH channel");
        libssh2_session_disconnect(session, "channel fail");
        libssh2_session_free(session);
        close(sock);
        return NULL;
    }

    rc = libssh2_channel_request_pty_ex(channel, "xterm", 5, NULL, 0, cols, rows, 0, 0);
    if (rc != 0) {
        if (err_buf) snprintf(err_buf, err_len, "PTY request failed (%d)", rc);
        libssh2_channel_free(channel);
        libssh2_session_disconnect(session, "pty fail");
        libssh2_session_free(session);
        close(sock);
        return NULL;
    }

    rc = libssh2_channel_shell(channel);
    if (rc != 0) {
        if (err_buf) snprintf(err_buf, err_len, "Shell request failed (%d)", rc);
        libssh2_channel_free(channel);
        libssh2_session_disconnect(session, "shell fail");
        libssh2_session_free(session);
        close(sock);
        return NULL;
    }

    // Switch session to non-blocking for responsive terminal I/O
    libssh2_keepalive_config(session, 1, 20);
    libssh2_session_set_blocking(session, 0);

    ssh_conn_t *c = calloc(1, sizeof(ssh_conn_t));
    if (!c) {
        libssh2_channel_free(channel);
        libssh2_session_disconnect(session, "oom");
        libssh2_session_free(session);
        close(sock);
        return NULL;
    }
    c->sock = sock;
    c->session = session;
    c->channel = channel;
    c->eof = false;
    return c;
}

int ssh_client_read(ssh_conn_t *c, uint8_t *buf, size_t max_len) {
    if (!c || !c->channel || c->eof) return 0;
    ssize_t n = libssh2_channel_read(c->channel, (char *)buf, max_len);
    if (n > 0) return (int)n;
    if (n == LIBSSH2_ERROR_EAGAIN) {
        // Also drain stderr so it appears on terminal
        ssize_t ne = libssh2_channel_read_stderr(c->channel, (char *)buf, max_len);
        if (ne > 0) return (int)ne;
        if (libssh2_channel_eof(c->channel)) c->eof = true;
        return 0;
    }
    if (n == 0 && libssh2_channel_eof(c->channel)) {
        c->eof = true;
        return 0;
    }
    if (n < 0) {
        c->eof = true;
        return -1;
    }
    return 0;
}

int ssh_client_write(ssh_conn_t *c, const void *buf, size_t len) {
    if (!c || !c->channel || c->eof || len == 0) return 0;
    const char *p = (const char *)buf;
    size_t sent = 0;
    int tries = 0;
    while (sent < len && tries < 40) {
        ssize_t n = libssh2_channel_write(c->channel, p + sent, len - sent);
        if (n > 0) {
            sent += (size_t)n;
        } else if (n == LIBSSH2_ERROR_EAGAIN) {
            tries++;
            vTaskDelay(pdMS_TO_TICKS(5));
        } else {
            c->eof = true;
            return -1;
        }
    }
    return (int)sent;
}

void ssh_client_resize(ssh_conn_t *c, int cols, int rows) {
    if (!c || !c->channel || c->eof) return;
    libssh2_channel_request_pty_size(c->channel, cols, rows);
}

bool ssh_client_is_eof(ssh_conn_t *c) {
    if (!c) return true;
    if (!c->eof && c->channel && libssh2_channel_eof(c->channel)) c->eof = true;
    return c->eof;
}

void ssh_client_keepalive(ssh_conn_t *c) {
    if (!c || !c->session || c->eof) return;
    int next = 0;
    libssh2_keepalive_send(c->session, &next);
}

void ssh_client_close(ssh_conn_t *c) {
    if (!c) return;
    if (c->session) libssh2_session_set_blocking(c->session, 1);
    if (c->channel) {
        libssh2_channel_send_eof(c->channel);
        libssh2_channel_close(c->channel);
        libssh2_channel_free(c->channel);
    }
    if (c->session) {
        libssh2_session_disconnect(c->session, "TomatOS disconnect");
        libssh2_session_free(c->session);
    }
    if (c->sock >= 0) close(c->sock);
    free(c);
}
