BUILD_DIR ?= build
CFLAGS ?= -O2 -g
VULTITAP_CFLAGS = -std=c11 -Wall -Wextra -Wpedantic

PATTERN_SMOKE = $(BUILD_DIR)/pattern-smoke
PATTERN_SOURCE = src/apps/pattern/pattern.c
PATTERN_HEADERS = src/apps/app.h src/apps/pattern/pattern.h
HOST = $(BUILD_DIR)/vultitap-host
SESSION_TEST = $(BUILD_DIR)/session-switch
SESSION_SOURCES = $(PATTERN_SOURCE) src/host/session.c src/host/catalog.c src/fabric/router.c
SESSION_HEADERS = $(PATTERN_HEADERS) src/host/session.h src/fabric/router.h

.PHONY: all check clean
all: $(HOST) $(PATTERN_SMOKE) $(SESSION_TEST)

check: all
	$(PATTERN_SMOKE)
	$(SESSION_TEST)
	sh t/host_cli.sh $(HOST)

clean:
	rm -rf -- $(BUILD_DIR)

$(PATTERN_SMOKE): $(PATTERN_SOURCE) t/pattern_smoke.c $(PATTERN_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(HOST): src/host/main.c $(SESSION_SOURCES) $(SESSION_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(SESSION_TEST): t/session_switch.c $(SESSION_SOURCES) $(SESSION_HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) -Isrc $(CFLAGS) $(VULTITAP_CFLAGS) $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

$(BUILD_DIR):
	mkdir -p -- $@
