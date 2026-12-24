BUILD_DIR ?= build
CFLAGS ?= -O2 -g
VULTITAP_CFLAGS = -std=c11 -Wall -Wextra -Wpedantic

PATTERN_SMOKE = $(BUILD_DIR)/pattern-smoke
PATTERN_SOURCE = src/apps/pattern/pattern.c
PATTERN_HEADERS = src/apps/app.h src/apps/pattern/pattern.h
HOST = $(BUILD_DIR)/vultitap-host
PATTERN_HELPER = $(BUILD_DIR)/vultitap-pattern
IPC_SOURCES = src/ipc/wire.c src/ipc/codec.c
IPC_HEADERS = src/ipc/wire.h src/ipc/codec.h
SESSION_TEST = $(BUILD_DIR)/session-switch
IPC_TEST = $(BUILD_DIR)/ipc-test
SESSION_SOURCES = $(PATTERN_SOURCE) src/host/session.c src/host/catalog.c src/fabric/router.c src/ipc/adapter.c $(IPC_SOURCES)
SESSION_HEADERS = $(PATTERN_HEADERS) src/host/session.h src/fabric/router.h src/ipc/adapter.h $(IPC_HEADERS)

.PHONY: all check clean
all: $(HOST) $(PATTERN_HELPER) $(PATTERN_SMOKE) $(SESSION_TEST) $(IPC_TEST)

check: all
	$(PATTERN_SMOKE)
	$(SESSION_TEST)
	$(IPC_TEST) check
	sh t/host_cli.sh $(HOST)

clean:
	rm -rf -- $(BUILD_DIR)

$(PATTERN_SMOKE): $(PATTERN_SOURCE) t/pattern_smoke.c $(PATTERN_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(PATTERN_HELPER): src/ipc/pattern_main.c $(IPC_SOURCES) $(PATTERN_SOURCE) $(IPC_HEADERS) $(PATTERN_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(HOST): src/host/main.c $(SESSION_SOURCES) $(SESSION_HEADERS) | $(BUILD_DIR) $(PATTERN_HELPER)
	$(CC) $(CPPFLAGS) -Isrc $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(SESSION_TEST): t/session_switch.c $(SESSION_SOURCES) $(SESSION_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(IPC_TEST): t/ipc.c $(SESSION_SOURCES) $(SESSION_HEADERS) | $(BUILD_DIR) $(PATTERN_HELPER)
	$(CC) $(CPPFLAGS) -Isrc $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(BUILD_DIR):
	mkdir -p -- $@

QLINQ_DIR ?= ../qlinq
QLINQ_LIB ?= $(QLINQ_DIR)/libqlinq_unicast.a
QLINQ_LDLIBS ?= -lpthread -lrt -ldl -lm -lssl -lcrypto
ZSTD_LDLIBS ?= -lzstd
ifneq ($(LIBRETRO_INCLUDE),)
SNES_SOURCES = src/apps/snes/snes.c
SNES_HEADERS = $(LIBRETRO_INCLUDE)/libretro.h
SNES_CPPFLAGS = -DVT_WITH_SNES -isystem $(LIBRETRO_INCLUDE)
endif

QLINQ_LOOPBACK = $(BUILD_DIR)/qlinq-loopback
QLINQ_HOST = $(BUILD_DIR)/vultitap-host-qlinq
QLINQ_SOURCES = src/fabric/qlinq_session.c src/fabric/invite.c
QLINQ_HEADERS = src/fabric/qlinq_session.h src/fabric/invite.h $(QLINQ_DIR)/src/common/qlinq.h

.PHONY: qlinq check-qlinq
qlinq: $(QLINQ_HOST) $(QLINQ_LOOPBACK) $(PATTERN_HELPER)

check-qlinq: qlinq $(IPC_TEST)
	sh t/qlinq_loopback.sh $(QLINQ_LOOPBACK) $(IPC_TEST)

$(QLINQ_HOST): src/host/main.c $(SNES_SOURCES) $(SNES_HEADERS) $(QLINQ_SOURCES) $(SESSION_SOURCES) $(SESSION_HEADERS) $(QLINQ_HEADERS) $(QLINQ_LIB) | $(BUILD_DIR) $(PATTERN_HELPER)
	$(CC) $(CPPFLAGS) -Isrc -isystem $(QLINQ_DIR)/src/common -DVT_WITH_QLINQ $(SNES_CPPFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(QLINQ_LIB) $(QLINQ_LDLIBS) $(ZSTD_LDLIBS) $(LDLIBS)

$(QLINQ_LOOPBACK): t/qlinq_loopback.c $(QLINQ_SOURCES) $(SESSION_SOURCES) $(SESSION_HEADERS) $(QLINQ_HEADERS) $(QLINQ_LIB) | $(BUILD_DIR) $(IPC_TEST) $(PATTERN_HELPER)
	$(CC) $(CPPFLAGS) -Isrc -isystem $(QLINQ_DIR)/src/common $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(QLINQ_LIB) $(QLINQ_LDLIBS) $(ZSTD_LDLIBS) $(LDLIBS)

SDL_CFLAGS ?= $(shell pkg-config --cflags sdl3)
SDL_LIBS ?= $(shell pkg-config --libs sdl3)
QLINQ_CLIENT = $(BUILD_DIR)/vultitap-client

.PHONY: client
client: $(QLINQ_CLIENT)

$(QLINQ_CLIENT): src/client/main.c $(QLINQ_SOURCES) $(SESSION_SOURCES) $(SESSION_HEADERS) $(QLINQ_HEADERS) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc -isystem $(QLINQ_DIR)/src/common $(SDL_CFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(QLINQ_LIB) $(QLINQ_LDLIBS) $(ZSTD_LDLIBS) $(SDL_LIBS) $(LDLIBS)

.PHONY: check-client
check-client: $(QLINQ_CLIENT) $(QLINQ_HOST) $(PATTERN_HELPER)
	python3 t/client_smoke.py $(QLINQ_HOST) $(QLINQ_CLIENT)

INVITE_PROBE = $(BUILD_DIR)/invite-probe

.PHONY: check-invite
check-invite: $(QLINQ_CLIENT) $(QLINQ_HOST) $(INVITE_PROBE)
	python3 t/invite_smoke.py $(QLINQ_HOST) $(QLINQ_CLIENT) $(INVITE_PROBE)

$(INVITE_PROBE): t/invite_probe.c $(QLINQ_SOURCES) $(SESSION_SOURCES) $(SESSION_HEADERS) $(QLINQ_HEADERS) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc -isystem $(QLINQ_DIR)/src/common $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(QLINQ_LIB) $(QLINQ_LDLIBS) $(ZSTD_LDLIBS) $(LDLIBS)
