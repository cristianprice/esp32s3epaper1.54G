// JSON nesting-depth pre-scan; see json_depth.h. One pass over the text that only tracks whether
// it is inside a string literal (a backslash escapes the next character, RFC 8259 section 7), so
// brackets inside strings are not counted. A closing bracket without an opener is ignored.
#include "json_depth.h"

bool json_too_deep(const char *text, size_t len, int max)
{
    int depth = 0;
    bool str = false, esc = false;
    for (size_t i = 0; i < len; i++) {
        const char c = text[i];
        if (str) {
            if (esc) {
                esc = false;
            } else if (c == '\\') {
                esc = true;
            } else if (c == '"') {
                str = false;
            }
        } else if (c == '"') {
            str = true;
        } else if (c == '[' || c == '{') {
            if (++depth > max) {
                return true;
            }
        } else if ((c == ']' || c == '}') && depth > 0) {
            depth--;
        }
    }
    return false;
}
