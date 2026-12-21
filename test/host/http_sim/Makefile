# Host tests for components/http_sim.  `make test`
#
# cJSON comes from ESP-IDF (IDF_PATH). TLS tests need a host build of ESP-IDF's mbedTLS
# sources: `make test` builds it once into MBEDTLS_BUILD (/tmp, not in git) when cmake and the
# sources are there; otherwise the TLS tests print SKIPPED.

IDF_PATH      ?= $(HOME)/.platformio/packages/framework-espidf
CJSON_DIR     ?= $(IDF_PATH)/components/json/cJSON
MBEDTLS_SRC   ?= $(IDF_PATH)/components/mbedtls/mbedtls
MBEDTLS_BUILD ?= /tmp/hs_mbedtls/build
OUT           ?= /tmp/hs_test_build
TLS_OUT       ?= /tmp/hs_tls_out

COMP   := ../../../components/http_sim
CC     ?= gcc
SAN    := -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined
CFLAGS := -std=gnu11 -g -O1 -Wall -Wextra -Werror $(SAN) -I$(COMP) -I$(COMP)/include -I$(CJSON_DIR)
CORE   := $(COMP)/hs_path.c $(COMP)/hs_routes.c $(COMP)/hs_serve.c $(COMP)/hs_core.c $(COMP)/port_posix.c

MBEDTLS_LIBS := $(MBEDTLS_BUILD)/library/libmbedx509.a $(MBEDTLS_BUILD)/library/libmbedtls.a \
                $(MBEDTLS_BUILD)/library/libmbedcrypto.a
HAVE_TLS := $(and $(wildcard $(MBEDTLS_BUILD)/library/libmbedcrypto.a),$(wildcard test_tls.c),$(wildcard $(COMP)/hs_tls.c))

.PHONY: test all clean mbedtls run openssl-check

test: mbedtls
	@$(MAKE) --no-print-directory run

mbedtls:
	@if [ ! -f $(MBEDTLS_BUILD)/library/libmbedcrypto.a ] && [ -d $(MBEDTLS_SRC) ] && command -v cmake >/dev/null; then \
	  echo "building host mbedTLS from $(MBEDTLS_SRC)"; \
	  cmake -S $(MBEDTLS_SRC) -B $(MBEDTLS_BUILD) -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF \
	        -DCMAKE_BUILD_TYPE=Release >/dev/null && cmake --build $(MBEDTLS_BUILD) -j8 >/dev/null; \
	fi

$(OUT)/cJSON.o: $(CJSON_DIR)/cJSON.c
	@mkdir -p $(OUT)
	$(CC) -std=gnu11 -g -O1 $(SAN) -c $< -o $@

ifneq ($(HAVE_TLS),)
$(OUT)/test_http_sim: test_http_sim.c test_tls.c $(CORE) $(COMP)/hs_tls.c $(COMP)/*.h $(OUT)/cJSON.o
	$(CC) $(CFLAGS) -I$(MBEDTLS_SRC)/include test_http_sim.c test_tls.c $(CORE) $(COMP)/hs_tls.c $(OUT)/cJSON.o \
	      $(MBEDTLS_LIBS) -o $@
else
$(OUT)/test_http_sim: test_http_sim.c tls_stub.c $(CORE) $(COMP)/*.h $(OUT)/cJSON.o
	$(CC) $(CFLAGS) test_http_sim.c tls_stub.c $(CORE) $(OUT)/cJSON.o -o $@
endif

all: $(OUT)/test_http_sim

run: $(OUT)/test_http_sim
	rm -rf $(TLS_OUT)
	ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 $(OUT)/test_http_sim fixtures $(TLS_OUT)
ifneq ($(HAVE_TLS),)
	@$(MAKE) --no-print-directory openssl-check
endif

# The generated certificate must be a valid X.509 v3 ECDSA P-256 cert with the right SANs.
openssl-check:
	@command -v openssl >/dev/null || { echo "openssl check SKIPPED (no openssl)"; exit 0; }; \
	openssl x509 -in $(TLS_OUT)/cert.pem -noout -text > $(OUT)/cert.txt && \
	grep -q "Version: 3" $(OUT)/cert.txt && \
	grep -q "ASN1 OID: prime256v1" $(OUT)/cert.txt && \
	grep -q "ecdsa-with-SHA256" $(OUT)/cert.txt && \
	grep -q "DNS:simstation-154g, DNS:simstation-154g.local, IP Address:192.168.1.222" $(OUT)/cert.txt && \
	grep -q "TLS Web Server Authentication" $(OUT)/cert.txt && \
	grep -q "CA:FALSE" $(OUT)/cert.txt && \
	openssl verify -CAfile $(TLS_OUT)/cert.pem -partial_chain -attime 1798761600 $(TLS_OUT)/cert.pem >/dev/null && \
	openssl ec -in $(TLS_OUT)/key.pem -check -noout 2>/dev/null && \
	[ "$$(openssl x509 -in $(TLS_OUT)/cert.pem -noout -pubkey | openssl sha256)" = \
	  "$$(openssl ec -in $(TLS_OUT)/key.pem -pubout 2>/dev/null | openssl sha256)" ] && \
	echo "openssl: certificate and key OK" || { echo "openssl check FAILED"; cat $(OUT)/cert.txt; exit 1; }

clean:
	rm -rf $(OUT) $(TLS_OUT)
