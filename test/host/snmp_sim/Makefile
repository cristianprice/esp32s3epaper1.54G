# Host tests for components/snmp_sim.  `make test` builds with ASan/UBSan and runs everything.
# Real recordings: `make test REAL=<dir>` (default ~/epd_tools/snmp/realdata, see test/device/snmp/09_datasets.sh; skipped if missing).
CC      ?= gcc
COMP    := ../../../components/snmp_sim
SRCS    := $(COMP)/snmp_sim.c $(COMP)/sim_value.c $(COMP)/sim_reader.c $(COMP)/sim_cache.c \
           $(COMP)/sim_index.c $(COMP)/sim_overlay.c $(COMP)/port_posix.c
HDRS    := $(wildcard $(COMP)/*.h $(COMP)/include/*.h) test_common.h
CFLAGS  := -std=gnu11 -Wall -Wextra -Werror -Wshadow -g -I$(COMP)/include -I$(COMP) -pthread
SAN     := -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all
REAL    ?= $(HOME)/epd_tools/snmp/realdata

all: test_snmp_sim bench_snmp_sim

test_snmp_sim: test_snmp_sim.c $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) $(SAN) -o $@ test_snmp_sim.c $(SRCS)

bench_snmp_sim: bench.c $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) -O2 -o $@ bench.c $(SRCS)

test: test_snmp_sim bench_snmp_sim
	./test_snmp_sim fixtures $(REAL)
	./bench_snmp_sim

clean:
	rm -f test_snmp_sim bench_snmp_sim

.PHONY: all test clean
