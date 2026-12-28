// FTP server for the SD card; see ftp_server.h for the command set and the settings.
//
// Protocol: RFC 959 (base protocol), RFC 2389 (FEAT/OPTS), RFC 2428 (EPSV), RFC 3659 (SIZE,
// MDTM, REST STREAM, MLST/MLSD). Passive mode only; every transfer is binary stream mode.
//
// Tasks: a listener task ("ftp") accepts control connections on FTP_PORT and hands each one
// to a persistent per-slot session task ("ftp_s0", "ftp_s1", ...) through a 1-deep queue. A
// session task runs its whole control session, data transfers included, so a slow transfer
// only blocks its own session. All these task stacks are in PSRAM.
//
// Locking: s_mux is a spinlock (critical section), so only short copies are done inside it.
// It guards s_cfg, the slot table (s_sess, s_reserved), the per-slot transfer labels
// (s_xfer), the counters, s_running and s_next_port. A session_t is owned by its session
// task; other tasks only read its display fields through ftp_server_get_status().
// Disabling the server bumps s_generation; idle sessions notice within about 1 s (the control
// socket's receive timeout) and close with 421.
//
// Memory: session_t and listing buffers are in PSRAM; the transfer buffer comes from
// sd_buf_alloc() and only exists while a RETR/STOR/APPE runs.
#include "board.h"
#include "ftp_server.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "sd_service.h"
#include "wifi_manager.h"

static const char *TAG = "ftp";

#define LINE_MAX_LEN     1100      // a 255-character UTF-8 name can take 1020 bytes
#define XFER_BUF         (32 * 1024)   // PSRAM
#define DATA_ACCEPT_S    15        // start_data waits this long for the client to connect
#define DATA_TIMEOUT_S   30        // SO_RCVTIMEO of the data socket
#define SEND_SLICE_S     5         // SO_SNDTIMEO of the data and control sockets (send_all re-checks progress)
#ifndef FTP_STALL_WINDOW_S
#define FTP_STALL_WINDOW_S 30      // send_all gives up after this long with < FTP_STALL_MIN_BYTES sent
#endif
#ifndef FTP_STALL_MIN_BYTES
#define FTP_STALL_MIN_BYTES 4096
#endif
#define SESSION_STACK    6144      // per-session task stack (PSRAM)
#define LISTING_MAX      (2 * 1024 * 1024)   // in-memory listing cap; larger answers 451
#define NVS_NS           "ftp"

// One control session. Allocated (PSRAM) by accept_client on the listener task, then owned by
// its session task, which frees it when the session ends.
typedef struct {
    int slot;
    int ctrl;
    int pasv;                      // passive listener, -1 if none
    struct in_addr local_ip;       // address the client reached us on
    char peer[48];
    char user[33];
    bool logged_in;
    char cwd[SD_VPATH_MAX];
    char rnfr[SD_VPATH_MAX];       // RNFR source, valid while rnfr_set
    bool rnfr_set;                 // only for the command right after RNFR
    uint64_t rest;                 // REST offset for the next RETR/STOR, then cleared
    int64_t last_us;               // last command or end of transfer (idle timeout)
    char rbuf[LINE_MAX_LEN + 1];   // received bytes not yet split into lines
    size_t rlen;
    char line[LINE_MAX_LEN + 1];   // current command line, Telnet bytes and CR removed
    char *xbuf;                    // transfer buffer while a transfer runs (internal, DMA)
    size_t xcap;
} session_t;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static ftp_config_t s_cfg = { .enabled = true, .read_only = false, .pasv_min = 50000, .pasv_max = 50009,
                              .idle_timeout_s = 300 };
static session_t *s_sess[FTP_MAX_SESSIONS];       // guarded by s_mux; NULL until the session is ready
static bool s_reserved[FTP_MAX_SESSIONS];         // guarded by s_mux; slot taken by a connecting client
static char s_xfer[FTP_MAX_SESSIONS][80];         // guarded by s_mux
static uint64_t s_bytes_rx, s_bytes_tx;           // guarded by s_mux (also the counters below)
static uint32_t s_files_rx, s_files_tx, s_total, s_rejected;
static volatile uint32_t s_generation;            // bumped on disable: sessions of older generations quit
static bool s_running;                            // listener open; guarded by s_mux
static uint16_t s_next_port;                      // next passive port to try; guarded by s_mux
static TaskHandle_t s_listener;                   // notified when the settings change
static QueueHandle_t s_slot_q[FTP_MAX_SESSIONS];  // new sessions for each session task

// ---- settings ----

// Reads the settings from NVS; a missing key keeps the default in s_cfg. Called once by
// ftp_server_start() before any task exists.
static void load_config(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t u8;
    uint16_t u16;
    if (nvs_get_u8(h, "enabled", &u8) == ESP_OK) {
        s_cfg.enabled = u8;
    }
    if (nvs_get_u8(h, "ro", &u8) == ESP_OK) {
        s_cfg.read_only = u8;
    }
    if (nvs_get_u16(h, "pasv_min", &u16) == ESP_OK) {
        s_cfg.pasv_min = u16;
    }
    if (nvs_get_u16(h, "pasv_max", &u16) == ESP_OK) {
        s_cfg.pasv_max = u16;
    }
    if (nvs_get_u16(h, "idle", &u16) == ESP_OK) {
        s_cfg.idle_timeout_s = u16;
    }
    nvs_close(h);
}

// Writes all settings to the NVS namespace. Returns the nvs_open or nvs_commit error.
static esp_err_t save_config(const ftp_config_t *c)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    nvs_set_u8(h, "enabled", c->enabled);
    nvs_set_u8(h, "ro", c->read_only);
    nvs_set_u16(h, "pasv_min", c->pasv_min);
    nvs_set_u16(h, "pasv_max", c->pasv_max);
    nvs_set_u16(h, "idle", c->idle_timeout_s);
    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

void ftp_server_get_config(ftp_config_t *out)
{
    portENTER_CRITICAL(&s_mux);
    *out = s_cfg;
    portEXIT_CRITICAL(&s_mux);
}

