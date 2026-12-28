// Audio MCP tools (PLAN section 9), mcp_audio.c:
//   audio_status, audio_record_start, audio_record_stop, audio_play (path or base64 data, save_as),
//   audio_pause, audio_resume, audio_stop, audio_set_volume, audio_list_recordings, audio_beep,
//   audio_set_alerts.
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Registers the audio tools with the MCP server (call once at start, after audio_svc_start()).
// On boards without audio (board_caps()->audio false, the GEEK) the tools are still listed,
// marked not available, and every call answers a tool error. Returns the registration result.
esp_err_t mcp_tools_register_audio(void);

#ifdef __cplusplus
}
#endif
