BUILD_DIR ?= build
UNAME_S := $(shell uname -s)
CFLAGS ?= -O2 -g
ifeq ($(SANITIZE),1)
SANITIZE_FLAGS = -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS := -O1 -g $(SANITIZE_FLAGS)
LDFLAGS += $(SANITIZE_FLAGS)
endif
VULTITAP_CFLAGS = -std=c11 -Wall -Wextra -Wpedantic -pthread

QLINQ_DIR ?= deps/qlinq
QLINQ_LIB ?= $(QLINQ_DIR)/libqlinq.a
CODEC_TARGET ?= portable
QLINQ_INC = -isystem $(QLINQ_DIR)/src/common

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
ROVER_HELPER = $(BUILD_DIR)/vultitap-rover
IPC_SOURCES = src/ipc/wire.c src/ipc/codec.c src/fabric/discovery.c src/fabric/stream_source.c $(PLATFORM_SOURCES)
IPC_HEADERS = src/ipc/wire.h src/ipc/codec.h src/fabric/discovery.h src/fabric/stream_source.h $(PLATFORM_HEADERS)
HELPER_SDK_SOURCES = src/ipc/helper.c src/apps/checkpoint.c $(IPC_SOURCES)
HELPER_SDK_HEADERS = src/ipc/helper.h src/apps/checkpoint.h $(IPC_HEADERS) $(PATTERN_HEADERS)
SESSION_TEST = $(BUILD_DIR)/session-switch
APP_RUNNER_TEST = $(BUILD_DIR)/app-runner-test
IPC_TEST = $(BUILD_DIR)/ipc-test
SESSION_SOURCES = $(PATTERN_SOURCE) src/apps/checkpoint.c src/host/session.c src/host/app_runner.c src/host/catalog.c src/host/catalog_store.c src/host/artifact_check.c src/host/artifact.c src/fabric/router.c src/ipc/adapter.c $(IPC_SOURCES)
SESSION_HEADERS = $(PATTERN_HEADERS) src/apps/checkpoint.h src/host/session.h src/host/app_runner.h src/host/catalog_store.h src/host/artifact_check.h src/host/artifact.h src/fabric/router.h src/ipc/adapter.h $(IPC_HEADERS)

.PHONY: all check clean indent sdk
all: $(HOST) $(PATTERN_HELPER) $(PATTERN_SMOKE) $(SESSION_TEST) $(IPC_TEST)

