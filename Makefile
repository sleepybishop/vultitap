.DEFAULT_GOAL := all

BUILD_DIR ?= build
NM ?= nm
STRIP ?= strip
PROVE ?= prove
PROVE_FLAGS ?= -j4
PROVE_RUN = BUILD_DIR=$(call quote,$(BUILD_DIR)) NM=$(call quote,$(NM)) $(PROVE) -I. $(PROVE_FLAGS)
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
UNAME_S := $(shell uname -s)
CFLAGS ?= -O2 -g
ifeq ($(SANITIZE),1)
SANITIZE_FLAGS = -fsanitize=address,undefined -fno-omit-frame-pointer
override CFLAGS := -O1 -g $(SANITIZE_FLAGS) $(filter-out -O2,$(CFLAGS))
override LDFLAGS += $(SANITIZE_FLAGS)
endif
VULTITAP_CFLAGS = -std=c11 -Wall -Wextra -Wpedantic -Wstrict-prototypes -Wshadow -Wundef -Wformat=2 -Wvla -pthread

QLINQ_DIR ?= deps/qlinq
QLINQ_LIB ?= $(QLINQ_DIR)/libqlinq.a
CODEC_TARGET ?= portable
QLINQ_INC = -isystem $(QLINQ_DIR)/src/common
CMSGPACK_DIR ?= deps/cmsgpack
CMSGPACK_INC = -isystem $(CMSGPACK_DIR)
CMSGPACK_SOURCE = $(CMSGPACK_DIR)/cmsgpack.c

ifeq ($(UNAME_S),Darwin)
PLATFORM_DIR = src/platform/unix/apple
VULTITAP_CFLAGS += -D_DARWIN_C_SOURCE
else
PLATFORM_DIR = src/platform/unix/linux
endif
PLATFORM_BASE = $(PLATFORM_DIR)/base.c src/platform/file.c src/platform/ini.c
PLATFORM_SOURCES = $(PLATFORM_BASE) $(PLATFORM_DIR)/os.c

ifeq ($(UNAME_S),Darwin)
OPENSSL_PREFIX ?= $(shell brew --prefix openssl@3 2>/dev/null || brew --prefix openssl 2>/dev/null || echo /opt/homebrew/opt/openssl)
QLINQ_CPPFLAGS ?= $(shell pkg-config --cflags openssl 2>/dev/null || echo -I$(OPENSSL_PREFIX)/include)
QLINQ_LDLIBS ?= -lpthread -ldl -lm $(shell pkg-config --libs openssl 2>/dev/null || echo -L$(OPENSSL_PREFIX)/lib -lssl -lcrypto)
else
QLINQ_CPPFLAGS ?=
QLINQ_LDLIBS ?= -lpthread -lrt -ldl -lm -lssl -lcrypto
endif

# Only the opt-in adapter needs Zstandard headers or libraries.
ZSTD ?= 0
VTAP ?= 0
ifeq ($(UNAME_S),Darwin)
ZSTD_PREFIX ?= $(shell brew --prefix zstd 2>/dev/null || echo /opt/homebrew/opt/zstd)
endif
ZSTD_CFLAGS_AUTO = $(shell pkg-config --cflags libzstd 2>/dev/null || echo $(if $(ZSTD_PREFIX),-I$(ZSTD_PREFIX)/include))
ZSTD_LDLIBS_AUTO = $(shell pkg-config --libs libzstd 2>/dev/null || echo $(if $(ZSTD_PREFIX),-L$(ZSTD_PREFIX)/lib) -lzstd)
ifeq ($(ZSTD),1)
COMPACT_SOURCE = src/optional/zstd.c
ZSTD_CFLAGS ?= $(ZSTD_CFLAGS_AUTO)
ZSTD_LDLIBS ?= $(ZSTD_LDLIBS_AUTO)
COMPACT_CFLAGS := $(ZSTD_CFLAGS)
COMPACT_LIBS := $(ZSTD_LDLIBS)
else ifeq ($(ZSTD),0)
COMPACT_SOURCE = src/media/compact_none.c
COMPACT_CFLAGS :=
COMPACT_LIBS :=
else
$(error ZSTD must be 0 or 1)
endif
ifneq ($(filter $(VTAP),0 1),$(VTAP))
$(error VTAP must be 0 or 1)
endif
VTAP_READER_SOURCES = src/vtap/target.c src/vtap/reader.c
VTAP_SOURCES = $(VTAP_READER_SOURCES) src/vtap/writer.c
VTAP_ZSTD_CFLAGS = $(if $(ZSTD_CFLAGS),$(ZSTD_CFLAGS),$(ZSTD_CFLAGS_AUTO))
VTAP_ZSTD_LDLIBS = $(if $(ZSTD_LDLIBS),$(ZSTD_LDLIBS),$(ZSTD_LDLIBS_AUTO))
ifeq ($(VTAP),1)
VTAP_HOST_SOURCES = src/host/vtap_store.c $(VTAP_READER_SOURCES)
VTAP_HOST_LDLIBS := $(VTAP_ZSTD_LDLIBS)
else
VTAP_HOST_SOURCES = src/host/vtap_store_none.c
VTAP_HOST_LDLIBS :=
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
ifndef CODEC_CFLAGS
CODEC_CFLAGS := $(shell pkg-config --cflags $(CODEC_PACKAGES))
endif
ifndef CODEC_LDLIBS
CODEC_LDLIBS := $(shell pkg-config --libs $(CODEC_PACKAGES))
endif
endif

