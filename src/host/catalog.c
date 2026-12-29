#include "host/session.h"

#include <sys/stat.h>
#include <unistd.h>

bool vt_catalog_executable_available(const char *path) {
  struct stat st;
  return path && *path && stat(path, &st) == 0 && S_ISREG(st.st_mode) &&
         access(path, X_OK) == 0;
}
