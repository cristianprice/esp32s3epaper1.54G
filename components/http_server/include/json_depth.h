// JSON nesting-depth pre-scan (no ESP-IDF dependencies; host-tested in test/host/json_depth).
//
// cJSON parses and frees recursively, one stack frame per nesting level, up to
// CJSON_NESTING_LIMIT (1000). On the 7 KB httpd stack a few hundred '[' overflow it, so
// untrusted bodies are scanned first and refused when they nest deeper than a small limit.
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define JSON_DEPTH_MAX 16   // the deepest legitimate REST or MCP body nests about 6 levels

// True if `text` (len bytes, need not be NUL-terminated) opens more than `max` nested
// arrays/objects at any point. Brackets inside strings (with \" escapes) are ignored; the
// scan stops early once the limit is passed. Malformed JSON is left for the parser.
bool json_too_deep(const char *text, size_t len, int max);

#ifdef __cplusplus
}
#endif