// Validates, applies under s_mux, saves to NVS and wakes the listener so it opens or closes its
// socket. Turning the server off bumps s_generation so the open sessions close. Returns ESP_OK
// even when the NVS save fails (msg says so); ESP_ERR_INVALID_ARG only for bad values.
esp_err_t ftp_server_configure(const ftp_config_t *c, char *msg, size_t len)
{
    if (c->pasv_min < 1024 || c->pasv_max < c->pasv_min || c->pasv_max - c->pasv_min > 99) {
        snprintf(msg, len, "passive ports: 1024 <= min <= max, at most 100 ports");
        return ESP_ERR_INVALID_ARG;
    }
    if (c->idle_timeout_s < 30 || c->idle_timeout_s > 3600) {
        snprintf(msg, len, "idle timeout: 30..3600 s");
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&s_mux);
    const bool was = s_cfg.enabled;
    s_cfg = *c;
    if (was && !c->enabled) {
        s_generation++;
    }
    portEXIT_CRITICAL(&s_mux);
    esp_err_t err = save_config(c);
    if (s_listener) {
        xTaskNotifyGive(s_listener);
    }
    ESP_LOGI(TAG, "config: %s, %s, passive %u-%u, idle %u s", c->enabled ? "enabled" : "disabled",
             c->read_only ? "read-only" : "read-write", c->pasv_min, c->pasv_max, c->idle_timeout_s);
    snprintf(msg, len, "%s", err == ESP_OK ? "saved" : "applied, but saving to NVS failed");
    return ESP_OK;
}

// Snapshot of the settings, sessions and counters. Reserved slots whose session is not yet
// published (s_sess still NULL) are skipped.
void ftp_server_get_status(ftp_status_t *out)
{
    memset(out, 0, sizeof *out);
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_mux);
    out->running = s_running;
    out->cfg = s_cfg;
    for (int i = 0; i < FTP_MAX_SESSIONS; i++) {
        const session_t *s = s_sess[i];
        if (s == NULL) {
            continue;
        }
        ftp_session_info_t *si = &out->session[i];
        si->active = true;
        strlcpy(si->client, s->peer, sizeof si->client);
        strlcpy(si->user, s->user, sizeof si->user);
        strlcpy(si->cwd, s->cwd, sizeof si->cwd);
        strlcpy(si->transfer, s_xfer[i], sizeof si->transfer);
        si->idle_s = (uint32_t)((now - s->last_us) / 1000000);
        out->sessions++;
    }
    out->bytes_rx = s_bytes_rx;
    out->bytes_tx = s_bytes_tx;
    out->files_rx = s_files_rx;
    out->files_tx = s_files_tx;
    out->sessions_total = s_total;
    out->sessions_rejected = s_rejected;
    portEXIT_CRITICAL(&s_mux);
}

// ---- control channel ----

// Both sockets have SO_SNDTIMEO = SEND_SLICE_S, so a blocked send() returns every few seconds
// (with a partial count or EAGAIN). Progress is measured over time, not per send(): the clock
// restarts only once FTP_STALL_MIN_BYTES more have gone out, and a peer that stays connected
// but sends fewer within FTP_STALL_WINDOW_S is dropped (the transfer fails with 426; on the
// control socket the session ends at its next read). Partial writes that only fill the
// socket buffer therefore no longer restart a full window.
static bool send_all(int fd, const char *p, size_t n)
{
    int64_t mark_us = esp_timer_get_time();
    size_t since_mark = 0;
    while (n > 0) {
        const int w = send(fd, p, n, 0);
        if (w > 0) {
            p += w;
            n -= (size_t)w;
            since_mark += (size_t)w;
        } else if (w == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
            return false;
        }
        const int64_t now = esp_timer_get_time();
        if (since_mark >= FTP_STALL_MIN_BYTES) {
            mark_us = now;
            since_mark = 0;
        } else if (n > 0 && now - mark_us >= FTP_STALL_WINDOW_S * 1000000LL) {
            ESP_LOGW(TAG, "send on %d: under %d B sent in %d s, peer stopped reading, giving up", fd,
                     FTP_STALL_MIN_BYTES, FTP_STALL_WINDOW_S);
            return false;
        }
    }
    return true;
}

// Sends a single-line reply "<code> <text>" + CRLF (RFC 959 section 4.2); long text is cut.
// When the send fails the control socket is shut down, so the session's next read ends it.
static void reply(session_t *s, int code, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void reply(session_t *s, int code, const char *fmt, ...)
{
    char buf[LINE_MAX_LEN + 16];
    int n = snprintf(buf, sizeof buf, "%d ", code);
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(buf + n, sizeof buf - n - 2, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof buf - 3) {
        n = sizeof buf - 3;
    }
    buf[n++] = '\r';
    buf[n++] = '\n';
    if (!send_all(s->ctrl, buf, (size_t)n)) {
        shutdown(s->ctrl, SHUT_RDWR);  // the next read fails and the session ends
    }
}

// Sets (fmt != NULL) or clears (fmt == NULL) this slot's transfer label shown in the status.
static void set_xfer(session_t *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void set_xfer(session_t *s, const char *fmt, ...)
{
    char tmp[80] = "";
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(tmp, sizeof tmp, fmt, ap);
        va_end(ap);
    }
    portENTER_CRITICAL(&s_mux);
    strcpy(s_xfer[s->slot], tmp);
    portEXIT_CRITICAL(&s_mux);
}

// Next command line into s->line. Returns 1 for a line, 0 on idle timeout or shutdown,
// -1 when the connection is gone.
static int read_line(session_t *s)
{
    for (;;) {
        char *nl = memchr(s->rbuf, '\n', s->rlen);
        if (nl) {
            size_t n = (size_t)(nl - s->rbuf);
            size_t o = 0;
            // RFC 959 section 4.1.3: before ABOR a client may send Telnet IP and Synch (IAC IP,
            // IAC DM). An IAC and the byte after it are skipped; a lone DM (0xf2) is dropped.
            for (size_t i = 0; i < n; i++) {
                const unsigned char c = (unsigned char)s->rbuf[i];
                if (c == 0xff && i + 1 < n) {  // Telnet IAC sequence (clients send it before ABOR)
                    i++;
                    continue;
                }
                if (c != '\r' && c != 0xf2) {
                    s->line[o++] = (char)c;
                }
            }
            s->line[o] = '\0';
            s->rlen -= n + 1;
            memmove(s->rbuf, nl + 1, s->rlen);
            s->last_us = esp_timer_get_time();
            return 1;
        }
        if (s->rlen >= LINE_MAX_LEN) {
            s->rlen = 0;  // overlong line: drop it
            reply(s, 500, "Line too long");
        }
        int r = recv(s->ctrl, s->rbuf + s->rlen, LINE_MAX_LEN - s->rlen, 0);
        if (r > 0) {
            s->rlen += (size_t)r;
            continue;
        }
        if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
            return -1;
        }
        // 1 s receive timeout: check idle time and shutdown.
        ftp_config_t cfg;
        ftp_server_get_config(&cfg);
        if (!cfg.enabled) {
            reply(s, 421, "FTP server disabled; closing");
            return 0;
        }
        if (esp_timer_get_time() - s->last_us > (int64_t)cfg.idle_timeout_s * 1000000) {
            reply(s, 421, "Idle timeout (%u s); closing", cfg.idle_timeout_s);
            return 0;
        }
    }
}

