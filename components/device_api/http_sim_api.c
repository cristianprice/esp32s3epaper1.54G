// HTTP(S) simulator management for REST (/api/sim/http/...) and MCP (http_sim_* tools).
//
// api_http_sim() is the one entry point both use: an operation name and a JSON object of
// arguments in, an HTTP status and a JSON result (or an error message) out. The work is done
// by components/http_sim (thread safe). Operations that write NVS (profile, config) and the
// ones that parse routes.json run in the caller's task: the 8080 httpd task or the MCP task,
// both with internal stacks.
//
// REST routes (same on every board; 503 if the simulator did not start):
//   GET    /api/sim/http                   status and the profile list
//   POST   /api/sim/http/profile           {name, force} select a profile
//   GET    /api/sim/http/routes            the routes of the active profile
//   POST   /api/sim/http/routes            {route, index, insert} add or replace a route
//   DELETE /api/sim/http/routes?index=N or ?method=&path=   remove a route
//   POST   /api/sim/http/save {force}, /api/sim/http/discard   write or drop the edits
//   POST   /api/sim/http/config            {http_enabled, https_enabled, http_port, https_port}
//   GET    /api/sim/http/tls, POST /api/sim/http/tls/regenerate   HTTPS identity / new device cert
//   POST   /api/sim/http/test              {method, uri, accept_encoding, max_body} runs a
//                                          request through the simulator without the network
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "device_api.h"
#include "http_server.h"
#include "http_sim.h"

// TEST_BODY_*: how much of the simulated response body op_test returns (default, maximum).
#define ERR_LEN        200
#define TEST_BODY_DEF  1024
#define TEST_BODY_MAX  (16 * 1024)

// Boolean argument; absent or null = def. False (with err) if it is not a bool.
static bool arg_bool(const cJSON *in, const char *key, bool def, bool *out, char *err, size_t n)
{
    const cJSON *v = cJSON_GetObjectItem(in, key);
    if (v == NULL || cJSON_IsNull(v)) {
        *out = def;
        return true;
    }
    if (!cJSON_IsBool(v)) {
        snprintf(err, n, "%s must be true or false", key);
        return false;
    }
    *out = cJSON_IsTrue(v);
    return true;
}

// Integer argument; absent = def. Accepts a JSON number or a decimal string (query strings).
static bool arg_int(const cJSON *in, const char *key, long def, long min, long max, long *out, char *err, size_t n)
{
    const cJSON *v = cJSON_GetObjectItem(in, key);
    *out = def;
    if (v == NULL || cJSON_IsNull(v)) {
        return true;
    }
    double d;
    if (cJSON_IsNumber(v)) {
        d = v->valuedouble;
    } else if (cJSON_IsString(v) && v->valuestring[0]) {
        char *end;
        d = (double)strtol(v->valuestring, &end, 10);
        if (*end) {
            snprintf(err, n, "%s must be an integer", key);
            return false;
        }
    } else {
        snprintf(err, n, "%s must be an integer", key);
        return false;
    }
    if (d != (double)(long)d || d < (double)min || d > (double)max) {
        snprintf(err, n, "%s must be an integer %ld..%ld", key, min, max);
        return false;
    }
    *out = (long)d;
    return true;
}

