/* lwIP SNMP glue (device only): our UDP 161 receive task, the MIB tree registered with lwIP,
 * the SNMPv3 USM callbacks and the dataset dispatch.
 *
 * Receive path: the task pre-parses the community (v2c) or msgUserName (v3, plain text even
 * with privacy) with sa_peek() (fails closed: anything malformed or unknown is dropped), hands
 * the packet to snmp_receive() bound to that version and name (lwIP drops it if its own parse
 * disagrees, see sa_lwip_request_check), and picks the MIB list for that packet:
 *   - device view: lwIP MIB-II groups with our interfaces/ifMIB/entity/entitySensor leaves,
 *     SNMP-FRAMEWORK-MIB, SNMP-USM-MIB and the private MIB. The write community is "" so
 *     lwIP answers every SET with notWritable (snmp_msg.c), including lwIP's own read-write
 *     objects (snmpEnableAuthenTraps, ipForwarding, ...): the real agent is read-only.
 *   - dataset view (snmp_sim, phase 11): one leaf at .1 that forwards to the resolver.
 * Packets are handled one at a time under sa_req_lock(), so switching communities and MIB
 * lists per packet is safe.
 *
 * Task: "snmp_agent" (priority 5, no affinity), 10 KB stack in PSRAM (CMakeLists.txt sets
 * SNMP_AGENT_TASK_STACK; -DSNMP_AGENT_STACK_INTERNAL=1 is the fallback for an internal stack).
 * It also runs the 1 s poll (sa_poll.c) off the 1 s receive timeout. It never writes flash or
 * NVS. Buffers: the packet copy and the lwIP system strings and value buffer are PSRAM
 * allocations made by snmp_agent_start; lwIP's request struct sits on this task's stack.
 * Nothing here depends on the board. */
#include <string.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "lwip/api.h"
#include "lwip/apps/snmp.h"
#include "lwip/apps/snmp_core.h"
#include "lwip/apps/snmp_mib2.h"
#include "lwip/apps/snmp_scalar.h"
#include "lwip/apps/snmp_snmpv2_framework.h"
#include "lwip/apps/snmp_snmpv2_usm.h"
#include "lwip/apps/snmp_threadsync.h"
#include "lwip/apps/snmpv3.h"
#include "lwip/netif.h"
#include "lwip/udp.h"
#include "sa_ber.h"
#include "sa_internal.h"
#include "snmp_core_priv.h"
#include "snmp_msg.h"

#if !LWIP_SNMP || !LWIP_SNMP_V3 || !SNMP_USE_NETCONN || !LWIP_SNMP_CONFIGURE_VERSIONS
#error "snmp_agent: lwIP SNMP options missing (see components/snmp_agent/CMakeLists.txt)"
#endif
#if !MIB2_STATS
#error "snmp_agent: MIB2_STATS=1 must be defined build-wide (root CMakeLists.txt) and CONFIG_LWIP_STATS=y"
#endif
_Static_assert(SNMP_MAX_VALUE_SIZE <= SNMP_AGENT_VALUE_MAX, "lwIP value buffer larger than snmp_agent_value_t");
_Static_assert(SNMP_MAX_OBJ_ID_LEN <= SA_OID_MAX, "OID length");

static const char *TAG = "snmp_agent";

#ifndef SNMP_AGENT_TASK_STACK
#define SNMP_AGENT_TASK_STACK 8192
#endif
#ifndef SNMP_AGENT_TASK_PRIO
#define SNMP_AGENT_TASK_PRIO 5
#endif
#define RX_COPY_MAX 1500
#define SA_NODE_LEAF 0x20   /* our own leaf node type: lwIP treats every non-tree node as a leaf */

/* lwIP MIB-II group roots (defined in the lwIP sources, not exported by a header) */
extern const struct snmp_scalar_array_node snmp_mib2_snmp_root;
extern const struct snmp_tree_node snmp_mib2_udp_root;
extern const struct snmp_tree_node snmp_mib2_tcp_root;
extern const struct snmp_scalar_array_node snmp_mib2_icmp_root;
extern const struct snmp_scalar_array_node snmp_mib2_system_node;
extern const struct snmp_tree_node snmp_mib2_at_root;
extern const struct snmp_tree_node snmp_mib2_ip_root;

static struct netconn *s_conn;
static uint8_t *s_rx;                 /* packet copy for peeking (PSRAM) */
static uint32_t s_applied = UINT32_MAX;
/* read community (validated: 1..32 printable characters); set by apply_config() before the
 * first packet. No placeholder value: lwIP would compare on-wire bytes with it. */
