// SD card MCP tools: sd_info, sd_list, sd_read, sd_write, sd_delete, sd_mkdir, sd_move, plus
// ftp_status and ftp_configure. Same sd_service functions and path rules as the REST API.
// Read and write buffers are PSRAM; the whole chunk of a call is held in memory, so the per-call
// limits below follow the board's PSRAM size (BOARD_PSRAM_SMALL on the 2 MB GEEK).
// board.h is included directly for BOARD_PSRAM_SMALL (an undefined macro would silently select
// the 8 MB limits); the #error below catches a profile that does not define it.
#include <stdio.h>
#include <string.h>
#include "board.h"
#include "device_api.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "mbedtls/base64.h"
#include "mcp_tools.h"
#include "sd_service.h"

#ifndef BOARD_PSRAM_SMALL
#error "board.h must define BOARD_PSRAM_SMALL"
#endif

// Chunk advice for sd_write, from the board's MCP request limit (CONFIG_MCP_MAX_BODY_KB).
#if BOARD_PSRAM_SMALL
#define SD_CHUNK_TEXT   "~128 KB"
#define SD_REQ_CAP_TEXT "192 KB"
#else
#define SD_CHUNK_TEXT   "~512 KB"
#define SD_REQ_CAP_TEXT "2 MB"
#endif

static const char *TAG = "mcp_sd";

// The base64 reply exists twice while it is built (structuredContent and the text copy):
// 2 MB PSRAM boards read at most 64 KB per call (a reply of about 180 KB).
#if BOARD_PSRAM_SMALL
#define READ_MAX     (64 * 1024)
#define READ_MAX_TXT "65536"
#else
#define READ_MAX     (256 * 1024)
#define READ_MAX_TXT "262144"
#endif
#define READ_DEFAULT (64 * 1024)
#define LIST_DEFAULT 200

// Tool error "<path>: <sd_err_str text>".
static esp_err_t sd_fail(mcp_result_t *res, esp_err_t err, const char *path)
{
    return mcp_result_error(res, "%s: %s", path, sd_err_str(err));
}

static esp_err_t t_sd_info(const cJSON *args, mcp_result_t *res)
{
    (void)args;
    mcp_result_json(res, api_sd_info_json());
    return ESP_OK;
}

static esp_err_t t_sd_list(const cJSON *args, mcp_result_t *res)
{
    const char *path = mcp_arg_str(args, "path", "/");
    const int offset = mcp_arg_int(args, "offset", 0);
    const int limit = mcp_arg_int(args, "limit", LIST_DEFAULT);
    if (offset < 0 || limit < 1 || limit > 1000) {
        return mcp_result_error(res, "offset must be >= 0 and limit 1..1000");
    }
    cJSON *out;
    esp_err_t err = api_sd_list_json(path, offset, limit, &out);
    if (err != ESP_OK) {
        return sd_fail(res, err, path);
    }
    mcp_result_json(res, out);
    return ESP_OK;
}

// Valid UTF-8 without NUL bytes (and few control characters) is returned as text.
static bool looks_text(const uint8_t *p, size_t n)
{
    size_t i = 0;
    while (i < n) {
        const uint8_t c = p[i];
        if (c == 0 || (c < 0x20 && c != '\n' && c != '\r' && c != '\t')) {
            return false;
        }
        int extra = c < 0x80 ? 0 : (c & 0xe0) == 0xc0 ? 1 : (c & 0xf0) == 0xe0 ? 2 : (c & 0xf8) == 0xf0 ? 3 : -1;
        if (extra < 0) {
            return false;
        }
        if (i + (size_t)extra >= n && extra > 0) {
            return i > 0 && n - i <= 3;  // a character cut by the read window: still text
        }
        for (int k = 1; k <= extra; k++) {
            if ((p[i + k] & 0xc0) != 0x80) {
                return false;
            }
        }
        i += (size_t)extra + 1;
    }
    return true;
}

