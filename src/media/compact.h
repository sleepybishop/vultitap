#ifndef VULTITAP_MEDIA_COMPACT_H
#define VULTITAP_MEDIA_COMPACT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* the v1 compact format is fixed; builds without its codec use video/main
 * and can still forward application-defined tracks as opaque records */
typedef struct vt_compact_encoder vt_compact_encoder;

bool vt_compact_available(void);
/* start with a NULL encoder; zero means the caller should use raw video */
size_t vt_compact_encode(vt_compact_encoder **encoder, uint8_t *dst, size_t cap,
                         const uint8_t *src, size_t size);
void vt_compact_close(vt_compact_encoder *encoder);
/* accept only a complete frame of the expected decoded size */
bool vt_compact_decode(uint8_t *dst, size_t expected, const uint8_t *src,
                       size_t size);
/* decompress up to cap bytes; returns decoded length or zero on error */
size_t vt_compact_decode_bound(uint8_t *dst, size_t cap, const uint8_t *src,
                               size_t size);

#endif
