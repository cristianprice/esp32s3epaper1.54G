// Plain FTP server on TCP 21 for the SD card (PLAN 11). No authentication: any USER/PASS is
// accepted. Passive mode only (PASV, EPSV) on a configurable port range (default
// 50000-50009); active mode (PORT/EPRT) is refused. At most FTP_MAX_SESSIONS control
// sessions; a further client gets "421 Too many connections".
//
// Every file operation goes through sd_service, so FTP sees the same files and path rules as
// the web app and MCP. CWD/CDUP may use ".." inside the card; nothing above the card root is
// reachable. Files locked with sd_file_lock() (recording, image on screen) answer
// "550 File busy" to DELE, RNFR, STOR and APPE.
//
// Commands: USER PASS SYST FEAT OPTS PWD CWD CDUP TYPE MODE STRU PASV EPSV LIST NLST MLSD
// MLST SIZE MDTM RETR STOR APPE REST DELE MKD RMD RNFR RNTO NOOP QUIT ABOR (and XPWD XCWD
// XCUP XMKD XRMD ALLO STAT HELP).
//
// Settings (NVS namespace "ftp"): enabled (default on), read-only (rejects STOR, APPE, DELE,
// MKD, RMD, RNFR), passive port range, idle timeout (default 300 s). Changes apply at once;
// disabling closes the listener and the open sessions.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FTP_PORT          21
#define FTP_MAX_SESSIONS  2

typedef struct {
    bool enabled;
    bool read_only;
    uint16_t pasv_min, pasv_max;   // inclusive, 1024..65535, at most 100 ports
    uint16_t idle_timeout_s;       // 30..3600
} ftp_config_t;

typedef struct {
    bool active;
    char client[48];               // "ip:port"
    char user[33];
    char cwd[64];                  // shortened for display
    char transfer[80];             // "RETR /x.bin 1234 B" while a transfer runs, else ""
    uint32_t idle_s;
} ftp_session_info_t;

typedef struct {
    bool running;                  // listener open
    ftp_config_t cfg;
    int sessions;
    ftp_session_info_t session[FTP_MAX_SESSIONS];
    uint64_t bytes_rx, bytes_tx;   // data connections, since boot
    uint32_t files_rx, files_tx;
    uint32_t sessions_total, sessions_rejected;
} ftp_status_t;

// Threading: the getters may be called from any task and do not block (a short spinlock copy).
// FTP runs in its own tasks (listener + one per session slot).
//
// Loads the settings and starts the listener when enabled.
// Call once at boot, after nvs_flash_init(). ESP_ERR_NO_MEM if its tasks cannot be created.
esp_err_t ftp_server_start(void);
// Snapshot of the settings, open sessions and since-boot counters.
void ftp_server_get_status(ftp_status_t *out);
// Current settings.
void ftp_server_get_config(ftp_config_t *out);
// Validates, saves to NVS and applies. ESP_ERR_INVALID_ARG with a message in msg.
// Otherwise ESP_OK, with msg "saved" or a note that the NVS save failed. Writes flash (NVS), so
// do not call it from a task whose stack is in PSRAM.
esp_err_t ftp_server_configure(const ftp_config_t *cfg, char *msg, size_t len);

#ifdef __cplusplus
}
#endif
