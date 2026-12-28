/* Host (POSIX) port of the SNMP agent core: fake board state that the unit tests drive. */
#pragma once
#include "sa_port.h"

typedef struct {
    sa_board_t board;
    sa_netif_sample_t netif[2];
    sa_netif_sample_t netif_final[2];   /* consumed by the next poll */
    sa_wifi_t wifi;
    sa_sensors_t sensors;
    sa_battery_t battery;
    sa_sd_t sd;
    sa_ftp_t ftp;
    sa_display_t display;
    sa_mem_t mem;
    bool fake_clock;       /* true: sa_now_us() returns now_us */
    int hash_fail;         /* > 0: that many sa_hash_begin() calls fail (out of memory)... */
    int hash_fail_skip;    /* ...after this many more have succeeded */
    int kv_writes;         /* sa_kv_set() calls */
    int out_traps;         /* sa_lwip_count_trap() calls (snmpOutTraps on the device) */
    int64_t now_us;
} sa_fake_t;

extern sa_fake_t sa_fake;

/* > 0 while sa_malloc_big()/sa_calloc_big() allocate (PSRAM on the device); see test_alloc.c */
extern __thread volatile int sa_posix_big;

void sa_fake_reset(void);           /* default board, fake clock at 0, empty store */
void sa_fake_kv_clear(void);
int sa_fake_kv_count(void);
void sa_fake_advance_ms(int64_t ms);
