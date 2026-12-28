// Used when no host mbedTLS build is available: TLS tests are SKIPPED, TLS calls fail.
// The Makefile links this file instead of test_tls.c + hs_tls.c when HAVE_TLS is empty; it provides
// just the hs_tls.c symbols the rest of the core links against.
#include <stdio.h>
#include <string.h>
#include "hs_core.h"

// Stand-in for the TLS test group called from test_http_sim.c main().
void test_tls(const char *out_dir)
{
    (void)out_dir;
    printf("TLS tests SKIPPED (no host mbedTLS; run `make mbedtls` first)\n");
}

// Same behaviour as hs_tls.c: free both PEM buffers and zero the pair.
void hs_pem_pair_free(hs_pem_pair_t *p) { hs_free(p->cert); hs_free(p->key); memset(p, 0, sizeof(*p)); }
// Same threshold as hs_tls.c TIME_MIN (2025-01-01): earlier means the clock is not set.
bool hs_time_valid(time_t now) { return now >= 1735689600; }
// Always fails with HS_ERR_STATE and zeroed outputs: no certificate can be produced without mbedTLS.
int hs_tls_identity(const char *b, bool r, hs_pem_pair_t *o, hs_tls_info_t *i, char *err, size_t n)
{
    (void)b; (void)r;
    memset(o, 0, sizeof(*o));
    memset(i, 0, sizeof(*i));
    snprintf(err, n, "no TLS in this build");
    return HS_ERR_STATE;
}
