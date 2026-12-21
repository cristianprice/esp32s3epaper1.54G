# Host tests for components/snmp_agent.
#   make test        unit tests (ASan/UBSan)
#   make tools       traps and informs into net-snmp's snmptrapd (run_tools.sh; SNMPTRAPD=path)
COMP    := ../../../components/snmp_agent
IDF     ?= $(HOME)/.platformio/packages/framework-espidf
CJSON   := $(IDF)/components/json/cJSON
OUT     ?= /tmp/snmp_agent_host
CC      ?= gcc
CFLAGS  := -std=gnu11 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer \
           -D_GNU_SOURCE -I$(COMP) -I$(COMP)/include -I$(CJSON)
LDLIBS  := -lcrypto -lpthread

CORE    := $(addprefix $(COMP)/,sa_ber.c sa_config.c sa_mib.c sa_mib_if.c sa_mib_entity.c sa_mib_private.c \
           sa_names.c sa_poll.c sa_trap.c sa_usm.c sa_json.c port_posix.c)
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

test: $(OUT)/test_main
	$(OUT)/test_main

tools: $(OUT)/trap_cli
	OUT=$(OUT) ./run_tools.sh

clean:
	rm -rf $(OUT)

.PHONY: all test tools clean
