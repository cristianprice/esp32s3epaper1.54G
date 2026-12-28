// Host test for components/http_server/json_depth.c.  `make test`
//
// json_too_deep() is the pre-scan that refuses untrusted REST/MCP bodies nesting deeper than
// JSON_DEPTH_MAX before cJSON's recursive parser can overflow the httpd stack (see json_depth.h).
// Built with ASan/UBSan, so an over-read past `len` fails the run. Exit code 1 on any failure.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "json_depth.h"

static int s_fail;   // failed CHECKs (non-fatal)

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            fprintf(stderr, "%s:%d: FAIL %s\n", __FILE__, __LINE__, #cond); \
            s_fail++;                                                     \
        }                                                                 \
    } while (0)

// json_too_deep() on a NUL-terminated string with the production limit.
static bool deep(const char *s)
{
    return json_too_deep(s, strlen(s), JSON_DEPTH_MAX);
}

// n x open, then n x close, alternating '[' and '{"a":'.
static char *nest(int n, bool objects)
{
    char *b = malloc((size_t)n * 6 + 8);
    size_t w = 0;
    for (int i = 0; i < n; i++) {
        if (objects && i % 2) {
            memcpy(b + w, "{\"a\":", 5);
            w += 5;
        } else {
            b[w++] = '[';
        }
    }
    b[w++] = '1';
    for (int i = n - 1; i >= 0; i--) {
        b[w++] = objects && i % 2 ? '}' : ']';
    }
    b[w] = '\0';
    return b;
}

int main(void)
{
    // Limits: exactly JSON_DEPTH_MAX passes, one more fails.
    for (int objects = 0; objects < 2; objects++) {
        char *ok = nest(JSON_DEPTH_MAX, objects);
        char *bad = nest(JSON_DEPTH_MAX + 1, objects);
        char *huge = nest(5000, objects);
        CHECK(!deep(ok));
        CHECK(deep(bad));
        CHECK(deep(huge));
        free(ok);
        free(bad);
        free(huge);
    }
    // Sequential (not nested) containers never add up.
    char seq[4000] = "[";
    for (int i = 0; i < 500; i++) {
        strcat(seq, "[],");
    }
    strcat(seq, "{}]");
    CHECK(!deep(seq));

    // Ordinary bodies.
    CHECK(!deep(""));
    CHECK(!deep("{}"));
    CHECK(!deep("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"x\","
                "\"arguments\":{\"ops\":[{\"type\":\"text\",\"text\":\"hi\"}]}}}"));

    // Brackets inside strings, with escaped quotes and backslashes, do not count.
    CHECK(!deep("{\"s\":\"[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[\"}"));
    CHECK(!deep("{\"s\":\"\\\"[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[\"}"));
    CHECK(!deep("{\"s\":\"\\\\\",\"t\":[1]}"));
    // ...but an escaped backslash ends the escape: the quote after it closes the string.
    CHECK(deep("[\"\\\\\"[[[[[[[[[[[[[[[[[[[[[[[["));
    // Unterminated string: everything after the quote is string content.
    CHECK(!deep("{\"s\":\"[[[[[[[[[[[[[[[[[[[[[[[[[[[[[["));

    // Excess closers cannot bank depth.
    CHECK(deep("]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]][[[[[[[[[[[[[[[[["));
    CHECK(!deep("]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]][[[[[[[[[[[[[[[["));

    // Length-bounded: bytes after `len` are not read (no NUL needed).
    char *bad = nest(JSON_DEPTH_MAX + 1, false);
    CHECK(!json_too_deep(bad, JSON_DEPTH_MAX, JSON_DEPTH_MAX));
    CHECK(json_too_deep(bad, JSON_DEPTH_MAX + 1, JSON_DEPTH_MAX));
    char *exact = malloc(JSON_DEPTH_MAX + 1);  // no terminator: ASan catches an over-read
    memset(exact, '[', JSON_DEPTH_MAX + 1);
    CHECK(json_too_deep(exact, JSON_DEPTH_MAX + 1, JSON_DEPTH_MAX));
    CHECK(!json_too_deep(exact, JSON_DEPTH_MAX, JSON_DEPTH_MAX));
    free(exact);
    free(bad);

    if (s_fail) {
        fprintf(stderr, "%d check(s) failed\n", s_fail);
        return 1;
    }
    printf("json_depth: all checks passed\n");
    return 0;
}