// Reads one window [offset, offset+length) clipped to the file size; offset is read as a double
// so files over 2 GB can be addressed. Text is returned as is, anything else as base64.
static esp_err_t t_sd_read(const cJSON *args, mcp_result_t *res)
{
    const char *path = mcp_arg_str(args, "path", NULL);
    const double off_d = cJSON_IsNumber(cJSON_GetObjectItem(args, "offset")) ? cJSON_GetObjectItem(args, "offset")->valuedouble : 0;
    const int length = mcp_arg_int(args, "length", READ_DEFAULT);
    const char *enc = mcp_arg_str(args, "encoding", "auto");
    if (path == NULL) {
        return mcp_result_error(res, "path required");
    }
    if (off_d < 0 || length < 1 || length > READ_MAX) {
        return mcp_result_error(res, "offset must be >= 0 and length 1..%d", READ_MAX);
    }
    if (strcmp(enc, "auto") && strcmp(enc, "text") && strcmp(enc, "base64")) {
        return mcp_result_error(res, "encoding must be auto, text or base64");
    }
    char v[SD_VPATH_MAX];
    esp_err_t err = sd_path_normalize(path, v, sizeof v);
    sd_file_t *f = NULL;
    if (err == ESP_OK) {
        err = sd_open(v, SD_OPEN_READ, &f);
    }
    if (err != ESP_OK) {
        return sd_fail(res, err, path);
    }
    const uint64_t size = sd_size(f);
    const uint64_t off = (uint64_t)off_d;
    size_t want = off >= size ? 0 : (size - off < (uint64_t)length ? (size_t)(size - off) : (size_t)length);
    uint8_t *buf = heap_caps_malloc(want + 1, MALLOC_CAP_SPIRAM);
    ssize_t got = 0;
    if (buf == NULL) {
        err = ESP_ERR_NO_MEM;
    } else if (want > 0) {
        err = sd_seek(f, off);
        if (err == ESP_OK) {
            got = sd_read(f, buf, want, &err);
            if (got >= 0) {
                err = ESP_OK;
            }
        }
    }
    sd_close(f);
    if (err != ESP_OK) {
        heap_caps_free(buf);
        return sd_fail(res, err, path);
    }
    const bool text = strcmp(enc, "text") == 0 || (strcmp(enc, "auto") == 0 && looks_text(buf, (size_t)got));
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "path", v);
    cJSON_AddNumberToObject(o, "size", (double)size);
    cJSON_AddNumberToObject(o, "offset", (double)off);
    cJSON_AddNumberToObject(o, "length", (double)got);
    cJSON_AddBoolToObject(o, "eof", off + (uint64_t)got >= size);
    cJSON_AddStringToObject(o, "encoding", text ? "text" : "base64");
    if (text) {
        buf[got] = '\0';
        cJSON_AddStringToObject(o, "data", (const char *)buf);
    } else {
        size_t olen = 0;
        mbedtls_base64_encode(NULL, 0, &olen, buf, (size_t)got);
        char *b64 = heap_caps_malloc(olen + 1, MALLOC_CAP_SPIRAM);
        if (b64 == NULL || mbedtls_base64_encode((unsigned char *)b64, olen + 1, &olen, buf, (size_t)got) != 0) {
            heap_caps_free(b64);
            heap_caps_free(buf);
            cJSON_Delete(o);
            return mcp_result_error(res, "out of memory");
        }
        b64[olen] = '\0';
        cJSON_AddStringToObject(o, "data", b64);
        heap_caps_free(b64);
    }
    heap_caps_free(buf);
    mcp_result_json(res, o);
    return ESP_OK;
}