// String argument or NULL.
static const char *arg_str(const cJSON *in, const char *key)
{
    const cJSON *v = cJSON_GetObjectItem(in, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

// http_sim_status() with a "profiles" array added.
static cJSON *status_with_profiles(void)
{
    cJSON *o = http_sim_status();
    if (o != NULL) {
        cJSON *p = http_sim_list_profiles();
        if (p != NULL) {
            cJSON_AddItemToObject(o, "profiles", p);
        }
    }
    return o;
}

// Error code from http_sim -> HTTP status; on success *out = result().
static int done(int e, cJSON **out, cJSON *(*result)(void))
{
    if (e < 0) {
        return http_sim_err_status(e);
    }
    *out = result();
    return 200;
}

// Partial update: absent fields keep the current config; applied at once and saved (NVS).
static int op_config(const cJSON *in, cJSON **out, char *err, size_t n)
{
    http_sim_config_t c;
    http_sim_get_config(&c);
    long port;
    if (!arg_bool(in, "http_enabled", c.http_enabled, &c.http_enabled, err, n) ||
        !arg_bool(in, "https_enabled", c.https_enabled, &c.https_enabled, err, n)) {
        return 400;
    }
    if (!arg_int(in, "http_port", c.http_port, 1, 65535, &port, err, n)) {
        return 400;
    }
    c.http_port = (uint16_t)port;
    if (!arg_int(in, "https_port", c.https_port, 1, 65535, &port, err, n)) {
        return 400;
    }
    c.https_port = (uint16_t)port;
    return done(http_sim_configure(&c, err, n), out, status_with_profiles);
}

// No index (-1): replace the route with the same method and path, else append. With index:
// replace routes[index], or insert before it when insert is true. The answer adds "index".
static int op_set_route(const cJSON *in, cJSON **out, char *err, size_t n)
{
    const cJSON *route = cJSON_GetObjectItem(in, "route");
    if (!cJSON_IsObject(route)) {
        snprintf(err, n, "route must be an object (a routes.json route)");
        return 400;
    }
    long index;
    bool insert;
    if (!arg_int(in, "index", -1, -1, 1000, &index, err, n) || !arg_bool(in, "insert", false, &insert, err, n)) {
        return 400;
    }
    const int e = http_sim_set_route(route, (int)index, insert, err, n);
    if (e < 0) {
        return http_sim_err_status(e);
    }
    *out = http_sim_list_routes();
    if (*out != NULL) {
        cJSON_AddNumberToObject(*out, "index", e);
    }
    return 200;
}

static int op_remove_route(const cJSON *in, cJSON **out, char *err, size_t n)
{
    long index;
    if (!arg_int(in, "index", -1, -1, 1000, &index, err, n)) {
        return 400;
    }
    const char *method = arg_str(in, "method"), *path = arg_str(in, "path");
    if (index < 0 && (method == NULL || path == NULL)) {
        snprintf(err, n, "give index, or method and path");
        return 400;
    }
    return done(http_sim_remove_route((int)index, method, path, err, n), out, http_sim_list_routes);
}

static int op_test(const cJSON *in, cJSON **out, char *err, size_t n)
{
    const char *method = arg_str(in, "method"), *uri = arg_str(in, "uri");
    if (method == NULL) {
        method = "GET";
    }
    if (uri == NULL || uri[0] != '/') {
        snprintf(err, n, "uri must be a path starting with / (query allowed)");
        return 400;
    }
    long max_body;
    if (!arg_int(in, "max_body", TEST_BODY_DEF, 0, TEST_BODY_MAX, &max_body, err, n)) {
        return 400;
    }
    *out = http_sim_test_request(method, uri, arg_str(in, "accept_encoding"), (size_t)max_body);
    return 200;
}

// Dispatches op (see device_api.h). Every non-200 answer carries a message in err.
int api_http_sim(const char *op, const cJSON *in, cJSON **out, char *err, size_t n)
{
    *out = NULL;
    err[0] = 0;
    if (!http_sim_started()) {
        snprintf(err, n, "the HTTP simulator did not start (see the serial log)");
        return 503;
    }
    bool force;
    int status;
    if (strcmp(op, "status") == 0) {
        *out = status_with_profiles();
        status = 200;
    } else if (strcmp(op, "profile") == 0) {
        const char *name = arg_str(in, "name");
        if (name == NULL) {
            snprintf(err, n, "name is required");
            return 400;
        }
        if (!arg_bool(in, "force", false, &force, err, n)) {
            return 400;
        }
        status = done(http_sim_select_profile(name, force, err, n), out, status_with_profiles);
    } else if (strcmp(op, "routes") == 0) {
        *out = http_sim_list_routes();
        status = 200;
    } else if (strcmp(op, "set_route") == 0) {
        status = op_set_route(in, out, err, n);
    } else if (strcmp(op, "remove_route") == 0) {
        status = op_remove_route(in, out, err, n);
    } else if (strcmp(op, "save") == 0) {
        if (!arg_bool(in, "force", false, &force, err, n)) {
            return 400;
        }
        status = done(http_sim_save(force, err, n), out, http_sim_list_routes);
    } else if (strcmp(op, "discard") == 0) {
        status = done(http_sim_discard(err, n), out, http_sim_list_routes);
    } else if (strcmp(op, "config") == 0) {
        status = op_config(in, out, err, n);
    } else if (strcmp(op, "tls") == 0) {
        *out = http_sim_tls_info();
        status = 200;
    } else if (strcmp(op, "tls_regenerate") == 0) {
        status = done(http_sim_tls_regenerate(err, n), out, http_sim_tls_info);
    } else if (strcmp(op, "test") == 0) {
        status = op_test(in, out, err, n);
    } else {
        snprintf(err, n, "unknown operation %s", op);
        return 400;
    }
    if (status == 200 && *out == NULL) {
        snprintf(err, n, "out of memory");
        return 500;
    }
    if (status != 200 && err[0] == 0) {
        snprintf(err, n, "failed (%d)", status);
    }
    return status;
}

// ---- REST ----

// Maps api_http_sim()'s numeric status to an HTTP status line.
static const char *status_line(int status)
{
    switch (status) {
    case 200: return "200 OK";
    case 400: return "400 Bad Request";
    case 404: return "404 Not Found";
    case 409: return "409 Conflict";
    case 503: return "503 Service Unavailable";
    default: return "500 Internal Server Error";
    }
}

// Runs op and sends its JSON result or the error.
static esp_err_t reply(httpd_req_t *req, const char *op, const cJSON *in)
{
    char err[ERR_LEN];
    cJSON *out;
    const int status = api_http_sim(op, in, &out, err, sizeof err);
    if (status != 200) {
        return http_send_error(req, status_line(status), "%s", err);
    }
    return http_send_json(req, NULL, out);
}

// POST with a JSON body (an empty body is an empty object).
static esp_err_t post_op(httpd_req_t *req, const char *op)
{
    cJSON *body = http_recv_json(req);
    if (body == NULL) {
        return ESP_OK;   // error already sent
    }
    const esp_err_t r = reply(req, op, body);
    cJSON_Delete(body);
    return r;
}

static esp_err_t get_status(httpd_req_t *req) { return reply(req, "status", NULL); }
static esp_err_t get_routes(httpd_req_t *req) { return reply(req, "routes", NULL); }
static esp_err_t get_tls(httpd_req_t *req) { return reply(req, "tls", NULL); }
static esp_err_t post_profile(httpd_req_t *req) { return post_op(req, "profile"); }
static esp_err_t post_routes(httpd_req_t *req) { return post_op(req, "set_route"); }
static esp_err_t post_save(httpd_req_t *req) { return post_op(req, "save"); }
static esp_err_t post_discard(httpd_req_t *req) { return post_op(req, "discard"); }
static esp_err_t post_config(httpd_req_t *req) { return post_op(req, "config"); }
static esp_err_t post_regenerate(httpd_req_t *req) { return post_op(req, "tls_regenerate"); }
static esp_err_t post_test(httpd_req_t *req) { return post_op(req, "test"); }

// DELETE /api/sim/http/routes?index=N or ?method=GET&path=/x
static esp_err_t delete_routes(httpd_req_t *req)
{
    char index[12], method[12], path[260];
    cJSON *in = cJSON_CreateObject();
    if (in == NULL) {
        return http_send_error(req, "500 Internal Server Error", "out of memory");
    }
    if (http_query_str(req, "index", index, sizeof index)) {
        cJSON_AddStringToObject(in, "index", index);
    }
    if (http_query_str(req, "method", method, sizeof method)) {
        cJSON_AddStringToObject(in, "method", method);
    }
    if (http_query_str(req, "path", path, sizeof path)) {
        cJSON_AddStringToObject(in, "path", path);
    }
    const esp_err_t r = reply(req, "remove_route", in);
    cJSON_Delete(in);
    return r;
}

esp_err_t device_api_register_http_sim_rest(void)
{
    static const struct {
        const char *uri;
        httpd_method_t method;
        esp_err_t (*fn)(httpd_req_t *);
    } routes[] = {
        { "/api/sim/http", HTTP_GET, get_status },
        { "/api/sim/http/profile", HTTP_POST, post_profile },
        { "/api/sim/http/routes", HTTP_GET, get_routes },
        { "/api/sim/http/routes", HTTP_POST, post_routes },
        { "/api/sim/http/routes", HTTP_DELETE, delete_routes },
        { "/api/sim/http/save", HTTP_POST, post_save },
        { "/api/sim/http/discard", HTTP_POST, post_discard },
        { "/api/sim/http/config", HTTP_POST, post_config },
        { "/api/sim/http/tls", HTTP_GET, get_tls },
        { "/api/sim/http/tls/regenerate", HTTP_POST, post_regenerate },
        { "/api/sim/http/test", HTTP_POST, post_test },
    };
    esp_err_t first = ESP_OK;
    for (size_t i = 0; i < sizeof routes / sizeof routes[0]; i++) {
        const esp_err_t err = http_server_route(routes[i].uri, routes[i].method, routes[i].fn);
        if (first == ESP_OK) {
            first = err;
        }
    }
    return first;
}
