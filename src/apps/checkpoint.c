#define _POSIX_C_SOURCE 200809L

#include "apps/checkpoint.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void *vt_state_read(const char *path, size_t max_size, size_t *length)
{
    FILE *file = fopen(path, "rb");
    if (!file) {
        return NULL;
    }
    void *bytes = NULL;
    long size = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    if (size > 0 && (size_t)size <= max_size && fseek(file, 0, SEEK_SET) == 0) {
        bytes = malloc((size_t)size);
        if (bytes && fread(bytes, 1, (size_t)size, file) != (size_t)size) {
            free(bytes);
            bytes = NULL;
        }
    }
    fclose(file);
    if (bytes) {
        *length = (size_t)size;
    }
    return bytes;
}

bool vt_state_write(const char *path, const void *state, size_t size)
{
    static const char suffix[] = ".tmp.XXXXXX";
    size_t length = strlen(path);
    char *temp = malloc(length + sizeof(suffix));
    if (!temp) {
        return false;
    }
    memcpy(temp, path, length);
    memcpy(temp + length, suffix, sizeof(suffix));
    int fd = mkstemp(temp);
    if (fd < 0) {
        free(temp);
        return false;
    }
    FILE *file = fdopen(fd, "wb");
    bool saved = false;
    if (file) {
        saved = fwrite(state, 1, size, file) == size && fflush(file) == 0 && fsync(fd) == 0;
        saved = fclose(file) == 0 && saved;
        saved = saved && rename(temp, path) == 0;
    } else {
        close(fd);
    }
    if (!saved) {
        unlink(temp);
    }
    free(temp);
    return saved;
}