static char s_comm[SNMP_AGENT_NAME_MAX + 1];
/* system group strings lwIP reads (PSRAM, allocated by snmp_agent_start) */
typedef struct {
    u8_t descr[160], name[SNMP_AGENT_SYS_STR_MAX + 1], contact[SNMP_AGENT_SYS_STR_MAX + 1],
        loc[SNMP_AGENT_SYS_STR_MAX + 1];
    sa_val_t val;   /* value of the current varbind: SNMP task, or a holder of sa_req_lock() */
} sa_bufs_t;
static sa_bufs_t *s_b;
static u16_t s_sysdescr_len, s_sysname_len, s_syscontact_len, s_sysloc_len;
/* written at start, read by lwIP in the SNMP task: PSRAM .bss (audit L8) */
EXT_RAM_BSS_ATTR static struct snmp_obj_id s_dev_oid;
EXT_RAM_BSS_ATTR static u32_t s_priv_base[SA_OID_MAX];
static char s_eid[SNMP_AGENT_ENGINE_ID_MAX];
static u8_t s_eid_len;

/* dataset of the packet being processed */
static char s_ds_name[SNMP_AGENT_NAME_MAX + 1];
static bool s_ds_rw;
static const snmp_agent_dataset_ops_t *s_ds_ops;

#define s_val (s_b->val)

/* ------------------------------------------------------------------ our modules as lwIP leaves */

/* The agent module whose base OID is exactly the leaf's root (lwIP passes the OID of the leaf
 * node, the instance OID is below it). */
static const sa_mib_module_t *module_for(const u32_t *root, u8_t len)
{
    const sa_mib_module_t *mods[8];
    size_t n = sa_mib_modules(mods, 8);
    for (size_t i = 0; i < n; i++) {
        if (mods[i]->base.len == len && !memcmp(mods[i]->base.v, root, len * 4u)) {
            return mods[i];
        }
    }
    return NULL;
}

/* lwIP reads the value after get_instance: read it again (the state may have changed in
 * between) and refuse a type change from the type get_instance reported. */
static s16_t leaf_get_value(struct snmp_node_instance *ni, void *value)
{
    const sa_mib_module_t *m = ni->reference.const_ptr;
    if (!m || !sa_mib_get(m, ni->instance_oid.id, ni->instance_oid.len, &s_val) || s_val.type != ni->asn1_type) {
        return -1;
    }
    u16_t n = s_val.len > SNMP_MAX_VALUE_SIZE ? SNMP_MAX_VALUE_SIZE : s_val.len;
    memcpy(value, s_val.v.bytes, n);
    return (s16_t)n;
}

static void leaf_fill(struct snmp_node_instance *ni, const sa_mib_module_t *m)
{
    ni->asn1_type = s_val.type;
    ni->access = SNMP_NODE_INSTANCE_READ_ONLY;
    ni->get_value = leaf_get_value;
    ni->set_test = NULL;
    ni->set_value = NULL;
    ni->release_instance = NULL;
    ni->reference.const_ptr = m;
}

static snmp_err_t leaf_get_instance(const u32_t *root, u8_t root_len, struct snmp_node_instance *ni)
{
    const sa_mib_module_t *m = module_for(root, root_len);
    if (!m || !sa_mib_get(m, ni->instance_oid.id, ni->instance_oid.len, &s_val)) {
        return SNMP_ERR_NOSUCHINSTANCE;
    }
    leaf_fill(ni, m);
    return SNMP_ERR_NOERROR;
}

static snmp_err_t leaf_get_next_instance(const u32_t *root, u8_t root_len, struct snmp_node_instance *ni)
{
    const sa_mib_module_t *m = module_for(root, root_len);
    sa_oid_t next;
    if (!m || !sa_mib_next(m, ni->instance_oid.id, ni->instance_oid.len, &next, &s_val) ||
        root_len + next.len > SNMP_MAX_OBJ_ID_LEN) {
        return SNMP_ERR_NOSUCHINSTANCE;
    }
    snmp_oid_assign(&ni->instance_oid, next.v, next.len);
    leaf_fill(ni, m);
    return SNMP_ERR_NOERROR;
}

/* One lwIP leaf node per agent module; lwIP hands it the whole instance OID below the arc and
 * the generic MIB engine (sa_mib.c) does the rest. */
#define SA_LEAF(name, arc) \
    static const struct snmp_leaf_node name = { .node = { SA_NODE_LEAF, arc }, \
                                                .get_instance = leaf_get_instance, \
                                                .get_next_instance = leaf_get_next_instance }
