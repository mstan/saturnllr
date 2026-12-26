#include "present_scale.h"
#include "present_layout.h"

#include <stdlib.h>
#include <string.h>

struct SaturnScaleSpan { unsigned low, high, first, last; }; /* First and last weights, in 1/output units. */

static struct SaturnScaleSpan span(unsigned index, unsigned size, unsigned output)
{
    const uint64_t first = (uint64_t)index * size, last = first + size;
    struct SaturnScaleSpan s = {.low = (unsigned)(first / output), .high = (unsigned)((last - 1) / output)};
    s.first = (unsigned)((s.low == s.high ? last : (uint64_t)(s.low + 1) * output) - first);
    s.last = (unsigned)(last - (uint64_t)s.high * output);
    return s;
}

static void scale_row(const SaturnPresentScale *scale, const uint8_t *source, float *out)
{
    const float whole = (float)scale->output;
    for (unsigned x = 0; x < scale->output; ++x) {
        const struct SaturnScaleSpan s = scale->spans[x];
        const uint8_t *pixel = source + (size_t)s.low * 3;
        float sum[3];
        for (unsigned i = 0; i < 3; ++i)
            sum[i] = pixel[i] * (float)s.first;
        for (unsigned at = s.low + 1; at < s.high; ++at) {
            pixel += 3;
            for (unsigned i = 0; i < 3; ++i)
                sum[i] += pixel[i] * whole;
        }
        if (s.high != s.low) {
            pixel += 3;
            for (unsigned i = 0; i < 3; ++i)
                sum[i] += pixel[i] * (float)s.last;
        }
        for (unsigned i = 0; i < 3; ++i)
            *out++ = sum[i];
    }
}

bool saturn_present_scale(SaturnPresentScale *scale, const uint8_t *rgb, unsigned width, unsigned height,
                          uint8_t *output, size_t pitch, unsigned output_width, unsigned output_height)
{
    if (!width || !height || !output_width || !output_height)
        return false;
    const size_t values = (size_t)output_width * 3;
    if (scale->width != width || scale->output != output_width) {
        struct SaturnScaleSpan *spans = realloc(scale->spans, output_width * sizeof(*spans));
        if (!spans)
            return false;
        scale->spans = spans;
        scale->width = width;
        scale->output = output_width;
        for (unsigned x = 0; x < output_width; ++x)
            spans[x] = span(x, width, output_width);
    }
    if (scale->row_values < values) {
        float *rows = realloc(scale->rows, 2 * values * sizeof(*rows));
        if (!rows)
            return false;
        scale->rows = rows;
        scale->row_values = values;
    }
    float *row = scale->rows, *sum = scale->rows + values;
    const float whole = 1.0f / ((float)width * (float)height);
    unsigned loaded = height;
    struct SaturnScaleSpan previous = {.low = height};
    for (unsigned y = 0; y < output_height; ++y, output += pitch) {
        const struct SaturnScaleSpan s = span(y, height, output_height);
        if (y && s.low == s.high && previous.low == previous.high && previous.low == s.low) {
            memcpy(output, output - pitch, values); /* The same picture line again. */
            continue;
        }
        previous = s;
        memset(sum, 0, values * sizeof(*sum));
        for (unsigned at = s.low; at <= s.high; ++at) {
            if (loaded != at)
                scale_row(scale, rgb + (size_t)at * width * 3, row);
            loaded = at;
            const float weight = (float)(at == s.low ? s.first : at == s.high ? s.last : output_height) * whole;
            for (size_t i = 0; i < values; ++i)
                sum[i] += row[i] * weight;
        }
        for (size_t i = 0; i < values; ++i)
            output[i] = (uint8_t)(sum[i] + 0.5f);
    }
    return true;
}

bool saturn_present_window(SaturnPresentScale *scale, const uint8_t *rgb, unsigned width, unsigned height,
                           unsigned native_width, bool hard, uint8_t *window, unsigned window_width, unsigned window_height)
{
    const size_t pitch = (size_t)window_width * 3;
    memset(window, 0, pitch * window_height);
    const SaturnPresentRect place = saturn_present_layout((int)window_width, (int)window_height, width, native_width);
    if (place.width <= 0 || place.height <= 0)
        return true;
    window += (size_t)place.y * pitch + (size_t)place.x * 3;
    const unsigned columns = (unsigned)place.width, rows = (unsigned)place.height;
    if (!hard)
        return saturn_present_scale(scale, rgb, width, height, window, pitch, columns, rows);
    for (unsigned y = 0; y < rows; ++y, window += pitch) {
        const uint8_t *line = rgb + (size_t)((2 * (uint64_t)y + 1) * height / (2 * rows)) * width * 3;
        for (unsigned x = 0; x < columns; ++x)
            memcpy(window + (size_t)x * 3, line + (size_t)((2 * (uint64_t)x + 1) * width / (2 * columns)) * 3, 3);
    }
    return true;
}

void saturn_present_scale_free(SaturnPresentScale *scale)
{
    free(scale->spans);
    free(scale->rows);
    *scale = (SaturnPresentScale){0};
}