// During a transfer: true if the client sent ABOR (other commands are answered 4xx and dropped).
// Polled between buffers of a transfer: a non-blocking MSG_PEEK costs one recv per buffer, and
// a command is only consumed once its whole line has arrived. A lost control connection also
// counts as an abort.
static bool abort_requested(session_t *s)
{
    char tmp[64];
    int r = recv(s->ctrl, tmp, sizeof tmp, MSG_DONTWAIT | MSG_PEEK);
    if (r <= 0) {
        return false;
    }
    if (memchr(tmp, '\n', (size_t)r) == NULL) {
        return false;
    }
    if (read_line(s) != 1) {
        return true;
    }
    for (char *p = s->line; *p; p++) {
        *p = (char)toupper((unsigned char)*p);
    }
    if (strstr(s->line, "ABOR")) {
        return true;
    }
    if (strncasecmp(s->line, "NOOP", 4) == 0 || strncasecmp(s->line, "STAT", 4) == 0) {
        reply(s, 213, "Transfer in progress");
    } else {
        reply(s, 450, "Transfer in progress; command ignored");
    }
    return false;
}

// Maps an sd_service error to an FTP reply code (RFC 959 section 4.2.1): 553 name not allowed,
// 552 storage exceeded (card full), 451 local error, 550 anything else (not found, busy...).
static int sd_reply_code(esp_err_t err)
{
    switch (err) {
    case ESP_ERR_INVALID_ARG: return 553;
    case ESP_ERR_INVALID_RESPONSE: return 451;
    case ESP_ERR_INVALID_SIZE: return 552;
    case ESP_ERR_NO_MEM:
    case ESP_FAIL: return 451;
    default: return 550;
    }
}

// Replies to a failed SD operation with sd_reply_code() and a short message.
static void reply_sd(session_t *s, esp_err_t err)
{
    const char *m = err == ESP_ERR_INVALID_STATE ? "File busy"
                    : err == ESP_ERR_NOT_FOUND ? "No such file or directory"
                    : err == ESP_ERR_INVALID_ARG ? "Invalid path"
                    : sd_err_str(err);
    reply(s, sd_reply_code(err), "%s", m);
}

// ---- data channel ----

static void close_pasv(session_t *s)
{
    if (s->pasv >= 0) {
        close(s->pasv);
        s->pasv = -1;
    }
}

// Opens a passive listener (backlog 1, any local address) on the next port of the configured
// range; ports are handed out round robin across sessions through s_next_port. Tries each port
// of the range once. Returns the port, or -1 if none could be bound. The data connection is
// accepted from whichever client connects first; the peer address is not checked.
static int open_pasv(session_t *s)
{
    close_pasv(s);
    ftp_config_t cfg;
    ftp_server_get_config(&cfg);
    const int n = cfg.pasv_max - cfg.pasv_min + 1;
    for (int i = 0; i < n; i++) {
        portENTER_CRITICAL(&s_mux);
        if (s_next_port < cfg.pasv_min || s_next_port > cfg.pasv_max) {
            s_next_port = cfg.pasv_min;
        }
        const uint16_t port = s_next_port++;
        portEXIT_CRITICAL(&s_mux);
        int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (fd < 0) {
            ESP_LOGW(TAG, "passive socket: errno %d", errno);
            return -1;
        }
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_ANY) };
        if (bind(fd, (struct sockaddr *)&a, sizeof a) == 0 && listen(fd, 1) == 0) {
            s->pasv = fd;
            return port;
        }
        close(fd);
    }
    return -1;
}

// Waits up to DATA_ACCEPT_S for the data connection, then closes the passive listener. Gives the
// data socket the SEND_SLICE_S send timeout (send_all) and the DATA_TIMEOUT_S receive timeout
// (a stalled upload fails). Returns the socket or -1.
static int accept_data(session_t *s)
{
    if (s->pasv < 0) {
        return -1;
    }
    fd_set rf;
    FD_ZERO(&rf);
    FD_SET(s->pasv, &rf);
    struct timeval tv = { .tv_sec = DATA_ACCEPT_S };
    int fd = -1;
    if (select(s->pasv + 1, &rf, NULL, NULL, &tv) > 0) {
        fd = accept(s->pasv, NULL, NULL);
    }
    close_pasv(s);  // one transfer per PASV/EPSV
    if (fd >= 0) {
        struct timeval sto = { .tv_sec = SEND_SLICE_S };
        struct timeval rto = { .tv_sec = DATA_TIMEOUT_S };
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sto, sizeof sto);
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rto, sizeof rto);
    }
    return fd;
}

// Opens the data connection after "150". Returns the socket or -1 (425 already sent).
static int start_data(session_t *s, const char *what)
{
    if (s->pasv < 0) {
        reply(s, 425, "Use PASV or EPSV first");
        return -1;
    }
    reply(s, 150, "Opening BINARY mode data connection for %s", what);
    int fd = accept_data(s);
    if (fd < 0) {
        reply(s, 425, "Can't open data connection");
    }
    return fd;
}

// Transfer buffer from sd_service, allocated for each transfer and freed after it. xcap is the
// size actually obtained.
static bool alloc_xbuf(session_t *s)
{
    if (s->xbuf == NULL) {
        s->xbuf = sd_buf_alloc(XFER_BUF, &s->xcap);
    }
    return s->xbuf != NULL;
}

static void free_xbuf(session_t *s)
{
    sd_buf_free(s->xbuf);
    s->xbuf = NULL;
    s->xcap = 0;
}

// ---- listings ----