SA_LEAF(s_if_leaf, 2);
SA_LEAF(s_ifmib_leaf, 31);
SA_LEAF(s_entity_leaf, 47);
SA_LEAF(s_sensor_leaf, 99);
SA_LEAF(s_priv_leaf, 0);   /* its own MIB with the enterprise base, set by apply_config() */

/* mib-2 with our interfaces group instead of lwIP's (ascending arcs) */
static const struct snmp_node *const s_mib2_nodes[] = {
    &snmp_mib2_system_node.node.node,
    &s_if_leaf.node,
    &snmp_mib2_at_root.node,
    &snmp_mib2_ip_root.node,
    &snmp_mib2_icmp_root.node.node,
    &snmp_mib2_tcp_root.node,
    &snmp_mib2_udp_root.node,
    &snmp_mib2_snmp_root.node.node,
    &s_ifmib_leaf.node,
    &s_entity_leaf.node,
    &s_sensor_leaf.node,
};
static const struct snmp_tree_node s_mib2_root = SNMP_CREATE_TREE_NODE(1, s_mib2_nodes);
static const u32_t s_mib2_base[] = { 1, 3, 6, 1, 2, 1 };
static const struct snmp_mib s_mib2 = SNMP_MIB_CREATE(s_mib2_base, &s_mib2_root.node);
static struct snmp_mib s_priv_mib = { .base_oid = s_priv_base, .base_oid_len = 0, .root_node = &s_priv_leaf.node };
static const struct snmp_mib *s_dev_mibs[] = { &s_mib2, &snmpframeworkmib, &snmpusmmib, &s_priv_mib };

/* lwIP's ifTable is replaced, but snmp_mib2.c still references its root */
const struct snmp_tree_node snmp_mib2_interface_root = { { SNMP_NODE_TREE, 2 }, 0, NULL };

/* ip group index columns (ipAdEntIfIndex, ipRouteIfIndex, ipNetToMediaIfIndex) use our ifIndex
 * instead of lwIP's netif number, which changes on every mode switch (linked with
 * -Wl,--wrap=netif_to_num). Loopback and unknown netifs give 0. */
u8_t __wrap_netif_to_num(const struct netif *netif)
{
    return (u8_t)sa_port_netif_ifindex(netif);
}

/* ------------------------------------------------------------------ dataset leaf at .1 */

static const u32_t s_ds_base[] = { 1 };

/* Dataset result -> lwIP error for SETs: a missing object cannot be created (noCreation). */
static snmp_err_t ds_err(snmp_agent_ds_result_t r)
{
    switch (r) {
    case SNMP_AGENT_DS_OK: return SNMP_ERR_NOERROR;
    case SNMP_AGENT_DS_NO_SUCH: return SNMP_ERR_NOCREATION;
    case SNMP_AGENT_DS_NOT_WRITABLE: return SNMP_ERR_NOTWRITABLE;
    case SNMP_AGENT_DS_WRONG_TYPE: return SNMP_ERR_WRONGTYPE;
    case SNMP_AGENT_DS_WRONG_VALUE: return SNMP_ERR_WRONGVALUE;
    case SNMP_AGENT_DS_NO_CREATION: return SNMP_ERR_NOCREATION;
    default: return SNMP_ERR_GENERROR;
    }
}

/* The dataset MIB is based at .1 with the leaf arc 1, so the full OID is 1 + the instance. */
static size_t ds_full(const struct snmp_node_instance *ni, uint32_t *full)
{
    full[0] = 1;
    memcpy(full + 1, ni->instance_oid.id, ni->instance_oid.len * 4u);
    return ni->instance_oid.len + 1u;
}

static s16_t ds_get_value(struct snmp_node_instance *ni, void *value)
{
    uint32_t full[SA_OID_MAX + 1];
    size_t n = ds_full(ni, full);
    if (s_ds_ops->get(s_ds_name, full, n, &s_val, s_ds_ops->ctx) != SNMP_AGENT_DS_OK || s_val.type != ni->asn1_type) {
        return -1;
    }
    u16_t l = s_val.len > SNMP_MAX_VALUE_SIZE ? SNMP_MAX_VALUE_SIZE : s_val.len;
    memcpy(value, s_val.v.bytes, l);
    return (s16_t)l;
}

static void ds_value(struct snmp_node_instance *ni, u16_t len, const void *value, sa_val_t *v)
{
    v->type = ni->asn1_type;
    v->len = len > SNMP_AGENT_VALUE_MAX ? SNMP_AGENT_VALUE_MAX : len;
    memcpy(v->v.bytes, value, v->len);
}

