/* aa_canvas over a 32-bit premultiplied ARGB buffer (wl_shm format ARGB8888), with FreeType text
 * found through fontconfig. Used by the Wayland app and by headless PNG snapshots on Linux. */
#ifndef AA_SW_CANVAS_H
#define AA_SW_CANVAS_H
#include "ui/ui.h"
#include <stdint.h>
typedef struct aa_sw aa_sw;
/* size: UI font size in logical px; scale: device pixels per logical px */
aa_sw *aa_sw_new(double size, double scale);
void aa_sw_free(aa_sw *g);
/* binds a w*h pixel buffer (stride in bytes) for one frame; coordinates passed to the UI are logical */
void aa_sw_begin(aa_sw *g, uint32_t *px, int w, int h, int stride, aa_canvas *out);
int aa_sw_write_png(const uint32_t *px, int w, int h, int stride, const char *path);
int aa_sw_snapshot(aa_ui *u, double w, double h, double scale, const char *png_path);
#endif
