# Host tests for components/snmp_agent.
#   make test        unit tests (ASan/UBSan), then the allocation trace (make alloc)
#   make alloc       trap job allocation trace: no internal-heap allocation per job after warm-up
#   make tools       traps and informs into net-snmp's snmptrapd (run_tools.sh; SNMPTRAPD=path)
#   make lwip        lwIP's SNMP parser as the device builds it (lwip_parse/, ASan): oversize v3
#                    fields and the request check hook
#   make lwip-unpatched  the same frames against the unpatched IDF snmp_msg.c: must make ASan
#                    report the stack overflow (proves the lwip test detects it)
COMP    := ../../../components/snmp_agent
IDF     ?= $(HOME)/.platformio/packages/framework-espidf
CJSON   := $(IDF)/components/json/cJSON
OUT     ?= /tmp/snmp_agent_host
CC      ?= gcc
CFLAGS  := -std=gnu11 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer \
           -D_GNU_SOURCE -I$(COMP) -I$(COMP)/include -I$(CJSON)
LDLIBS  := -lcrypto -lpthread

CORE    := $(addprefix $(COMP)/,sa_ber.c sa_config.c sa_mib.c sa_mib_if.c sa_mib_entity.c sa_mib_private.c \
           sa_names.c sa_peek.c sa_poll.c sa_trap.c sa_usm.c sa_json.c port_posix.c)
HDRS    := $(wildcard $(COMP)/*.h $(COMP)/include/*.h)

all: $(OUT)/test_main $(OUT)/trap_cli

$(OUT):
	mkdir -p $(OUT)

$(OUT)/cJSON.o: $(CJSON)/cJSON.c | $(OUT)
	$(CC) -std=gnu11 -g -O1 -fsanitize=address,undefined -c $< -o $@

$(OUT)/test_main: test_main.c $(CORE) $(HDRS) $(OUT)/cJSON.o | $(OUT)
	$(CC) $(CFLAGS) test_main.c $(CORE) $(OUT)/cJSON.o -o $@ $(LDLIBS)

$(OUT)/trap_cli: trap_cli.c $(CORE) $(HDRS) $(OUT)/cJSON.o | $(OUT)
	$(CC) $(CFLAGS) trap_cli.c $(CORE) $(OUT)/cJSON.o -o $@ $(LDLIBS)

# no sanitizers: malloc/free are wrapped (-Wl,--wrap) to classify every allocation
ALLOC_WRAP := -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=free,--wrap=socket,--wrap=close
$(OUT)/cJSON_plain.o: $(CJSON)/cJSON.c | $(OUT)
	$(CC) -std=gnu11 -g -O1 -c $< -o $@

$(OUT)/test_alloc: test_alloc.c $(CORE) $(HDRS) $(OUT)/cJSON_plain.o | $(OUT)
	$(CC) -std=gnu11 -g -O1 -Wall -Wextra -Werror -D_GNU_SOURCE -I$(COMP) -I$(COMP)/include -I$(CJSON) \
	    test_alloc.c $(CORE) $(OUT)/cJSON_plain.o -o $@ $(ALLOC_WRAP) $(LDLIBS)

alloc: $(OUT)/test_alloc
	$(OUT)/test_alloc

test: $(OUT)/test_main $(OUT)/test_alloc
	$(OUT)/test_main
	$(OUT)/test_alloc

tools: $(OUT)/trap_cli
	OUT=$(OUT) ./run_tools.sh

clean:
	rm -rf $(OUT)

# ---- lwIP SNMP message parser (patched copy vs. IDF original)
LWIP     := $(IDF)/components/lwip/lwip
LWIPSNMP := $(LWIP)/src/apps/snmp
LP       := lwip_parse
LWIP_CFLAGS := -std=gnu11 -g -O0 -fsanitize=address,undefined -fno-sanitize=shift -fno-omit-frame-pointer -D_GNU_SOURCE -w \
               -I$(LP) -I$(LWIP)/src/include -I$(LWIP)/contrib/ports/unix/port/include -I$(LWIPSNMP)
LWIP_SRCS := $(LWIPSNMP)/snmp_asn1.c $(LWIPSNMP)/snmp_pbuf_stream.c $(LWIP)/src/core/pbuf.c \
             $(LWIP)/src/core/def.c $(LWIP)/src/core/mem.c $(LWIP)/src/core/memp.c $(LP)/stubs.c $(LP)/test_lwip_parse.c

$(OUT)/sa_peek.o: $(COMP)/sa_peek.c $(HDRS) | $(OUT)
	$(CC) $(CFLAGS) -c $(COMP)/sa_peek.c -o $@

$(OUT)/test_lwip_parse: $(COMP)/lwip_patched/snmp_msg.c $(LWIP_SRCS) $(LP)/lwipopts.h snmp_frames.h $(OUT)/sa_peek.o | $(OUT)
	$(CC) $(LWIP_CFLAGS) -DSNMP_MSG_REQUEST_CHECK=test_request_check $(COMP)/lwip_patched/snmp_msg.c \
	    $(LWIP_SRCS) $(OUT)/sa_peek.o -o $@

$(OUT)/test_lwip_unpatched: $(LWIPSNMP)/snmp_msg.c $(LWIP_SRCS) $(LP)/lwipopts.h snmp_frames.h | $(OUT)
	$(CC) $(LWIP_CFLAGS) -DUNPATCHED $(LWIPSNMP)/snmp_msg.c $(LWIP_SRCS) -o $@

lwip: $(OUT)/test_lwip_parse
	$(OUT)/test_lwip_parse

lwip-unpatched: $(OUT)/test_lwip_unpatched
	@if $(OUT)/test_lwip_unpatched > $(OUT)/unpatched.log 2>&1; then \
	    echo "unpatched lwIP was NOT caught"; exit 1; fi; \
	grep -m1 -E "stack-buffer-overflow|stack-use-after|buffer-overflow" $(OUT)/unpatched.log && \
	    echo "OK: ASan reports the overflow in the unpatched IDF snmp_msg.c"

.PHONY: all test alloc tools clean lwip lwip-unpatched

