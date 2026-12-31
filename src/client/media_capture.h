#ifndef VULTITAP_CLIENT_MEDIA_CAPTURE_H
#define VULTITAP_CLIENT_MEDIA_CAPTURE_H

#include "apps/app.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct vt_media_capture vt_media_capture;

vt_media_capture *vt_media_capture_create(void);
void vt_media_capture_destroy(vt_media_capture *cap);

bool vt_media_capture_open_camera(vt_media_capture *cap, uint32_t max_w,
                                  uint32_t max_h, unsigned want_fps);
void vt_media_capture_close_camera(vt_media_capture *cap);
bool vt_media_capture_camera_active(const vt_media_capture *cap);
unsigned vt_media_capture_camera_fps(const vt_media_capture *cap);
void vt_media_capture_set_camera_paused(vt_media_capture *cap, bool paused);
void vt_media_capture_clear_camera(vt_media_capture *cap);
/* returns true when a new I420 frame is available in *out_yuv (borrowed) */
bool vt_media_capture_poll_camera(vt_media_capture *cap, vt_video *out_yuv);

bool vt_media_capture_open_mic(vt_media_capture *cap, uint32_t sample_rate);
void vt_media_capture_close_mic(vt_media_capture *cap);
bool vt_media_capture_mic_active(const vt_media_capture *cap);
uint32_t vt_media_capture_mic_rate(const vt_media_capture *cap);
void vt_media_capture_set_mic_paused(vt_media_capture *cap, bool paused);
void vt_media_capture_clear_mic(vt_media_capture *cap);
/* drains up to max_frames of mono S16 PCM; returns frame count read */
size_t vt_media_capture_poll_mic(vt_media_capture *cap, int16_t *mono,
                                 size_t max_frames);

#endif
