// SimStation app_main: brings up the board, services and network in dependency order, then
// returns (the services run in their own tasks; app_main's task ends). Runs once in the main
// task, whose stack is internal RAM (CONFIG_ESP_MAIN_TASK_STACK_SIZE): that matters for the
// NVS writes done here (nvs_init, snmp_agent_init), since flash writes need an internal stack.
// Also holds the glue that is not owned by one component: audio alert beeps for SD, battery,
// MCP and Wi-Fi events, the button actions and the BOOT-held Wi-Fi reset.
//
// Per board (board.h): BOARD_HAS_I2C / BOARD_HAS_SHTC3 start the sensor; BOARD_HAS_AUDIO
// selects the real audio service or its stub (the GEEK: audio_svc_start() only logs, and
// audio_svc_alert() does nothing); BOARD_HAS_PWR_BUTTON enables power off by PWR long press.
// BOARD_BTN_STATUS is PWR on the e-paper board and BOOT on the GEEK. Routes and MCP tools of
// missing hardware are still registered and answer "not available on this board".
#include <string.h>
#include "audio_api.h"
#include "audio_svc.h"
#include "board.h"
#include "device_api.h"
#include "display_svc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "http_server.h"
#include "mcp_server.h"
#include "mcp_audio.h"
#include "mcp_tools.h"
#include "net_services.h"
#include "power.h"
#include "sd_service.h"
#include "ftp_server.h"
#include "http_sim.h"
#include "mcp_snmp.h"
#include "snmp_agent.h"
#include "snmp_api.h"
#include "nvs_flash.h"
#include "sensors.h"
#include "sys_info.h"
#include "web_ui.h"
#include "wifi_manager.h"

static const char *TAG = "main";

#define WIFI_SETTLE_MS     25000  // longest wait for STA-with-IP or the fallback AP
#define BOOT_RESET_HOLD_MS 5000   // BOOT held this long forgets Wi-Fi ...
#define BOOT_RESET_WINDOW  30000  // ... when the hold starts within this time after boot
#define BOOT_POLL_MS       100

// NVS init; a full or newer-format partition is erased and initialised again.
static void nvs_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition unusable (%s), erasing", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

// ---- audio alert beeps (PLAN section 9): event sources -> audio_svc_alert(), which never blocks ----
static void audio_on_sd(sd_event_t ev, void *arg)
{
    (void)arg;
    if (!power_off_in_progress()) {   // the power-off sequence unmounts the card itself
        audio_svc_alert(ev == SD_EVENT_INSERTED ? AUDIO_ALERT_SD_INSERTED : AUDIO_ALERT_SD_REMOVED);
    }
}

static void audio_on_battery_low(int level_pct, const sys_battery_t *b)
{
    (void)b;
    audio_svc_alert(level_pct <= 10 ? AUDIO_ALERT_BATTERY_10 : AUDIO_ALERT_BATTERY_20);
}

static void audio_on_mcp_call(const char *tool)
{
    if (strncmp(tool, "audio_", 6) != 0) {   // the audio tools make their own sound
        audio_svc_alert(AUDIO_ALERT_MCP_COMMAND);
    }
}

// Wi-Fi listener: net_services (clock, display) first, then a beep when the station gets or
// loses its address. Brief station probes from the fallback soft-AP are ignored. The first
// connection after boot is silent (it would beep at every power-up); reconnects still beep.
static void on_wifi(const wifi_mgr_status_t *st, void *ctx)
{
    static bool s_up, s_was_up;
    net_services_on_wifi(st, ctx);
    const bool up = st->mode == WIFI_MGR_MODE_STA && st->sta_connected;
    if (!st->sta_probe && up != s_up) {
        s_up = up;
        if (up && !s_was_up) {
            s_was_up = true;
        } else {
            audio_svc_alert(up ? AUDIO_ALERT_WIFI_CONNECTED : AUDIO_ALERT_WIFI_LOST);
        }
    }
}

