#define _POSIX_C_SOURCE 200809L

#include "apps/checkpoint.h"
#include "apps/nds/nds.h"
#include "fabric/outputs.h"
#include "ipc/wire.h"

#include <assert.h>
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct vt_stream_source {
  size_t declared;
  unsigned posts[4];
  uint16_t top_px0;
  uint16_t bot_px0;
};

vt_stream_source *vt_stream_source_create(void) {
  return calloc(1, sizeof(struct vt_stream_source));
}

void vt_stream_source_destroy(vt_stream_source *s) { free(s); }

bool vt_stream_source_declare(vt_stream_source *s, uint64_t generation,
                              const vt_stream_offer *offers, size_t count) {
  (void)generation;
  (void)offers;
  if (!s || !count) {
    return false;
  }
  s->declared = count;
  return true;
}

bool vt_stream_source_post(vt_stream_source *s, uint64_t generation,
                           size_t slot, uint64_t sequence, uint64_t pts_ns,
                           bool keyframe, const void *data, size_t size) {
  (void)generation;
  (void)sequence;
  (void)pts_ns;
  (void)keyframe;
  if (!s || slot >= 4 || !data || size < 2) {
    return false;
  }
  s->posts[slot]++;
  if (slot == 1) {
    s->top_px0 = vt_get16(data);
  } else if (slot == 3) {
    s->bot_px0 = vt_get16(data);
  }
  return true;
}

static void write_file_bytes(const char *path, const void *data, size_t len) {
  FILE *f = fopen(path, "wb");
  assert(f);
  assert(fwrite(data, 1, len, f) == len);
  assert(fclose(f) == 0);
}

static size_t read_file_bytes(const char *path, uint8_t *buf, size_t cap) {
  FILE *f = fopen(path, "rb");
  assert(f);
  size_t n = fread(buf, 1, cap, f);
  assert(fclose(f) == 0);
  return n;
}