static snmp_err_t ds_set_test(struct snmp_node_instance *ni, u16_t len, void *value)
{
    if (!s_ds_rw || !s_ds_ops->set_test) {
        return SNMP_ERR_NOTWRITABLE;   /* v3 user with access ro */
    }
    uint32_t full[SA_OID_MAX + 1];
    size_t n = ds_full(ni, full);
    ds_value(ni, len, value, &s_val);
    return ds_err(s_ds_ops->set_test(s_ds_name, full, n, &s_val, s_ds_ops->ctx));
}

/* Commit phase: set_test already accepted the value, so a failure here is commitFailed. */
static snmp_err_t ds_set_value(struct snmp_node_instance *ni, u16_t len, void *value)
{
    if (!s_ds_rw || !s_ds_ops->set) {
        return SNMP_ERR_NOTWRITABLE;
    }
    uint32_t full[SA_OID_MAX + 1];
    size_t n = ds_full(ni, full);
    ds_value(ni, len, value, &s_val);
    return s_ds_ops->set(s_ds_name, full, n, &s_val, s_ds_ops->ctx) == SNMP_AGENT_DS_OK ? SNMP_ERR_NOERROR
                                                                                         : SNMP_ERR_COMMITFAILED;
}

static void ds_fill(struct snmp_node_instance *ni)
{
    ni->asn1_type = s_val.type;
    ni->access = SNMP_NODE_INSTANCE_READ_WRITE;   /* the dataset decides in set_test */
    ni->get_value = ds_get_value;
    ni->set_test = ds_set_test;
    ni->set_value = ds_set_value;
    ni->release_instance = NULL;
}

static snmp_err_t ds_get_instance(const u32_t *root, u8_t root_len, struct snmp_node_instance *ni)
{
    (void)root;
    (void)root_len;
    uint32_t full[SA_OID_MAX + 1];
    size_t n = ds_full(ni, full);
    if (!s_ds_ops || s_ds_ops->get(s_ds_name, full, n, &s_val, s_ds_ops->ctx) != SNMP_AGENT_DS_OK) {
        return SNMP_ERR_NOSUCHINSTANCE;
    }
    ds_fill(ni);
    return SNMP_ERR_NOERROR;
}

static snmp_err_t ds_get_next_instance(const u32_t *root, u8_t root_len, struct snmp_node_instance *ni)
{
    (void)root;
    (void)root_len;
    uint32_t full[SA_OID_MAX + 1], next[SNMP_MAX_OBJ_ID_LEN];
    size_t n = ds_full(ni, full), nl = SNMP_MAX_OBJ_ID_LEN;
    if (!s_ds_ops || !s_ds_ops->next ||
        s_ds_ops->next(s_ds_name, full, n, next, &nl, &s_val, s_ds_ops->ctx) != SNMP_AGENT_DS_OK || nl < 2 ||
        nl > SNMP_MAX_OBJ_ID_LEN || next[0] != 1) {
        return SNMP_ERR_NOSUCHINSTANCE;
    }
    snmp_oid_assign(&ni->instance_oid, next + 1, (u8_t)(nl - 1));
    ds_fill(ni);
    return SNMP_ERR_NOERROR;
}

static const struct snmp_leaf_node s_ds_leaf = { .node = { SA_NODE_LEAF, 1 },
                                                 .get_instance = ds_get_instance,
                                                 .get_next_instance = ds_get_next_instance };
static const struct snmp_mib s_ds_mib = SNMP_MIB_CREATE(s_ds_base, &s_ds_leaf.node);
static const struct snmp_mib *s_ds_mibs[] = { &s_ds_mib };

/* ------------------------------------------------------------------ SNMPv3 USM callbacks
 * lwIP's snmpv3.h interface, called from snmp_receive() in the SNMP task: engine ID, boots and
 * time come from the agent state, users from the agent's user table (read-only to lwIP). */

void snmpv3_get_engine_id(const char **id, u8_t *len)
{
    *id = s_eid;
    *len = s_eid_len;
}

err_t snmpv3_set_engine_id(const char *id, u8_t len)
{
    (void)id;
    (void)len;
    return ERR_VAL;   /* configured through the API only */
}

u32_t snmpv3_get_engine_boots(void)
{
    return g_sa.boots;
}

void snmpv3_set_engine_boots(u32_t boots)
{
    /* lwIP calls this when snmpEngineTime reaches its maximum; sa_engine_time() already wraps
     * before that (68 years), so in practice unused. Kept in RAM. */
    sa_lock();
    g_sa.boots = boots;
    sa_unlock();
}

u32_t snmpv3_get_engine_time(void)
{
    return sa_engine_time();
}

void snmpv3_reset_engine_time(void)
{
    sa_lock();
    g_sa.time_offset_s = sa_now_us() / 1000000;
    sa_unlock();
}

