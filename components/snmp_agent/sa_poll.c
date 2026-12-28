/* The 1 s poll: samples the services and the netif counters (no lock held while sampling,
 * because the port may wait for the tcpip thread), then updates the MIB state under the lock.
 * MIB callbacks only ever read this state.
 *
 * Runs in the snmp_agent task (PSRAM stack) once a second, and once from snmp_agent_start() in
 * app_main. Service getters are read the same way on every board; on boards without a sensor
 * or battery the matching entity rows do not exist, so those values are never shown. */
#include <string.h>
#include "sa_internal.h"

static volatile bool s_sd_event;
static volatile uint32_t s_sd_event_cs;
static const snmp_agent_app_hooks_t *s_hooks;
static uint32_t s_tick;

/* Stores the pointer only: hooks must stay valid (normally a static const table). */
void snmp_agent_set_app_hooks(const snmp_agent_app_hooks_t *hooks)
{
    sa_lock();
    s_hooks = hooks;
    sa_unlock();
}

/* sd_service listener: only flags the event and its time for the next poll, which
 * then moves entLastChangeTime even if the card was removed and re-inserted in between. */
void sa_poll_sd_event(bool inserted)
{
    (void)inserted;
    s_sd_event_cs = sa_uptime_cs();
    s_sd_event = true;
}

void sa_poll_once(void)
{
    sa_netif_sample_t nif[2], fin[2];
    sa_wifi_t wifi;
    sa_sensors_t sens;
    sa_battery_t bat;
    sa_sd_t sd;
    sa_ftp_t ftp;
    sa_display_t disp;
    sa_mem_t mem;
    char path[128] = "";
    int audio = 0;

    sa_port_netif_poll(nif, fin);
    sa_port_wifi(&wifi);
    sa_port_sensors(&sens);
    sa_port_battery(&bat);
    sa_port_sd(&sd);
    sa_port_ftp(&ftp);
    sa_port_display(&disp);
    sa_port_mem(&mem);

    /* the hooks are called without sa_lock: they may take other components' locks */
    sa_lock();
    const snmp_agent_app_hooks_t *hooks = s_hooks;
    sa_unlock();
    bool have_path = false;
    if (hooks && hooks->image_path) {
        have_path = hooks->image_path(path, sizeof(path), hooks->ctx);
    }
    if (hooks && hooks->audio_state) {
        audio = hooks->audio_state(hooks->ctx);
    }

    uint32_t now = sa_uptime_cs();
    sa_lock();
    for (int i = 0; i < SNMP_AGENT_IF_COUNT; i++) {
        if (fin[i].present) {
            sa_ifctr_update(&g_sa.ifs[i].ctr, &fin[i]);   /* counted until the netif was removed */
        }
        sa_ifctr_update(&g_sa.ifs[i].ctr, &nif[i]);
    }
    sa_if_apply_wifi(g_sa.ifs, &wifi, now);
    /* RSSI is sampled every 10 s (entPhySensorValueUpdateRate) */
    if (s_tick % 10 == 0 || wifi.sta_connected != g_sa.wifi.sta_connected) {
        g_sa.rssi_stamp_cs = now;
    } else {
        wifi.rssi = g_sa.wifi.rssi;
    }
    g_sa.wifi = wifi;
    g_sa.sensors = sens;
    g_sa.battery = bat;
    /* entLastChangeTime: the SD card row (7) and its containment row come or go. An event
     * with no visible difference means removed and re-inserted between two polls. */
    if (g_sa.sd_known && (sd.present != g_sa.sd.present || s_sd_event)) {
        g_sa.ent_last_change_cs = s_sd_event ? s_sd_event_cs : now;
    }
    s_sd_event = false;
    g_sa.sd = sd;
    g_sa.sd_known = true;
    g_sa.ftp = ftp;
    g_sa.display = disp;
    g_sa.mem = mem;
    if (have_path) {
        memcpy(g_sa.image_path, path, sizeof(g_sa.image_path));
        g_sa.image_path[sizeof(g_sa.image_path) - 1] = 0;
    }
    g_sa.audio_state = audio;
    sa_unlock();
    s_tick++;
}
