// GET /api/sys/memory: heap per capability and every task's stack high-water mark, for
// finding internal-RAM consumers. ?print=1 also prints heap_caps_print_heap_info() for
// internal RAM to the serial log. "sockets" counts the open lwIP sockets (TCP, UDP) against
// CONFIG_LWIP_MAX_SOCKETS, for checking the socket budget in the README.
#include <stdlib.h>
#include <string.h>
#include "device_api.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "http_server.h"
#include "lwip/sockets.h"

// heap_caps_get_info() of one capability set as JSON.
static cJSON *caps_json(uint32_t caps)
{
    multi_heap_info_t in;
    heap_caps_get_info(&in, caps);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "free", in.total_free_bytes);
    cJSON_AddNumberToObject(o, "allocated", in.total_allocated_bytes);
    cJSON_AddNumberToObject(o, "largest", in.largest_free_block);
    cJSON_AddNumberToObject(o, "min_free", in.minimum_free_bytes);
    cJSON_AddNumberToObject(o, "blocks", in.allocated_blocks);
    return o;
}

// qsort() comparator: tasks by name, for a stable listing.
static int by_name(const void *a, const void *b)
{
    return strcmp(((const TaskStatus_t *)a)->pcTaskName, ((const TaskStatus_t *)b)->pcTaskName);
}

// Counts open lwIP sockets by probing every descriptor with SO_TYPE; getsockopt() fails on a
// free slot. lwIP numbers its sockets from LWIP_SOCKET_OFFSET.
static cJSON *sockets_json(void)
{
    int tcp = 0, udp = 0, other = 0;
    for (int fd = LWIP_SOCKET_OFFSET; fd < LWIP_SOCKET_OFFSET + CONFIG_LWIP_MAX_SOCKETS; fd++) {
        int type = 0;
        socklen_t len = sizeof type;
        if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) != 0) {
            continue;   // not open
        }
        if (type == SOCK_STREAM) {
            tcp++;
        } else if (type == SOCK_DGRAM) {
            udp++;
        } else {
            other++;
        }
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "open", tcp + udp + other);
    cJSON_AddNumberToObject(o, "tcp", tcp);
    cJSON_AddNumberToObject(o, "udp", udp);
    cJSON_AddNumberToObject(o, "max", CONFIG_LWIP_MAX_SOCKETS);
    return o;
}

cJSON *api_memory_json(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddItemToObject(o, "internal", caps_json(MALLOC_CAP_INTERNAL));
    cJSON_AddItemToObject(o, "dma", caps_json(MALLOC_CAP_DMA));
    cJSON_AddItemToObject(o, "psram", caps_json(MALLOC_CAP_SPIRAM));
    cJSON_AddItemToObject(o, "sockets", sockets_json());
    // Task list (needs the trace facility). A few spare slots in case tasks start meanwhile;
    // the array goes to PSRAM to spare internal RAM.
#if CONFIG_FREERTOS_USE_TRACE_FACILITY
    const UBaseType_t n = uxTaskGetNumberOfTasks() + 4;
    TaskStatus_t *ts = heap_caps_malloc(n * sizeof *ts, MALLOC_CAP_SPIRAM);
    if (ts) {
        const UBaseType_t got = uxTaskGetSystemState(ts, n, NULL);
        qsort(ts, got, sizeof *ts, by_name);
        cJSON *arr = cJSON_AddArrayToObject(o, "tasks");
        for (UBaseType_t i = 0; i < got; i++) {
            cJSON *t = cJSON_CreateObject();
            cJSON_AddStringToObject(t, "name", ts[i].pcTaskName);
            cJSON_AddNumberToObject(t, "prio", ts[i].uxCurrentPriority);
            cJSON_AddNumberToObject(t, "stack_free_min", ts[i].usStackHighWaterMark);
            cJSON_AddStringToObject(t, "stack_in", esp_ptr_external_ram(ts[i].pxStackBase) ? "psram" : "internal");
            cJSON_AddItemToArray(arr, t);
        }
        heap_caps_free(ts);
    }
#endif
    return o;
}

static esp_err_t get_memory(httpd_req_t *req)
{
    long print = 0;
    if (http_query_int(req, "print", &print) && print) {
        heap_caps_print_heap_info(MALLOC_CAP_INTERNAL);
    }
    return http_send_json(req, NULL, api_memory_json());
}

esp_err_t device_api_register_mem_rest(void)
{
    return http_server_route("/api/sys/memory", HTTP_GET, get_memory);
}
