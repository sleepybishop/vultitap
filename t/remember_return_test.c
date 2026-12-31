/* exercise viewer callbacks without opening SDL or a network */
#define main viewer_program_main
#define vt_client_export_return stub_vt_client_export_return
#define vt_return_record_save stub_vt_return_record_save
#include "../src/client/main.c"
#undef main
#undef vt_client_export_return
#undef vt_return_record_save
#include <assert.h>

static vt_return_record exported;
static unsigned saves;
static bool record_exists;

bool stub_vt_client_export_return(const vt_client_runtime *rt,
                                  vt_return_record *rec) {
  (void)rt;
  *rec = exported;
  return true;
}
bool stub_vt_return_record_save(const char *path, const vt_return_record *rec) {
  (void)path;
  (void)rec;
  saves++;
  record_exists = true;
  return true;
}
int main(void) {
  vt_client_runtime rt = {.have_welcome = true, .have_state = true};
  client viewer = {.rt = &rt, .remember_path = "return.vtr"};
  snprintf(exported.address, sizeof(exported.address), "127.0.0.1");
  exported.port = 1234;
  snprintf(exported.tls_name, sizeof(exported.tls_name), "first.local");
  snprintf(exported.app_id, sizeof(exported.app_id), "same-app");
  snprintf(exported.app_profile, sizeof(exported.app_profile), "same-profile");
  on_rt_connected(&viewer, false);
  maybe_save_return(&viewer, false);
  assert(record_exists && saves == 1);
  /* forget-return removes a record during the live session */
  record_exists = false;
  maybe_save_return(&viewer, false);
  on_rt_connected(&viewer, true);
  maybe_save_return(&viewer, false);
  assert(!record_exists && saves == 1);
  /* a different host with identical app/profile needs its own record */
  exported.port++;
  maybe_save_return(&viewer, false);
  assert(record_exists && saves == 2);
  snprintf(exported.address, sizeof(exported.address), "127.0.0.2");
  maybe_save_return(&viewer, false);
  assert(saves == 3);
  snprintf(exported.tls_name, sizeof(exported.tls_name), "second.local");
  maybe_save_return(&viewer, false);
  assert(saves == 4);
  exported.trust_size = 1;
  exported.trust[0] = 7;
  maybe_save_return(&viewer, false);
  assert(saves == 5);
  exported.trust[0] = 8;
  maybe_save_return(&viewer, false);
  assert(saves == 6);
  record_exists = false;
  on_rt_connected(&viewer, false);
  maybe_save_return(&viewer, false);
  assert(record_exists && saves == 7);
  return 0;
}
