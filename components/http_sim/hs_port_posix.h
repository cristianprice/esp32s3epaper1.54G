// Test controls of the host port (port_posix.c).
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

void hs_posix_set_root(const char *dir);      // folder that acts as the SD card root
void hs_posix_advance_ms(int64_t ms);         // fake monotonic clock
void hs_posix_set_wall(time_t t);             // 0 = real time
void hs_posix_set_card(bool present);         // simulate card removal
void hs_posix_set_ip(const uint8_t *ip);      // NULL = no address
void hs_posix_set_verbose(bool on);
void hs_posix_kv_clear(void);
// Abort on any key/value access (NVS must never be touched on the request path).
void hs_posix_kv_guard(bool on);