typedef struct {
    // The whole listing is built in PSRAM before the data connection is opened, so an SD error
    // or an overflow can still be answered on the control channel.
    char *buf;
    size_t len, cap;
    int fmt;          // 0 LIST, 1 NLST, 2 MLSD
    time_t now;
    bool overflow;
} listing_t;

static void lappend(listing_t *l, const char *p, size_t n)
{
    if (l->len + n > l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 4096;
        while (cap < l->len + n) {
            cap *= 2;
        }
        if (cap > LISTING_MAX) {
            l->overflow = true;
            return;
        }
        char *nb = heap_caps_realloc(l->buf, cap, MALLOC_CAP_SPIRAM);
        if (nb == NULL) {
            l->overflow = true;
            return;
        }
        l->buf = nb;
        l->cap = cap;
    }
    memcpy(l->buf + l->len, p, n);
    l->len += n;
}

// RFC 3659 section 7 facts for MLST/MLSD. modify is UTC (YYYYMMDDHHMMSS, section 2.3); the perm
// letters are those of section 7.5.5.
static void fmt_mlst_facts(const sd_entry_t *e, char *out, size_t len)
{
    struct tm tm;
    gmtime_r(&e->mtime, &tm);
    char mod[16];
    strftime(mod, sizeof mod, "%Y%m%d%H%M%S", &tm);
    if (e->dir) {
        snprintf(out, len, "type=dir;modify=%s;perm=flcdmpe;", mod);
    } else {
        snprintf(out, len, "type=file;size=%llu;modify=%s;perm=adfrwe;", (unsigned long long)e->size, mod);
    }
}

// Appends one entry in the listing's format.
static void list_line(listing_t *l, const sd_entry_t *e)
{
    char line[SD_NAME_MAX + 128];
    int n;
    if (l->fmt == 1) {
        n = snprintf(line, sizeof line, "%s\r\n", e->name);
    } else if (l->fmt == 2) {
        char facts[96];
        fmt_mlst_facts(e, facts, sizeof facts);
        n = snprintf(line, sizeof line, "%s %s\r\n", facts, e->name);
    } else {
        // Unix "ls -l" format, which FileZilla, WinSCP and Windows Explorer parse.
        struct tm tm;
        localtime_r(&e->mtime, &tm);
        char date[16];
        // Like ls: time of day for entries from the last ~6 months, the year for older ones.
        const bool recent = e->mtime <= l->now + 3600 && l->now - e->mtime < 180L * 86400;
        strftime(date, sizeof date, recent ? "%b %e %H:%M" : "%b %e  %Y", &tm);
        n = snprintf(line, sizeof line, "%s 1 ftp ftp %13llu %s %s\r\n", e->dir ? "drwxr-xr-x" : "-rw-r--r--",
                     (unsigned long long)e->size, date, e->name);
    }
    if (n > 0) {
        lappend(l, line, (size_t)n < sizeof line ? (size_t)n : sizeof line - 1);
    }
}

// sd_list() callback; returns false to stop the walk once the listing overflowed.
static bool list_cb(const sd_entry_t *e, void *arg)
{
    listing_t *l = arg;
    list_line(l, e);
    return !l->overflow;
}

// LIST, NLST and MLSD (fmt 0, 1, 2). A file argument lists just that file, except for MLSD,
// which needs a directory (RFC 3659 section 7.1).
static void do_list(session_t *s, const char *arg, int fmt)
{
    // LIST options ("-la") are ignored; the rest is a path.
    while (arg && *arg == '-') {
        while (*arg && *arg != ' ') {
            arg++;
        }
        while (*arg == ' ') {
            arg++;
        }
    }
    char v[SD_VPATH_MAX];
    esp_err_t err = sd_path_join(s->cwd, arg, v, sizeof v);
    sd_entry_t st;
    if (err == ESP_OK) {
        err = sd_stat(v, &st);
    }
    if (err != ESP_OK) {
        reply_sd(s, err);
        return;
    }
    if (fmt == 2 && !st.dir) {
        reply(s, 501, "Not a directory");
        return;
    }
    listing_t l = { .fmt = fmt, .now = time(NULL) };
    if (st.dir) {
        err = sd_list(v, list_cb, &l);
    } else {
        const char *slash = strrchr(v, '/');
        strlcpy(st.name, slash ? slash + 1 : v, sizeof st.name);
        list_line(&l, &st);
    }
    if (err != ESP_OK || l.overflow) {
        heap_caps_free(l.buf);
        if (l.overflow) {
            reply(s, 451, "Listing too large");
        } else {
            reply_sd(s, err);
        }
        return;
    }
    int fd = start_data(s, "directory listing");
    if (fd >= 0) {
        const bool ok = l.len == 0 || send_all(fd, l.buf, l.len);
        close(fd);
        if (ok) {
            reply(s, 226, "Transfer complete");
        } else {
            reply(s, 426, "Connection closed; transfer aborted");
        }
    }
    heap_caps_free(l.buf);
}

// ---- file transfers ----

// Adds to the since-boot data counters; file_done also counts one complete file.
static void add_bytes(bool rx, uint64_t n, bool file_done)
{
    portENTER_CRITICAL(&s_mux);
    if (rx) {
        s_bytes_rx += n;
        s_files_rx += file_done;
    } else {
        s_bytes_tx += n;
        s_files_tx += file_done;
    }
    portEXIT_CRITICAL(&s_mux);
}

