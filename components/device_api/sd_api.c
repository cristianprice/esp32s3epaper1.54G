// SD card: shared JSON builders (REST + MCP) and the /api/sd REST routes.
//
// File up- and downloads run in http_server's async workers (http_run_async), streamed in
// chunks through a PSRAM transfer buffer from sd_buf_alloc() (the SDMMC driver bounces it
// through a small internal DMA buffer), so they have no size limit and do not hold the server
// task. Downloads send their own headers: Content-Length, Accept-Ranges and single-range
// replies (206, RFC 7233), so a browser <audio> element can seek in a recording.
//
//   GET    /api/sd                       card info (api_sd_info_json())
//   GET    /api/sd/list?path=&offset=&limit=   directory listing
//   GET    /api/sd/file?path=&download=1 file contents (Range supported)
//   PUT    /api/sd/file?path=&overwrite=0     upload the body (201 Created)
//   DELETE /api/sd/file?path=            file or empty folder
//   POST   /api/sd/mkdir {path, parents}, /api/sd/move {from, to}, /api/sd/mount {mount}
//
// Same routes on every board. The bus is reported as "sd_bus" in /api/status
// (BOARD_SD_BUS_DESC); both boards use SDMMC 1-bit, on the GEEK over the TF slot's SPI wiring
// with D3 held high.
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "device_api.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "http_server.h"
#include "net_services.h"
#include "sd_service.h"
#include "wifi_manager.h"

static const char *TAG = "sd_api";

// QPATH_MAX: a query value may be URL-encoded (3 bytes per character). XFER_BUF is what
// sd_buf_alloc() tries first; it falls back to smaller buffers. RECV_RETRIES lets a slow
// client stall up to about a minute in total before an upload is dropped.
#define QPATH_MAX       (SD_VPATH_MAX * 3 + 8)   // URL-encoded path
#define XFER_BUF        (32 * 1024)   // PSRAM
#define RECV_RETRIES    6                        // x recv_wait_timeout (10 s)
#define TMP_SUFFIX      ".upload"

// ---- JSON ----

// Local time string of a file time.
static void iso_time(time_t t, char *buf, size_t len)
{
    net_services_format_local(t, buf, len);
}

static cJSON *api_sd_entry_json(const sd_entry_t *e)
{
    cJSON *o = cJSON_CreateObject();
    char t[40];
    cJSON_AddStringToObject(o, "name", e->name);
    cJSON_AddBoolToObject(o, "dir", e->dir);
    cJSON_AddNumberToObject(o, "size", (double)e->size);
    cJSON_AddNumberToObject(o, "mtime", (double)e->mtime);
    iso_time(e->mtime, t, sizeof t);
    cJSON_AddStringToObject(o, "modified", t);
    return o;
}