SDL_CFLAGS ?= $(shell pkg-config --cflags sdl3 2>/dev/null)
SDL_LIBS ?= $(shell pkg-config --libs sdl3 2>/dev/null)

PIPEWIRE := $(shell pkg-config --exists libpipewire-0.3 && echo 1 || echo 0)
ifeq ($(PIPEWIRE),1)
PIPEWIRE_CPPFLAGS = -DVT_WITH_PIPEWIRE
ifndef PIPEWIRE_CFLAGS
PIPEWIRE_CFLAGS := $(subst -I,-isystem ,$(shell pkg-config --cflags libpipewire-0.3 2>/dev/null))
endif
ifndef PIPEWIRE_LDLIBS
PIPEWIRE_LDLIBS := $(shell pkg-config --libs libpipewire-0.3 2>/dev/null)
endif
endif

TEST_APP_SOURCE = t/test_app.c
TEST_APP_HELPER = $(BUILD_DIR)/vultitap-test-app
RECORD_SOURCES = src/ipc/record.c src/ipc/codec.c src/fabric/discovery.c
IPC_SOURCES = $(RECORD_SOURCES) src/ipc/wire.c src/fabric/stream_source.c $(PLATFORM_SOURCES)
HELPER_SDK_SOURCES = src/ipc/helper.c src/apps/checkpoint.c $(IPC_SOURCES)
VTAP_TEST = $(BUILD_DIR)/vtap-test
HELPER_TESTS = $(BUILD_DIR)/ipc-audio-scheduler-test $(BUILD_DIR)/ipc-helper-recovery-test
RECOVERY_TESTS = $(BUILD_DIR)/client-recovery-test $(BUILD_DIR)/input-heartbeat-test $(BUILD_DIR)/camera-recovery-test \
                 $(BUILD_DIR)/net-video-retry-test $(BUILD_DIR)/venus-keyframe-test
SDL_TESTS = $(BUILD_DIR)/remember-return-test $(BUILD_DIR)/opus-stall-test
OUTPUT_PACING_TEST = $(BUILD_DIR)/output-pacing-test
PASSTHROUGH_PACING_TEST = $(BUILD_DIR)/passthrough-pacing-test
TRANSFER_TEST = $(BUILD_DIR)/transfer-protocol-test
SENDER_TEST = $(BUILD_DIR)/transfer-sender-test
ARTIFACT_TEST = $(BUILD_DIR)/artifact-store-test
MULTICAST_TEST = $(BUILD_DIR)/multicast-test
CLI_EMIT_TEST = $(BUILD_DIR)/intent-cli-emit-test
SESSION_TEST = $(BUILD_DIR)/session-switch
APP_RUNNER_TEST = $(BUILD_DIR)/app-runner-test
IPC_TEST = $(BUILD_DIR)/ipc-test
SESSION_SOURCES = src/apps/checkpoint.c src/host/session.c src/host/app_runner.c src/media/picture.c src/host/catalog.c src/host/catalog_store.c src/host/artifact_check.c src/host/artifact.c $(VTAP_HOST_SOURCES) src/fabric/router.c src/ipc/adapter.c $(IPC_SOURCES)

DISCOVERY_TEST = $(BUILD_DIR)/discovery-test
QLINQ_LOOPBACK = $(BUILD_DIR)/qlinq-loopback
CLIENT_UI_TEST = $(BUILD_DIR)/client-ui-test
CLIENT_RUNTIME_TEST = $(BUILD_DIR)/client-runtime-test
AV_SYNC_TEST = $(BUILD_DIR)/av-sync-test
NETWORK_BENCH = $(BUILD_DIR)/network-bench
HD_INTERACTIVE_BENCH = $(BUILD_DIR)/hd-interactive-bench
UHD_PASSTHROUGH_TEST = $(BUILD_DIR)/uhd-passthrough-test
CLIENT_UI_SOURCES = src/client/prefs.c src/client/ui_state.c
CLIENT_RUNTIME_SOURCES = src/client/runtime.c src/client/streams.c src/client/audio_receiver.c src/client/video_receiver.c src/client/ui_state.c src/client/return_store.c src/client/launch_args.c src/client/intent_cli.c $(CMSGPACK_SOURCE)
CLIENT_SOURCES = src/client/main.c src/client/av_sync.c src/media/picture.c src/client/prefs.c src/client/sdl_common.c src/client/media_capture.c
QLINQ_HOST = $(BUILD_DIR)/vultitap-host
QLINQ_CLIENT = $(BUILD_DIR)/vultitap-client
ADMIN_CLI = $(BUILD_DIR)/vultitap-admin
LAUNCHER_CLI = $(BUILD_DIR)/vultitap
TRANSFER_SOURCES = src/fabric/transfer.c
# Both endpoints share the network protocol and codecs. Only hosts run apps,
# manage membership and accept transfers.
QLINQ_COMMON_SOURCES = $(COMPACT_SOURCE) src/fabric/qlinq_protocol.c src/fabric/invite.c src/fabric/frame_worker.c src/media/codecs.c
QLINQ_HOST_SOURCES = $(QLINQ_COMMON_SOURCES) $(TRANSFER_SOURCES) src/fabric/outputs.c src/fabric/qlinq_session.c src/fabric/invite_host.c src/fabric/join_requests.c src/host/provision.c
QLINQ_HEADERS = $(QLINQ_DIR)/src/common/qlinq.h $(QLINQ_DIR)/src/common/group_policy.h $(QLINQ_DIR)/src/common/repair_policy.h $(QLINQ_DIR)/src/common/qlinq_scheduler.h
HOST_PROVISION_SOURCES = src/host/display.c src/host/control.c src/host/app_upload.c $(CMSGPACK_SOURCE)

