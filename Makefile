BUILD_DIR ?= build
UNAME_S := $(shell uname -s)
CFLAGS ?= -O2 -g
ifeq ($(SANITIZE),1)
SANITIZE_FLAGS = -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS := -O1 -g $(SANITIZE_FLAGS)
LDFLAGS += $(SANITIZE_FLAGS)
endif
VULTITAP_CFLAGS = -std=c11 -Wall -Wextra -Wpedantic -pthread

PLATFORM_HEADERS = src/platform/platform.h
ifeq ($(UNAME_S),Darwin)
PLATFORM_SOURCES = src/platform/unix/apple/os.c
VULTITAP_CFLAGS += -D_DARWIN_C_SOURCE
else
PLATFORM_SOURCES = src/platform/unix/linux/os.c
endif

PATTERN_SMOKE = $(BUILD_DIR)/pattern-smoke
PATTERN_SOURCE = src/apps/pattern/pattern.c
PATTERN_HEADERS = src/apps/app.h src/apps/pattern/pattern.h
HOST = $(BUILD_DIR)/vultitap-host
PATTERN_HELPER = $(BUILD_DIR)/vultitap-pattern
IPC_SOURCES = src/ipc/wire.c src/ipc/codec.c $(PLATFORM_SOURCES)
IPC_HEADERS = src/ipc/wire.h src/ipc/codec.h $(PLATFORM_HEADERS)
SESSION_TEST = $(BUILD_DIR)/session-switch
APP_RUNNER_TEST = $(BUILD_DIR)/app-runner-test
IPC_TEST = $(BUILD_DIR)/ipc-test
SESSION_SOURCES = $(PATTERN_SOURCE) src/apps/checkpoint.c src/host/session.c src/host/app_runner.c src/host/catalog.c src/fabric/router.c src/ipc/adapter.c $(IPC_SOURCES)
SESSION_HEADERS = $(PATTERN_HEADERS) src/apps/checkpoint.h src/host/session.h src/host/app_runner.h src/fabric/router.h src/ipc/adapter.h $(IPC_HEADERS)

.PHONY: all check clean indent
all: $(HOST) $(PATTERN_HELPER) $(PATTERN_SMOKE) $(SESSION_TEST) $(IPC_TEST)

check: all $(APP_RUNNER_TEST)
	$(APP_RUNNER_TEST)
	$(PATTERN_SMOKE)
	$(SESSION_TEST)
	$(IPC_TEST) check
	sh t/host_cli.sh $(HOST)

clean:
	rm -rf -- $(BUILD_DIR)

FORMAT_SOURCES = $(shell find src t -type f \( -name '*.c' -o -name '*.h' \) | sort)

indent:
	clang-format -style=LLVM -i $(FORMAT_SOURCES)

