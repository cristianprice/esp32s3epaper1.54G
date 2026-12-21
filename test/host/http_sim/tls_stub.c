// Used when no host mbedTLS build is available: TLS tests are SKIPPED, TLS calls fail.
#include <stdio.h>
#include <string.h>
#include "hs_core.h"

void test_tls(const char *out_dir)
{
    (void)out_dir;
    printf("TLS tests SKIPPED (no host mbedTLS; run `make mbedtls` first)\n");
}

void hs_pem_pair_free(hs_pem_pair_t *p) { hs_free(p->cert); hs_free(p->key); memset(p, 0, sizeof(*p)); }
bool hs_time_valid(time_t now) { return now >= 1735689600; }
int hs_tls_identity(const char *b, bool r, hs_pem_pair_t *o, hs_tls_info_t *i, char *err, size_t n)
{
    (void)b; (void)r;
    memset(o, 0, sizeof(*o));
    memset(i, 0, sizeof(*i));
    snprintf(err, n, "no TLS in this build");
    return HS_ERR_STATE;
}