// Writes one chunk. "create" is checked with sd_stat() before the open (not atomic). Base64 is
// decoded into a PSRAM buffer first, so the request plus its decoded data must fit in PSRAM.
static esp_err_t t_sd_write(const cJSON *args, mcp_result_t *res)
{
    const char *path = mcp_arg_str(args, "path", NULL);
    const char *data = mcp_arg_str(args, "data", NULL);
    const char *enc = mcp_arg_str(args, "encoding", "text");
    const char *mode = mcp_arg_str(args, "mode", "overwrite");
    if (path == NULL || data == NULL) {
        return mcp_result_error(res, "path and data required");
    }
    const bool b64 = strcmp(enc, "base64") == 0;
    if (!b64 && strcmp(enc, "text") != 0) {
        return mcp_result_error(res, "encoding must be text or base64");
    }
    sd_open_mode_t om;
    if (strcmp(mode, "overwrite") == 0 || strcmp(mode, "create") == 0) {
        om = SD_OPEN_WRITE;
    } else if (strcmp(mode, "append") == 0) {
        om = SD_OPEN_APPEND;
    } else {
        return mcp_result_error(res, "mode must be overwrite, create or append");
    }
    char v[SD_VPATH_MAX];
    esp_err_t err = sd_path_normalize(path, v, sizeof v);
    if (err != ESP_OK) {
        return sd_fail(res, err, path);
    }
    sd_entry_t st;
    err = sd_stat(v, &st);
    if (err == ESP_OK && st.dir) {
        return mcp_result_error(res, "%s is a folder", v);
    }
    if (err == ESP_OK && strcmp(mode, "create") == 0) {
        return mcp_result_error(res, "%s exists (mode=create); use overwrite or append", v);
    }
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        return sd_fail(res, err, v);
    }

    const uint8_t *bytes = (const uint8_t *)data;
    size_t n = strlen(data);
    uint8_t *dec = NULL;
    if (b64) {
        size_t olen = 0;
        mbedtls_base64_decode(NULL, 0, &olen, (const unsigned char *)data, n);
        dec = heap_caps_malloc(olen ? olen : 1, MALLOC_CAP_SPIRAM);
        if (dec == NULL) {
            return mcp_result_error(res, "out of memory");
        }
        if (mbedtls_base64_decode(dec, olen, &olen, (const unsigned char *)data, n) != 0) {
            heap_caps_free(dec);
            return mcp_result_error(res, "data is not valid base64");
        }
        bytes = dec;
        n = olen;
    }
    sd_file_t *f = NULL;
    err = sd_open(v, om, &f);
    if (err == ESP_OK && n > 0 && sd_write(f, bytes, n, &err) >= 0) {
        err = ESP_OK;
    }
    uint64_t size = f ? sd_size(f) : 0;
    const esp_err_t cerr = sd_close(f);
    heap_caps_free(dec);
    if (err == ESP_OK) {
        err = cerr;
    }
    if (err != ESP_OK) {
        return sd_fail(res, err, v);
    }
    ESP_LOGI(TAG, "sd_write %s: %u B (%s), size now %llu", v, (unsigned)n, mode, (unsigned long long)size);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "path", v);
    cJSON_AddNumberToObject(o, "written", (double)n);
    cJSON_AddNumberToObject(o, "size", (double)size);
    mcp_result_json(res, o);
    return ESP_OK;
}

static esp_err_t t_sd_delete(const cJSON *args, mcp_result_t *res)
{
    const char *path = mcp_arg_str(args, "path", NULL);
    if (path == NULL) {
        return mcp_result_error(res, "path required");
    }
    esp_err_t err = sd_delete(path);
    if (err == ESP_ERR_NOT_ALLOWED) {
        return mcp_result_error(res, "%s: folder not empty (delete its contents first) or the root", path);
    }
    if (err != ESP_OK) {
        return sd_fail(res, err, path);
    }
    mcp_result_text(res, "Deleted %s", path);
    return ESP_OK;
}

static esp_err_t t_sd_mkdir(const cJSON *args, mcp_result_t *res)
{
    const char *path = mcp_arg_str(args, "path", NULL);
    if (path == NULL) {
        return mcp_result_error(res, "path required");
    }
    esp_err_t err = sd_mkdir(path, mcp_arg_bool(args, "parents", true));
    if (err == ESP_ERR_NOT_ALLOWED) {
        return mcp_result_error(res, "%s already exists", path);
    }
    if (err != ESP_OK) {
        return sd_fail(res, err, path);
    }
    mcp_result_text(res, "Created %s", path);
    return ESP_OK;
}

static esp_err_t t_sd_move(const cJSON *args, mcp_result_t *res)
{
    const char *from = mcp_arg_str(args, "from", NULL);
    const char *to = mcp_arg_str(args, "to", NULL);
    if (from == NULL || to == NULL) {
        return mcp_result_error(res, "from and to required");
    }
    esp_err_t err = sd_rename(from, to);
    if (err == ESP_ERR_NOT_ALLOWED) {
        return mcp_result_error(res, "%s already exists", to);
    }
    if (err != ESP_OK) {
        return sd_fail(res, err, from);
    }
    mcp_result_text(res, "Moved %s to %s", from, to);
    return ESP_OK;
}

static esp_err_t t_ftp_status(const cJSON *args, mcp_result_t *res)
{
    (void)args;
    mcp_result_json(res, api_ftp_json());
    return ESP_OK;
}

static esp_err_t t_ftp_configure(const cJSON *args, mcp_result_t *res)
{
    char msg[160];
    if (api_ftp_configure(args, msg, sizeof msg) != ESP_OK) {
        return mcp_result_error(res, "%s", msg);
    }
    mcp_result_json(res, api_ftp_json());
    return ESP_OK;
}

#define PATH_PROP "\"path\":{\"type\":\"string\",\"description\":\"path on the card, e.g. /images/cat.png\"}"

