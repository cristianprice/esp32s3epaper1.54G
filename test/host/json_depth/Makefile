# Host test for components/http_server/json_depth.c.  `make test`
COMP   := ../../../components/http_server
OUT    ?= /tmp/json_depth_test
CC     ?= gcc
SAN    := -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined
CFLAGS := -std=gnu11 -g -O1 -Wall -Wextra -Werror $(SAN) -I$(COMP)/include

.PHONY: test clean

test: $(OUT)/test_json_depth
	$(OUT)/test_json_depth

$(OUT)/test_json_depth: test_json_depth.c $(COMP)/json_depth.c $(COMP)/include/json_depth.h
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) test_json_depth.c $(COMP)/json_depth.c -o $@

clean:
	rm -rf $(OUT)