// Card identity comes from the CID register (revision: major.minor nibbles).
cJSON *api_sd_info_json(void)
{
    sd_info_t in;
    sd_get_info(&in);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "mounted", in.mounted);
    cJSON_AddStringToObject(o, "mount_point", SD_MOUNT_POINT);
    if (in.mounted) {
        cJSON_AddStringToObject(o, "type", in.type);
        cJSON_AddStringToObject(o, "fs", in.fs);
        cJSON_AddNumberToObject(o, "capacity_bytes", (double)in.capacity_bytes);
        if (in.free_valid) {
            cJSON_AddNumberToObject(o, "total_bytes", (double)in.total_bytes);
            cJSON_AddNumberToObject(o, "free_bytes", (double)in.free_bytes);
            cJSON_AddNumberToObject(o, "used_bytes", (double)(in.total_bytes - in.free_bytes));
        } else {
            cJSON_AddNullToObject(o, "free_bytes");
        }
        cJSON *cid = cJSON_AddObjectToObject(o, "card");
        cJSON_AddStringToObject(cid, "name", in.name);
        cJSON_AddNumberToObject(cid, "manufacturer_id", in.mfg_id);
        cJSON_AddNumberToObject(cid, "oem_id", in.oem_id);
        char s[24];
        snprintf(s, sizeof s, "%d.%d", (in.revision >> 4) & 0xf, in.revision & 0xf);
        cJSON_AddStringToObject(cid, "revision", s);
        snprintf(s, sizeof s, "%08" PRIx32, in.serial);
        cJSON_AddStringToObject(cid, "serial", s);
        snprintf(s, sizeof s, "%04d-%02d", in.mfg_year, in.mfg_month);
        cJSON_AddStringToObject(cid, "manufactured", s);
        cJSON_AddNumberToObject(cid, "sector_size", in.sector_size);
        cJSON_AddNumberToObject(cid, "clock_khz", in.freq_khz);
        cJSON_AddNumberToObject(cid, "bus_width", in.bus_width);
    } else {
        cJSON_AddStringToObject(o, "error", in.last_error[0] ? in.last_error : "no card");
    }
    cJSON_AddNumberToObject(o, "mounts", in.mounts);
    if (in.last_change_us) {
        cJSON_AddNumberToObject(o, "last_change_s_ago", (double)((esp_timer_get_time() - in.last_change_us) / 1000000));
    }
    cJSON_AddNumberToObject(o, "transfers_running", http_async_busy());
    return o;
}

typedef struct {
    cJSON *arr;
    int skip, limit, total;
} list_ctx_t;

// sd_list() callback: counts every entry, keeps only the offset..offset+limit window.
static bool list_cb(const sd_entry_t *e, void *arg)
{
    list_ctx_t *c = arg;
    if (c->total >= c->skip && (c->limit <= 0 || c->total < c->skip + c->limit)) {
        cJSON_AddItemToArray(c->arr, api_sd_entry_json(e));
    }
    c->total++;
    return true;
}

esp_err_t api_sd_list_json(const char *path, int offset, int limit, cJSON **out)
{
    char v[SD_VPATH_MAX];
    esp_err_t err = sd_path_normalize(path ? path : "/", v, sizeof v);
    if (err != ESP_OK) {
        return err;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "path", v);
    list_ctx_t c = { .arr = cJSON_AddArrayToObject(o, "entries"), .skip = offset, .limit = limit };
    err = sd_list(v, list_cb, &c);
    if (err != ESP_OK) {
        cJSON_Delete(o);
        return err;
    }
    cJSON_AddNumberToObject(o, "total", c.total);
    cJSON_AddNumberToObject(o, "offset", offset);
    cJSON_AddBoolToObject(o, "truncated", limit > 0 && c.total > offset + limit);
    *out = o;
    return ESP_OK;
}

const char *api_sd_http_status(esp_err_t err)
{
    switch (err) {
    case ESP_ERR_INVALID_ARG: return "400 Bad Request";
    case ESP_ERR_NOT_FOUND: return "404 Not Found";
    case ESP_ERR_INVALID_STATE:
    case ESP_ERR_NOT_ALLOWED: return "409 Conflict";
    case ESP_ERR_INVALID_RESPONSE: return "503 Service Unavailable";
    case ESP_ERR_INVALID_SIZE: return "507 Insufficient Storage";
    default: return "500 Internal Server Error";
    }
}

// ---- REST helpers ----

// Error reply for an sd_service code, prefixed with what failed (usually the path).
static esp_err_t sd_error(httpd_req_t *req, esp_err_t err, const char *what)
{
    return http_send_error(req, api_sd_http_status(err), "%s: %s", what, sd_err_str(err));
}

