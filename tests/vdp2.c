#include "vdp2.h"
#ifdef SATURNLLR_GPU_VIDEO
#include "vdp2_gpu_frame.h"
#endif

#include <stdio.h>
#include <string.h>

#define CHECK(test) do { if (!(test)) { fputs(#test "\n", stderr); return 1; } } while (0)

enum { WIDTH = 320, HEIGHT = 224, MARGIN = 16, TABLE = 0x40000 };

static SaturnVdp2 video;
static uint8_t sprites[512 * 256 * 2], rgb[(WIDTH + 2 * MARGIN) * HEIGHT * 3];

static bool set(unsigned offset, uint16_t value)
{
    return saturn_vdp2_write(&video, 0x05f80000 + offset, 2, value);
}

static bool store(unsigned offset, unsigned size, uint32_t value)
{
    return saturn_vdp2_write(&video, 0x05e00000 + offset, size, value);
}

static bool render(unsigned margin)
{
    unsigned width, height;
    return saturn_vdp2_render_wide(&video, sprites, NULL, margin, 3, rgb, sizeof(rgb), &width, &height) &&
           width == WIDTH + 2 * margin && height == HEIGHT;
}

/* Every dot of the test bitmaps shows its own source row. */
static bool rows_match(unsigned margin, int left, unsigned top, const unsigned *entries, unsigned stride, unsigned delay)
{
    const uint8_t *pixel = rgb;
    for (unsigned y = 0; y < HEIGHT; ++y) {
        for (int x = -(int)margin; x < WIDTH + (int)margin; ++x, pixel += 3) {
            const int shown = x < 0 ? 0 : x >= WIDTH ? WIDTH - 1 : x;
            int column = (left % 8 + shown) / 8 - (int)delay;
            if (column < 0)
                column = delay == 1 ? 0 : WIDTH / 8;
            const unsigned scroll = entries ? entries[(unsigned)column * stride] : 0;
            const unsigned row = (((top + scroll) >> 8) + y) & 255;
            if ((pixel[0] >> 3 | (pixel[1] >> 3) << 5) != (int)row) {
                fprintf(stderr, "x=%d y=%u: expected row %u\n", x, y, row);
                return false;
            }
        }
    }
    return true;
}

