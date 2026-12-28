/* Object names accepted in trap varbind refs: a numeric OID, or "name[.instance]" for the
 * common objects of the real agent (an optional "MODULE::" prefix is ignored). */
#include <string.h>
#include "sa_internal.h"

typedef struct {
    const char *name;
    const char *oid;
} sa_name_t;

static const sa_name_t NAMES[] = {
    { "sysDescr", "1.3.6.1.2.1.1.1" },
    { "sysObjectID", "1.3.6.1.2.1.1.2" },
    { "sysUpTime", "1.3.6.1.2.1.1.3" },
    { "sysContact", "1.3.6.1.2.1.1.4" },
    { "sysName", "1.3.6.1.2.1.1.5" },
    { "sysLocation", "1.3.6.1.2.1.1.6" },
    { "ifNumber", "1.3.6.1.2.1.2.1" },
    { "ifIndex", "1.3.6.1.2.1.2.2.1.1" },
    { "ifDescr", "1.3.6.1.2.1.2.2.1.2" },
    { "ifType", "1.3.6.1.2.1.2.2.1.3" },
    { "ifMtu", "1.3.6.1.2.1.2.2.1.4" },
    { "ifSpeed", "1.3.6.1.2.1.2.2.1.5" },
    { "ifPhysAddress", "1.3.6.1.2.1.2.2.1.6" },
    { "ifAdminStatus", "1.3.6.1.2.1.2.2.1.7" },
    { "ifOperStatus", "1.3.6.1.2.1.2.2.1.8" },
    { "ifLastChange", "1.3.6.1.2.1.2.2.1.9" },
    { "ifInOctets", "1.3.6.1.2.1.2.2.1.10" },
    { "ifInErrors", "1.3.6.1.2.1.2.2.1.14" },
    { "ifOutOctets", "1.3.6.1.2.1.2.2.1.16" },
    { "ifOutErrors", "1.3.6.1.2.1.2.2.1.20" },
    { "ifName", "1.3.6.1.2.1.31.1.1.1.1" },
    { "ifHCInOctets", "1.3.6.1.2.1.31.1.1.1.6" },
    { "ifHCOutOctets", "1.3.6.1.2.1.31.1.1.1.10" },
    { "ifHighSpeed", "1.3.6.1.2.1.31.1.1.1.15" },
    { "ifAlias", "1.3.6.1.2.1.31.1.1.1.18" },
    { "entPhysicalDescr", "1.3.6.1.2.1.47.1.1.1.1.2" },
    { "entPhysicalClass", "1.3.6.1.2.1.47.1.1.1.1.5" },
    { "entPhysicalName", "1.3.6.1.2.1.47.1.1.1.1.7" },
    { "entPhysicalSerialNum", "1.3.6.1.2.1.47.1.1.1.1.11" },
    { "entPhysicalAlias", "1.3.6.1.2.1.47.1.1.1.1.14" },
    { "entPhysicalAssetID", "1.3.6.1.2.1.47.1.1.1.1.15" },
    { "entLastChangeTime", "1.3.6.1.2.1.47.1.4.1" },
    { "entPhySensorType", "1.3.6.1.2.1.99.1.1.1.1" },
    { "entPhySensorScale", "1.3.6.1.2.1.99.1.1.1.2" },
    { "entPhySensorPrecision", "1.3.6.1.2.1.99.1.1.1.3" },
    { "entPhySensorValue", "1.3.6.1.2.1.99.1.1.1.4" },
    { "entPhySensorOperStatus", "1.3.6.1.2.1.99.1.1.1.5" },
    { "entPhySensorUnitsDisplay", "1.3.6.1.2.1.99.1.1.1.6" },
    { "entPhySensorValueTimeStamp", "1.3.6.1.2.1.99.1.1.1.7" },
};

/* "1.3.6..." or ".1.3.6...", or a name from NAMES with an optional ".<instance>" (any number of
 * arcs, appended to the column OID). A name must match whole: "ifIndex" never matches
 * "ifIndexFoo". false for anything else or an OID longer than SA_OID_MAX. */
bool sa_ref_parse(const char *ref, sa_oid_t *out)
{
    if (!ref || !*ref) {
        return false;
    }
    const char *colons = strstr(ref, "::");
    if (colons) {
        ref = colons + 2;
    }
    if (*ref == '.' || (*ref >= '0' && *ref <= '9')) {
        return sa_oid_parse(ref, out);
    }
    for (size_t i = 0; i < SA_ARRAY_LEN(NAMES); i++) {
        size_t n = strlen(NAMES[i].name);
        if (strncmp(ref, NAMES[i].name, n) || (ref[n] && ref[n] != '.')) {
            continue;
        }
        if (!sa_oid_parse(NAMES[i].oid, out)) {
            return false;
        }
        if (!ref[n]) {
            return true;
        }
        sa_oid_t inst;
        if (!sa_oid_parse_suffix(ref + n + 1, &inst)) {
            return false;
        }
        for (int k = 0; k < inst.len; k++) {
            if (!sa_oid_append(out, inst.v[k])) {
                return false;
            }
        }
        return true;
    }
    return false;
}