// RETR, resuming at a pending REST offset (RFC 3659 section 5, REST STREAM). Sends the file in
// xcap-sized chunks and checks for ABOR after each one. An aborted transfer gets 426 and then
// 226, the sequence RFC 959 section 4.1.3 gives for ABOR during a transfer.
static void do_retr(session_t *s, const char *arg)
{
    const uint64_t rest = s->rest;
    s->rest = 0;
    char v[SD_VPATH_MAX];
    esp_err_t err = sd_path_join(s->cwd, arg, v, sizeof v);
    sd_file_t *f = NULL;
    if (err == ESP_OK) {
        err = sd_open(v, SD_OPEN_READ, &f);
    }
    if (err != ESP_OK) {
        reply_sd(s, err);
        return;
    }
    const uint64_t size = sd_size(f);
    if (rest > size || (rest > 0 && sd_seek(f, rest) != ESP_OK)) {
        sd_close(f);
        reply(s, 554, "Invalid restart position");
        return;
    }
    if (!alloc_xbuf(s)) {
        sd_close(f);
        reply(s, 451, "Out of memory");
        return;
    }
    char what[SD_VPATH_MAX + 32];
    snprintf(what, sizeof what, "%s (%llu bytes)", v, (unsigned long long)(size - rest));
    int fd = start_data(s, what);
    if (fd < 0) {
        sd_close(f);
        free_xbuf(s);
        return;
    }
    wifi_manager_perf_hold(true);  // Wi-Fi power save off during the transfer
    set_xfer(s, "RETR %.60s", v);
    const int64_t t0 = esp_timer_get_time();
    uint64_t sent = 0;
    int result = 0;  // 0 ok, 1 read error, 2 connection, 3 aborted
    for (;;) {
        esp_err_t rerr = ESP_OK;
        const ssize_t got = sd_read(f, s->xbuf, s->xcap, &rerr);
        if (got < 0) {
            result = 1;
            break;
        }
        if (got == 0) {
            break;
        }
        if (!send_all(fd, s->xbuf, (size_t)got)) {
            result = 2;
            break;
        }
        sent += (uint64_t)got;
        if (abort_requested(s)) {
            result = 3;
            break;
        }
    }
    close(fd);
    sd_close(f);
    free_xbuf(s);
    set_xfer(s, NULL);
    wifi_manager_perf_hold(false);
    add_bytes(false, sent, result == 0);
    const int64_t ms = (esp_timer_get_time() - t0) / 1000;
    ESP_LOGI(TAG, "%s RETR %s: %llu B in %lld ms (%.0f KB/s)%s", s->peer, v, (unsigned long long)sent, ms,
             ms ? sent / 1.024 / ms : 0.0, result ? " - incomplete" : "");
    switch (result) {
    case 0: reply(s, 226, "Transfer complete"); break;
    case 1: reply(s, 451, "Read error"); break;
    case 2: reply(s, 426, "Connection closed; transfer aborted"); break;
    default:
        reply(s, 426, "Transfer aborted");
        reply(s, 226, "Abort successful");
        break;
    }
}

// STOR and APPE. With a pending REST (STOR only) the file is opened for writing at that offset,
// which must not be past its end. In stream mode the client marks the end of the file by
// closing the data connection (RFC 959 section 3.4.1). A failing sd_close() (final flush)
// counts as a write error; ESP_ERR_INVALID_SIZE from the card is reported as 552 card full.
static void do_stor(session_t *s, const char *arg, bool append)
{
    const uint64_t rest = s->rest;
    s->rest = 0;
    ftp_config_t cfg;
    ftp_server_get_config(&cfg);
    if (cfg.read_only) {
        reply(s, 550, "Read-only mode");
        return;
    }
    char v[SD_VPATH_MAX];
    esp_err_t err = sd_path_join(s->cwd, arg, v, sizeof v);
    if (err != ESP_OK) {
        reply_sd(s, err);
        return;
    }
    if (sd_file_busy(v, NULL)) {
        reply(s, 550, "File busy");
        return;
    }
    sd_file_t *f = NULL;
    err = sd_open(v, append ? SD_OPEN_APPEND : rest > 0 ? SD_OPEN_WRITE_AT : SD_OPEN_WRITE, &f);
    if (err == ESP_OK && rest > 0 && !append) {
        if (rest > sd_size(f)) {
            sd_close(f);
            reply(s, 554, "Restart position beyond end of file");
            return;
        }
        err = sd_seek(f, rest);
    }
    if (err != ESP_OK) {
        sd_close(f);
        reply_sd(s, err);
        return;
    }
    if (!alloc_xbuf(s)) {
        sd_close(f);
        reply(s, 451, "Out of memory");
        return;
    }
    int fd = start_data(s, v);
    if (fd < 0) {
        sd_close(f);
        free_xbuf(s);
        return;
    }
    wifi_manager_perf_hold(true);
    set_xfer(s, "%s %.60s", append ? "APPE" : "STOR", v);
    const int64_t t0 = esp_timer_get_time();
    uint64_t got_total = 0;
    int result = 0;  // 0 ok, 1 write error, 2 connection, 3 aborted
    esp_err_t werr = ESP_OK;
    bool eof = false;
    while (!eof) {
        size_t fill = 0;
        while (fill < s->xcap) {  // fill the buffer: large card writes are fast ones
            int r = recv(fd, s->xbuf + fill, s->xcap - fill, 0);
            if (r == 0) {
                eof = true;
                break;
            }
            if (r < 0) {
                result = 2;
                eof = true;
                break;
            }
            fill += (size_t)r;
        }
        if (fill > 0 && sd_write(f, s->xbuf, fill, &werr) < 0) {
            result = 1;
            break;
        }
        got_total += fill;
        if (!eof && abort_requested(s)) {
            result = 3;
            break;
        }
    }
    close(fd);
    esp_err_t cerr = sd_close(f);
    if (result == 0 && cerr != ESP_OK) {
        result = 1;
        werr = cerr;
    }
    free_xbuf(s);
    set_xfer(s, NULL);
    wifi_manager_perf_hold(false);
    add_bytes(true, got_total, result == 0);
    const int64_t ms = (esp_timer_get_time() - t0) / 1000;
    ESP_LOGI(TAG, "%s %s %s: %llu B in %lld ms (%.0f KB/s)%s", s->peer, append ? "APPE" : "STOR", v,
             (unsigned long long)got_total, ms, ms ? got_total / 1.024 / ms : 0.0, result ? " - incomplete" : "");
    switch (result) {
    case 0: reply(s, 226, "Transfer complete"); break;
    case 1:
        if (werr == ESP_ERR_INVALID_SIZE) {
            reply(s, 552, "SD card full");
        } else {
            reply(s, 451, "Write error: %s", sd_err_str(werr));
        }
        break;
    case 2: reply(s, 426, "Connection closed; transfer aborted"); break;
    default:
        reply(s, 426, "Transfer aborted");
        reply(s, 226, "Abort successful");
        break;
    }
}

// ---- commands ----

// Doubles embedded double quotes for a 257 reply (RFC 959 Appendix II).
static void quote_path(const char *in, char *out, size_t len)
{
    size_t o = 0;
    for (const char *p = in; *p && o + 2 < len; p++) {
        if (*p == '"') {
            out[o++] = '"';
        }
        out[o++] = *p;
    }
    out[o] = '\0';
}