$(PATTERN_SMOKE): $(PATTERN_SOURCE) t/pattern_smoke.c $(PATTERN_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(PATTERN_HELPER): src/ipc/pattern_main.c $(IPC_SOURCES) $(PATTERN_SOURCE) $(IPC_HEADERS) $(PATTERN_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(HOST): src/host/main.c $(SESSION_SOURCES) $(SESSION_HEADERS) | $(BUILD_DIR) $(PATTERN_HELPER)
	$(CC) $(CPPFLAGS) -Isrc $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(APP_RUNNER_TEST): t/app_runner_test.c src/host/app_runner.c src/ipc/wire.c $(PLATFORM_SOURCES) $(SESSION_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(SESSION_TEST): t/session_switch.c $(SESSION_SOURCES) $(SESSION_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(IPC_TEST): t/ipc.c $(SESSION_SOURCES) $(SESSION_HEADERS) | $(BUILD_DIR) $(PATTERN_HELPER)
	$(CC) $(CPPFLAGS) -Isrc $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(BUILD_DIR):
	mkdir -p -- $@

QLINQ_DIR ?= deps/qlinq
QLINQ_LIB ?= $(QLINQ_DIR)/libqlinq.a
ifeq ($(UNAME_S),Darwin)
OPENSSL_PREFIX ?= $(shell brew --prefix openssl@3 2>/dev/null || brew --prefix openssl 2>/dev/null || echo /opt/homebrew/opt/openssl)
ZSTD_PREFIX ?= $(shell brew --prefix zstd 2>/dev/null || echo /opt/homebrew/opt/zstd)
QLINQ_CPPFLAGS ?= $(shell pkg-config --cflags openssl 2>/dev/null || echo -I$(OPENSSL_PREFIX)/include) $(shell pkg-config --cflags libzstd 2>/dev/null || echo -I$(ZSTD_PREFIX)/include)
QLINQ_LDLIBS ?= -lpthread -ldl -lm $(shell pkg-config --libs openssl 2>/dev/null || echo -L$(OPENSSL_PREFIX)/lib -lssl -lcrypto)
ZSTD_LDLIBS ?= $(shell pkg-config --libs libzstd 2>/dev/null || echo -L$(ZSTD_PREFIX)/lib -lzstd)
else
QLINQ_CPPFLAGS ?=
QLINQ_LDLIBS ?= -lpthread -lrt -ldl -lm -lssl -lcrypto
ZSTD_LDLIBS ?= -lzstd
endif

$(QLINQ_LIB):
	$(MAKE) -C $(QLINQ_DIR) WITH_FLEXICAST=1 libqlinq.a
CODEC_PACKAGES = libavcodec libavutil libswscale libswresample opus
CODECS := $(shell pkg-config --exists $(CODEC_PACKAGES) && echo 1 || echo 0)
ifeq ($(CODECS),1)
CODEC_CPPFLAGS = -DVT_WITH_CODECS
CODEC_CFLAGS := $(shell pkg-config --cflags $(CODEC_PACKAGES))
CODEC_LDLIBS := $(shell pkg-config --libs $(CODEC_PACKAGES))
endif
ifneq ($(LIBRETRO_INCLUDE),)
SNES_SOURCES = src/apps/snes/snes.c src/apps/nds/nds.c
SNES_HEADERS = $(LIBRETRO_INCLUDE)/libretro.h src/apps/nds/nds.h
SNES_CPPFLAGS = -DVT_WITH_SNES -DVT_WITH_NDS -isystem $(LIBRETRO_INCLUDE)
NDS_CORE_TEST = $(BUILD_DIR)/nds-core-test
MOCK_NDS_CORE = $(BUILD_DIR)/mock-nds-core.so
endif

NDS_TEST_SOURCES = src/apps/nds/nds_test.c
NDS_TEST_HEADERS = src/apps/nds/nds_test.h

DISCOVERY_TEST = $(BUILD_DIR)/discovery-test
QLINQ_LOOPBACK = $(BUILD_DIR)/qlinq-loopback
CLIENT_UI_TEST = $(BUILD_DIR)/client-ui-test
CLIENT_RUNTIME_TEST = $(BUILD_DIR)/client-runtime-test
NETWORK_BENCH = $(BUILD_DIR)/network-bench
CLIENT_UI_SOURCES = src/client/prefs.c src/client/ui_state.c
CLIENT_UI_HEADERS = src/client/pad_latch.h src/client/prefs.h src/client/ui_state.h
CLIENT_RUNTIME_SOURCES = src/client/runtime.c src/client/streams.c src/client/ui_state.c
CLIENT_RUNTIME_HEADERS = src/client/runtime.h src/client/streams.h src/client/pad_latch.h src/client/ui_state.h
CLIENT_SOURCES = src/client/runtime.c src/client/streams.c src/client/intent_cli.c src/client/sdl_common.c $(CLIENT_UI_SOURCES)
CLIENT_HEADERS = src/client/runtime.h src/client/streams.h src/client/intent_cli.h src/client/sdl_common.h $(CLIENT_UI_HEADERS)
QLINQ_HOST = $(BUILD_DIR)/vultitap-host-qlinq
QLINQ_SOURCES = src/fabric/discovery.c src/fabric/outputs.c src/fabric/qlinq_session.c src/fabric/invite.c src/fabric/frame_worker.c src/media/codecs.c
QLINQ_HEADERS = src/fabric/discovery.h src/fabric/outputs.h src/fabric/qlinq_session.h src/fabric/invite.h src/fabric/frame_worker.h src/media/codecs.h $(QLINQ_DIR)/src/common/qlinq.h $(QLINQ_DIR)/src/common/repair_policy.h $(QLINQ_DIR)/src/common/qlinq_scheduler.h

.PHONY: qlinq check-qlinq check-network check-network-codecs
qlinq: $(QLINQ_HOST) $(QLINQ_LOOPBACK) $(PATTERN_HELPER)

$(DISCOVERY_TEST): t/discovery.c src/fabric/discovery.c $(QLINQ_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc -isystem $(QLINQ_DIR)/src/common $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

check-qlinq: qlinq $(DISCOVERY_TEST) $(IPC_TEST) $(CLIENT_UI_TEST) $(CLIENT_RUNTIME_TEST) $(PATTERN_HELPER)
	$(DISCOVERY_TEST)
	$(CLIENT_UI_TEST)
	sh t/client_runtime_test.sh $(CLIENT_RUNTIME_TEST)
	sh t/qlinq_loopback.sh $(QLINQ_LOOPBACK) $(IPC_TEST)

check-network: $(NETWORK_BENCH)
	sh t/network_bench.sh $(NETWORK_BENCH) 0

check-network-codecs: $(NETWORK_BENCH)
	sh t/network_bench.sh $(NETWORK_BENCH) 1

$(CLIENT_UI_TEST): t/client_ui_test.c $(CLIENT_UI_SOURCES) $(PLATFORM_SOURCES) $(CLIENT_UI_HEADERS) $(PLATFORM_HEADERS) $(QLINQ_HEADERS) $(SESSION_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc -isystem $(QLINQ_DIR)/src/common $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(CLIENT_RUNTIME_TEST): src/apps/rover.c src/apps/rover.h $(NDS_TEST_SOURCES) $(NDS_TEST_HEADERS) t/client_runtime_test.c $(CLIENT_RUNTIME_SOURCES) $(CLIENT_RUNTIME_HEADERS) $(QLINQ_SOURCES) $(SESSION_SOURCES) $(SESSION_HEADERS) $(QLINQ_HEADERS) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc -isystem $(QLINQ_DIR)/src/common $(QLINQ_CPPFLAGS) $(CODEC_CPPFLAGS) $(CODEC_CFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(QLINQ_LIB) $(QLINQ_LDLIBS) $(ZSTD_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

$(NETWORK_BENCH): t/network_bench.c $(CLIENT_RUNTIME_SOURCES) $(CLIENT_RUNTIME_HEADERS) $(QLINQ_SOURCES) $(SESSION_SOURCES) $(SESSION_HEADERS) $(QLINQ_HEADERS) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc -isystem $(QLINQ_DIR)/src/common $(QLINQ_CPPFLAGS) $(CODEC_CPPFLAGS) $(CODEC_CFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(QLINQ_LIB) $(QLINQ_LDLIBS) $(ZSTD_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

$(QLINQ_HOST): src/apps/rover.c src/apps/rover.h $(NDS_TEST_SOURCES) $(NDS_TEST_HEADERS) src/host/main.c src/host/tui.c src/host/tui.h $(SNES_SOURCES) $(SNES_HEADERS) $(QLINQ_SOURCES) $(SESSION_SOURCES) $(SESSION_HEADERS) $(QLINQ_HEADERS) $(QLINQ_LIB) | $(BUILD_DIR) $(PATTERN_HELPER)
	$(CC) $(CPPFLAGS) -Isrc -isystem $(QLINQ_DIR)/src/common $(QLINQ_CPPFLAGS) $(CODEC_CPPFLAGS) $(CODEC_CFLAGS) -DVT_WITH_QLINQ $(SNES_CPPFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(QLINQ_LIB) $(QLINQ_LDLIBS) $(ZSTD_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

$(QLINQ_LOOPBACK): t/qlinq_loopback.c src/client/pad_latch.h $(QLINQ_SOURCES) $(SESSION_SOURCES) $(SESSION_HEADERS) $(QLINQ_HEADERS) $(QLINQ_LIB) | $(BUILD_DIR) $(IPC_TEST) $(PATTERN_HELPER)
	$(CC) $(CPPFLAGS) -Isrc -isystem $(QLINQ_DIR)/src/common $(QLINQ_CPPFLAGS) $(CODEC_CPPFLAGS) $(CODEC_CFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(QLINQ_LIB) $(QLINQ_LDLIBS) $(ZSTD_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

SDL_CFLAGS ?= $(shell pkg-config --cflags sdl3)
SDL_LIBS ?= $(shell pkg-config --libs sdl3)
QLINQ_CLIENT = $(BUILD_DIR)/vultitap-client
DS_CLIENT = $(BUILD_DIR)/vultitap-ds

.PHONY: client ds-client
client: $(QLINQ_CLIENT) $(DS_CLIENT)
ds-client: $(DS_CLIENT)

$(QLINQ_CLIENT): src/client/main.c $(CLIENT_SOURCES) $(CLIENT_HEADERS) $(QLINQ_SOURCES) $(SESSION_SOURCES) $(SESSION_HEADERS) $(QLINQ_HEADERS) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc -isystem $(QLINQ_DIR)/src/common $(QLINQ_CPPFLAGS) $(CODEC_CPPFLAGS) $(CODEC_CFLAGS) $(SDL_CFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(QLINQ_LIB) $(QLINQ_LDLIBS) $(ZSTD_LDLIBS) $(CODEC_LDLIBS) $(SDL_LIBS) $(LDLIBS)

$(DS_CLIENT): src/client/ds_main.c src/client/sdl_common.c src/client/sdl_common.h src/client/prefs.c src/client/prefs.h $(CLIENT_RUNTIME_SOURCES) $(CLIENT_RUNTIME_HEADERS) $(QLINQ_SOURCES) $(SESSION_SOURCES) $(SESSION_HEADERS) $(QLINQ_HEADERS) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc -isystem $(QLINQ_DIR)/src/common $(QLINQ_CPPFLAGS) $(CODEC_CPPFLAGS) $(CODEC_CFLAGS) $(SDL_CFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(QLINQ_LIB) $(QLINQ_LDLIBS) $(ZSTD_LDLIBS) $(CODEC_LDLIBS) $(SDL_LIBS) $(LDLIBS)

.PHONY: check-client check-client-codecs check-ds-client
check-client: $(QLINQ_CLIENT) $(DS_CLIENT) $(QLINQ_HOST) $(PATTERN_HELPER)
	python3 t/client_smoke.py $(QLINQ_HOST) $(QLINQ_CLIENT)
	python3 t/ds_smoke.py $(QLINQ_HOST) $(QLINQ_CLIENT) $(DS_CLIENT)

check-ds-client: $(QLINQ_CLIENT) $(DS_CLIENT) $(QLINQ_HOST)
	python3 t/ds_smoke.py $(QLINQ_HOST) $(QLINQ_CLIENT) $(DS_CLIENT)

check-client-codecs: $(QLINQ_CLIENT) $(QLINQ_HOST) $(PATTERN_HELPER)
	python3 t/client_smoke.py $(QLINQ_HOST) $(QLINQ_CLIENT) --codecs

INVITE_PROBE = $(BUILD_DIR)/invite-probe
MULTICAST_TEST = $(BUILD_DIR)/multicast-test

.PHONY: check-invite check-multicast check-multicast-client
check-invite: $(QLINQ_CLIENT) $(QLINQ_HOST) $(INVITE_PROBE) $(PATTERN_HELPER)
	python3 t/invite_smoke.py $(QLINQ_HOST) $(QLINQ_CLIENT) $(INVITE_PROBE)

check-multicast: $(MULTICAST_TEST) $(QLINQ_HOST) $(PATTERN_HELPER)
	sh t/multicast_test.sh $(MULTICAST_TEST) $(QLINQ_HOST)

check-multicast-client: $(QLINQ_HOST) $(QLINQ_CLIENT) $(PATTERN_HELPER)
	python3 t/multicast_smoke.py $(QLINQ_HOST) $(QLINQ_CLIENT)

$(INVITE_PROBE): t/invite_probe.c $(QLINQ_SOURCES) $(SESSION_SOURCES) $(SESSION_HEADERS) $(QLINQ_HEADERS) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc -isystem $(QLINQ_DIR)/src/common $(QLINQ_CPPFLAGS) $(CODEC_CPPFLAGS) $(CODEC_CFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(QLINQ_LIB) $(QLINQ_LDLIBS) $(ZSTD_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

$(MULTICAST_TEST): t/multicast_test.c $(QLINQ_SOURCES) $(SESSION_SOURCES) $(SESSION_HEADERS) $(QLINQ_HEADERS) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc -isystem $(QLINQ_DIR)/src/common $(QLINQ_CPPFLAGS) $(CODEC_CPPFLAGS) $(CODEC_CFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(QLINQ_LIB) $(QLINQ_LDLIBS) $(ZSTD_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

ifneq ($(LIBRETRO_INCLUDE),)
.PHONY: check-nds
check-nds: $(NDS_CORE_TEST) $(MOCK_NDS_CORE)
	$(NDS_CORE_TEST) $(MOCK_NDS_CORE)

$(MOCK_NDS_CORE): t/mock_nds_core.c $(SNES_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -isystem $(LIBRETRO_INCLUDE) $(CFLAGS) $(VULTITAP_CFLAGS) -fPIC -shared $(LDFLAGS) -o $@ $(filter %.c,$^)

$(NDS_CORE_TEST): t/nds_core_test.c src/apps/nds/nds.c src/apps/checkpoint.c src/ipc/wire.c $(PLATFORM_SOURCES) $(SNES_HEADERS) $(QLINQ_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc -isystem $(QLINQ_DIR)/src/common $(QLINQ_CPPFLAGS) $(SNES_CPPFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) -lpthread -ldl $(ZSTD_LDLIBS) $(LDLIBS)
endif