check: all $(APP_RUNNER_TEST) check-output-pacing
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
	$(CC) $(CPPFLAGS) -Isrc $(QLINQ_INC) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(PATTERN_HELPER): src/ipc/pattern_main.c $(PATTERN_SOURCE) $(HELPER_SDK_SOURCES) $(HELPER_SDK_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(QLINQ_INC) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(HOST): src/host/main.c $(SESSION_SOURCES) $(SESSION_HEADERS) | $(BUILD_DIR) $(PATTERN_HELPER)
	$(CC) $(CPPFLAGS) $(CRYPTO_CPPFLAGS) -Isrc $(QLINQ_INC) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(CRYPTO_LDLIBS) $(LDLIBS)

$(APP_RUNNER_TEST): t/app_runner_test.c src/host/app_runner.c src/ipc/wire.c $(PLATFORM_SOURCES) $(SESSION_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(QLINQ_INC) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(SESSION_TEST): t/session_switch.c $(SESSION_SOURCES) $(SESSION_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CRYPTO_CPPFLAGS) -Isrc $(QLINQ_INC) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(CRYPTO_LDLIBS) $(LDLIBS)

$(IPC_TEST): t/ipc.c $(SESSION_SOURCES) $(SESSION_HEADERS) | $(BUILD_DIR) $(PATTERN_HELPER)
	$(CC) $(CPPFLAGS) $(CRYPTO_CPPFLAGS) -Isrc $(QLINQ_INC) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(CRYPTO_LDLIBS) $(LDLIBS)

$(BUILD_DIR):
	mkdir -p -- $@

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

# Always let QLINQ compare its configuration stamp. A cached native archive
# can otherwise silently introduce build-machine instructions on another CPU.
ifeq ($(QLINQ_LIB),$(QLINQ_DIR)/libqlinq.a)
.PHONY: check-qlinq-config
$(QLINQ_LIB): check-qlinq-config
	$(MAKE) -C $(QLINQ_DIR) WITH_FLEXICAST=1 CODEC_TARGET=$(CODEC_TARGET) libqlinq.a
endif

# Offline catalogs verify managed helper digests without linking libqlinq.
CRYPTO_CPPFLAGS ?= $(shell pkg-config --cflags libcrypto 2>/dev/null || echo $(if $(OPENSSL_PREFIX),-I$(OPENSSL_PREFIX)/include))
CRYPTO_LDLIBS ?= $(shell pkg-config --libs libcrypto 2>/dev/null || echo $(if $(OPENSSL_PREFIX),-L$(OPENSSL_PREFIX)/lib) -lcrypto)

CODEC_PACKAGES = libavcodec libavutil libswscale libswresample opus
CODECS := $(shell pkg-config --exists $(CODEC_PACKAGES) && echo 1 || echo 0)
ifeq ($(CODECS),1)
CODEC_CPPFLAGS = -DVT_WITH_CODECS
CODEC_CFLAGS := $(shell pkg-config --cflags $(CODEC_PACKAGES))
CODEC_LDLIBS := $(shell pkg-config --libs $(CODEC_PACKAGES))
endif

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
ADMIN_CLI = $(BUILD_DIR)/vultitap-admin
TRANSFER_SOURCES = src/fabric/transfer.c
TRANSFER_HEADERS = src/fabric/transfer.h
QLINQ_SOURCES = $(TRANSFER_SOURCES) src/fabric/outputs.c src/fabric/qlinq_session.c src/fabric/invite.c src/fabric/frame_worker.c src/media/codecs.c src/host/provision.c
QLINQ_HEADERS = src/fabric/qlinq_provisioned.h $(TRANSFER_HEADERS) src/fabric/outputs.h src/fabric/qlinq_session.h src/fabric/invite.h src/fabric/frame_worker.h src/media/codecs.h src/host/provision.h $(QLINQ_DIR)/src/common/qlinq.h $(QLINQ_DIR)/src/common/repair_policy.h $(QLINQ_DIR)/src/common/qlinq_scheduler.h
HOST_PROVISION_SOURCES = src/host/display.c src/host/control.c src/host/app_upload.c
HOST_PROVISION_HEADERS = src/host/display.h src/host/control.h src/host/app_upload.h

APP_SDK_LIB = $(BUILD_DIR)/libvultitap-app.a
CLIENT_SDK_LIB = $(BUILD_DIR)/libvultitap-client.a
APP_SDK_OBJS = $(patsubst %.c,$(BUILD_DIR)/sdk_app/%.o,$(HELPER_SDK_SOURCES))
CLIENT_SDK_SRCS = $(CLIENT_RUNTIME_SOURCES) src/client/prefs.c src/client/sdl_common.c $(QLINQ_SOURCES) $(SESSION_SOURCES)
CLIENT_SDK_OBJS = $(patsubst %.c,$(BUILD_DIR)/sdk_client/%.o,$(CLIENT_SDK_SRCS))

sdk: $(APP_SDK_LIB) $(CLIENT_SDK_LIB)

.PHONY: check-sdk-headers
check-sdk-headers:
	@for std in c++17 c++20; do \
		printf '%s\n' 'extern "C" {' '#include "client/runtime.h"' '}' | \
		$(CXX) $(CPPFLAGS) -Isrc $(QLINQ_INC) -std=$$std -x c++ -fsyntax-only - || exit 1; \
	done

$(BUILD_DIR)/sdk_app/%.o: %.c $(HELPER_SDK_HEADERS) | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) -Isrc $(QLINQ_INC) $(CFLAGS) $(VULTITAP_CFLAGS) -c $< -o $@

$(APP_SDK_LIB): $(APP_SDK_OBJS)
	$(AR) rcs $@ $^

$(BUILD_DIR)/sdk_client/%.o: %.c $(CLIENT_HEADERS) $(QLINQ_HEADERS) $(SESSION_HEADERS) | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) -Isrc $(QLINQ_INC) $(QLINQ_CPPFLAGS) $(CODEC_CPPFLAGS) $(CODEC_CFLAGS) $(SDL_CFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) -c $< -o $@

