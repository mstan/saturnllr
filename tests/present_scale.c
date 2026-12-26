/* The window scaler: every dot of the picture gets the same share of the screen at any window size. */
#include "present_scale.h"
#include "present_layout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(test) do { if (!(test)) { fputs(#test "\n", stderr); return 1; } } while (0)

enum { WIDTH = 352, HEIGHT = 224, MOST = 1600 };

static uint8_t picture[WIDTH * HEIGHT * 3], window[MOST * MOST * 3];
static SaturnPresentScale scale;

static void noise(void)
{
    unsigned seed = 1;
    for (size_t i = 0; i < sizeof(picture); ++i)
        picture[i] = (uint8_t)((seed = seed * 1103515245 + 12345) >> 16);
}

/* One white column, then one white row: the light on the screen must not depend on which one. */
static int even_dots(unsigned width, unsigned height)
{
    unsigned least = ~0u, most = 0;
    for (unsigned at = 0; at < WIDTH; ++at) {
        memset(picture, 0, sizeof(picture));
        for (unsigned y = 0; y < HEIGHT; ++y)
            picture[(y * WIDTH + at) * 3 + 1] = 255;
        CHECK(saturn_present_scale(&scale, picture, WIDTH, HEIGHT, window, width * 3, width, height));
        unsigned light = 0;
        for (unsigned x = 0; x < width; ++x)
            light += window[(height / 2 * width + x) * 3 + 1];
        least = light < least ? light : least;
        most = light > most ? light : most;
    }
    CHECK(most - least <= 4 && abs((int)(least + most) / 2 - (int)(255 * width / WIDTH)) <= 4);
    return 0;
}

int main(void)
{
    static const unsigned sizes[][2] = {{1440, 1080}, {960, 720}, {1067, 800}, {300, 200}, {353, 225}, {97, 1501}};
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); ++i)
        CHECK(!even_dots(sizes[i][0], sizes[i][1]));
    /* Whole multiples repeat the dots exactly, as they always did. */
    noise();
    CHECK(saturn_present_scale(&scale, picture, WIDTH, HEIGHT, window, WIDTH * 4 * 3, WIDTH * 4, HEIGHT * 3));
    for (unsigned y = 0; y < HEIGHT * 3; ++y)
        for (unsigned x = 0; x < WIDTH * 4; ++x)
            CHECK(!memcmp(window + (y * WIDTH * 4 + x) * 3, picture + (y / 3 * WIDTH + x / 4) * 3, 3));
    /* A 4:3 picture in a 16:9 window has black sides, and hard scaling uses the picture's own colors only. */
    memset(picture, 255, sizeof(picture));
    for (unsigned hard = 0; hard < 2; ++hard) {
        CHECK(saturn_present_window(&scale, picture, WIDTH, HEIGHT, WIDTH, hard != 0, window, 1600, 900));
        for (unsigned y = 0; y < 900; ++y)
            for (unsigned x = 0; x < 1600; ++x)
                CHECK(window[(y * 1600 + x) * 3] == (x >= 200 && x < 1400 ? 255 : 0));
    }
    saturn_present_scale_free(&scale);
    return 0;
}