CODEC_SENSITIVE = src/fabric/qlinq_session.c src/media/codecs.c src/client/runtime.c t/client_recovery.c t/passthrough_pacing_test.c t/input_heartbeat_test.c t/camera_recovery_test.c t/net_video_retry.c t/venus_keyframe_test.c
SDL_SENSITIVE = src/client/sdl_common.c src/client/main.c src/client/media_capture.c t/remember_return_test.c t/opus_stall_test.c
to_objs = $(foreach s,$(1),$(if $(filter $(s),$(SDL_SENSITIVE)),$(BUILD_DIR)/sdl/$(s:.c=.o),$(if $(filter $(s),$(CODEC_SENSITIVE)),$(BUILD_DIR)/codec/$(s:.c=.o),$(BUILD_DIR)/obj/$(s:.c=.o))))

# Compare the complete effective configuration before reusing objects. A single
# stamp also covers flags shared by the SDK, host and client object sets.
CONFIG_STAMP = $(BUILD_DIR)/.build-config
.PHONY: FORCE
FORCE:

# Quote values as shell data, including user-supplied quotes and dollar signs.
quote = '$(subst ','"'"',$(1))'
CONFIG_VARS = CC AR CPPFLAGS CFLAGS VULTITAP_CFLAGS LDFLAGS LDLIBS QLINQ_LIB QLINQ_INC QLINQ_CPPFLAGS QLINQ_LDLIBS CRYPTO_CPPFLAGS CRYPTO_LDLIBS ZSTD COMPACT_CFLAGS COMPACT_LIBS VTAP VTAP_HOST_LDLIBS CODECS CODEC_TARGET CODEC_CPPFLAGS CODEC_CFLAGS CODEC_LDLIBS
$(CONFIG_STAMP): FORCE | $(BUILD_DIR)
	@printf '%s\n' $(foreach v,$(CONFIG_VARS),$(call quote,$(v)=$($(v)))) > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || mv -f $@.tmp $@

$(BUILD_DIR):
	mkdir -p -- $@

# Keep SDL and PipeWire discovery and flag changes local to graphical targets.
SDL_STAMP = $(BUILD_DIR)/.sdl-config
$(SDL_STAMP): FORCE | $(BUILD_DIR)
	@printf '%s\n' $(call quote,SDL_CFLAGS=$(SDL_CFLAGS)) $(call quote,SDL_LIBS=$(SDL_LIBS)) $(call quote,PIPEWIRE=$(PIPEWIRE)) $(call quote,PIPEWIRE_CFLAGS=$(PIPEWIRE_CFLAGS)) $(call quote,PIPEWIRE_LDLIBS=$(PIPEWIRE_LDLIBS)) > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || mv -f $@.tmp $@

# Keep standalone VTAP Zstandard discovery and flag changes local to VTAP targets.
VTAP_STAMP = $(BUILD_DIR)/.vtap-config
$(VTAP_STAMP): FORCE | $(BUILD_DIR)
	@printf '%s\n' $(call quote,VTAP_ZSTD_CFLAGS=$(VTAP_ZSTD_CFLAGS)) $(call quote,VTAP_ZSTD_LDLIBS=$(VTAP_ZSTD_LDLIBS)) > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || mv -f $@.tmp $@