// Path from ?path= (URL-decoded and normalised). On failure an error was sent.
static bool query_path(httpd_req_t *req, const char *key, char *v)
{
    char *q = heap_caps_malloc(QPATH_MAX, MALLOC_CAP_SPIRAM);
    bool ok = q && http_query_str(req, key, q, QPATH_MAX);
    if (!ok) {
        heap_caps_free(q);
        http_send_error(req, "400 Bad Request", "query parameter '%s' required (path on the card, e.g. /images/a.png)", key);
        return false;
    }
    esp_err_t err = sd_path_normalize(q, v, SD_VPATH_MAX);
    heap_caps_free(q);
    if (err != ESP_OK) {
        http_send_error(req, "400 Bad Request", "invalid path: '..', '\\', ':' and control characters are not allowed");
        return false;
    }
    return true;
}

// ?key=0/1 as bool; def when absent.
static bool query_flag(httpd_req_t *req, const char *key, bool def)
{
    long v;
    return http_query_int(req, key, &v) ? v != 0 : def;
}

// Content-Type by extension; unknown = application/octet-stream.
static const char *mime_for(const char *name)
{
    static const struct { const char *ext, *mime; } M[] = {
        { "txt", "text/plain; charset=utf-8" }, { "log", "text/plain; charset=utf-8" },
        { "csv", "text/csv" }, { "json", "application/json" }, { "html", "text/html" }, { "htm", "text/html" },
        { "css", "text/css" }, { "js", "text/javascript" }, { "xml", "application/xml" },
        { "png", "image/png" }, { "jpg", "image/jpeg" }, { "jpeg", "image/jpeg" }, { "bmp", "image/bmp" },
        { "gif", "image/gif" }, { "svg", "image/svg+xml" }, { "wav", "audio/wav" }, { "mp3", "audio/mpeg" },
        { "snmprec", "text/plain; charset=utf-8" }, { "walk", "text/plain; charset=utf-8" },
        { "pem", "text/plain" }, { "gz", "application/gzip" }, { "zip", "application/zip" },
        { "pdf", "application/pdf" },
    };
    const char *dot = strrchr(name, '.');
    if (dot) {
        for (size_t i = 0; i < sizeof M / sizeof M[0]; i++) {
            if (strcasecmp(dot + 1, M[i].ext) == 0) {
                return M[i].mime;
            }
        }
    }
    return "application/octet-stream";
}

// "bytes=a-b", "bytes=a-", "bytes=-n" against size. Returns false if absent or unusable.
static bool parse_range(httpd_req_t *req, uint64_t size, uint64_t *from, uint64_t *to, bool *bad)
{
    *bad = false;
    char h[64];
    if (httpd_req_get_hdr_value_str(req, "Range", h, sizeof h) != ESP_OK || strncmp(h, "bytes=", 6) != 0) {
        return false;
    }
    const char *p = h + 6;
    if (strchr(p, ',')) {
        return false;  // multiple ranges: send the whole file
    }
    char *end;
    if (*p == '-') {
        const uint64_t n = strtoull(p + 1, &end, 10);
        if (n == 0 || size == 0) {
            *bad = true;
            return false;
        }
        *from = n >= size ? 0 : size - n;
        *to = size - 1;
        return true;
    }
    *from = strtoull(p, &end, 10);
    if (*end != '-') {
        return false;
    }
    *to = end[1] ? strtoull(end + 1, NULL, 10) : size - 1;
    if (*to >= size) {
        *to = size - 1;
    }
    if (*from >= size || *from > *to) {
        *bad = true;
        return false;
    }
    return true;
}

// ---- download ----

