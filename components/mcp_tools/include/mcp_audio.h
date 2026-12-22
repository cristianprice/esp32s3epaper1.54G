// Audio MCP tools (PLAN section 9), mcp_audio.c:
//   audio_status, audio_record_start, audio_record_stop, audio_play (path or base64 data, save_as),
//   audio_pause, audio_resume, audio_stop, audio_set_volume, audio_list_recordings, audio_beep,
//   audio_set_alerts.
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t mcp_tools_register_audio(void);

#ifdef __cplusplus
}
#endif