# Let each object track its own headers so client builds are independent of
# host and helper headers. QLINQ uses -isystem and is tracked explicitly.
DEP_DIRS = $(addprefix $(BUILD_DIR)/,obj codec sdl)
-include $(foreach d,$(DEP_DIRS),$(wildcard $(d)/t/*.d $(d)/src/*/*.d $(d)/src/*/*/*.d $(d)/src/*/*/*/*.d)) $(wildcard $(BUILD_DIR)/output-pacing-wire.d)

$(BUILD_DIR)/obj/src/optional/zstd.o: private override CPPFLAGS += $(COMPACT_CFLAGS)
$(BUILD_DIR)/obj/src/vtap/%.o: private override CPPFLAGS += $(VTAP_ZSTD_CFLAGS)
$(BUILD_DIR)/obj/src/host/vtap_store.o: private override CPPFLAGS += $(VTAP_ZSTD_CFLAGS)
$(BUILD_DIR)/obj/t/vtap_test.o: private override CPPFLAGS += $(VTAP_ZSTD_CFLAGS)
$(call to_objs,src/vtap/pack_main.c $(VTAP_SOURCES) src/host/vtap_store.c t/vtap_test.c): $(VTAP_STAMP)
$(BUILD_DIR)/obj/%.o: %.c Makefile $(CONFIG_STAMP) $(QLINQ_HEADERS) | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CRYPTO_CPPFLAGS) -Isrc -It $(QLINQ_INC) $(CMSGPACK_INC) $(QLINQ_CPPFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) -MMD -MP -c $< -o $@

$(BUILD_DIR)/codec/%.o: %.c Makefile $(CONFIG_STAMP) $(QLINQ_HEADERS) | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CRYPTO_CPPFLAGS) -Isrc -It $(QLINQ_INC) $(CMSGPACK_INC) $(QLINQ_CPPFLAGS) $(CODEC_CPPFLAGS) $(CODEC_CFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) -MMD -MP -c $< -o $@

$(BUILD_DIR)/sdl/%.o: %.c Makefile $(CONFIG_STAMP) $(SDL_STAMP) $(QLINQ_HEADERS) | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CRYPTO_CPPFLAGS) -Isrc -It $(QLINQ_INC) $(CMSGPACK_INC) $(QLINQ_CPPFLAGS) $(CODEC_CPPFLAGS) $(CODEC_CFLAGS) $(SDL_CFLAGS) $(PIPEWIRE_CPPFLAGS) $(PIPEWIRE_CFLAGS) $(CFLAGS) $(VULTITAP_CFLAGS) -MMD -MP -c $< -o $@

.PHONY: all check test clean indent
all: $(TEST_APP_HELPER) $(SESSION_TEST) $(IPC_TEST)

check: all $(APP_RUNNER_TEST) $(AV_SYNC_TEST) $(OUTPUT_PACING_TEST) $(HELPER_TESTS)
	$(PROVE_RUN) t/01_core.t

test: all $(APP_RUNNER_TEST) $(AV_SYNC_TEST) $(OUTPUT_PACING_TEST) $(HELPER_TESTS) \
      qlinq $(CLI_EMIT_TEST) $(PASSTHROUGH_PACING_TEST) $(RECOVERY_TESTS) \
      $(DISCOVERY_TEST) $(CLIENT_UI_TEST) $(CLIENT_RUNTIME_TEST) \
      $(TRANSFER_TEST) $(SENDER_TEST) $(ARTIFACT_TEST) $(QLINQ_CLIENT) $(SDL_TESTS)
	$(PROVE_RUN) t/01_core.t t/02_discovery_ui.t t/03_transfer.t \
		t/04_client_runtime.t t/05_qlinq_loopback.t t/06_host_startup.t \
		t/07_shutdown.t t/08_transfer_smoke.t t/09_run_here.t \
		t/10_launcher.t t/11_join_requests.t t/12_provision.t t/13_client.t

clean:
	rm -rf -- $(BUILD_DIR)

FORMAT_SOURCES = $(shell find src t -type f \( -name '*.c' -o -name '*.h' \) | sort)

indent:
	clang-format -style=LLVM -i $(FORMAT_SOURCES)

$(TEST_APP_HELPER): $(call to_objs,t/test_app_main.c $(TEST_APP_SOURCE) $(COMPACT_SOURCE) $(HELPER_SDK_SOURCES)) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(COMPACT_LIBS) $(LDLIBS)

$(APP_RUNNER_TEST): $(call to_objs,t/app_runner_test.c src/host/app_runner.c src/media/picture.c src/ipc/record.c $(PLATFORM_SOURCES)) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(AV_SYNC_TEST): $(call to_objs,t/av_sync_test.c src/client/av_sync.c src/media/picture.c) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(SESSION_TEST): $(call to_objs,t/session_switch.c $(TEST_APP_SOURCE) $(COMPACT_SOURCE) $(SESSION_SOURCES)) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(COMPACT_LIBS) $(VTAP_HOST_LDLIBS) $(CRYPTO_LDLIBS) $(LDLIBS)

$(IPC_TEST): $(call to_objs,t/ipc.c $(TEST_APP_SOURCE) $(COMPACT_SOURCE) src/ipc/helper.c $(SESSION_SOURCES)) | $(BUILD_DIR) $(TEST_APP_HELPER)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(COMPACT_LIBS) $(VTAP_HOST_LDLIBS) $(CRYPTO_LDLIBS) $(LDLIBS)

APP_SDK_LIB = $(BUILD_DIR)/libvultitap-app.a
CLIENT_SDK_LIB = $(BUILD_DIR)/libvultitap-client.a
APP_SDK_OBJS = $(call to_objs,$(HELPER_SDK_SOURCES))
CLIENT_SDK_SRCS = $(CLIENT_RUNTIME_SOURCES) $(QLINQ_COMMON_SOURCES) $(RECORD_SOURCES) $(PLATFORM_BASE)
CLIENT_SDK_OBJS = $(call to_objs,$(CLIENT_SDK_SRCS))

SDK_DIR ?= $(BUILD_DIR)/sdk
SDK_PUBLIC_HEADERS = \
	apps/app.h \
	apps/checkpoint.h \
	client/intent_cli.h \
	client/launch_args.h \
	client/return_store.h \
	client/runtime.h \
	client/ui_state.h \
	fabric/discovery.h \
	fabric/frame_worker.h \
	fabric/grant.h \
	fabric/invite_token.h \
	fabric/qlinq_protocol.h \
	fabric/stream_source.h \
	ipc/codec.h \
	ipc/helper.h \
	ipc/record.h \
	ipc/wire.h \
	media/codecs.h \
	platform/base.h \
	platform/file.h \
	platform/platform.h

VTAP_PACK = $(BUILD_DIR)/vultitap-pack

.PHONY: sdk sdk-stage
sdk: $(APP_SDK_LIB) $(CLIENT_SDK_LIB)

sdk-stage: $(APP_SDK_LIB) $(CLIENT_SDK_LIB) $(QLINQ_LIB) $(if $(filter 1,$(VTAP)),$(VTAP_PACK))
	@QLINQ_LDLIBS=$(call quote,$(QLINQ_LDLIBS)) sh scripts/stage-sdk.sh $(call quote,$(SDK_DIR)) $(call quote,$(BUILD_DIR)) \
		$(call quote,$(QLINQ_LIB)) $(VTAP) $(QLINQ_HEADERS) -- $(SDK_PUBLIC_HEADERS)

.PHONY: check-sdk-headers
check-sdk-headers:
	@tmp=$$(mktemp -d) && trap 'rm -rf -- "$$tmp"' EXIT && \
	mkdir -p "$$tmp/include/vultitap" && \
	for h in $(QLINQ_HEADERS); do cp "$$h" "$$tmp/include/"; done && \
	for h in $(SDK_PUBLIC_HEADERS); do mkdir -p "$$tmp/include/vultitap/$$(dirname "$$h")" && cp "src/$$h" "$$tmp/include/vultitap/$$h"; done && \
	for h in $(SDK_PUBLIC_HEADERS); do \
		printf '#include "%s"\n' "$$h" | $(CC) $(CPPFLAGS) -I"$$tmp/include/vultitap" -isystem "$$tmp/include" -std=c11 -Wall -Wextra -Wpedantic -x c -fsyntax-only - || exit 1; \
		for std in c++17 c++20; do \
			printf 'extern "C" {\n#include "%s"\n}\n' "$$h" | $(CXX) $(CPPFLAGS) -I"$$tmp/include/vultitap" -isystem "$$tmp/include" -std=$$std -x c++ -fsyntax-only - || exit 1; \
		done; \
	done

$(APP_SDK_LIB): $(APP_SDK_OBJS)
	@rm -f $@.tmp
	$(AR) rcs $@.tmp $^
	@mv -f $@.tmp $@

CLIENT_SDK_LIBS = $(BUILD_DIR)/vultitap-client.libs
$(CLIENT_SDK_LIBS): $(CONFIG_STAMP)
	@printf '%s\n' $(call quote,$(strip $(COMPACT_LIBS) $(CODEC_LDLIBS))) > $@

$(CLIENT_SDK_LIB): $(CLIENT_SDK_OBJS) $(CLIENT_SDK_LIBS)
	@# Recreate the archive so removed or switched adapters cannot linger.
	@rm -f $@.tmp
	$(AR) rcs $@.tmp $(filter %.o,$^)
	@mv -f $@.tmp $@

.PHONY: host admin qlinq launcher check-qlinq check-network check-network-codecs check-provision check-run-here check-launcher check-join-requests
host: $(QLINQ_HOST)
admin: $(ADMIN_CLI)
launcher: $(LAUNCHER_CLI)
qlinq: $(QLINQ_HOST) $(ADMIN_CLI) $(LAUNCHER_CLI) $(QLINQ_LOOPBACK) $(TEST_APP_HELPER)

.PHONY: portable
portable: override CODEC_TARGET = portable
portable: $(QLINQ_HOST) $(ADMIN_CLI) $(LAUNCHER_CLI) $(TEST_APP_HELPER)

OUTPUT_PACING_WIRE = $(BUILD_DIR)/output-pacing-wire.o
$(OUTPUT_PACING_WIRE): src/ipc/record.c src/ipc/record.h src/apps/app.h Makefile $(CONFIG_STAMP) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Dvt_ipc_now=vt_wire_ipc_now -Isrc $(QLINQ_INC) $(CFLAGS) $(VULTITAP_CFLAGS) -MMD -MP -c $< -o $@

$(OUTPUT_PACING_TEST): $(call to_objs,t/output_pacing.c src/fabric/outputs.c src/fabric/stream_source.c src/fabric/discovery.c $(PLATFORM_SOURCES)) $(OUTPUT_PACING_WIRE) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(LDLIBS)

.PHONY: check-output-pacing
check-output-pacing: $(OUTPUT_PACING_TEST)
	$(OUTPUT_PACING_TEST)

$(PASSTHROUGH_PACING_TEST): $(call to_objs,t/passthrough_pacing_test.c $(filter-out src/fabric/qlinq_session.c,$(QLINQ_HOST_SOURCES)) $(SESSION_SOURCES)) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(QLINQ_LDLIBS) $(COMPACT_LIBS) $(VTAP_HOST_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)
.PHONY: check-passthrough-pacing
check-passthrough-pacing: $(PASSTHROUGH_PACING_TEST)
	$(PASSTHROUGH_PACING_TEST)

$(DISCOVERY_TEST): $(call to_objs,t/discovery.c src/fabric/discovery.c src/ipc/record.c) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(LDLIBS)

check-qlinq: qlinq $(CLI_EMIT_TEST) $(PASSTHROUGH_PACING_TEST) $(RECOVERY_TESTS) $(DISCOVERY_TEST) $(IPC_TEST) $(CLIENT_UI_TEST) $(CLIENT_RUNTIME_TEST)
	$(PROVE_RUN) t/02_discovery_ui.t t/04_client_runtime.t t/05_qlinq_loopback.t t/06_host_startup.t

check-network: $(NETWORK_BENCH)
	sh t/network_bench.sh $(NETWORK_BENCH) 0

check-network-codecs: $(NETWORK_BENCH)
	sh t/network_bench.sh $(NETWORK_BENCH) 1

.PHONY: check-hd-interactive check-uhd
check-hd-interactive: $(HD_INTERACTIVE_BENCH)
	@test -n "$(SCENE_HELPER)" || { echo "set SCENE_HELPER=/path/to/vultitap-scene" >&2; exit 1; }
	$(HD_INTERACTIVE_BENCH) $(SCENE_HELPER)

check-uhd: check-passthrough-pacing $(UHD_PASSTHROUGH_TEST)
	sh t/network_bench.sh $(UHD_PASSTHROUGH_TEST) 0

$(CLIENT_UI_TEST): $(call to_objs,t/client_ui_test.c $(CLIENT_UI_SOURCES) $(PLATFORM_BASE)) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(CLIENT_RUNTIME_TEST): $(call to_objs,src/ipc/helper.c t/client_runtime_test.c $(TEST_APP_SOURCE) $(CLIENT_RUNTIME_SOURCES) $(QLINQ_HOST_SOURCES) $(SESSION_SOURCES)) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(QLINQ_LDLIBS) $(COMPACT_LIBS) $(VTAP_HOST_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

$(BUILD_DIR)/ipc-audio-scheduler-test: $(call to_objs,t/ipc_audio_scheduler_test.c)
$(BUILD_DIR)/ipc-helper-recovery-test: $(call to_objs,t/ipc_helper_recovery_test.c)
$(HELPER_TESTS): $(call to_objs,$(filter-out src/ipc/helper.c src/ipc/wire.c,$(HELPER_SDK_SOURCES)) $(COMPACT_SOURCE)) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(COMPACT_LIBS) $(LDLIBS)

$(BUILD_DIR)/input-heartbeat-test: $(call to_objs,t/input_heartbeat_test.c $(filter-out src/client/runtime.c,$(CLIENT_SDK_SRCS))) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(QLINQ_LDLIBS) $(COMPACT_LIBS) $(CODEC_LDLIBS) $(LDLIBS)

$(BUILD_DIR)/camera-recovery-test: $(call to_objs,t/camera_recovery_test.c $(filter-out src/fabric/qlinq_session.c src/fabric/qlinq_protocol.c,$(QLINQ_HOST_SOURCES)) $(SESSION_SOURCES)) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(QLINQ_LDLIBS) $(COMPACT_LIBS) $(VTAP_HOST_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

$(BUILD_DIR)/net-video-retry-test: $(call to_objs,t/net_video_retry.c $(filter-out src/fabric/qlinq_session.c,$(QLINQ_HOST_SOURCES)) $(SESSION_SOURCES)) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(QLINQ_LDLIBS) $(COMPACT_LIBS) $(VTAP_HOST_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

.PHONY: check-vaapi
check-vaapi: $(BUILD_DIR)/vaapi-encode-test
	VULTITAP_VIDEO_ENCODER=vaapi VULTITAP_VIDEO_DECODER=software VULTITAP_VAAPI_DEVICE=/dev/null $< --bad-device
	VULTITAP_VIDEO_ENCODER=vaapi VULTITAP_VIDEO_DECODER=software $<

$(BUILD_DIR)/vaapi-encode-test: $(call to_objs,t/vaapi_encode_test.c src/media/codecs.c) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(CODEC_LDLIBS) $(LDLIBS)

$(BUILD_DIR)/venus-keyframe-test: $(call to_objs,t/venus_keyframe_test.c $(filter-out src/fabric/qlinq_session.c src/media/codecs.c,$(QLINQ_HOST_SOURCES)) $(SESSION_SOURCES)) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(QLINQ_LDLIBS) $(COMPACT_LIBS) $(VTAP_HOST_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

$(BUILD_DIR)/remember-return-test: $(call to_objs,t/remember_return_test.c $(filter-out src/client/main.c,$(CLIENT_SOURCES))) $(CLIENT_SDK_LIB) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(QLINQ_LDLIBS) $(COMPACT_LIBS) $(CODEC_LDLIBS) $(SDL_LIBS) $(PIPEWIRE_LDLIBS) $(LDLIBS)

$(BUILD_DIR)/opus-stall-test: $(call to_objs,t/opus_stall_test.c $(TEST_APP_SOURCE) src/client/av_sync.c src/client/sdl_common.c src/client/prefs.c src/media/picture.c) $(CLIENT_SDK_LIB) $(APP_SDK_LIB) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(QLINQ_LDLIBS) $(COMPACT_LIBS) $(CODEC_LDLIBS) $(SDL_LIBS) $(LDLIBS)

$(BUILD_DIR)/client-recovery-test: $(call to_objs,t/client_recovery.c $(filter-out src/client/runtime.c,$(CLIENT_SDK_SRCS))) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(QLINQ_LDLIBS) $(COMPACT_LIBS) $(CODEC_LDLIBS) $(LDLIBS)

$(NETWORK_BENCH): $(call to_objs,t/network_bench.c $(TEST_APP_SOURCE) $(CLIENT_RUNTIME_SOURCES) $(QLINQ_HOST_SOURCES) $(SESSION_SOURCES)) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(QLINQ_LDLIBS) $(COMPACT_LIBS) $(VTAP_HOST_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

$(HD_INTERACTIVE_BENCH): $(call to_objs,t/hd_interactive_bench.c $(CLIENT_RUNTIME_SOURCES) $(QLINQ_HOST_SOURCES) $(SESSION_SOURCES)) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(QLINQ_LDLIBS) $(COMPACT_LIBS) $(VTAP_HOST_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

$(UHD_PASSTHROUGH_TEST): $(call to_objs,t/uhd_passthrough_test.c $(CLIENT_RUNTIME_SOURCES) $(QLINQ_HOST_SOURCES) $(SESSION_SOURCES)) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(QLINQ_LDLIBS) $(COMPACT_LIBS) $(VTAP_HOST_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

$(QLINQ_HOST): $(call to_objs,src/host/main.c src/host/cli.c $(HOST_PROVISION_SOURCES) $(QLINQ_HOST_SOURCES) $(SESSION_SOURCES)) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(QLINQ_LDLIBS) $(COMPACT_LIBS) $(VTAP_HOST_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

ADMIN_CLIENT_SOURCES = src/admin/client.c $(CMSGPACK_SOURCE)
$(ADMIN_CLI): $(call to_objs,src/admin/main.c $(ADMIN_CLIENT_SOURCES) src/admin/push_app.c $(TRANSFER_SOURCES) src/host/provision.c src/fabric/invite.c src/fabric/invite_host.c src/ipc/record.c $(PLATFORM_SOURCES)) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(QLINQ_LDLIBS) $(LDLIBS)

LAUNCHER_SOURCES = src/launcher/main.c src/launcher/run_here.c src/launcher/hosts.c src/launcher/dispatch.c src/launcher/manage.c src/launcher/join_client.c src/fabric/join_requests.c src/client/return_store.c
$(LAUNCHER_CLI): $(call to_objs,$(LAUNCHER_SOURCES) $(ADMIN_CLIENT_SOURCES) src/host/provision.c src/fabric/invite.c src/fabric/invite_host.c src/ipc/record.c $(PLATFORM_SOURCES)) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(QLINQ_LDLIBS) $(LDLIBS)

$(QLINQ_LOOPBACK): $(call to_objs,t/qlinq_loopback.c $(TEST_APP_SOURCE) $(QLINQ_HOST_SOURCES) $(SESSION_SOURCES)) $(QLINQ_LIB) | $(BUILD_DIR) $(IPC_TEST) $(TEST_APP_HELPER)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(QLINQ_LDLIBS) $(COMPACT_LIBS) $(VTAP_HOST_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

.PHONY: client
client: $(QLINQ_CLIENT)

$(QLINQ_CLIENT): $(call to_objs,$(CLIENT_SOURCES)) $(CLIENT_SDK_LIB) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(QLINQ_LDLIBS) $(COMPACT_LIBS) $(CODEC_LDLIBS) $(SDL_LIBS) $(PIPEWIRE_LDLIBS) $(LDLIBS)

.PHONY: check-client check-client-deps check-sdk-deps check-client-codecs
check-sdk-deps: $(CLIENT_SDK_LIB)
	sh t/client_deps.sh "$(NM)" $(CLIENT_SDK_LIB)

check-client-deps: $(QLINQ_CLIENT) $(CLIENT_SDK_LIB)
	sh t/client_deps.sh "$(NM)" $(QLINQ_CLIENT) $(CLIENT_SDK_LIB)

check-client: $(QLINQ_CLIENT) $(CLIENT_SDK_LIB) $(QLINQ_HOST) $(TEST_APP_HELPER) $(ADMIN_CLI) $(SDL_TESTS)
	$(PROVE_RUN) t/13_client.t

check-client-codecs: $(QLINQ_CLIENT) $(CLIENT_SDK_LIB) $(QLINQ_HOST) $(TEST_APP_HELPER) $(ADMIN_CLI) $(SDL_TESTS)
	VULTITAP_TEST_CODECS=1 $(PROVE_RUN) t/13_client.t

$(TRANSFER_TEST): $(call to_objs,t/transfer_protocol.c $(TRANSFER_SOURCES) $(PLATFORM_SOURCES)) $(OUTPUT_PACING_WIRE) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(SENDER_TEST): $(call to_objs,t/transfer_sender.c src/admin/push_app.c $(TRANSFER_SOURCES) $(PLATFORM_SOURCES)) $(OUTPUT_PACING_WIRE) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(CRYPTO_LDLIBS) $(LDLIBS)

ifeq ($(VTAP),1)
$(ARTIFACT_TEST): private override CPPFLAGS += -DVT_TEST_VTAP
$(ARTIFACT_TEST): src/vtap/writer.c src/platform/file.c $(VTAP_STAMP)
endif
$(ARTIFACT_TEST): t/artifact_store.c src/host/artifact.c src/host/artifact.h src/host/artifact_check.c src/host/artifact_check.h src/host/vtap_store.h $(VTAP_HOST_SOURCES) $(CONFIG_STAMP) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CRYPTO_CPPFLAGS) $(if $(filter 1,$(VTAP)),$(VTAP_ZSTD_CFLAGS)) -DVT_ARTIFACT_TEST_HOOKS -Isrc $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(VTAP_HOST_LDLIBS) $(CRYPTO_LDLIBS) $(LDLIBS)

.PHONY: check-transfer-protocol check-transfer check-artifact-store
check-artifact-store: $(ARTIFACT_TEST)
	$(ARTIFACT_TEST)

check-transfer-protocol: $(TRANSFER_TEST) $(SENDER_TEST)
	$(TRANSFER_TEST)
	$(SENDER_TEST)

check-transfer: $(TRANSFER_TEST) $(SENDER_TEST) $(ARTIFACT_TEST) $(QLINQ_HOST) $(ADMIN_CLI) $(QLINQ_CLIENT) $(TEST_APP_HELPER)
	$(PROVE_RUN) t/03_transfer.t t/08_transfer_smoke.t

.PHONY: check-shutdown
check-shutdown: $(QLINQ_HOST) $(ADMIN_CLI) $(TEST_APP_HELPER)
	$(PROVE_RUN) t/07_shutdown.t

check-run-here: $(LAUNCHER_CLI) $(QLINQ_HOST) $(ADMIN_CLI) $(TEST_APP_HELPER)
	$(PROVE_RUN) t/09_run_here.t

check-launcher: $(LAUNCHER_CLI) $(QLINQ_HOST) $(ADMIN_CLI) $(QLINQ_CLIENT) $(TEST_APP_HELPER)
	$(PROVE_RUN) t/10_launcher.t

check-join-requests: $(LAUNCHER_CLI) $(QLINQ_HOST) $(ADMIN_CLI) $(QLINQ_CLIENT) $(TEST_APP_HELPER)
	$(PROVE_RUN) t/11_join_requests.t

check-provision: $(TRANSFER_TEST) $(SENDER_TEST) $(ARTIFACT_TEST) $(LAUNCHER_CLI) $(QLINQ_HOST) $(ADMIN_CLI) $(QLINQ_CLIENT) $(TEST_APP_HELPER)
	$(PROVE_RUN) t/03_transfer.t t/07_shutdown.t t/08_transfer_smoke.t t/09_run_here.t t/10_launcher.t t/11_join_requests.t t/12_provision.t


.PHONY: check-multicast check-multicast-client
check-multicast: $(MULTICAST_TEST) $(QLINQ_HOST) $(TEST_APP_HELPER) $(ADMIN_CLI)
	VULTITAP_TEST_MULTICAST_MODE=host $(PROVE_RUN) t/14_multicast.t

check-multicast-client: $(QLINQ_HOST) $(QLINQ_CLIENT) $(TEST_APP_HELPER) $(ADMIN_CLI)
	VULTITAP_TEST_MULTICAST_MODE=client $(PROVE_RUN) t/14_multicast.t

$(MULTICAST_TEST): $(call to_objs,t/multicast_test.c $(TEST_APP_SOURCE) $(QLINQ_HOST_SOURCES) $(SESSION_SOURCES)) $(QLINQ_LIB) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(QLINQ_LDLIBS) $(COMPACT_LIBS) $(VTAP_HOST_LDLIBS) $(CODEC_LDLIBS) $(LDLIBS)

.PHONY: pack check-vtap
pack: $(VTAP_PACK)

$(VTAP_PACK): $(call to_objs,src/vtap/pack_main.c $(VTAP_SOURCES) src/platform/file.c) $(VTAP_STAMP) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $(filter %.o,$^) $(VTAP_ZSTD_LDLIBS) $(CRYPTO_LDLIBS) $(LDLIBS)

$(VTAP_TEST): $(call to_objs,t/vtap_test.c $(VTAP_SOURCES) src/platform/file.c) $(VTAP_STAMP) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $(filter %.o,$^) $(VTAP_ZSTD_LDLIBS) $(CRYPTO_LDLIBS) $(LDLIBS)

check-vtap: $(VTAP_PACK) $(VTAP_TEST)
	$(PROVE_RUN) t/15_vtap.t

.PHONY: check-vtap-smoke
check-vtap-smoke: $(VTAP_PACK) $(QLINQ_HOST) $(ADMIN_CLI) $(QLINQ_CLIENT) $(TEST_APP_HELPER) $(APP_SDK_LIB)
	@test "$(VTAP)" = "1" || { echo "check-vtap-smoke requires VTAP=1" >&2; exit 1; }
	$(MAKE) BUILD_DIR=$(BUILD_DIR)/vtap-lean VTAP=0 $(BUILD_DIR)/vtap-lean/vultitap-host
	CC=$(call quote,$(CC)) VT_SANITIZE_FLAGS=$(call quote,$(SANITIZE_FLAGS)) python3 -B t/vtap_smoke.py $(QLINQ_HOST) $(BUILD_DIR)/vtap-lean/vultitap-host $(ADMIN_CLI) $(QLINQ_CLIENT) $(VTAP_PACK) $(APP_SDK_LIB)

.PHONY: check-build-config
check-build-config:
	sh t/build_config.sh

$(CLI_EMIT_TEST): $(call to_objs,t/intent_cli_emit.c src/client/intent_cli.c $(CMSGPACK_SOURCE) $(PLATFORM_BASE)) | $(BUILD_DIR)
	$(CC) -pthread $(LDFLAGS) -o $@ $^ $(LDLIBS)

.PHONY: check-intent-cli
check-intent-cli: $(CLI_EMIT_TEST)
	python3 -B t/intent_cli_json.py $(CLI_EMIT_TEST)

INSTALL_BINS = $(QLINQ_HOST) $(QLINQ_CLIENT) $(ADMIN_CLI) $(LAUNCHER_CLI) $(VTAP_PACK)

.PHONY: strip install install-strip
strip:
	@for b in $(INSTALL_BINS); do \
		if [ -f "$$b" ]; then \
			$(STRIP) -o "$$b.stripped" "$$b" && chmod 0755 "$$b.stripped" && mv -f "$$b.stripped" "$$b" || exit 1; \
		fi; \
	done

install:
	mkdir -p -- "$(DESTDIR)$(BINDIR)"
	@found=0; for b in $(INSTALL_BINS); do \
		if [ -f "$$b" ]; then \
			found=1; name=$$(basename "$$b"); \
			cp "$$b" "$(DESTDIR)$(BINDIR)/$$name.tmp" && chmod 0755 "$(DESTDIR)$(BINDIR)/$$name.tmp" && mv -f "$(DESTDIR)$(BINDIR)/$$name.tmp" "$(DESTDIR)$(BINDIR)/$$name" || exit 1; \
		fi; \
	done; \
	if [ "$$found" -eq 0 ]; then echo "no built binaries found in $(BUILD_DIR); build host, client, admin, or pack first" >&2; exit 1; fi

install-strip:
	mkdir -p -- "$(DESTDIR)$(BINDIR)"
	@found=0; for b in $(INSTALL_BINS); do \
		if [ -f "$$b" ]; then \
			found=1; name=$$(basename "$$b"); \
			$(STRIP) -o "$(DESTDIR)$(BINDIR)/$$name.tmp" "$$b" && chmod 0755 "$(DESTDIR)$(BINDIR)/$$name.tmp" && mv -f "$(DESTDIR)$(BINDIR)/$$name.tmp" "$(DESTDIR)$(BINDIR)/$$name" || exit 1; \
		fi; \
	done; \
	if [ "$$found" -eq 0 ]; then echo "no built binaries found in $(BUILD_DIR); build host, client, admin, launcher, or pack first" >&2; exit 1; fi