// Replies 550 and returns false in read-only mode.
static bool write_allowed(session_t *s)
{
    ftp_config_t cfg;
    ftp_server_get_config(&cfg);
    if (cfg.read_only) {
        reply(s, 550, "Read-only mode");
        return false;
    }
    return true;
}

// Runs one command line (s->line, split in place into verb and argument; the verb is upper-cased).
// Returns false to end the session.
static bool command(session_t *s)
{
    char *cmd = s->line;
    char *arg = strchr(cmd, ' ');
    if (arg) {
        *arg++ = '\0';
    } else {
        arg = cmd + strlen(cmd);
    }
    for (char *p = cmd; *p; p++) {
        *p = (char)toupper((unsigned char)*p);
    }
#define CMD(x) (strcmp(cmd, x) == 0)

    // Commands up to the login check work before USER/PASS; any password is accepted.
    if (CMD("USER")) {
        strlcpy(s->user, *arg ? arg : "anonymous", sizeof s->user);
        s->logged_in = false;
        reply(s, 331, "Any password will do");
        return true;
    }
    if (CMD("PASS")) {
        s->logged_in = true;
        reply(s, 230, "Logged in (no authentication on this device)");
        return true;
    }
    if (CMD("QUIT")) {
        reply(s, 221, "Bye");
        return false;
    }
    if (CMD("SYST")) {
        reply(s, 215, "UNIX Type: L8");
        return true;
    }
    if (CMD("FEAT")) {
        // Multi-line FEAT reply (RFC 2389 section 3.2); the MLST line lists the facts (RFC 3659 section 7.8).
        static const char F[] = "211-Features:\r\n EPSV\r\n PASV\r\n SIZE\r\n MDTM\r\n REST STREAM\r\n"
                                " MLST type*;size*;modify*;perm*;\r\n UTF8\r\n211 End\r\n";
        send_all(s->ctrl, F, sizeof F - 1);
        return true;
    }
    if (CMD("OPTS")) {
        reply(s, 200, "OK");
        return true;
    }
    if (CMD("NOOP")) {
        reply(s, 200, "OK");
        return true;
    }
    if (CMD("HELP")) {
        reply(s, 214, "Commands: USER PASS SYST FEAT OPTS PWD CWD CDUP TYPE MODE STRU PASV EPSV LIST NLST MLSD "
                      "MLST SIZE MDTM RETR STOR APPE REST DELE MKD RMD RNFR RNTO NOOP QUIT ABOR");
        return true;
    }
    if (CMD("AUTH") || CMD("PBSZ") || CMD("PROT")) {
        reply(s, 502, "TLS not supported (plain FTP only)");
        return true;
    }
    if (!s->logged_in) {
        reply(s, 530, "Log in with USER and PASS (any)");
        return true;
    }

    if (CMD("PWD") || CMD("XPWD")) {
        char q[SD_VPATH_MAX * 2];
        quote_path(s->cwd, q, sizeof q);
        reply(s, 257, "\"%s\" is the current directory", q);
    } else if (CMD("CWD") || CMD("XCWD") || CMD("CDUP") || CMD("XCUP")) {
        char v[SD_VPATH_MAX];
        esp_err_t err = sd_path_join(s->cwd, (CMD("CDUP") || CMD("XCUP")) ? ".." : arg, v, sizeof v);
        sd_entry_t st;
        if (err == ESP_OK) {
            err = sd_stat(v, &st);
        }
        if (err == ESP_OK && !st.dir) {
            err = ESP_ERR_NOT_FOUND;
        }
        if (err != ESP_OK) {
            reply_sd(s, err);
        } else {
            strcpy(s->cwd, v);
            reply(s, 250, "Directory changed to %s", v);
        }
    } else if (CMD("TYPE")) {
        // TYPE A is accepted but data is never converted: every transfer is binary.
        const char t = (char)toupper((unsigned char)arg[0]);
        if (t == 'A' || t == 'I' || t == 'L') {
            reply(s, 200, "Type set to %c", t);
        } else {
            reply(s, 504, "Type not supported");
        }
    } else if (CMD("MODE")) {
        reply(s, toupper((unsigned char)arg[0]) == 'S' ? 200 : 504, "Mode S only");
    } else if (CMD("STRU")) {
        reply(s, toupper((unsigned char)arg[0]) == 'F' ? 200 : 504, "Structure F only");
    } else if (CMD("PASV")) {
        // 227 reply (RFC 959 section 4.1.2): h1,h2,h3,h4,p1,p2 with the address this client reached,
        // right on both the station and the soft-AP interface.
        const int port = open_pasv(s);
        const uint32_t ip = ntohl(s->local_ip.s_addr);
        if (port < 0 || ip == 0) {
            reply(s, 425, "No passive port available");
        } else {
            reply(s, 227, "Entering Passive Mode (%u,%u,%u,%u,%d,%d)", (unsigned)(ip >> 24), (unsigned)(ip >> 16 & 0xff),
                  (unsigned)(ip >> 8 & 0xff), (unsigned)(ip & 0xff), port >> 8, port & 0xff);
        }
    } else if (CMD("EPSV")) {
        // RFC 2428 section 3: the 229 reply carries only the port; EPSV ALL is just acknowledged.
        if (strcasecmp(arg, "ALL") == 0) {
            reply(s, 200, "EPSV ALL ok");
        } else {
            const int port = open_pasv(s);
            if (port < 0) {
                reply(s, 425, "No passive port available");
            } else {
                reply(s, 229, "Entering Extended Passive Mode (|||%d|)", port);
            }
        }
    } else if (CMD("PORT") || CMD("EPRT")) {
        reply(s, 502, "Active mode not supported; use passive mode (PASV/EPSV)");
    } else if (CMD("LIST")) {
        do_list(s, arg, 0);
    } else if (CMD("NLST")) {
        do_list(s, arg, 1);
    } else if (CMD("MLSD")) {
        do_list(s, arg, 2);
    } else if (CMD("MLST")) {
        char v[SD_VPATH_MAX];
        sd_entry_t st;
        esp_err_t err = sd_path_join(s->cwd, arg, v, sizeof v);
        if (err == ESP_OK) {
            err = sd_stat(v, &st);
        }
        if (err != ESP_OK) {
            reply_sd(s, err);
        } else {
            char facts[96], out[SD_VPATH_MAX + 160];
            fmt_mlst_facts(&st, facts, sizeof facts);
            int n = snprintf(out, sizeof out, "250-Listing %s\r\n %s %s\r\n250 End\r\n", v, facts, v);
            send_all(s->ctrl, out, (size_t)n < sizeof out ? (size_t)n : sizeof out - 1);
        }
    } else if (CMD("SIZE") || CMD("MDTM")) {
        char v[SD_VPATH_MAX];
        sd_entry_t st;
        esp_err_t err = sd_path_join(s->cwd, arg, v, sizeof v);
        if (err == ESP_OK) {
            err = sd_stat(v, &st);
        }
        if (err != ESP_OK) {
            reply_sd(s, err);
        } else if (st.dir) {
            reply(s, 550, "Not a regular file");
        } else if (CMD("SIZE")) {
            reply(s, 213, "%llu", (unsigned long long)st.size);
        } else {
            struct tm tm;
            gmtime_r(&st.mtime, &tm);
            char t[16];
            strftime(t, sizeof t, "%Y%m%d%H%M%S", &tm);
            reply(s, 213, "%s", t);
        }
    } else if (CMD("REST")) {
        char *end;
        const unsigned long long n = strtoull(arg, &end, 10);
        if (end == arg || *end) {
            reply(s, 501, "REST needs a byte offset");
        } else {
            s->rest = n;
            reply(s, 350, "Restarting at %llu", n);
        }
    } else if (CMD("RETR")) {
        do_retr(s, arg);
    } else if (CMD("STOR") || CMD("APPE")) {
        do_stor(s, arg, CMD("APPE"));
    } else if (CMD("DELE") || CMD("RMD") || CMD("XRMD") || CMD("MKD") || CMD("XMKD")) {
        if (!write_allowed(s)) {
            return true;
        }
        char v[SD_VPATH_MAX];
        esp_err_t err = sd_path_join(s->cwd, arg, v, sizeof v);
        const bool mkd = CMD("MKD") || CMD("XMKD");
        if (err == ESP_OK) {
            err = CMD("DELE") ? sd_remove(v) : mkd ? sd_mkdir(v, false) : sd_rmdir(v);
        }
        if (err != ESP_OK) {
            if (err == ESP_ERR_NOT_ALLOWED) {
                reply(s, 550, mkd ? "Already exists" : CMD("DELE") ? "Is a directory" : "Directory not empty or not a directory");
            } else {
                reply_sd(s, err);
            }
        } else if (mkd) {
            char q[SD_VPATH_MAX * 2];
            quote_path(v, q, sizeof q);
            reply(s, 257, "\"%s\" created", q);
        } else {
            reply(s, 250, "Deleted %s", v);
        }
    } else if (CMD("RNFR")) {
        if (!write_allowed(s)) {
            return true;
        }
        sd_entry_t st;
        esp_err_t err = sd_path_join(s->cwd, arg, s->rnfr, sizeof s->rnfr);
        if (err == ESP_OK) {
            err = sd_stat(s->rnfr, &st);
        }
        if (err == ESP_OK && sd_file_busy(s->rnfr, NULL)) {
            err = ESP_ERR_INVALID_STATE;
        }
        s->rnfr_set = err == ESP_OK;
        if (err != ESP_OK) {
            reply_sd(s, err);
        } else {
            reply(s, 350, "Ready for RNTO");
        }
        return true;  // keeps rnfr_set for the next command
    } else if (CMD("RNTO")) {
        if (!s->rnfr_set) {
            reply(s, 503, "RNFR first");
        } else {
            char v[SD_VPATH_MAX];
            esp_err_t err = sd_path_join(s->cwd, arg, v, sizeof v);
            if (err == ESP_OK) {
                err = sd_rename(s->rnfr, v);
            }
            if (err == ESP_ERR_NOT_ALLOWED) {
                reply(s, 553, "Destination exists");
            } else if (err != ESP_OK) {
                reply_sd(s, err);
            } else {
                reply(s, 250, "Renamed");
            }
        }
    } else if (CMD("ABOR")) {  // outside a transfer; during one, abort_requested() handles it
        close_pasv(s);
        reply(s, 225, "No transfer to abort");
    } else if (CMD("ALLO")) {
        reply(s, 202, "No storage allocation necessary");
    } else if (CMD("STAT")) {
        if (*arg) {
            reply(s, 502, "STAT with a path is not supported; use LIST");
        } else {
            char out[256];
            int n = snprintf(out, sizeof out, "211-" BOARD_DEVICE_NAME " FTP\r\n Logged in as %s\r\n Directory %.100s\r\n211 End\r\n",
                             s->user, s->cwd);
            send_all(s->ctrl, out, (size_t)n);
        }
    } else if (CMD("SITE")) {
        reply(s, 502, "SITE commands not supported");
    } else {
        reply(s, 502, "Command not implemented");
    }
    // RNTO must come right after RNFR: any other command clears the pending rename.
    s->rnfr_set = false;
    return true;
#undef CMD
}