// GET /api/sd/file (async worker). The status line and headers are written by hand
// (http_send_raw) so the streamed body has an exact Content-Length (and Content-Range for a
// 206). Once the headers are out, a read error can only be signalled by closing the connection.
static esp_err_t get_file_async(httpd_req_t *req)
{
    char v[SD_VPATH_MAX];
    if (!query_path(req, "path", v)) {
        return ESP_OK;
    }
    sd_entry_t st;
    esp_err_t err = sd_stat(v, &st);
    if (err == ESP_OK && st.dir) {
        return http_send_error(req, "400 Bad Request", "%s is a folder; use /api/sd/list", v);
    }
    sd_file_t *f = NULL;
    if (err == ESP_OK) {
        err = sd_open(v, SD_OPEN_READ, &f);
    }
    if (err != ESP_OK) {
        return sd_error(req, err, v);
    }
    const uint64_t size = sd_size(f);
    uint64_t from = 0, to = size ? size - 1 : 0;
    bool bad;
    const bool partial = parse_range(req, size, &from, &to, &bad);
    char hdr[512];
    if (bad) {
        sd_close(f);
        int n = snprintf(hdr, sizeof hdr, "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%llu\r\n"
                         "Content-Length: 0\r\n\r\n", (unsigned long long)size);
        return http_send_raw(req, hdr, (size_t)n);
    }
    const uint64_t len = size ? to - from + 1 : 0;
    const char *name = strrchr(v, '/') + 1;
    int n = snprintf(hdr, sizeof hdr,
                     "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %llu\r\nAccept-Ranges: bytes\r\n"
                     "Cache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\n",
                     partial ? "206 Partial Content" : "200 OK", mime_for(name), (unsigned long long)len);
    if (partial) {
        n += snprintf(hdr + n, sizeof hdr - n, "Content-Range: bytes %llu-%llu/%llu\r\n", (unsigned long long)from,
                      (unsigned long long)to, (unsigned long long)size);
    }
    if (query_flag(req, "download", false) && strlen(name) < 200 && !strchr(name, '"')) {
        n += snprintf(hdr + n, sizeof hdr - n, "Content-Disposition: attachment; filename=\"%s\"\r\n", name);
    }
    n += snprintf(hdr + n, sizeof hdr - n, "\r\n");

    size_t cap = 0;
    char *buf = sd_buf_alloc(XFER_BUF, &cap);
    if (buf == NULL) {
        sd_close(f);
        return http_send_error(req, "503 Service Unavailable", "out of memory");
    }
    err = http_send_raw(req, hdr, (size_t)n);
    if (err == ESP_OK && from > 0) {
        err = sd_seek(f, from);
    }
    const int64_t t0 = esp_timer_get_time();
    int64_t sd_us = 0;
    uint64_t left = len;
    while (err == ESP_OK && left > 0) {
        const size_t want = left < cap ? (size_t)left : cap;
        esp_err_t rerr = ESP_FAIL;
        const int64_t ts = esp_timer_get_time();
        const ssize_t got = sd_read(f, buf, want, &rerr);
        sd_us += esp_timer_get_time() - ts;
        if (got <= 0) {
            ESP_LOGW(TAG, "GET %s: read failed at %llu (%s)", v, (unsigned long long)(len - left), sd_err_str(rerr));
            err = ESP_FAIL;  // headers are out: only closing the connection can signal it
            break;
        }
        err = http_send_raw(req, buf, (size_t)got);
        left -= (uint64_t)got;
    }
    sd_buf_free(buf);
    sd_close(f);
    const int64_t ms = (esp_timer_get_time() - t0) / 1000;
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "GET %s: %llu B in %lld ms (%.0f KB/s; card %lld ms)", v, (unsigned long long)len, ms,
                 ms ? len / 1.024 / ms : 0.0, sd_us / 1000);
    } else {
        ESP_LOGW(TAG, "GET %s aborted after %llu of %llu B", v, (unsigned long long)(len - left), (unsigned long long)len);
    }
    return err;
}

// Bulk transfers run with Wi-Fi power save off (see wifi_manager_perf_hold()).
static esp_err_t get_file_perf(httpd_req_t *req)
{
    wifi_manager_perf_hold(true);
    esp_err_t err = get_file_async(req);
    wifi_manager_perf_hold(false);
    return err;
}

static esp_err_t get_file(httpd_req_t *req)
{
    return http_run_async(req, get_file_perf);
}

// ---- upload ----

