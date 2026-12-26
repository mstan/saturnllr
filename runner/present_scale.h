#ifndef SATURNLLR_PRESENT_SCALE_H
#define SATURNLLR_PRESENT_SCALE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Scale a 24-bit picture to its place on the screen. Each output pixel is the average of the
 * picture area it covers, like runner/shaders/present.hlsl. False: out of memory. */
typedef struct {
    unsigned width, output;
    struct SaturnScaleSpan *spans;
    float *rows;
    size_t row_values;
} SaturnPresentScale;

bool saturn_present_scale(SaturnPresentScale *scale, const uint8_t *rgb, unsigned width, unsigned height,
                          uint8_t *output, size_t pitch, unsigned output_width, unsigned output_height);
/* The whole window: the picture at saturn_present_layout with black around it. Hard: repeat picture pixels instead. */
bool saturn_present_window(SaturnPresentScale *scale, const uint8_t *rgb, unsigned width, unsigned height,
                           unsigned native_width, bool hard, uint8_t *window, unsigned window_width, unsigned window_height);
void saturn_present_scale_free(SaturnPresentScale *scale);

#endif