// ---- sessions ----

// Runs one control session on its session task until QUIT, an error, the idle timeout or a
// disable, then closes its sockets, unpublishes the slot and frees the session.
static void run_session(session_t *s)
{
    const uint32_t gen = s_generation;
    ESP_LOGI(TAG, "session %d from %s", s->slot, s->peer);
    reply(s, 220, BOARD_DEVICE_NAME " FTP ready (no authentication; SD card at /)");
    for (;;) {
        if (gen != s_generation) {
            reply(s, 421, "FTP server disabled; closing");
            break;
        }
        int r = read_line(s);
        if (r <= 0) {
            break;
        }
        if (s->line[0] == '\0') {
            continue;
        }
        if (strncasecmp(s->line, "PASS ", 5) == 0) {
            ESP_LOGD(TAG, "%s: PASS ***", s->peer);
        } else {
            ESP_LOGD(TAG, "%s: %s", s->peer, s->line);
        }
        const bool more = command(s);
        s->last_us = esp_timer_get_time();  // the idle timeout starts after a transfer, not at its start
        if (!more) {
            break;
        }
    }
    close_pasv(s);
    close(s->ctrl);
    free_xbuf(s);
    ESP_LOGI(TAG, "session %d (%s) closed", s->slot, s->peer);
    portENTER_CRITICAL(&s_mux);
    s_sess[s->slot] = NULL;
    s_xfer[s->slot][0] = '\0';
    portEXIT_CRITICAL(&s_mux);
    heap_caps_free(s);
}