// PUT /api/sd/file (async worker). Returning ESP_FAIL makes the worker close the connection;
// it is used whenever the body was not fully read.
static esp_err_t put_file_async(httpd_req_t *req)
{
    char v[SD_VPATH_MAX];
    if (!query_path(req, "path", v)) {
        return ESP_FAIL;  // body not read: close
    }
    const size_t total = req->content_len;
    const bool overwrite = query_flag(req, "overwrite", true);
    sd_entry_t st;
    esp_err_t err = sd_stat(v, &st);
    const bool exists = err == ESP_OK;
    const char *owner = NULL;
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        sd_error(req, err, v);
        return ESP_FAIL;
    }
    if (strcmp(v, "/") == 0 || (exists && st.dir)) {
        http_send_error(req, "409 Conflict", "%s is a folder", v);
        return ESP_FAIL;
    }
    if (exists && !overwrite) {
        http_send_error(req, "409 Conflict", "%s exists (overwrite=0)", v);
        return ESP_FAIL;
    }
    if (sd_file_busy(v, &owner)) {
        http_send_error(req, "409 Conflict", "%s is busy (in use by %s)", v, owner);
        return ESP_FAIL;
    }
    sd_info_t in;
    sd_get_info(&in);
    if (in.free_valid && (uint64_t)total > in.free_bytes) {  // the old file stays until the new one is complete
        http_send_error(req, "507 Insufficient Storage", "%u B do not fit: %llu B free", (unsigned)total,
                        (unsigned long long)in.free_bytes);
        return ESP_FAIL;
    }
    // Write to "<path>.upload", then replace the target: a failed upload never leaves a
    // half-written file under the real name, and readers see the old or the new file.
    char tmp[SD_VPATH_MAX];
    if (snprintf(tmp, sizeof tmp, "%s" TMP_SUFFIX, v) >= (int)sizeof tmp) {
        http_send_error(req, "400 Bad Request", "path too long");
        return ESP_FAIL;
    }
    sd_file_t *f = NULL;
    err = sd_open(tmp, SD_OPEN_WRITE, &f);
    if (err != ESP_OK) {
        sd_error(req, err, v);
        return ESP_FAIL;
    }
    sd_reserve(f, total);
    // Only now that the file is open: an early error must reach the client as the final reply.
    char expect[16];
    if (httpd_req_get_hdr_value_str(req, "Expect", expect, sizeof expect) == ESP_OK &&
        strcasecmp(expect, "100-continue") == 0) {
        // esp_http_server does not answer it; without this curl waits 1 s before sending.
        static const char CONT[] = "HTTP/1.1 100 Continue\r\n\r\n";
        http_send_raw(req, CONT, sizeof CONT - 1);
    }
    size_t cap = 0;
    char *buf = sd_buf_alloc(XFER_BUF, &cap);
    if (buf == NULL) {
        sd_close(f);
        sd_remove(tmp);
        http_send_error(req, "503 Service Unavailable", "out of memory");
        return ESP_FAIL;
    }
    const int64_t t0 = esp_timer_get_time();
    int64_t sd_us = 0;
    size_t done = 0;
    int timeouts = 0;
    esp_err_t werr = ESP_OK;
    bool recv_failed = false;
    while (done < total) {
        // Fill the buffer before each write: large writes are what makes the card fast.
        size_t fill = 0;
        const size_t want = total - done < cap ? total - done : cap;
        while (fill < want) {
            int r = httpd_req_recv(req, buf + fill, want - fill);
            if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= RECV_RETRIES) {
                continue;
            }
            if (r <= 0) {
                recv_failed = true;
                break;
            }
            fill += (size_t)r;
        }
        const int64_t ts = esp_timer_get_time();
        if (fill > 0 && sd_write(f, buf, fill, &werr) < 0) {
            break;
        }
        sd_us += esp_timer_get_time() - ts;
        done += fill;
        if (recv_failed) {
            break;
        }
    }
    sd_buf_free(buf);
    esp_err_t cerr = sd_close(f);
    const int64_t ms = (esp_timer_get_time() - t0) / 1000;
    if (done < total || cerr != ESP_OK) {
        sd_remove(tmp);
        ESP_LOGW(TAG, "PUT %s failed at %u of %u B (%s)", v, (unsigned)done, (unsigned)total,
                 recv_failed ? "connection" : sd_err_str(werr != ESP_OK ? werr : cerr));
        if (!recv_failed) {
            sd_error(req, werr != ESP_OK ? werr : cerr, v);
        }
        return ESP_FAIL;
    }
    sd_write_begin(v);  // one write-hook bracket for remove + rename (SNMP simulator datasets)
    if (exists) {
        err = sd_remove(v);
        if (err != ESP_OK) {
            sd_write_end(v);
            sd_remove(tmp);
            sd_error(req, err, v);
            return ESP_OK;
        }
    }
    err = sd_rename(tmp, v);
    sd_write_end(v);
    if (err != ESP_OK) {
        sd_error(req, err, v);
        return ESP_OK;
    }
    ESP_LOGI(TAG, "PUT %s: %u B in %lld ms (%.0f KB/s; card %lld ms)", v, (unsigned)total, ms,
             ms ? total / 1.024 / ms : 0.0, sd_us / 1000);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON_AddStringToObject(o, "path", v);
    cJSON_AddNumberToObject(o, "size", (double)total);
    cJSON_AddBoolToObject(o, "replaced", exists);
    cJSON_AddNumberToObject(o, "ms", (double)ms);
    return http_send_json(req, "201 Created", o);
}

