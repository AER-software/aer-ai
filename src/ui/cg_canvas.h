/* aa_canvas over CoreGraphics + CoreText (macOS, iOS, iPadOS). Coordinates are top-left origin. */
#ifndef AA_CG_CANVAS_H
#define AA_CG_CANVAS_H
#include "ui/ui.h"
#include <CoreGraphics/CoreGraphics.h>
typedef struct aa_cg aa_cg;
aa_cg *aa_cg_new(double font_size);
void aa_cg_free(aa_cg *g);
/* Binds a context whose user space is already top-left origin (flipped) for one frame. */
void aa_cg_begin(aa_cg *g, CGContextRef ctx, aa_canvas *out);
/* Renders the UI into a PNG (headless snapshot for tests and docs). 0 on success. */
int aa_cg_snapshot(aa_ui *u, double w, double h, double scale, const char *png_path);
#endif
