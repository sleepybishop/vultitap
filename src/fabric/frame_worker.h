#ifndef VULTITAP_FRAME_WORKER_H
#define VULTITAP_FRAME_WORKER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct vt_frame_worker vt_frame_worker;
typedef bool (*vt_frame_transform)(void *context, const void *input,
                                   void *output);

typedef struct {
  uint64_t input_replaced, output_replaced;
} vt_frame_worker_stats;

/* one running job and one pending job; new input replaces the pending job */
vt_frame_worker *vt_frame_worker_open(size_t input_size, size_t output_size,
                                      vt_frame_transform, void *context);
vt_frame_worker *vt_frame_worker_open_ex(size_t input_size, size_t output_size,
                                         vt_frame_transform,
                                         void (*free_input)(void *),
                                         void (*free_output)(void *),
                                         void *context);
void vt_frame_worker_close(vt_frame_worker *);

/* fill the returned slot and call submit on the same thread before taking
 * output */
void *vt_frame_worker_input(vt_frame_worker *);
void vt_frame_worker_submit(vt_frame_worker *);
void vt_frame_worker_cancel(vt_frame_worker *);

/* borrowed until the next successful take or close */
const void *vt_frame_worker_take(vt_frame_worker *, bool *ok);
bool vt_frame_worker_busy(vt_frame_worker *);
bool vt_frame_worker_input_pending(vt_frame_worker *);
bool vt_frame_worker_output_pending(vt_frame_worker *);
vt_frame_worker_stats vt_frame_worker_get_stats(vt_frame_worker *);

#endif