static esp_err_t put_file_perf(httpd_req_t *req)
{
    wifi_manager_perf_hold(true);
    esp_err_t err = put_file_async(req);
    wifi_manager_perf_hold(false);
    return err;
}

static esp_err_t put_file(httpd_req_t *req)
{
    return http_run_async(req, put_file_perf);
}

// ---- small operations ----

// GET /api/sd
static esp_err_t get_sd(httpd_req_t *req)
{
    return http_send_json(req, NULL, api_sd_info_json());
}

// GET /api/sd/list: path defaults to "/", limit 0 = all.
static esp_err_t get_list(httpd_req_t *req)
{
    char *q = heap_caps_malloc(QPATH_MAX, MALLOC_CAP_SPIRAM);
    if (q == NULL) {
        return http_send_error(req, "503 Service Unavailable", "out of memory");
    }
    if (!http_query_str(req, "path", q, QPATH_MAX)) {
        strcpy(q, "/");
    }
    long offset = 0, limit = 0;
    http_query_int(req, "offset", &offset);
    http_query_int(req, "limit", &limit);
    cJSON *out = NULL;
    esp_err_t err = api_sd_list_json(q, offset < 0 ? 0 : (int)offset, (int)limit, &out);
    if (err != ESP_OK) {
        http_send_error(req, api_sd_http_status(err), "%s: %s", q, sd_err_str(err));
        heap_caps_free(q);
        return ESP_OK;
    }
    heap_caps_free(q);
    return http_send_json(req, NULL, out);
}

// DELETE /api/sd/file: 409 for a folder that is not empty.
static esp_err_t delete_file(httpd_req_t *req)
{
    char v[SD_VPATH_MAX];
    if (!query_path(req, "path", v)) {
        return ESP_OK;
    }
    esp_err_t err = sd_delete(v);
    if (err == ESP_ERR_NOT_ALLOWED) {
        return http_send_error(req, "409 Conflict", "%s: folder not empty", v);
    }
    if (err != ESP_OK) {
        return sd_error(req, err, v);
    }
    ESP_LOGI(TAG, "deleted %s", v);
    return http_send_ok(req, "deleted");
}