// Status screen toggle: PWR on the e-paper board, BOOT on boards without PWR (BOARD_BTN_STATUS).
// Power off: PWR held 3 s, on boards that have it.
static void on_button(gpio_num_t button, board_btn_event_t event)
{
    if (power_off_in_progress()) {
        return;
    }
    const char *name = button == BOARD_BTN_BOOT ? "BOOT" : "PWR";
    if (button == BOARD_BTN_STATUS && event == BOARD_BTN_SHORT) {
        ESP_LOGI(TAG, "%s short press: toggle status screen", name);
        display_svc_toggle_status();
#if BOARD_HAS_PWR_BUTTON
    } else if (button == BOARD_BTN_PWR && event == BOARD_BTN_LONG) {
        ESP_LOGW(TAG, "PWR held 3 s: power off");
        power_off_start("PWR long press", 0);
#endif
    } else {
        ESP_LOGI(TAG, "%s %s press (no action)", name, event == BOARD_BTN_SHORT ? "short" : "long");
    }
}

// GPIO0 (BOOT) is a strapping pin: held through a reset it starts the ROM download mode, so
// "held at power-on" means pressed right after the board starts. A hold of 5 s that starts
// within the first 30 s after boot forgets the saved network and starts the soft-AP.
static void boot_reset_poll(void *arg)
{
    static int held_ms;
    esp_timer_handle_t self = *(esp_timer_handle_t *)arg;
    const int64_t now_ms = esp_timer_get_time() / 1000;

    if (board_button_held(BOARD_BTN_BOOT)) {
        held_ms += BOOT_POLL_MS;
        if (held_ms >= BOOT_RESET_HOLD_MS) {
            ESP_LOGW(TAG, "BOOT held %d s: forgetting Wi-Fi, starting the soft-AP", BOOT_RESET_HOLD_MS / 1000);
            wifi_manager_forget(0);
            esp_timer_stop(self);
        }
    } else {
        held_ms = 0;
        if (now_ms > BOOT_RESET_WINDOW) {
            esp_timer_stop(self);
        }
    }
}

// Starts boot_reset_poll every BOOT_POLL_MS (esp_timer task); it stops itself.
static void boot_reset_watch(void)
{
    static esp_timer_handle_t t;
    const esp_timer_create_args_t args = { .callback = boot_reset_poll, .arg = &t, .name = "boot_reset" };
    if (esp_timer_create(&args, &t) == ESP_OK) {
        esp_timer_start_periodic(t, BOOT_POLL_MS * 1000);
    }
}

// BOOT already held when the app starts (pressed during the bootloader): wait up to 5 s.
static bool boot_held_at_start(void)
{
    int ms = 0;
    while (board_button_held(BOARD_BTN_BOOT) && ms < BOOT_RESET_HOLD_MS) {
        vTaskDelay(pdMS_TO_TICKS(BOOT_POLL_MS));
        ms += BOOT_POLL_MS;
    }
    return ms >= BOOT_RESET_HOLD_MS;
}