/* Usable, and the name also fits the engine ID lwIP is using for this packet (s_eid_len, the
 * applied copy): the configured one may change between apply_config() and the usmUserTable
 * walk (H6). sa_lock() held. */
static bool lwip_user_ok(const sa_user_t *u)
{
    return sa_user_usable(u) && sa_user_name_fits(strnlen(u->name, sizeof(u->name)), s_eid_len);
}

static const sa_user_t *usable_user(const char *name)
{
    const sa_user_t *u = sa_user_find(name);
    return (u && lwip_user_ok(u)) ? u : NULL;
}

/* Keys of a usable user (keys localized to the current engine ID, name fits); ERR_VAL makes lwIP
 * answer unknownUserName. */
err_t snmpv3_get_user(const char *username, snmpv3_auth_algo_t *auth_algo, u8_t *auth_key,
                      snmpv3_priv_algo_t *priv_algo, u8_t *priv_key)
{
    err_t err = ERR_VAL;
    sa_lock();
    const sa_user_t *u = username ? usable_user(username) : NULL;
    if (u) {
        if (auth_algo) {
            *auth_algo = u->auth == SNMP_AGENT_AUTH_MD5 ? SNMP_V3_AUTH_ALGO_MD5
                       : u->auth == SNMP_AGENT_AUTH_SHA ? SNMP_V3_AUTH_ALGO_SHA
                                                         : SNMP_V3_AUTH_ALGO_INVAL;
        }
        if (auth_key) {
            memcpy(auth_key, u->auth_key, 20);
        }
        if (priv_algo) {
            *priv_algo = u->priv == SNMP_AGENT_PRIV_DES ? SNMP_V3_PRIV_ALGO_DES
                       : u->priv == SNMP_AGENT_PRIV_AES ? SNMP_V3_PRIV_ALGO_AES
                                                         : SNMP_V3_PRIV_ALGO_INVAL;
        }
        if (priv_key) {
            memcpy(priv_key, u->priv_key, 20);
        }
        err = ERR_OK;
    }
    sa_unlock();
    return err;
}

u8_t snmpv3_get_amount_of_users(void)
{
    u8_t n = 0;
    sa_lock();
    for (int i = 0; i < SNMP_AGENT_MAX_USERS; i++) {
        n += g_sa.users[i].used && lwip_user_ok(&g_sa.users[i]);
    }
    sa_unlock();
    return n;
}

err_t snmpv3_get_user_storagetype(const char *username, snmpv3_user_storagetype_t *type)
{
    sa_lock();
    bool ok = username && usable_user(username);
    sa_unlock();
    if (!ok) {
        return ERR_VAL;
    }
    *type = SNMP_V3_USER_STORAGETYPE_READONLY;
    return ERR_OK;
}

err_t snmpv3_get_username(char *username, u8_t index)
{
    err_t err = ERR_VAL;
    u8_t k = 0;
    sa_lock();
    for (int i = 0; i < SNMP_AGENT_MAX_USERS; i++) {
        const sa_user_t *u = &g_sa.users[i];
        if (u->used && lwip_user_ok(u) && k++ == index) {
            /* lwIP's buffer is char username[32] (snmp_snmpv2_usm.c); usable names are shorter */
            snprintf(username, 32, "%s", u->name);
            err = ERR_OK;
            break;
        }
    }
    sa_unlock();
    return err;
}

/* ------------------------------------------------------------------ transport (replaces snmp_netconn.c) */

/* lwIP's transport hooks; the agent owns the netconn (snmp_netconn.c is not built). */
err_t snmp_sendto(void *handle, struct pbuf *p, const ip_addr_t *dst, u16_t port)
{
    struct netbuf buf;
    memset(&buf, 0, sizeof(buf));
    buf.p = p;
    return netconn_sendto((struct netconn *)handle, &buf, dst, port);
}