static const mcp_tool_t SD_TOOLS[] = {
    { "sd_info",
      "SD card state: mounted, type (SDHC...), file system, capacity, free and used bytes, card name, "
      "serial and manufacturing date. Standard folders: /images, /recordings, /snmp, /http.",
      "{\"type\":\"object\",\"properties\":{}}", t_sd_info },
    { "sd_list",
      "Lists a folder on the SD card: entries with name, dir, size (bytes), mtime (epoch) and modified "
      "(local time). Paths are relative to the card root; '..' is rejected.",
      "{\"type\":\"object\",\"properties\":{" PATH_PROP ","
      "\"offset\":{\"type\":\"integer\",\"minimum\":0,\"default\":0},"
      "\"limit\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":1000,\"default\":200}}}",
      t_sd_list },
    { "sd_read",
      "Reads part of a file: `offset` and `length` (at most " READ_MAX_TXT " bytes per call; loop with offset for "
      "more). encoding auto (text for UTF-8 files, else base64), text or base64. Returns data, size, eof.",
      "{\"type\":\"object\",\"properties\":{" PATH_PROP ","
      "\"offset\":{\"type\":\"integer\",\"minimum\":0,\"default\":0},"
      "\"length\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":" READ_MAX_TXT ",\"default\":65536},"
      "\"encoding\":{\"type\":\"string\",\"enum\":[\"auto\",\"text\",\"base64\"],\"default\":\"auto\"}},"
      "\"required\":[\"path\"]}",
      t_sd_read },
    { "sd_write",
      "Writes a file. data is text or base64 (encoding). mode overwrite (default; creates the file), "
      "create (fails if it exists) or append. Large files: send chunks of up to " SD_CHUNK_TEXT " of base64, the "
      "first with mode=overwrite and the rest with mode=append (requests are capped at " SD_REQ_CAP_TEXT "). Folders "
      "must exist (sd_mkdir).",
      "{\"type\":\"object\",\"properties\":{" PATH_PROP ","
      "\"data\":{\"type\":\"string\"},"
      "\"encoding\":{\"type\":\"string\",\"enum\":[\"text\",\"base64\"],\"default\":\"text\"},"
      "\"mode\":{\"type\":\"string\",\"enum\":[\"overwrite\",\"create\",\"append\"],\"default\":\"overwrite\"}},"
      "\"required\":[\"path\",\"data\"]}",
      t_sd_write },
    { "sd_delete", "Deletes a file or an empty folder. Files in use (recording, shown on screen) are refused.",
      "{\"type\":\"object\",\"properties\":{" PATH_PROP "},\"required\":[\"path\"]}", t_sd_delete },
    { "sd_mkdir", "Creates a folder (and missing parents unless parents=false).",
      "{\"type\":\"object\",\"properties\":{" PATH_PROP ",\"parents\":{\"type\":\"boolean\",\"default\":true}},"
      "\"required\":[\"path\"]}",
      t_sd_mkdir },
    { "sd_move", "Renames or moves a file or folder. Fails if the destination exists.",
      "{\"type\":\"object\",\"properties\":{\"from\":{\"type\":\"string\"},\"to\":{\"type\":\"string\"}},"
      "\"required\":[\"from\",\"to\"]}",
      t_sd_move },
    { "ftp_status",
      "FTP server (port 21, plain FTP, passive mode, no authentication, rooted at the SD card): enabled, "
      "read-only, passive port range, idle timeout, URL, open sessions with their current transfer, and "
      "byte/file counters.",
      "{\"type\":\"object\",\"properties\":{}}", t_ftp_status },
    { "ftp_configure",
      "Changes FTP settings (saved; applied at once; disabling closes open sessions). Pass only what changes.",
      "{\"type\":\"object\",\"properties\":{"
      "\"enabled\":{\"type\":\"boolean\"},"
      "\"read_only\":{\"type\":\"boolean\",\"description\":\"refuse STOR, APPE, DELE, MKD, RMD, RNFR\"},"
      "\"pasv_min\":{\"type\":\"integer\",\"minimum\":1024,\"maximum\":65535},"
      "\"pasv_max\":{\"type\":\"integer\",\"minimum\":1024,\"maximum\":65535},"
      "\"idle_timeout_s\":{\"type\":\"integer\",\"minimum\":30,\"maximum\":3600}}}",
      t_ftp_configure },
};

esp_err_t mcp_tools_register_sd(void)
{
    esp_err_t err = mcp_tools_register_array(SD_TOOLS, sizeof SD_TOOLS / sizeof SD_TOOLS[0]);
    ESP_LOGI(TAG, "%u SD and FTP tools registered (%s)", (unsigned)(sizeof SD_TOOLS / sizeof SD_TOOLS[0]), esp_err_to_name(err));
    return err;
}