$(CLIENT_SDK_LIB): $(CLIENT_SDK_OBJS)
	$(AR) rcs $@ $^

.PHONY: qlinq check-qlinq check-network check-network-codecs check-provision
qlinq: $(QLINQ_HOST) $(ADMIN_CLI) $(ROVER_HELPER) $(QLINQ_LOOPBACK) $(PATTERN_HELPER)

.PHONY: portable
portable: override CODEC_TARGET = portable
portable: $(QLINQ_HOST) $(ADMIN_CLI) $(ROVER_HELPER) $(PATTERN_HELPER)

$(ROVER_HELPER): src/ipc/rover_main.c src/apps/rover.c src/apps/rover.h $(HELPER_SDK_SOURCES) $(HELPER_SDK_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(QLINQ_INC) $(QLINQ_CPPFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(ZSTD_LDLIBS) $(LDLIBS)

OUTPUT_PACING_WIRE = $(BUILD_DIR)/output-pacing-wire.o
$(OUTPUT_PACING_WIRE): src/ipc/wire.c src/ipc/wire.h $(PLATFORM_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Dvt_ipc_now=vt_wire_ipc_now -Isrc $(QLINQ_INC) $(CFLAGS) $(VULTITAP_CFLAGS) -c $< -o $@

OUTPUT_PACING_TEST = $(BUILD_DIR)/output-pacing-test
$(OUTPUT_PACING_TEST): t/output_pacing.c src/fabric/outputs.c src/fabric/stream_source.c src/fabric/discovery.c $(PLATFORM_SOURCES) $(OUTPUT_PACING_WIRE) $(QLINQ_HEADERS) $(IPC_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(QLINQ_INC) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS)

.PHONY: check-output-pacing
check-output-pacing: $(OUTPUT_PACING_TEST)
	$(OUTPUT_PACING_TEST)

$(DISCOVERY_TEST): t/discovery.c src/fabric/discovery.c $(QLINQ_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(QLINQ_INC) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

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
	$(CC) $(CPPFLAGS) -Isrc $(QLINQ_INC) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(CLIENT_RUNTIME_TEST): src/apps/rover.c src/apps/rover.h src/ipc/helper.c t/dual_screen_fixture.c t/dual_screen_fixture.h t/client_runtime_test.c $(CLIENT_RUNTIME_SOURCES) $(CLIENT_RUNTIME_HEADERS) $(QLINQ_SOURCES) $(SESSION_SOURCES) $(SESSION_HEADERS) $(QLINQ_HEADERS) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc -It $(QLINQ_INC) $(QLINQ_CPPFLAGS) $(CODEC_CPPFLAGS) $(CODEC_CFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(QLINQ_LIB) $(QLINQ_LDLIBS) $(ZSTD_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

$(NETWORK_BENCH): t/network_bench.c $(CLIENT_RUNTIME_SOURCES) $(CLIENT_RUNTIME_HEADERS) $(QLINQ_SOURCES) $(SESSION_SOURCES) $(SESSION_HEADERS) $(QLINQ_HEADERS) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(QLINQ_INC) $(QLINQ_CPPFLAGS) $(CODEC_CPPFLAGS) $(CODEC_CFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(QLINQ_LIB) $(QLINQ_LDLIBS) $(ZSTD_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

$(QLINQ_HOST): src/host/main.c src/host/tui.c src/host/tui.h $(HOST_PROVISION_SOURCES) $(HOST_PROVISION_HEADERS) $(QLINQ_SOURCES) $(SESSION_SOURCES) $(SESSION_HEADERS) $(QLINQ_HEADERS) $(QLINQ_LIB) | $(BUILD_DIR) $(PATTERN_HELPER)
	$(CC) $(CPPFLAGS) -Isrc $(QLINQ_INC) $(QLINQ_CPPFLAGS) $(CODEC_CPPFLAGS) $(CODEC_CFLAGS) -DVT_WITH_QLINQ $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(QLINQ_LIB) $(QLINQ_LDLIBS) $(ZSTD_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

$(ADMIN_CLI): src/admin/main.c src/admin/push_app.c src/admin/push_app.h src/host/artifact.h $(TRANSFER_SOURCES) $(TRANSFER_HEADERS) src/host/provision.c src/host/provision.h src/fabric/invite.c src/fabric/invite.h src/apps/checkpoint.c src/apps/checkpoint.h src/ipc/wire.c src/ipc/wire.h $(PLATFORM_SOURCES) $(PLATFORM_HEADERS) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(QLINQ_INC) $(QLINQ_CPPFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(QLINQ_LIB) $(QLINQ_LDLIBS) $(LDLIBS)

$(QLINQ_LOOPBACK): t/qlinq_loopback.c src/client/pad_latch.h $(QLINQ_SOURCES) $(SESSION_SOURCES) $(SESSION_HEADERS) $(QLINQ_HEADERS) $(QLINQ_LIB) | $(BUILD_DIR) $(IPC_TEST) $(PATTERN_HELPER)
	$(CC) $(CPPFLAGS) -Isrc $(QLINQ_INC) $(QLINQ_CPPFLAGS) $(CODEC_CPPFLAGS) $(CODEC_CFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(QLINQ_LIB) $(QLINQ_LDLIBS) $(ZSTD_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

SDL_CFLAGS ?= $(shell pkg-config --cflags sdl3)
SDL_LIBS ?= $(shell pkg-config --libs sdl3)
QLINQ_CLIENT = $(BUILD_DIR)/vultitap-client

.PHONY: client
client: $(QLINQ_CLIENT)

$(QLINQ_CLIENT): src/client/main.c $(CLIENT_SOURCES) $(CLIENT_HEADERS) $(QLINQ_SOURCES) $(SESSION_SOURCES) $(SESSION_HEADERS) $(QLINQ_HEADERS) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(QLINQ_INC) $(QLINQ_CPPFLAGS) $(CODEC_CPPFLAGS) $(CODEC_CFLAGS) $(SDL_CFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(QLINQ_LIB) $(QLINQ_LDLIBS) $(ZSTD_LDLIBS) $(CODEC_LDLIBS) $(SDL_LIBS) $(LDLIBS)

.PHONY: check-client check-client-codecs
check-client: $(QLINQ_CLIENT) $(QLINQ_HOST) $(PATTERN_HELPER)
	python3 t/client_smoke.py $(QLINQ_HOST) $(QLINQ_CLIENT)

check-client-codecs: $(QLINQ_CLIENT) $(QLINQ_HOST) $(PATTERN_HELPER)
	python3 t/client_smoke.py $(QLINQ_HOST) $(QLINQ_CLIENT) --codecs

TRANSFER_TEST = $(BUILD_DIR)/transfer-protocol-test
$(TRANSFER_TEST): t/transfer_protocol.c $(TRANSFER_SOURCES) $(TRANSFER_HEADERS) $(OUTPUT_PACING_WIRE) $(PLATFORM_SOURCES) $(QLINQ_HEADERS) $(IPC_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(QLINQ_INC) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(LDLIBS)

SENDER_TEST = $(BUILD_DIR)/transfer-sender-test
$(SENDER_TEST): t/transfer_sender.c src/admin/push_app.c src/admin/push_app.h src/host/artifact.h $(TRANSFER_SOURCES) $(OUTPUT_PACING_WIRE) $(PLATFORM_SOURCES) $(QLINQ_HEADERS) $(IPC_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CRYPTO_CPPFLAGS) -Isrc $(QLINQ_INC) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c %.o,$^) $(CRYPTO_LDLIBS) $(LDLIBS)

ARTIFACT_TEST = $(BUILD_DIR)/artifact-store-test
$(ARTIFACT_TEST): t/artifact_store.c src/host/artifact.c src/host/artifact.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CRYPTO_CPPFLAGS) -DVT_ARTIFACT_TEST_HOOKS -Isrc $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(CRYPTO_LDLIBS) $(LDLIBS)

.PHONY: check-transfer-protocol check-transfer check-artifact-store
check-artifact-store: $(ARTIFACT_TEST)
	$(ARTIFACT_TEST)

check-transfer-protocol: $(TRANSFER_TEST) $(SENDER_TEST)
	$(TRANSFER_TEST)
	$(SENDER_TEST)

check-transfer: check-transfer-protocol check-artifact-store $(QLINQ_HOST) $(ADMIN_CLI) $(QLINQ_CLIENT) $(ROVER_HELPER) $(PATTERN_HELPER)
	python3 -B t/transfer_smoke.py $(QLINQ_HOST) $(ADMIN_CLI) $(QLINQ_CLIENT) $(ROVER_HELPER) $(PATTERN_HELPER)

check-provision: check-transfer $(QLINQ_HOST) $(ADMIN_CLI) $(QLINQ_CLIENT) $(ROVER_HELPER) $(PATTERN_HELPER)
	python3 t/provision_smoke.py $(QLINQ_HOST) $(ADMIN_CLI) $(QLINQ_CLIENT) $(ROVER_HELPER)

INVITE_PROBE = $(BUILD_DIR)/invite-probe
MULTICAST_TEST = $(BUILD_DIR)/multicast-test

.PHONY: check-invite check-multicast check-multicast-client
check-invite: $(QLINQ_CLIENT) $(QLINQ_HOST) $(ROVER_HELPER) $(INVITE_PROBE) $(PATTERN_HELPER)
	python3 t/invite_smoke.py $(QLINQ_HOST) $(QLINQ_CLIENT) $(INVITE_PROBE) $(ROVER_HELPER)

check-multicast: $(MULTICAST_TEST) $(QLINQ_HOST) $(PATTERN_HELPER)
	sh t/multicast_test.sh $(MULTICAST_TEST) $(QLINQ_HOST)

check-multicast-client: $(QLINQ_HOST) $(QLINQ_CLIENT) $(PATTERN_HELPER)
	python3 t/multicast_smoke.py $(QLINQ_HOST) $(QLINQ_CLIENT)

$(INVITE_PROBE): t/invite_probe.c $(QLINQ_SOURCES) $(SESSION_SOURCES) $(SESSION_HEADERS) $(QLINQ_HEADERS) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(QLINQ_INC) $(QLINQ_CPPFLAGS) $(CODEC_CPPFLAGS) $(CODEC_CFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(QLINQ_LIB) $(QLINQ_LDLIBS) $(ZSTD_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

$(MULTICAST_TEST): t/multicast_test.c $(QLINQ_SOURCES) $(SESSION_SOURCES) $(SESSION_HEADERS) $(QLINQ_HEADERS) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(QLINQ_INC) $(QLINQ_CPPFLAGS) $(CODEC_CPPFLAGS) $(CODEC_CFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(QLINQ_LIB) $(QLINQ_LDLIBS) $(ZSTD_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)
