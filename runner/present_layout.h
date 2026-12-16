#ifndef SATURNLLR_PRESENT_LAYOUT_H
#define SATURNLLR_PRESENT_LAYOUT_H

/* Output geometry for the desktop picture, computed by the pinned
 * recomp-presentation-core layout. Rendering stays engine-owned. */
typedef struct {
    int x, y, width, height;
} SaturnPresentRect;

#ifdef __cplusplus
extern "C" {
#endif
/* Largest centred destination for a picture whose native area is 4:3 and
 * whose width may include widescreen side margins: picture_width columns
 * span 4 * picture_width / (3 * native_width) of the native height. Returns
 * an empty rectangle when nothing fits. */
SaturnPresentRect saturn_present_layout(int drawable_width, int drawable_height,
                                        unsigned picture_width, unsigned native_width);
#ifdef __cplusplus
}
#endif

#endif
