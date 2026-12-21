# Host tests for components/audio_svc (portable core).  `make test`
#
# libhelix-mp3 is built from the same sources the device uses (chmorgan/esp-libhelix-mp3
# 1.0.3): from the worktree's managed_components after a device build, else downloaded once
# from the ESP component registry into HELIX_DL (/tmp). Its x86-64 primitives come from
# helix_host_shim.h (-include); helix objects are built without -Werror and without UBSan
# (third-party fixed-point code).
#
# MP3 fixtures and reference decodes are generated with ffmpeg into FIX (/tmp, not git).
# A separate ThreadSanitizer build runs the ring-buffer stress test.

ROOT     := ../../..
COMP     := $(ROOT)/components/audio_svc
OUT      ?= /tmp/au_test_build
FIX      ?= /tmp/au_fixtures
HELIX_DL ?= /tmp/au_helix
HELIX_URL = https://components-file.espressif.com/components/chmorgan/esp-libhelix-mp3/1.0.3/chmorgan__esp-libhelix-mp3-v1.0.3.zip
HELIX_MC := $(ROOT)/managed_components/chmorgan__esp-libhelix-mp3/libhelix-mp3
HELIX    ?= $(if $(wildcard $(HELIX_MC)/mp3dec.c),$(HELIX_MC),$(HELIX_DL)/libhelix-mp3)

CC     ?= gcc
SAN    := -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined
WARN   := -Wall -Wextra -Werror
CFLAGS := -std=gnu11 -g -O1 $(WARN) $(SAN) -I$(COMP) -I$(HELIX)/pub
# helix's fixed-point code relies on shifts of negative values and int overflow (UBSan
# reports them), so its objects get ASan only; our code keeps ASan + UBSan.
HXFLAGS := -std=gnu11 -g -O1 -w -fsanitize=address -fno-omit-frame-pointer -include $(CURDIR)/helix_host_shim.h -I$(HELIX)/pub -I$(HELIX)/real
CORE   := $(COMP)/au_ring.c $(COMP)/au_wav.c $(COMP)/au_dsp.c $(COMP)/au_mp3.c $(COMP)/au_src.c \
          $(COMP)/port_posix.c
HDRS   := $(COMP)/au_core.h $(COMP)/au_port.h

.PHONY: test run helix fixtures tsan clean

test: helix fixtures
	@$(MAKE) --no-print-directory run tsan

helix:
	@if [ ! -f $(HELIX)/mp3dec.c ]; then \
	  echo "downloading libhelix-mp3 1.0.3 into $(HELIX_DL)"; \
	  mkdir -p $(HELIX_DL) && curl -sL "$(HELIX_URL)" -o $(HELIX_DL)/helix.zip && \
	  python3 -c "import zipfile,sys; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])" $(HELIX_DL)/helix.zip $(HELIX_DL); \
	fi

fixtures:
	@[ -f $(FIX)/manifest.txt ] || sh gen_fixtures.sh $(FIX)

HELIX_SRCS = $(wildcard $(HELIX)/*.c) $(wildcard $(HELIX)/real/*.c)

$(OUT)/libhelix.a: $(HELIX_SRCS) helix_host_shim.h
	@mkdir -p $(OUT)/hx
	@rm -f $(OUT)/hx/*.o
	@for f in $(HELIX_SRCS); do \
	  $(CC) $(HXFLAGS) -c $$f -o $(OUT)/hx/$$(basename $$f .c).o || exit 1; \
	done
	ar rcs $@ $(OUT)/hx/*.o

$(OUT)/test_audio: test_audio.c $(CORE) $(HDRS) $(OUT)/libhelix.a
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) test_audio.c $(CORE) $(OUT)/libhelix.a -lm -lpthread -o $@

$(OUT)/test_ring_tsan: test_ring_tsan.c $(COMP)/au_ring.c $(COMP)/port_posix.c $(HDRS)
	@mkdir -p $(OUT)
	$(CC) -std=gnu11 -g -O1 $(WARN) -fsanitize=thread -I$(COMP) test_ring_tsan.c $(COMP)/au_ring.c \
	      $(COMP)/port_posix.c -lpthread -o $@

run: $(OUT)/test_audio
	ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 $(OUT)/test_audio $(FIX)

tsan: $(OUT)/test_ring_tsan
	@# setarch -R: TSan cannot map its shadow memory with the high mmap ASLR entropy of
	@# recent kernels ("unexpected memory mapping")
	TSAN_OPTIONS=halt_on_error=1 setarch $$(uname -m) -R $(OUT)/test_ring_tsan

clean:
	rm -rf $(OUT)