// One persistent task per session slot. Their stacks are in PSRAM: they only use sockets and
// the SD card (SDMMC, not flash) and never write NVS (settings are saved by the HTTP task).
static void session_task(void *arg)
{
    QueueHandle_t q = arg;
    for (;;) {
        session_t *s;
        if (xQueueReceive(q, &s, portMAX_DELAY) == pdTRUE) {
            run_session(s);
        }
    }
}

// On the listener task: accepts one control connection, reserves a free slot under s_mux, builds
// the session and queues it to that slot's session task. With no free slot it answers 421 and
// closes. The control socket gets a 1 s receive timeout, so read_line() can check the idle
// timeout and the enabled flag, and the SEND_SLICE_S send timeout used by send_all().
static void accept_client(int lfd)
{
    struct sockaddr_in peer;
    socklen_t pl = sizeof peer;
    int fd = accept(lfd, (struct sockaddr *)&peer, &pl);
    if (fd < 0) {
        return;
    }
    char ip[16];
    inet_ntoa_r(peer.sin_addr, ip, sizeof ip);
    int slot = -1;
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < FTP_MAX_SESSIONS; i++) {
        if (s_sess[i] == NULL && !s_reserved[i]) {
            slot = i;
            s_reserved[i] = true;  // s_sess[i] stays NULL (skipped by readers) until the struct is ready
            break;
        }
    }
    if (slot < 0) {
        s_rejected++;
    }
    portEXIT_CRITICAL(&s_mux);
    if (slot < 0) {
        static const char BUSY[] = "421 Too many connections (2 sessions max); try again later\r\n";
        send(fd, BUSY, sizeof BUSY - 1, 0);
        close(fd);
        ESP_LOGW(TAG, "rejected %s: %d sessions open", ip, FTP_MAX_SESSIONS);
        return;
    }
    session_t *s = heap_caps_calloc(1, sizeof *s, MALLOC_CAP_SPIRAM);
    if (s == NULL) {
        close(fd);
        portENTER_CRITICAL(&s_mux);
        s_reserved[slot] = false;
        portEXIT_CRITICAL(&s_mux);
        return;
    }
    s->slot = slot;
    s->ctrl = fd;
    s->pasv = -1;
    strcpy(s->cwd, "/");
    strcpy(s->user, "-");
    snprintf(s->peer, sizeof s->peer, "%s:%u", ip, ntohs(peer.sin_port));
    s->last_us = esp_timer_get_time();
    struct sockaddr_in local;
    socklen_t ll = sizeof local;
    if (getsockname(fd, (struct sockaddr *)&local, &ll) == 0) {
        s->local_ip = local.sin_addr;  // right in station and soft-AP mode alike
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    struct timeval to = { .tv_sec = 1 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof to);
    struct timeval sto = { .tv_sec = SEND_SLICE_S };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sto, sizeof sto);
    portENTER_CRITICAL(&s_mux);
    s_sess[slot] = s;
    s_reserved[slot] = false;
    s_total++;
    portEXIT_CRITICAL(&s_mux);
    if (xQueueSend(s_slot_q[slot], &s, 0) != pdTRUE) {
        static const char OOM[] = "421 Out of memory\r\n";
        send(fd, OOM, sizeof OOM - 1, 0);
        close(fd);
        portENTER_CRITICAL(&s_mux);
        s_sess[slot] = NULL;
        portEXIT_CRITICAL(&s_mux);
        heap_caps_free(s);
    }
}

// TCP listener on FTP_PORT. Returns the socket, or -1 (logged).
static int open_listener(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(FTP_PORT), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0 || listen(fd, 2) != 0) {
        ESP_LOGE(TAG, "listen on %d: errno %d", FTP_PORT, errno);
        close(fd);
        return -1;
    }
    return fd;
}

// Opens or closes the listener as the enabled setting changes (a task notification from
// ftp_server_configure() wakes it) and accepts clients with a 1 s select. Without a listener it
// retries every 5 s while enabled (e.g. bind failed) or sleeps until notified.
static void listener_task(void *arg)
{
    (void)arg;
    int lfd = -1;
    for (;;) {
        ftp_config_t cfg;
        ftp_server_get_config(&cfg);
        if (cfg.enabled && lfd < 0) {
            lfd = open_listener();
            if (lfd >= 0) {
                ESP_LOGI(TAG, "listening on %d (passive %u-%u%s)", FTP_PORT, cfg.pasv_min, cfg.pasv_max,
                         cfg.read_only ? ", read-only" : "");
            }
        } else if (!cfg.enabled && lfd >= 0) {
            close(lfd);
            lfd = -1;
            ESP_LOGI(TAG, "disabled");
        }
        portENTER_CRITICAL(&s_mux);
        s_running = lfd >= 0;
        portEXIT_CRITICAL(&s_mux);
        if (lfd < 0) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(cfg.enabled ? 5000 : portMAX_DELAY));
            continue;
        }
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(lfd, &rf);
        struct timeval tv = { .tv_sec = 1 };
        if (select(lfd + 1, &rf, NULL, NULL, &tv) > 0) {
            accept_client(lfd);
        }
        ulTaskNotifyTake(pdTRUE, 0);
    }
}

// Creates the per-slot queues and session tasks, then the listener task (priority 4, stacks in
// PSRAM). A second call does nothing. ESP_ERR_NO_MEM if a queue or task cannot be created.
esp_err_t ftp_server_start(void)
{
    if (s_listener) {
        return ESP_OK;
    }
    load_config();
    for (int i = 0; i < FTP_MAX_SESSIONS; i++) {
        char name[12];
        snprintf(name, sizeof name, "ftp_s%d", i);
        s_slot_q[i] = xQueueCreate(1, sizeof(session_t *));
        if (s_slot_q[i] == NULL ||
            xTaskCreatePinnedToCoreWithCaps(session_task, name, SESSION_STACK, s_slot_q[i], 4, NULL, tskNO_AFFINITY,
                                            MALLOC_CAP_SPIRAM) != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    }
    return xTaskCreatePinnedToCoreWithCaps(listener_task, "ftp", 4096, NULL, 4, &s_listener, tskNO_AFFINITY,
                                           MALLOC_CAP_SPIRAM) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
