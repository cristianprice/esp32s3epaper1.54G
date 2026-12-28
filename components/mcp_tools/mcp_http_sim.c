// MCP tools of the HTTP(S) simulator (PLAN 13.3). Each one maps to an api_http_sim()
// operation, the same code the REST endpoints /api/sim/http/... use.
#include <string.h>
#include "device_api.h"
#include "mcp_tools.h"

// api_http_sim() answers an HTTP status like the REST route: 200 gives the JSON result, any
// other status a tool error carrying its message.
static esp_err_t run(const char *op, const cJSON *args, mcp_result_t *res)
{
    char err[200];
    cJSON *out;
    if (api_http_sim(op, args, &out, err, sizeof err) != 200) {
        return mcp_result_error(res, "%s", err);
    }
    mcp_result_json(res, out);
    return ESP_OK;
}

static esp_err_t t_status(const cJSON *a, mcp_result_t *r) { return run("status", a, r); }
static esp_err_t t_select(const cJSON *a, mcp_result_t *r) { return run("profile", a, r); }
static esp_err_t t_list(const cJSON *a, mcp_result_t *r) { return run("routes", a, r); }
static esp_err_t t_set(const cJSON *a, mcp_result_t *r) { return run("set_route", a, r); }
static esp_err_t t_remove(const cJSON *a, mcp_result_t *r) { return run("remove_route", a, r); }
static esp_err_t t_save(const cJSON *a, mcp_result_t *r) { return run("save", a, r); }
static esp_err_t t_discard(const cJSON *a, mcp_result_t *r) { return run("discard", a, r); }
static esp_err_t t_configure(const cJSON *a, mcp_result_t *r) { return run("config", a, r); }
static esp_err_t t_test(const cJSON *a, mcp_result_t *r) { return run("test", a, r); }

static esp_err_t t_tls(const cJSON *a, mcp_result_t *r)
{
    return run(mcp_arg_bool(a, "regenerate", false) ? "tls_regenerate" : "tls", a, r);
}

#define ROUTE_SCHEMA                                                                                         \
    "{\"type\":\"object\",\"description\":\"A routes.json route\",\"properties\":{"                          \
    "\"method\":{\"type\":\"string\",\"enum\":[\"GET\",\"HEAD\",\"POST\",\"PUT\",\"PATCH\",\"DELETE\","     \
    "\"OPTIONS\",\"*\"]},"                                                                                   \
    "\"path\":{\"type\":\"string\",\"description\":\"Exact (/a/b) or prefix ending in /* (/api/*)\"},"       \
    "\"status\":{\"type\":\"integer\",\"minimum\":200,\"maximum\":599},"                                     \
    "\"headers\":{\"type\":\"object\",\"additionalProperties\":{\"type\":\"string\"}},"                      \
    "\"body\":{\"type\":\"string\",\"description\":\"Inline body, at most 16 KB\"},"                         \
    "\"body_file\":{\"type\":\"string\",\"description\":\"File relative to the profile folder\"},"           \
    "\"content_type\":{\"type\":\"string\"},"                                                                \
    "\"delay_ms\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":60000},"                                   \
    "\"name\":{\"type\":\"string\"}},\"required\":[\"method\",\"path\"]}"

static const mcp_tool_t TOOLS[] = {
    { "http_sim_status",
      "HTTP(S) device simulator (ports 80/443, site from /sdcard/http/<profile>/): active profile, state "
      "(ready, dirty = unsaved route edits, conflict, error, no_profile, no_card), errors and warnings, route "
      "count, listener config and state, TLS source, counters, and the list of profiles on the card.",
      "{\"type\":\"object\",\"properties\":{}}", t_status },
    { "http_sim_select_profile",
      "Makes a profile (folder under /sdcard/http) the active simulated site; saved across reboots. HTTPS "
      "restarts with the profile's tls/ pair if it has one. Refused while the current profile has unsaved "
      "route edits unless force is true (the edits are dropped).",
      "{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"},\"force\":{\"type\":\"boolean\"}},"
      "\"required\":[\"name\"]}",
      t_select },
    { "http_sim_list_routes",
      "Routes of the active profile in match order (first match wins), each with index and hit count, plus "
      "dirty/conflict flags.",
      "{\"type\":\"object\",\"properties\":{}}", t_list },
    { "http_sim_set_route",
      "Adds or replaces a route; applies at once (in RAM) and marks the profile dirty until http_sim_save. "
      "Without index: replaces the route with the same method and path, else appends. With index: replaces "
      "routes[index], or inserts before it when insert is true (index = count appends). Returns the routes "
      "and the route's index.",
      "{\"type\":\"object\",\"properties\":{\"route\":" ROUTE_SCHEMA ","
      "\"index\":{\"type\":\"integer\",\"minimum\":0},\"insert\":{\"type\":\"boolean\"}},\"required\":[\"route\"]}",
      t_set },
    { "http_sim_remove_route",
      "Removes a route by index, or by method and path. Applies at once; save with http_sim_save.",
      "{\"type\":\"object\",\"properties\":{\"index\":{\"type\":\"integer\",\"minimum\":0},"
      "\"method\":{\"type\":\"string\"},\"path\":{\"type\":\"string\"}}}",
      t_remove },
    { "http_sim_save",
      "Writes the edited routes to the profile's routes.json (atomic replace). Fails with a conflict if the "
      "file changed on the card since it was loaded; force overwrites it.",
      "{\"type\":\"object\",\"properties\":{\"force\":{\"type\":\"boolean\"}}}", t_save },
    { "http_sim_discard",
      "Drops unsaved route edits and re-reads routes.json from the card.",
      "{\"type\":\"object\",\"properties\":{}}", t_discard },
    { "http_sim_configure",
      "Enables or disables the simulated HTTP and HTTPS listeners and sets their ports (default 80 and 443; "
      "8080 and 21 belong to other services). Pass only what changes; applied at once and saved.",
      "{\"type\":\"object\",\"properties\":{\"http_enabled\":{\"type\":\"boolean\"},"
      "\"https_enabled\":{\"type\":\"boolean\"},\"http_port\":{\"type\":\"integer\",\"minimum\":1,"
      "\"maximum\":65535},\"https_port\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":65535}}}",
      t_configure },
    { "http_sim_tls_info",
      "HTTPS identity: source (profile tls/ pair or generated device certificate), SHA-256 fingerprint, "
      "validity, subject, SANs and any error (a broken profile pair falls back to the device certificate). "
      "regenerate: true creates a new device certificate (new fingerprint; HTTPS restarts).",
      "{\"type\":\"object\",\"properties\":{\"regenerate\":{\"type\":\"boolean\"}}}", t_tls },
    { "http_sim_test",
      "Runs a request through the simulator without the network and returns status, headers, the matching "
      "route or file and the first max_body bytes of the body (base64 when binary).",
      "{\"type\":\"object\",\"properties\":{\"method\":{\"type\":\"string\"},\"uri\":{\"type\":\"string\","
      "\"description\":\"Path and optional query, e.g. /api/status?x=1\"},\"accept_encoding\":{\"type\":"
      "\"string\"},\"max_body\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":16384}},\"required\":[\"uri\"]}",
      t_test },
};

esp_err_t mcp_tools_register_http_sim(void)
{
    return mcp_tools_register_array(TOOLS, sizeof TOOLS / sizeof TOOLS[0]);
}