// Simulated HTTP(S) device on 80/443 (components/http_sim). Started once the station has an
// address or the soft-AP is up (at most WIFI_SETTLE_MS): nobody can connect before that, and
// its first routes.json read (16 KB SD bounce buffer, 6 KB init stack) would otherwise land on
// the Wi-Fi association, the lowest point of the internal heap.
static void http_sim_start_when_online(void)
{
    for (int ms = 0; ms < WIFI_SETTLE_MS; ms += 200) {
        wifi_mgr_status_t w;
        wifi_manager_get_status(&w);
        if (w.sta_connected || w.ap_active) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    ESP_LOGI(TAG, "network up; internal free %u min %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    const http_sim_init_t hs = { .reserved_ports = { HTTP_SERVER_PORT, FTP_PORT } };
    const int err = http_sim_start(&hs);
    if (err != 0) {
        ESP_LOGW(TAG, "HTTP simulator: %d (see GET /api/sim/http)", err);
    }
}

void app_main(void)
{
    board_power_init();
    power_boot_init();
    nvs_init();
    net_services_tz_init();  // local time zone before anything formats time

    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint32_t flash = 0;
    esp_flash_get_size(NULL, &flash);
    ESP_LOGI(TAG, "%s (board profile %s): ESP32-S3 rev %d, %d cores, flash %lu MB, PSRAM %u MB",
             BOARD_MODEL, BOARD_ID, chip.revision, chip.cores, (unsigned long)(flash >> 20),
             (unsigned)(esp_psram_get_size() >> 20));

    ESP_ERROR_CHECK(sys_info_start());
    ESP_ERROR_CHECK(display_svc_start());
    // One refresh per boot: wait for the final Wi-Fi state before the first automatic redraw.
    display_svc_hold_for_network(WIFI_SETTLE_MS);

    esp_err_t err = ESP_OK;
#if BOARD_HAS_I2C
    err = board_i2c_init();
#endif
#if BOARD_HAS_SHTC3
    if (err == ESP_OK) {
        err = sensors_start();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "sensors not started: %s", esp_err_to_name(err));
    }
#else
    ESP_LOGI(TAG, "%s: no SHTC3 sensor, RTC, audio codec or battery on this board", BOARD_MODEL);
#endif

    err = sd_service_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SD service: %s", esp_err_to_name(err));
    }
    // After the SD service: shutdown hooks run in reverse order, so the audio hook (finish the
    // recording) runs before the card is unmounted.
#if BOARD_HAS_AUDIO
    err = audio_svc_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "audio: %s", esp_err_to_name(err));
    }
    if (sd_service_on_event(audio_on_sd, NULL) != ESP_OK) {
        ESP_LOGW(TAG, "audio: no SD listener slot left (no SD alert beeps)");
    }
    sys_info_on_battery_low(audio_on_battery_low);
#else
    audio_svc_start();   // the stub: logs that audio is not available, starts nothing
    (void)audio_on_sd;
    (void)audio_on_battery_low;
#endif
    // Wi-Fi modem sleep only on battery: on USB, REST/MCP round trips skip the DTIM wait.
    sys_info_on_power_change(wifi_manager_set_usb_power);
    mcp_server_set_call_hook(audio_on_mcp_call);

    ESP_ERROR_CHECK(net_services_init());
    err = snmp_agent_init();  // NVS load, snmpEngineBoots++ (writes NVS: internal app_main stack)
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SNMP agent init: %s", esp_err_to_name(err));
    }
    const bool force_ap = boot_held_at_start();
    ESP_ERROR_CHECK(wifi_manager_start(force_ap, on_wifi, NULL));
    err = net_services_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "network services: %s", esp_err_to_name(err));
    }

    // Port 8080: each service registers its routes, then the server starts.
    ESP_ERROR_CHECK(device_api_register_rest());
    ESP_ERROR_CHECK(web_ui_register());
    ESP_ERROR_CHECK(device_api_register_audio_rest());
    ESP_ERROR_CHECK(mcp_tools_register_audio());
    ESP_ERROR_CHECK(mcp_tools_register_core());
    ESP_ERROR_CHECK(mcp_tools_register_sd());
    ESP_ERROR_CHECK(mcp_tools_register_display());
    ESP_ERROR_CHECK(device_api_register_snmp_rest());
    ESP_ERROR_CHECK(mcp_tools_register_snmp());
    ESP_ERROR_CHECK(mcp_tools_register_http_sim());
    ESP_ERROR_CHECK(mcp_server_register_http());
    ESP_ERROR_CHECK(http_server_start());
    err = ftp_server_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "FTP server: %s", esp_err_to_name(err));
    }
    api_snmp_start();          // SNMP simulator, dataset resolver, SD hooks (before the agent starts)
    err = snmp_agent_start();  // UDP 161, after Wi-Fi, SD, sensors, FTP and display have started
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SNMP agent: %s", esp_err_to_name(err));
    }

    ESP_ERROR_CHECK(board_buttons_start(on_button));
    boot_reset_watch();
    http_sim_start_when_online();

    ESP_LOGI(TAG, "started; internal free %u min %u, PSRAM free %u min %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
}
