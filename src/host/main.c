#define _POSIX_C_SOURCE 200809L

#include "host/session.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stop_requested;

static void handle_signal(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

static bool install_signals(void)
{
    struct sigaction action = {.sa_handler = handle_signal};
    return sigemptyset(&action.sa_mask) == 0 &&
           sigaction(SIGINT, &action, NULL) == 0 &&
           sigaction(SIGTERM, &action, NULL) == 0;
}

static bool select_app(vt_session *session, const char *id)
{
    switch (vt_session_select(session, id)) {
    case VT_SELECT_OK:
        printf("running %s (generation %" PRIu64 ")\n", id,
               vt_session_status(session).generation);
        return true;
    case VT_SELECT_UNKNOWN:
        fprintf(stderr, "unknown app: %s\n", id);
        break;
    case VT_SELECT_INVALID:
        fprintf(stderr, "invalid catalog entry: %s\n", id);
        break;
    case VT_SELECT_FAILED:
        fprintf(stderr, "idle: could not start %s\n", id);
        break;
    }
    return false;
}

static bool run_command(vt_session *session, char *line)
{
    const char *space = " \t\r\n";
    const char *command = strtok(line, space);
    const char *argument = strtok(NULL, space);
    if (!command) {
        return true;
    }
    if (strcmp(command, "list") == 0 && !argument) {
        const char *active = vt_session_status(session).app_id;
        for (size_t index = 0; index < vt_builtin_catalog_count; index++) {
            const char *id = vt_builtin_catalog[index].id;
            printf("%s%s\n", id, active && strcmp(id, active) == 0 ? " (active)" : "");
        }
    } else if (strcmp(command, "select") == 0 && argument && !strtok(NULL, space)) {
        select_app(session, argument);
    } else if (strcmp(command, "stop") == 0 && !argument) {
        return false;
    } else {
        fputs("commands: list, select <id>, stop\n", stderr);
    }
    return true;
}

static int poll_timeout(uint64_t now_ns, uint64_t wake_ns)
{
    if (wake_ns == UINT64_MAX) {
        return -1;
    }
    if (wake_ns <= now_ns) {
        return 0;
    }
    uint64_t remaining = wake_ns - now_ns;
    uint64_t ms = remaining / 1000000 + (remaining % 1000000 != 0);
    return ms > INT_MAX ? INT_MAX : (int)ms;
}

static uint64_t monotonic_ns(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        perror("clock_gettime");
        exit(EXIT_FAILURE);
    }
    return (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
}

static int run(vt_session *session)
{
    char line[256];
    size_t length = 0;
    bool bad_line = false;
    struct pollfd input = {.fd = STDIN_FILENO, .events = POLLIN};

    while (!stop_requested) {
        uint64_t wake_ns;
        if (vt_session_step(session, monotonic_ns(), &wake_ns) != 0) {
            fputs("idle: app step failed\n", stderr);
        }
        int ready = poll(&input, 1, poll_timeout(monotonic_ns(), wake_ns));
        if (stop_requested) {
            return EXIT_SUCCESS;
        }
        if (ready == 0 || (ready < 0 && errno == EINTR)) {
            continue;
        }
        if (ready < 0) {
            perror("poll");
            return EXIT_FAILURE;
        }

        char bytes[256];
        ssize_t count = read(STDIN_FILENO, bytes, sizeof(bytes));
        if (count < 0 && (errno == EINTR || errno == EAGAIN)) {
            continue;
        }
        if (count < 0) {
            perror("read");
            return EXIT_FAILURE;
        }
        if (count == 0) {
            if (!bad_line && length != 0) {
                line[length] = '\0';
                run_command(session, line);
            }
            return EXIT_SUCCESS;
        }
        for (ssize_t index = 0; index < count; index++) {
            if (bytes[index] == '\n') {
                line[length] = '\0';
                if (!bad_line && !run_command(session, line)) {
                    return EXIT_SUCCESS;
                }
                length = 0;
                bad_line = false;
            } else if (!bad_line) {
                if (length == sizeof(line) - 1 || bytes[index] == '\0') {
                    fputs("invalid command line\n", stderr);
                    bad_line = true;
                } else {
                    line[length++] = bytes[index];
                }
            }
        }
    }
    return EXIT_SUCCESS;
}

int main(int argc, char *argv[])
{
    bool help = argc == 2 && strcmp(argv[1], "--help") == 0;
    bool startup = argc == 3 && strcmp(argv[1], "--select") == 0;
    if (help || (argc != 1 && !startup)) {
        fputs("usage: vultitap-host [--select <id>]\n", help ? stdout : stderr);
        return help ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (!install_signals()) {
        perror("sigaction");
        return EXIT_FAILURE;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    vt_session *session = vt_session_create(vt_builtin_catalog, vt_builtin_catalog_count);
    if (!session) {
        fputs("could not allocate session\n", stderr);
        return EXIT_FAILURE;
    }
    int status = !startup || select_app(session, argv[2]) ? run(session) : EXIT_FAILURE;
    vt_session_destroy(session);
    return status;
}