static int vertical_cell_scroll(void)
{
    saturn_vdp2_power_on(&video);
    for (unsigned y = 0; y < 256; ++y) {
        memset(video.vram + y * 512, (int)y, 512);           /* NBG0 */
        memset(video.vram + 0x20000 + y * 512, (int)y, 512); /* NBG1 */
        CHECK(saturn_vdp2_write(&video, 0x05f00000 + y * 2, 2, y));
    }
    /* Fractions of one half in the register and in every other entry must carry. */
    unsigned entries[2 * (WIDTH / 8 + 2)];
    for (unsigned i = 0; i < sizeof(entries) / sizeof(*entries); ++i) {
        entries[i] = (i * 5 + 1) * 256 + (i % 4 < 2 ? 128 : 0);
        CHECK(store(TABLE + 4 * i, 4, entries[i] << 8));
    }
    CHECK(set(0x000, 0x8000) && set(0x020, 0x0301) && set(0x028, 0x1212) && set(0x03c, 0x0010));
    CHECK(set(0x070, 3) && set(0x074, 2) && set(0x076, 0x8000) && set(0x078, 1) && set(0x07c, 1));
    CHECK(set(0x080, 14) && set(0x084, 7) && set(0x088, 1) && set(0x08c, 1));
    CHECK(set(0x09a, 1) && set(0x09c, 2) && set(0x0f8, 0x0007));

    CHECK(!render(0)); /* No bank reads the table. */
    CHECK(set(0x010, 0xcfff) && !render(0)); /* Only the other bank reads it. */
    CHECK(set(0x010, 0) && set(0x018, 0xcfff) && render(0));
    CHECK(rows_match(0, 3, 0x280, entries, 1, 0));
    CHECK(render(MARGIN) && rows_match(MARGIN, 3, 0x280, entries, 1, 0));
#ifdef SATURNLLR_GPU_VIDEO
    static SaturnVdp2GpuFrame frame;
    CHECK(saturn_vdp2_gpu_prepare(&video, 0, 0, &frame));
    CHECK(frame.layers[0].cell_scroll_table == TABLE && frame.layers[0].cell_scroll_step == 4 &&
          frame.layers[0].cell_scroll_delay == 0);
    CHECK(frame.lines[1].x == 3 && frame.lines[1].y == 3.5f && frame.lines[1].step_x == 1);
#endif
    CHECK(set(0x018, 0xfcff) && render(0) && rows_match(0, 3, 0x280, entries, 1, 0)); /* T1 */
    CHECK(set(0x018, 0xffcf) && render(0) && rows_match(0, 3, 0x280, entries, 1, 1)); /* T2 */
    CHECK(set(0x018, 0xffff) && set(0x01a, 0xfcff) && render(0) && rows_match(0, 3, 0x280, entries, 1, 2)); /* T5 */
#ifdef SATURNLLR_GPU_VIDEO
    CHECK(saturn_vdp2_gpu_prepare(&video, 0, 0, &frame) && frame.layers[0].cell_scroll_delay == 2);
#endif
    CHECK(set(0x018, 0xcfff) && !render(0)); /* Two reads in one cycle. */
    CHECK(set(0x01a, 0xffff) && render(0));

    /* Only unscaled columns are established, and only from an aligned dot in a reduction mode. */
    CHECK(set(0x078, 0) && set(0x07a, 0x8000) && !render(0));
    CHECK(set(0x078, 1) && set(0x07a, 0) && set(0x098, 1) && !render(0));
    CHECK(set(0x070, 8) && render(0) && rows_match(0, 8, 0x280, entries, 1, 0));
    CHECK(set(0x070, 3) && set(0x098, 0));

    /* Mosaic has priority, even without a table read. */
    CHECK(set(0x018, 0xffff) && set(0x022, 1) && render(0) && rows_match(0, 3, 0x280, NULL, 0, 0));
    CHECK(set(0x022, 0));

    /* Both layers share the table, one entry each in the order of their reads. */
    CHECK(set(0x020, 0x0303) && set(0x09a, 0x0101) && set(0x018, 0xcdff));
    CHECK(render(0) && rows_match(0, 3, 0x280, entries, 2, 0));
    CHECK(set(0x0f8, 0x0700) && render(0) && rows_match(0, 14, 0x700, entries + 1, 2, 0));
#ifdef SATURNLLR_GPU_VIDEO
    CHECK(set(0x0f8, 0x0607) && saturn_vdp2_gpu_prepare(&video, 0, 0, &frame));
    CHECK(frame.layers[0].cell_scroll_table == TABLE && frame.layers[0].cell_scroll_step == 8);
    CHECK(frame.layers[1].cell_scroll_table == TABLE + 4 && frame.layers[1].cell_scroll_step == 8);
    CHECK(set(0x0f8, 0x0700));
#endif
    CHECK(set(0x018, 0xdcff) && render(0) && rows_match(0, 14, 0x700, entries, 2, 0));
    CHECK(set(0x022, 1) && !render(0)); /* A mosaic layer's own table reads. */
    CHECK(set(0x022, 0) && set(0x018, 0xcffd) && !render(0)); /* NBG1 at T3. */
    CHECK(set(0x00e, 0x0200) && set(0x018, 0xcfff) && set(0x01c, 0xdfff) && !render(0)); /* Both at T0. */
    return 0;
}