// Body string field -> normalised path. On failure an error was sent.
static bool body_path(httpd_req_t *req, cJSON *body, const char *key, char *v)
{
    const cJSON *p = cJSON_GetObjectItem(body, key);
    if (!cJSON_IsString(p)) {
        http_send_error(req, "400 Bad Request", "\"%s\" (path on the card) required", key);
        return false;
    }
    if (sd_path_normalize(p->valuestring, v, SD_VPATH_MAX) != ESP_OK) {
        http_send_error(req, "400 Bad Request", "invalid path in \"%s\"", key);
        return false;
    }
    return true;
}

// POST /api/sd/mkdir {path, parents}: parents defaults to true; 409 if it exists.
static esp_err_t post_mkdir(httpd_req_t *req)
{
    cJSON *body = http_recv_json(req);
    if (body == NULL) {
        return ESP_OK;
    }
    char v[SD_VPATH_MAX];
    const bool ok = body_path(req, body, "path", v);
    const bool parents = !cJSON_IsFalse(cJSON_GetObjectItem(body, "parents"));
    cJSON_Delete(body);
    if (!ok) {
        return ESP_OK;
    }
    esp_err_t err = sd_mkdir(v, parents);
    if (err == ESP_ERR_NOT_ALLOWED) {
        return http_send_error(req, "409 Conflict", "%s already exists", v);
    }
    return err == ESP_OK ? http_send_ok(req, "created") : sd_error(req, err, v);
}

// POST /api/sd/move {from, to}: rename or move; 409 if the target exists.
static esp_err_t post_move(httpd_req_t *req)
{
    cJSON *body = http_recv_json(req);
    if (body == NULL) {
        return ESP_OK;
    }
    char from[SD_VPATH_MAX], to[SD_VPATH_MAX];
    const bool ok = body_path(req, body, "from", from) && body_path(req, body, "to", to);
    cJSON_Delete(body);
    if (!ok) {
        return ESP_OK;
    }
    esp_err_t err = sd_rename(from, to);
    if (err == ESP_ERR_NOT_ALLOWED) {
        return http_send_error(req, "409 Conflict", "%s already exists", to);
    }
    return err == ESP_OK ? http_send_ok(req, "moved") : sd_error(req, err, from);
}

// POST /api/sd/mount {mount}: true (default) mounts, false unmounts; 409 while files are open.
static esp_err_t post_mount(httpd_req_t *req)
{
    cJSON *body = http_recv_json(req);
    if (body == NULL) {
        return ESP_OK;
    }
    const bool mount = !cJSON_IsFalse(cJSON_GetObjectItem(body, "mount"));
    cJSON_Delete(body);
    esp_err_t err = mount ? sd_mount() : sd_unmount();
    if (err != ESP_OK) {
        return http_send_error(req, err == ESP_ERR_INVALID_STATE ? "409 Conflict" : "503 Service Unavailable",
                               "%s failed: %s", mount ? "mount" : "unmount",
                               err == ESP_ERR_INVALID_STATE ? "files are open" : sd_err_str(err));
    }
    return http_send_json(req, NULL, api_sd_info_json());
}

esp_err_t device_api_register_sd_rest(void)
{
    static const struct {
        const char *uri;
        httpd_method_t method;
        esp_err_t (*fn)(httpd_req_t *);
    } routes[] = {
        { "/api/sd", HTTP_GET, get_sd },
        { "/api/sd/list", HTTP_GET, get_list },
        { "/api/sd/file", HTTP_GET, get_file },
        { "/api/sd/file", HTTP_PUT, put_file },
        { "/api/sd/file", HTTP_DELETE, delete_file },
        { "/api/sd/mkdir", HTTP_POST, post_mkdir },
        { "/api/sd/move", HTTP_POST, post_move },
        { "/api/sd/mount", HTTP_POST, post_mount },
    };
    esp_err_t first = ESP_OK;
    for (size_t i = 0; i < sizeof routes / sizeof routes[0]; i++) {
        esp_err_t err = http_server_route(routes[i].uri, routes[i].method, routes[i].fn);
        if (first == ESP_OK) {
            first = err;
        }
    }
    return first;
}