u8_t snmp_get_local_ip_for_dst(void *handle, const ip_addr_t *dst, ip_addr_t *result)
{
    struct netconn *conn = (struct netconn *)handle;
    struct netif *dst_if;
    const ip_addr_t *dst_ip;
    LWIP_UNUSED_ARG(conn);
    ip_route_get_local_ip(&conn->pcb.udp->local_ip, dst, dst_if, dst_ip);
    if (dst_if && dst_ip) {
        ip_addr_copy(*result, *dst_ip);
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ configuration */

static void copy_os(u8_t *dst, u16_t *len, size_t cap, const char *src)
{
    size_t n = strlen(src);
    if (n > cap - 1) {
        n = cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = 0;
    *len = (u16_t)n;
}

/* Applies a changed configuration to lwIP. Caller holds sa_req_lock(). */
static void apply_config(void)
{
    sa_lock();
    if (g_sa.cfg_version == s_applied) {
        sa_unlock();
        return;
    }
    s_applied = g_sa.cfg_version;
    snmp_v1_enable(0);
    snmp_v2c_enable(g_sa.cfg.v2c_enabled);
    snmp_v3_enable(g_sa.cfg.v3_enabled);
    snprintf(s_comm, sizeof(s_comm), "%s", g_sa.cfg.community);
    copy_os(s_b->descr, &s_sysdescr_len, sizeof(s_b->descr), g_sa.sys_descr);
    copy_os(s_b->name, &s_sysname_len, sizeof(s_b->name), g_sa.cfg.sys_name);
    copy_os(s_b->contact, &s_syscontact_len, sizeof(s_b->contact), g_sa.cfg.sys_contact);
    copy_os(s_b->loc, &s_sysloc_len, sizeof(s_b->loc), g_sa.cfg.sys_location);
    memcpy(s_eid, g_sa.eid, g_sa.eid_len);
    s_eid_len = g_sa.eid_len;
    /* sysObjectID = <enterprise>.1.1 */
    u8_t n = g_sa.enterprise.len;
    if (n + 2u <= SNMP_MAX_OBJ_ID_LEN) {
        memcpy(s_dev_oid.id, g_sa.enterprise.v, n * 4u);
        s_dev_oid.id[n] = 1;
        s_dev_oid.id[n + 1] = 1;
        s_dev_oid.len = (u8_t)(n + 2);
    }
    memcpy(s_priv_base, sa_mod_private.base.v, sa_mod_private.base.len * 4u);
    s_priv_mib.base_oid_len = sa_mod_private.base.len;
    sa_unlock();
    snmp_set_device_enterprise_oid(&s_dev_oid);
    snmp_set_mibs(s_dev_mibs, (u8_t)LWIP_ARRAYSIZE(s_dev_mibs));
}

/* ------------------------------------------------------------------ receive task */

/* Security (review H1): the request lwIP may process, as chosen by the pre-parse. lwIP's
 * parser calls sa_lwip_request_check() (SNMP_MSG_REQUEST_CHECK in lwip_patched/snmp_msg.c)
 * with the version and community/user it decoded itself; anything else is dropped there.
 * Disarmed (version -1) outside snmp_receive(). */
static int s_bind_ver = -1;
static char s_bind_name[SNMP_AGENT_NAME_MAX + 1];

/* Agent counters live in g_sa and are bumped under sa_lock. */
static void count(uint32_t *c)
{
    sa_lock();
    (*c)++;
    sa_unlock();
}

u8_t sa_lwip_request_check(u8_t version, const char *name)
{
    if (s_bind_ver >= 0 && version == s_bind_ver && name && !strcmp(name, s_bind_name)) {
        return 1;
    }
    count(&g_sa.ctr.dropped);
    ESP_LOGD(TAG, "dropped a request that lwIP and the pre-parse read differently");
    return 0;
}

/* Hands the packet to lwIP, bound to the version and name the access decision was made for. */
static void receive_bound(struct netbuf *nb, const sa_peek_t *pk)
{
    s_bind_ver = pk->ver;
    snprintf(s_bind_name, sizeof(s_bind_name), "%s", pk->name);
    snmp_receive(s_conn, nb->p, &nb->addr, nb->port);
    s_bind_ver = -1;
    s_bind_name[0] = 0;
}

/* Fail closed: a packet is served only when the pre-parse accepts it and its community or
 * user maps to a view; everything else is dropped and counted. */
static void handle(struct netbuf *nb)
{
    sa_req_lock();
    apply_config();
    sa_peek_t pk = { .ver = -1 };
    struct pbuf *p = nb->p;
    bool fits = p && p->tot_len <= RX_COPY_MAX;
    if (!fits || !sa_peek(s_rx, pbuf_copy_partial(p, s_rx, RX_COPY_MAX, 0), &pk)) {
        snmp_stats.inpkts++;
        if (pk.ver == -2) {
            snmp_stats.inbadversions++;
        } else {
            snmp_stats.inasnparseerrs++;
        }
        count(&g_sa.ctr.dropped);
        sa_req_unlock();
        return;
    }
    const snmp_agent_dataset_ops_t *ops = sa_dataset_ops();
    char ds[SNMP_AGENT_NAME_MAX + 1] = "";
    bool rw = false, drop = false;
    if (pk.ver == SA_PEEK_V2C) {
        if (!strcmp(pk.name, s_comm)) {
            /* device view, read-only */
        } else if (sa_validate_name(pk.name, SNMP_AGENT_NAME_MAX) && ops && ops->exists &&
                   ops->exists(pk.name, ops->ctx)) {
            snprintf(ds, sizeof(ds), "%s", pk.name);
            rw = true;   /* the dataset decides per object in set_test */
        } else {
            /* unknown community: counted as lwIP would, never handed to lwIP */
            snmp_stats.inpkts++;
            snmp_stats.inbadcommunitynames++;
            drop = true;
        }
    } else if (pk.name[0]) {
        /* v3: the user's view and rights; lwIP authenticates this same user (bound above).
         * An unknown user goes to the read-only device view, where lwIP answers with the
         * unknownUserName report. */
        char view[SNMP_AGENT_NAME_MAX + 1] = "";
        sa_lock();
        const sa_user_t *u = usable_user(pk.name);
        if (u && u->view[0] && strcmp(u->view, SNMP_AGENT_VIEW_DEVICE)) {
            snprintf(view, sizeof(view), "%s", u->view);
            rw = u->rw;
        }
        sa_unlock();
        if (view[0]) {
            if (ops && ops->exists && ops->exists(view, ops->ctx)) {
                snprintf(ds, sizeof(ds), "%s", view);
            } else {
                drop = true;   /* dataset view without that dataset: no answer */
            }
        }
    }
    if (!drop && ds[0] && ops->prepare && !ops->prepare(ds, ops->ctx)) {
        drop = true;
    }
    if (drop) {
        count(&g_sa.ctr.dropped);
    } else if (ds[0]) {
        count(&g_sa.ctr.requests_dataset);
        snprintf(s_ds_name, sizeof(s_ds_name), "%s", ds);
        s_ds_rw = rw;
        s_ds_ops = ops;
        /* v3 copies the read community into the request, so any value works there; the
         * binding keeps a v2c frame from ever being compared with it */
        snmp_set_community(s_ds_name);
        snmp_set_community_write(s_ds_name);
        snmp_set_mibs(s_ds_mibs, 1);
        receive_bound(nb, &pk);
        snmp_set_mibs(s_dev_mibs, (u8_t)LWIP_ARRAYSIZE(s_dev_mibs));
        snmp_set_community(s_comm);
        snmp_set_community_write("");
        s_ds_name[0] = 0;
        s_ds_rw = false;
        s_ds_ops = NULL;
    } else {
        count(&g_sa.ctr.requests_device);
        snmp_set_community(s_comm);
        snmp_set_community_write("");   /* read-only: every SET answers notWritable */
        receive_bound(nb, &pk);
    }
    sa_req_unlock();
}

/* The SNMP task: one request at a time; the 1 s receive timeout also paces the poll. */
static void snmp_task(void *arg)
{
    (void)arg;
    int64_t last_poll = sa_now_us();
    for (;;) {
        struct netbuf *nb = NULL;
        err_t e = netconn_recv(s_conn, &nb);
        if (e == ERR_OK && nb) {
            handle(nb);
            netbuf_delete(nb);
        } else if (e != ERR_TIMEOUT && e != ERR_WOULDBLOCK) {
            sa_sleep_ms(10);   /* an error other than the 1 s receive timeout: no busy loop (audit L11) */
        }
        int64_t now = sa_now_us();
        if (now - last_poll >= 1000000) {
            last_poll = now;
            sa_poll_once();
        }
    }
}

/* Called once from app_main after snmp_agent_init(): lwIP setup, first poll (also registers the
 * netif hook through the tcpip thread), UDP 161 netconn, then the task. */
esp_err_t snmp_agent_start(void)
{
    if (!g_sa.initialised) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_conn) {
        return ESP_OK;
    }
    s_rx = sa_malloc_big(RX_COPY_MAX);
    s_b = sa_calloc_big(1, sizeof(*s_b));
    if (!s_rx || !s_b) {
        return ESP_ERR_NO_MEM;
    }
    snmp_threadsync_init(&snmp_mib2_lwip_locks, snmp_mib2_lwip_synchronizer);
    snmp_mib2_set_sysdescr(s_b->descr, &s_sysdescr_len);
    snmp_mib2_set_sysname_readonly(s_b->name, &s_sysname_len);
    snmp_mib2_set_syscontact_readonly(s_b->contact, &s_syscontact_len);
    snmp_mib2_set_syslocation_readonly(s_b->loc, &s_sysloc_len);
    snmp_set_auth_traps_enabled(0);   /* traps only on request */
    snmp_set_community_write("");
    sa_req_lock();
    apply_config();
    sa_req_unlock();

    esp_err_t err = (esp_err_t)sa_port_start();
    if (err != ESP_OK) {
        return err;
    }
    sa_poll_once();

    struct netconn *c = netconn_new(NETCONN_UDP);
    if (!c) {
        return ESP_ERR_NO_MEM;
    }
    if (netconn_bind(c, IP4_ADDR_ANY, SNMP_AGENT_PORT) != ERR_OK) {
        netconn_delete(c);
        ESP_LOGE(TAG, "cannot bind UDP %d", SNMP_AGENT_PORT);
        return ESP_FAIL;
    }
    netconn_set_recvtimeout(c, 1000);
    s_conn = c;
    snmp_traps_handle = c;
    /* Stack in PSRAM: this task never writes flash or NVS (the boots counter and every
     * configuration change are saved by the callers of the API). */
#if SNMP_AGENT_STACK_INTERNAL
    BaseType_t ok = xTaskCreate(snmp_task, "snmp_agent", SNMP_AGENT_TASK_STACK, NULL, SNMP_AGENT_TASK_PRIO, NULL);
#else
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(snmp_task, "snmp_agent", SNMP_AGENT_TASK_STACK, NULL,
                                                    SNMP_AGENT_TASK_PRIO, NULL, tskNO_AFFINITY, MALLOC_CAP_SPIRAM);
#endif
    if (ok != pdPASS) {
        netconn_delete(c);
        s_conn = NULL;
        return ESP_ERR_NO_MEM;
    }
    snmp_agent_engine_t e;
    snmp_agent_get_engine(&e);
    ESP_LOGI(TAG, "listening on UDP %d (v2c %s, v3 %s), engine %s boots %u", SNMP_AGENT_PORT,
             g_sa.cfg.v2c_enabled ? "on" : "off", g_sa.cfg.v3_enabled ? "on" : "off", e.id_hex, (unsigned)e.boots);
    return ESP_OK;
}

/* ------------------------------------------------------------------ reads for traps and REST */

/* Any task (trap worker, API callers): takes sa_req_lock, so it waits for a packet in progress
 * and always sees the device MIBs (handle() restores them before it unlocks). */
bool snmp_agent_read_oid(const uint32_t *oid, size_t len, snmp_agent_value_t *out)
{
    if (!oid || !len || len > SNMP_MAX_OBJ_ID_LEN || !s_conn) {
        return false;
    }
    bool ok = false;
    struct snmp_node_instance ni;
    memset(&ni, 0, sizeof(ni));
    sa_req_lock();
    apply_config();
    if (snmp_get_node_instance_from_oid(oid, (u8_t)len, &ni) == SNMP_ERR_NOERROR) {
        if ((ni.access & SNMP_NODE_INSTANCE_ACCESS_READ) && ni.get_value) {
            s16_t l = ni.get_value(&ni, out->v.bytes);   /* writes at most SNMP_MAX_VALUE_SIZE (static assert) */
            u16_t vl = (u16_t)(l & ~SNMP_GET_VALUE_RAW_DATA);
            if (l >= 0 && vl <= SNMP_MAX_VALUE_SIZE) {
                out->type = ni.asn1_type;
                out->len = vl;
                ok = true;
            }
        }
        if (ni.release_instance) {
            ni.release_instance(&ni);
        }
    }
    sa_req_unlock();
    return ok;
}

/* ------------------------------------------------------------------ counters */

/* Called by the trap path, outside the SNMP task: a plain increment of a statistics counter. */
void sa_lwip_count_trap(void)
{
    snmp_stats.outtraps++;
}

void sa_lwip_counters(snmp_agent_counters_t *c)
{
    const struct snmp_statistics *s = &snmp_stats;
    c->in_pkts = s->inpkts;
    c->out_pkts = s->outpkts;
    c->in_bad_versions = s->inbadversions;
    c->in_bad_community_names = s->inbadcommunitynames;
    c->in_asn_parse_errs = s->inasnparseerrs;
    c->in_get_requests = s->ingetrequests;
    c->in_get_nexts = s->ingetnexts;
    c->in_set_requests = s->insetrequests;
    c->out_get_responses = s->outgetresponses;
    c->out_traps = s->outtraps;
    c->out_no_such_names = s->outnosuchnames;
    c->out_gen_errs = s->outgenerrs;
    c->in_total_req_vars = s->intotalreqvars;
    c->usm_unsupported_sec_levels = s->unsupportedseclevels;
    c->usm_not_in_time_windows = s->notintimewindows;
    c->usm_unknown_user_names = s->unknownusernames;
    c->usm_unknown_engine_ids = s->unknownengineids;
    c->usm_wrong_digests = s->wrongdigests;
    c->usm_decryption_errors = s->decryptionerrors;
}