int main(int argc, char **argv) {
  if (argc != 2) {
    fprintf(stderr, "usage: %s <mock_nds_core.so>\n", argv[0]);
    return EXIT_FAILURE;
  }
  const char *core_path = argv[1];
  char dir_tpl[] = "/tmp/vt-nds-test-XXXXXX";
  char *dir = mkdtemp(dir_tpl);
  assert(dir);
  assert(setenv("VULTITAP_NDS_SYSTEM_DIR", dir, 1) == 0);
  assert(setenv("VULTITAP_NDS_SAVE_DIR", dir, 1) == 0);

  char rom_path[512], srm_path[512], bad_state_path[512];
  snprintf(rom_path, sizeof(rom_path), "%s/game.nds", dir);
  snprintf(srm_path, sizeof(srm_path), "%s/game.srm", dir);
  snprintf(bad_state_path, sizeof(bad_state_path), "%s/bad.state", dir);
  write_file_bytes(rom_path, "MOCKROM", 7);
  write_file_bytes(bad_state_path, "BADSTATE", 8);

  vt_stream_source *streams = vt_stream_source_create();
  assert(streams);
  vt_outputs outputs = {.generation = 1};

  /* 1. mismatched .srm file must be preserved untouched across open/run/close
   */
  const char existing_save[] = "EXISTING_PROGRESS_27_BYTES!";
  size_t existing_len = sizeof(existing_save) - 1;
  write_file_bytes(srm_path, existing_save, existing_len);
  vt_app *app = NULL;
  vt_nds_status status = {0};
  vt_config cfg = {
      .options = &status,
      .core_path = core_path,
      .rom_path = rom_path,
      .streams = streams,
  };
  char missing_dir[512];
  snprintf(missing_dir, sizeof(missing_dir), "%s/missing", dir);
  assert(setenv("VULTITAP_NDS_SAVE_DIR", missing_dir, 1) == 0);
  assert(vt_nds_ops.open(&cfg, &outputs, &app) != 0 && !app);
  assert(atomic_exchange(&status.notices, 0) == VT_NDS_SAVE_UNAVAILABLE);
  char oversized[600];
  memset(oversized, 'a', sizeof(oversized) - 1);
  oversized[sizeof(oversized) - 1] = 0;
  assert(setenv("VULTITAP_NDS_SAVE_DIR", oversized, 1) == 0);
  assert(vt_nds_ops.open(&cfg, &outputs, &app) != 0 && !app);
  assert(atomic_exchange(&status.notices, 0) == VT_NDS_SAVE_UNAVAILABLE);
  assert(setenv("VULTITAP_NDS_SAVE_DIR", dir, 1) == 0);
  assert(vt_nds_ops.open(&cfg, &outputs, &app) == 0 && app != NULL);
  uint64_t now = UINT64_C(1000000000), wake = 0;
  for (int i = 0; i < 4; i++) {
    assert(vt_nds_ops.step(app, now, &wake) == 0);
    now = wake;
  }
  vt_nds_ops.close(app);
  uint8_t srm_after[64] = {0};
  size_t srm_len = read_file_bytes(srm_path, srm_after, sizeof(srm_after));
  assert(srm_len == existing_len);
  assert(memcmp(srm_after, existing_save, existing_len) == 0);

  assert(atomic_exchange(&status.notices, 0) == VT_NDS_SAVE_UNAVAILABLE);

  /* 2. matching-size .srm loads, mutates, and persists cleanly */
  uint8_t good_save[16] = {10, 1, 2,  3,  4,  5,  6,  7,
                           8,  9, 10, 11, 12, 13, 14, 15};
  write_file_bytes(srm_path, good_save, sizeof(good_save));
  outputs.generation = 2;
  app = NULL;
  assert(vt_nds_ops.open(&cfg, &outputs, &app) == 0 && app != NULL);
  now = UINT64_C(1000000000);
  for (int i = 0; i < 3; i++) {
    assert(vt_nds_ops.step(app, now, &wake) == 0);
    now = wake;
  }
  vt_nds_ops.close(app);
  srm_len = read_file_bytes(srm_path, srm_after, sizeof(srm_after));
  assert(srm_len == 16 && srm_after[0] == 13 &&
         memcmp(srm_after + 1, good_save + 1, 15) == 0);

  /* 3. explicit bad startup state_path fails open and does not overwrite .srm
   */
  vt_config bad_cfg = cfg;
  bad_cfg.state_path = bad_state_path;
  outputs.generation = 3;
  app = NULL;
  assert(vt_nds_ops.open(&bad_cfg, &outputs, &app) != 0 && app == NULL);
  uint8_t srm_check[64] = {0};
  assert(read_file_bytes(srm_path, srm_check, sizeof(srm_check)) == 16);
  assert(memcmp(srm_check, srm_after, 16) == 0);

  /* 4. failed live restore rolls back to prior state; duplicate frames on even
   * ticks still publish valid screens (and melonds_mic_input_active=always) */
  memset(streams, 0, sizeof(*streams));
  assert(setenv("MOCK_NDS_DUPE_EVEN", "1", 1) == 0);
  outputs.generation = 4;
  app = NULL;
  assert(vt_nds_ops.open(&cfg, &outputs, &app) == 0 && app != NULL);
  now = UINT64_C(1000000000);
  for (int i = 0; i < 6; i++) {
    assert(vt_nds_ops.step(app, now, &wake) == 0);
    now = wake;
  }
  /* frame 0 was NULL, frame 1 painted tick=2, frame 2 (NULL dupe) published
   * tick=2, frame 3 painted tick=4, frame 4 (NULL dupe) published tick=4 */
  assert(streams->posts[0] == 2 && streams->posts[1] == 2 &&
         streams->posts[2] == 2 && streams->posts[3] == 2);
  assert(streams->top_px0 == 0x07e0);
  assert(streams->bot_px0 == 4);

  size_t snap_len = 0;
  void *snap_before = vt_nds_ops.snapshot(app, &snap_len);
  assert(snap_before && snap_len == 8);
  uint32_t tick_before = 0;
  memcpy(&tick_before, (uint8_t *)snap_before + 4, 4);
  assert(tick_before == 6);
  const uint8_t corrupt[8] = {0, 0, 0, 0, 9, 9, 9, 9};
  assert(!vt_nds_ops.restore(app, corrupt, sizeof(corrupt)));
  size_t after_len = 0;
  void *snap_after = vt_nds_ops.snapshot(app, &after_len);
  assert(snap_after && after_len == 8);
  uint32_t tick_after = 0;
  memcpy(&tick_after, (uint8_t *)snap_after + 4, 4);
  assert(tick_after == tick_before);
  free(snap_before);
  free(snap_after);

  uint8_t saved[64], after[64];
  size_t saved_size = read_file_bytes(srm_path, saved, sizeof(saved));
  assert(setenv("VT_MOCK_NDS_FAIL_RESTORE", "1", 1) == 0);
  assert(!vt_nds_ops.restore(app, corrupt, sizeof(corrupt)));
  assert(vt_nds_ops.step(app, now, &wake) == -1);
  vt_nds_ops.close(app);
  assert(read_file_bytes(srm_path, after, sizeof(after)) == saved_size);
  assert(!memcmp(saved, after, saved_size));
  unsetenv("VT_MOCK_NDS_FAIL_RESTORE");
  /* a directory replacing the save after startup forces atomic rename to
   * fail while leaving room for a recoverable sibling copy */
  app = NULL;
  assert(vt_nds_ops.open(&cfg, &outputs, &app) == 0 && app);
  assert(vt_nds_ops.step(app, now, &wake) == 0);
  assert(unlink(srm_path) == 0);
  assert(mkdir(srm_path, 0700) == 0);
  vt_nds_ops.close(app);
  char recovery[540];
  assert(atomic_exchange(&status.notices, 0) == VT_NDS_SAVE_RECOVERED);
  snprintf(recovery, sizeof(recovery), "%s.recovery.*", srm_path);
  glob_t matches = {0};
  assert(glob(recovery, 0, NULL, &matches) == 0 && matches.gl_pathc == 1);
  assert(read_file_bytes(matches.gl_pathv[0], after, sizeof(after)) == 16);
  assert(after[0] == saved[0] + 1 && !memcmp(after + 1, saved + 1, 15));
  assert(rmdir(srm_path) == 0);
  assert(rename(matches.gl_pathv[0], srm_path) == 0);
  globfree(&matches);
  vt_stream_source_destroy(streams);
  unlink(bad_state_path);
  unlink(srm_path);
  unlink(rom_path);
  rmdir(dir);
  puts("NDS adapter SRAM safety, restore rollback, mic config and dupe-frame "
       "tests passed.");
  return EXIT_SUCCESS;
}