/* The tallest cell map is 2048 dots, the full range of the 11-bit integer part. */
static int tallest_map(void)
{
    enum { PAGE = 0x2000, PLANES = 4 * PAGE, ROWS = 256, COLUMNS = WIDTH / 8 };
    static const uint16_t registers[][2] = {
        {0x000, 0x8000}, {0x018, 0xcfff}, {0x020, 0x0101}, {0x028, 0x0010}, {0x030, 0x8000}, {0x03a, 0x0003},
        {0x040, 0x0404}, {0x042, 0x0808}, {0x074, 0x0005}, {0x078, 0x0001}, {0x07c, 0x0001}, {0x09a, 0x0001},
        {0x09c, 0x0002}, {0x0f8, 0x0007}
    };
    saturn_vdp2_power_on(&video);
    for (unsigned i = 0; i < sizeof(registers) / sizeof(*registers); ++i)
        CHECK(set(registers[i][0], registers[i][1]));
    /* Every cell row of the map has one color, its own number. */
    for (unsigned row = 0; row < ROWS; ++row) {
        CHECK(saturn_vdp2_write(&video, 0x05f00000 + row * 2, 2, row));
        memset(video.vram + row * 64, (int)row, 64);
        for (unsigned column = 0; column < 128; ++column) {
            const unsigned page = row / 64 * 2 + column / 64;
            CHECK(store(PLANES + page * PAGE + (row % 64 * 64 + column % 64) * 2, 2, row * 2));
        }
    }
    /* Bit 26 is set in every entry, and so are the bits that hardware ignores. */
    for (unsigned i = 0; i <= COLUMNS; ++i)
        CHECK(store(TABLE + 4 * i, 4, 0xf80000ff | (1024 + 25 * i) << 16));
    CHECK(render(0));
    for (unsigned y = 0; y < HEIGHT; ++y)
        for (unsigned x = 0; x < WIDTH; ++x) {
            const uint8_t *pixel = rgb + 3 * (y * WIDTH + x);
            const unsigned row = (5 + 1024 + 25 * (x / 8) + y) % 2048 / 8;
            CHECK((unsigned)(pixel[0] >> 3 | (pixel[1] >> 3) << 5) == row);
        }
    return 0;
}

/* The VDP2 manual's section 15.4 example: line and cell scroll (SCRCTL 0007) together show
   a 320-dot-wide picture whose dots are contiguous in a 512-dot-wide RGB bitmap. */
static int contiguous_bitmap(void)
{
    enum { LINES = 0x60000, CELLS = 0x70000, COLUMNS = WIDTH / 8 };
    static const uint16_t registers[][2] = {
        {0x000, 0x8000}, {0x00e, 0x0200}, {0x010, 0x4444}, {0x012, 0x4444}, {0x014, 0xffff}, {0x016, 0xffff},
        {0x018, 0x4444}, {0x01a, 0x4444}, {0x01c, 0xcfff}, {0x01e, 0xffff}, {0x020, 0x0001}, {0x028, 0x0042},
        {0x078, 0x0001}, {0x07c, 0x0001}, {0x09a, 0x0007}, {0x09c, 0x0003}, {0x09e, 0x8000}, {0x0a0, 0x0003},
        {0x0f8, 0x0007}
    };
    saturn_vdp2_power_on(&video);
    for (unsigned i = 0; i < sizeof(registers) / sizeof(*registers); ++i)
        CHECK(set(registers[i][0], registers[i][1]));
    for (unsigned i = 0; i < WIDTH * HEIGHT; ++i)
        CHECK(store(4 * i, 4, 0x80000000u | i));
    for (unsigned w = 0; w <= COLUMNS; ++w)
        CHECK(store(CELLS + 4 * w, 4, 0x400 * w));
    for (unsigned n = 0; n < HEIGHT; ++n) {
        const unsigned row = (0x80 * WIDTH * n) & 0x01ff0000;
        const unsigned next_row = 64 * ((row >> 16) + 1);
        const unsigned change = next_row >= COLUMNS * (n + 1) ? 64 : next_row - COLUMNS * n;
        CHECK(store(LINES + 8 * n, 4, (0x10000 * WIDTH * n) & 0x01ff0000));
        CHECK(store(LINES + 8 * n + 4, 4, row + 0x400 * (64 - change)));
    }
    CHECK(render(0));
    for (unsigned i = 0; i < WIDTH * HEIGHT; ++i)
        CHECK((rgb[3 * i] | (unsigned)rgb[3 * i + 1] << 8 | (unsigned)rgb[3 * i + 2] << 16) == i);
#ifdef SATURNLLR_GPU_VIDEO
    static SaturnVdp2GpuFrame frame;
    CHECK(saturn_vdp2_gpu_prepare(&video, 0, 0, &frame));
    CHECK(frame.layers[0].cell_scroll_table == CELLS && frame.layers[0].cell_scroll_step == 4);
    CHECK(frame.lines[1].x == 320 && frame.lines[1].y == 0.625f);
#endif
    return 0;
}

int main(void)
{
    return vertical_cell_scroll() || tallest_map() || contiguous_bitmap();
}
