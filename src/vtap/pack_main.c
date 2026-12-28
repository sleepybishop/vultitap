#define _POSIX_C_SOURCE 200809L

#include "vtap/vtap.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(FILE *out) {
  fputs("usage:\n"
        "  vultitap-pack create <source-dir> <output.vtap>\n"
        "  vultitap-pack inspect <bundle.vtap>\n",
        out);
}

static void print_inventory(const vt_vtap_inventory *inv) {
  const vt_vtap_manifest *m = &inv->manifest;
  printf("format = %u\n", m->format);
  printf("id = %s\n", m->id);
  if (m->version[0]) {
    printf("version = %s\n", m->version);
  }
  printf("ipc = %u\n", m->ipc);
  printf("target = %s/%s (%s >= %s)\n", m->target.os, m->target.arch,
         m->target.abi, m->target.abi_min);
  printf("artifact_format = vtap-v1\n");
  printf("artifact_sha256 = %s\n", inv->archive_sha256);
  printf("artifact_bytes = %" PRIu64 "\n", inv->archive_bytes);
  printf("decompressed_bytes = %" PRIu64 "\n", inv->decompressed_bytes);
  printf("files = %zu\n", inv->count);
  for (size_t i = 0; i < inv->count; i++) {
    const vt_vtap_entry *e = &inv->entries[i];
    printf("  %04o %10" PRIu64 " %s  %s\n", e->mode, e->size, e->sha256,
           e->path);
  }
}

int main(int argc, char *argv[]) {
  if (argc < 2 || strcmp(argv[1], "--help") == 0 ||
      strcmp(argv[1], "-h") == 0) {
    usage(argc < 2 ? stderr : stdout);
    return argc < 2 ? EXIT_FAILURE : EXIT_SUCCESS;
  }
  char err[256] = {0};
  if (strcmp(argv[1], "create") == 0) {
    if (argc != 4) {
      usage(stderr);
      return EXIT_FAILURE;
    }
    vt_vtap_inventory inv = {0};
    if (!vt_vtap_pack_dir(argv[2], argv[3], &inv, err, sizeof(err))) {
      fprintf(stderr, "vultitap-pack: %s\n", err[0] ? err : "pack failed");
      return EXIT_FAILURE;
    }
    print_inventory(&inv);
    vt_vtap_inventory_free(&inv);
    return EXIT_SUCCESS;
  }
  if (strcmp(argv[1], "inspect") == 0) {
    if (argc != 3) {
      usage(stderr);
      return EXIT_FAILURE;
    }
    vt_vtap_inventory inv = {0};
    if (!vt_vtap_read_file(argv[2], NULL, &inv, NULL, err, sizeof(err))) {
      fprintf(stderr, "vultitap-pack: %s\n", err[0] ? err : "invalid bundle");
      return EXIT_FAILURE;
    }
    print_inventory(&inv);
    vt_vtap_inventory_free(&inv);
    return EXIT_SUCCESS;
  }
  usage(stderr);
  return EXIT_FAILURE;
}
