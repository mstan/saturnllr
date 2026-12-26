#include "vdp1.h"
#include "vdp2.h"
#ifdef SATURNLLR_GPU_VIDEO
#include "vdp2_gpu_frame.h"
#endif

#include <stdio.h>
#include <string.h>

#define CHECK(test) do { if (!(test)) { fputs(#test "\n", stderr); return 1; } } while (0)

enum { WIDTH = 320, HEIGHT = 224, MARGIN = 16, TABLE = 0x40000 };

static SaturnVdp2 video;
static uint8_t sprites[512 * 256 * 2], rgb[2 * (352 + 2 * MARGIN) * HEIGHT * 3];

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
    /* Two banks can read together, but the table's bank reads for one layer only. */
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

typedef uint16_t Register[2];

static bool set_all(const Register *registers, size_t bytes)
{
    for (unsigned i = 0; i < bytes / sizeof(*registers); ++i)
        if (!set(registers[i][0], registers[i][1]))
            return false;
    return true;
}

/* Whether the software renderer accepts the scene. The GPU preparation must agree. */
static int accepted(void)
{
    unsigned width, height;
    const bool software = saturn_vdp2_render_wide(&video, sprites, NULL, 0, 0, rgb, sizeof(rgb), &width, &height);
#ifdef SATURNLLR_GPU_VIDEO
    static SaturnVdp2GpuFrame frame;
    if (saturn_vdp2_gpu_prepare(&video, 0, 0, &frame) != software)
        return -1;
#endif
    return software;
}

static bool only_normal_accepts(unsigned tvmd)
{
    return accepted() == 0 && set(0x000, tvmd & ~2u) && accepted() == 1 && set(0x000, tvmd);
}

static uint32_t rgb555(unsigned word)
{
    uint32_t color = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const unsigned part = (word >> (5 * i)) & 31;
        color |= (part << 3 | part >> 2) << (8 * i);
    }
    return color;
}

static uint32_t shown(unsigned width, unsigned column, unsigned y)
{
    const uint8_t *pixel = rgb + 3 * (y * width + column);
    return pixel[0] | (uint32_t)pixel[1] << 8 | (uint32_t)pixel[2] << 16;
}

static uint32_t mixed(uint32_t top, uint32_t second, unsigned top_part, unsigned second_part)
{
    uint32_t color = 0;
    for (unsigned shift = 0; shift < 24; shift += 8)
        color |= (((top >> shift & 255) * top_part + (second >> shift & 255) * second_part) / 32) << shift;
    return color;
}

static uint32_t half(uint32_t a, uint32_t b)
{
    return mixed(a, b, 16, 16);
}

/* A 1024 by 256 NBG0 bitmap in which neighboring dots and distant ones differ. */
static unsigned bitmap_pen(unsigned x, unsigned y)
{
    x &= 1023;
    return (x + 3 * (x >> 8) + y) & 255;
}

static uint32_t pen_color(unsigned pen)
{
    return rgb555(pen * 37);
}

enum { BACK = 0x60000, BACK_COLOR = 0x03e0, LINES = 0x70000 };

static bool high_scene(unsigned tvmd)
{
    static const Register registers[] = {
        {0x00e, 0x1000}, {0x010, 0x44ff}, {0x012, 0xffff}, {0x018, 0xffff}, {0x01a, 0xffff}, {0x020, 0x0101},
        {0x028, 0x001a}, {0x070, 3}, {0x078, 1}, {0x07c, 1}, {0x088, 1}, {0x08c, 1}, {0x0ac, BACK >> 17}, {0x0f8, 7}
    };
    saturn_vdp2_power_on(&video);
    memset(sprites, 0, sizeof(sprites));
    if (!set(0x000, tvmd) || !set_all(registers, sizeof(registers)) || !store(BACK, 2, BACK_COLOR))
        return false;
    for (unsigned i = 0; i < 256; ++i)
        if (!saturn_vdp2_write(&video, 0x05f00000 + i * 2, 2, i * 37))
            return false;
    for (unsigned y = 0; y < 256; ++y)
        for (unsigned x = 0; x < 1024; ++x)
            video.vram[y * 1024 + x] = (uint8_t)bitmap_pen(x, y);
    return true;
}

/* Beside the picture a layer's map goes on, or art that ends with the picture is reflected or keeps its last column. */
static int layers_beside_the_picture(void)
{
    static const unsigned ways[] = {1, 1 | 1u << SATURN_WIDE_MIRROR, 1 | 1u << SATURN_WIDE_EDGE, 1u << SATURN_WIDE_MIRROR};
    for (unsigned mode = 0; mode < 4; ++mode) {
        const int dots = (mode & 1 ? 352 : 320) << (mode >> 1), margin = MARGIN << (mode >> 1);
        for (unsigned way = 0; way < 4; ++way) {
            unsigned width, height;
            CHECK(high_scene(0x8000 | mode));
            CHECK(saturn_vdp2_render_wide(&video, sprites, NULL, MARGIN, ways[way], rgb, sizeof(rgb), &width, &height));
            CHECK((int)width == dots + 2 * margin);
            for (int x = -margin; x < dots + margin; ++x) {
                const bool side = x < 0 || x >= dots;
                const int column = !side || way == 0 ? x : way == 1 ? (x < 0 ? -1 - x : 2 * dots - 1 - x) : x < 0 ? 0 : dots - 1;
                for (unsigned y = 0; y < HEIGHT; y += 37)
                    CHECK(shown(width, (unsigned)(x + margin), y) ==
                          (side && way == 3 ? rgb555(BACK_COLOR) : pen_color(bitmap_pen((unsigned)(column + 3) & 1023, y))));
            }
        }
    }
    return 0;
}

/* VDP2 manual, chapter 2.1: scroll screens show one source dot in each of the 640 or 704 dots.
   The VDP1 frame has 320 or 352 dots for the same line time, so each covers two. */
static int high_resolution_dots(void)
{
    static uint8_t wide_sprites[SATURN_VDP1_WIDE_FRAME_SIZE];
    for (unsigned mode = 2; mode < 4; ++mode) {
        const unsigned normal = mode == 2 ? 320 : 352, dots = 2 * normal;
        unsigned width, height;
        CHECK(high_scene(0x8000 | mode));
        CHECK(accepted() == 1);
        CHECK(!saturn_vdp2_render(&video, sprites, rgb, dots * HEIGHT * 3 - 1, &width, &height));
        CHECK(saturn_vdp2_render(&video, sprites, rgb, dots * HEIGHT * 3, &width, &height));
        CHECK(width == dots && height == HEIGHT);
        for (unsigned y = 0; y < HEIGHT; ++y)
            for (unsigned x = 0; x < dots; ++x)
                CHECK(shown(width, x, y) == pen_color(bitmap_pen(x + 3, y)));

        /* Sprite words name their own column. The last display columns stay empty. */
        CHECK(set(0x0e0, 0x0020) && set(0x0f0, 7) && set(0x0f8, 1));
        for (unsigned y = 0; y < HEIGHT; ++y)
            for (unsigned x = 0; x < normal - 1; ++x) {
                sprites[(y * 512 + x) * 2] = (uint8_t)(0x80 | x >> 8);
                sprites[(y * 512 + x) * 2 + 1] = (uint8_t)x;
            }
        for (unsigned y = 0; y < HEIGHT; ++y)
            for (unsigned x = 0; x < SATURN_VDP1_WIDE_WIDTH; ++x) {
                uint8_t *word = wide_sprites + (y * SATURN_VDP1_WIDE_WIDTH + x) * 2;
                word[0] = (uint8_t)(0xc0 | x >> 8);
                word[1] = (uint8_t)x;
            }
        CHECK(saturn_vdp2_render_wide(&video, sprites, wide_sprites, MARGIN, 1, rgb, sizeof(rgb), &width, &height));
        CHECK(width == dots + 4 * MARGIN && height == HEIGHT);
        for (unsigned column = 0; column < width; ++column) {
            const unsigned sprite = column / 2; /* From the left margin. */
            const uint32_t expected =
                sprite < MARGIN || sprite >= MARGIN + normal ? rgb555(0x4000 | (sprite + SATURN_WIDE_MAX_MARGIN - MARGIN)) :
                sprite == MARGIN + normal - 1 ? pen_color(bitmap_pen(column - 2 * MARGIN + 3, 9)) :
                rgb555(sprite - MARGIN);
            CHECK(shown(width, column, 9) == expected);
        }
#ifdef SATURNLLR_GPU_VIDEO
        static SaturnVdp2GpuFrame frame;
        CHECK(saturn_vdp2_gpu_prepare(&video, MARGIN, 1, &frame));
        CHECK(frame.registers.native_width == dots && frame.registers.native_height == HEIGHT);
        CHECK(frame.registers.margin == 2 * MARGIN && frame.registers.high_resolution == 1);
        CHECK(frame.lines[7].x == 3 && frame.lines[7].y == 7 && frame.lines[7].step_x == 1);
        CHECK(set(0x000, 0x8000 | (mode - 2)) && saturn_vdp2_gpu_prepare(&video, MARGIN, 1, &frame));
        CHECK(frame.registers.native_width == normal && frame.registers.margin == MARGIN);
        CHECK(frame.registers.high_resolution == 0);
#endif
    }
    return 0;
}

/* Table 8.1: high-resolution window positions use all 10 bits, and bit 0 selects a single dot. */
static int high_resolution_windows(void)
{
    enum { DOTS = 704 };
    unsigned width, height;
    CHECK(high_scene(0x8003));
    CHECK(set(0x0c0, 5) && set(0x0c4, 601) && set(0x0c6, 0x1ff) && set(0x0d0, 2));
    CHECK(accepted() == 1 && saturn_vdp2_render(&video, sprites, rgb, sizeof(rgb), &width, &height));
    for (unsigned x = 0; x < DOTS; ++x)
        CHECK(shown(DOTS, x, 4) == (x >= 5 && x <= 601 ? rgb555(BACK_COLOR) : pen_color(bitmap_pen(x + 3, 4))));
#ifdef SATURNLLR_GPU_VIDEO
    static SaturnVdp2GpuFrame frame;
    CHECK(saturn_vdp2_gpu_prepare(&video, 0, 0, &frame) && frame.backdrop[4].horizontal[0] == (601u << 16 | 5));
#endif
    for (unsigned y = 0; y < HEIGHT; ++y)
        CHECK(store(LINES + 4 * y, 4, (3 * y + 1) << 16 | (3 * y + 5)));
    CHECK(set(0x0d8, 0x8000 | LINES >> 17) && set(0x0da, LINES >> 1 & 0xffff));
    CHECK(accepted() == 1 && saturn_vdp2_render(&video, sprites, rgb, sizeof(rgb), &width, &height));
    for (unsigned y = 0; y < HEIGHT; ++y)
        for (unsigned x = 0; x < DOTS; ++x)
            CHECK(shown(DOTS, x, y) == (x >= 3 * y + 1 && x <= 3 * y + 5 ? rgb555(BACK_COLOR)
                                                                         : pen_color(bitmap_pen(x + 3, y))));
#ifdef SATURNLLR_GPU_VIDEO
    CHECK(saturn_vdp2_gpu_prepare(&video, 0, 0, &frame));
    CHECK(frame.backdrop[222].horizontal[0] == (671u << 16 | 667));
#endif
    return 0;
}

/* Table 12.1: with color RAM mode 1 or 2, the second image must have an RGB format. */
static int high_resolution_color_calculation(void)
{
    enum { X = 77, Y = 5, SECOND = 0x84, SECOND_WORD = 0x8484 };
    unsigned width, height;
#define TOP_DOT (saturn_vdp2_render(&video, sprites, rgb, sizeof(rgb), &width, &height) ? shown(width, X, Y) : ~0u)
    CHECK(high_scene(0x8003));
    const uint32_t top = pen_color(bitmap_pen(X + 3, Y));
    memset(video.vram + TABLE, SECOND, sizeof(video.vram) - TABLE); /* NBG1 and the back screen. */
    CHECK(set(0x0ec, 1) && set(0x108, 15)); /* 16:16, manual page 244. */
    CHECK(TOP_DOT == half(top, rgb555(SECOND_WORD))); /* The back screen is RGB. */
    CHECK(set(0x0e8, 1) && TOP_DOT == top);           /* The line color screen is not. Its word selects pen 1. */
    CHECK(set(0x000, 0x8001) && TOP_DOT == half(top, pen_color(1)));
    CHECK(set(0x000, 0x8003) && set(0x0e8, 0));

    CHECK(set(0x020, 0x0303) && set(0x028, 0x121a) && set(0x03c, 0x0020) && set(0x018, 0x55ff) && set(0x0f8, 0x0607));
    CHECK(TOP_DOT == top);
    CHECK(set(0x000, 0x8001) && TOP_DOT == half(top, pen_color(SECOND))); /* Normal resolution has no limit. */
    CHECK(set(0x000, 0x8003) && set(0x00e, 0) && TOP_DOT == half(top, pen_color(SECOND))); /* Mode 0 has none. */
    CHECK(set(0x00e, 0x1000) && set(0x028, 0x321a) && set(0x018, 0x5555));
    CHECK(TOP_DOT == half(top, rgb555(SECOND_WORD))); /* A 32,768-color NBG1. */
    CHECK(accepted() == 1);
#undef TOP_DOT
    CHECK(set(0x0ec, 0x0401) && only_normal_accepts(0x8003)); /* Extended color calculation. */
    return 0;
}

/* Color calculation in normal resolution. Every scroll screen shows its first color RAM entry on every dot,
   so each image is one color and only the registers decide the result. */
enum { SCREENS = 5, SPRITE_PEN = 5 * 256 + 1, LINE_PEN = 6 * 256, DOT_X = 9, DOT_Y = 5 };
enum { LAYER_RATIO = 8, LINE_RATIO = 14, BACK_RATIO = 15 }; /* Byte-wide fields from 100, after the 8 sprite ratios. */
static const uint16_t screen_word[SCREENS] = {0x7fff, 0x001f, 0x4210, 0x7c08, 0x02ff};
enum { SPRITE_WORD = 0x56a3, LINE_WORD = 0x2be4, BACK_WORD = 0 };

static bool store_color(unsigned index, uint16_t word)
{
    return saturn_vdp2_write(&video, 0x05f00000 + index * 2, 2, word);
}

static bool flat_scene(void)
{
    static const Register registers[] = {
        {0x000, 0x8000}, {0x00e, 0x1000}, {0x0ac, BACK >> 17}, {0x0a8, LINES >> 17}, {0x0aa, LINES >> 1 & 0xffff},
        {0x0e4, 0x3210}, {0x0e6, 0x0054}
    };
    saturn_vdp2_power_on(&video);
    memset(video.vram, 0, sizeof(video.vram));
    memset(sprites, 0, sizeof(sprites));
    bool ok = set_all(registers, sizeof(registers)) && store(BACK, 2, BACK_WORD) && store(LINES, 2, LINE_PEN) &&
              store_color(SPRITE_PEN, SPRITE_WORD) && store_color(LINE_PEN, LINE_WORD);
    for (unsigned i = 0; i < SCREENS; ++i)
        ok = ok && store_color(256 * i, screen_word[i]);
    return ok;
}

/* Two screens at most, by priority. Screen SCREENS is no screen. */
static bool show(unsigned top, unsigned second)
{
    const unsigned enabled = (top < SCREENS ? 0x101u << top : 0) | (second < SCREENS ? 0x101u << second : 0);
    uint8_t priority[SCREENS + 1] = {0};
    priority[second] = 2;
    priority[top] = 6;
    return set(0x020, (uint16_t)enabled) && set(0x0f8, (uint16_t)(priority[1] << 8 | priority[0])) &&
           set(0x0fa, (uint16_t)(priority[3] << 8 | priority[2])) && set(0x0fc, priority[4]);
}

static void put_sprite(unsigned word)
{
    sprites[(DOT_Y * 512 + DOT_X) * 2] = (uint8_t)(word >> 8);
    sprites[(DOT_Y * 512 + DOT_X) * 2 + 1] = (uint8_t)word;
}

static bool set_ratios(unsigned field, unsigned value, unsigned others)
{
    bool ok = true;
    for (unsigned i = 0; i < 16; i += 2)
        ok = ok && set(0x100 + i, (uint16_t)((i + 1 == field ? value : others) << 8 | (i == field ? value : others)));
    return ok;
}

static uint32_t dot(void)
{
    return render(0) ? shown(WIDTH, DOT_X, DOT_Y) : ~0u;
}

/* VDP2 manual, pages 212 and 244: "Top Image : Second Image" for one register value, and what white over
   black then shows. */
static const struct { unsigned value, top, second, white; } ratio_table[] = {
    {0, 31, 1, 247}, {1, 30, 2, 239}, {7, 24, 8, 191}, {15, 16, 16, 127}, {16, 15, 17, 119}, {30, 1, 31, 7}, {31, 0, 32, 0}
};

static int color_calculation_ratio(void)
{
    enum { SECOND_RATIO = 0x200, ADD = 0x100, SPRITE = 0x40, LINE = 0x20, ALL_SCREENS = 0x1f };
#ifdef SATURNLLR_GPU_VIDEO
    static SaturnVdp2GpuFrame frame;
#endif
    const uint32_t back = rgb555(BACK_WORD), line = rgb555(LINE_WORD), sprite = rgb555(SPRITE_WORD);
    for (unsigned i = 0; i < sizeof(ratio_table) / sizeof(*ratio_table); ++i) {
        const unsigned value = ratio_table[i].value, top = ratio_table[i].top, second = ratio_table[i].second;
        const unsigned others = value ^ 9;
        CHECK(flat_scene());

        /* The top image selects: each scroll screen and each sprite register, over the back screen. */
        for (unsigned screen = 0; screen < SCREENS; ++screen) {
            CHECK(set(0x0ec, ALL_SCREENS) && show(screen, SCREENS) && set_ratios(LAYER_RATIO + screen, value, others));
            CHECK(dot() == mixed(rgb555(screen_word[screen]), back, top, second));
            CHECK(screen || (dot() & 255) == ratio_table[i].white);
#ifdef SATURNLLR_GPU_VIDEO
            CHECK(saturn_vdp2_gpu_prepare(&video, 0, 0, &frame) && frame.layers[screen].mix == top);
#endif
        }
        CHECK(set(0x0ec, SPRITE) && set(0x0e0, 0x0700) && set(0x0f0, 7) && show(SCREENS, 0));
        for (unsigned bank = 0; bank < 8; ++bank) {
            put_sprite(bank << 11 | 1);
            CHECK(set_ratios(bank, value, others) && dot() == mixed(sprite, rgb555(screen_word[0]), top, second));
#ifdef SATURNLLR_GPU_VIDEO
            CHECK(saturn_vdp2_gpu_prepare(&video, 0, 0, &frame) && frame.registers.sprite_ratio[bank] == top);
#endif
        }

        /* The second image selects: another screen, a sprite, the back screen and the line color screen.
           Only the top image's enable bit counts (page 242). */
        put_sprite(0);
        CHECK(set(0x0ec, SECOND_RATIO | 1));
        for (unsigned screen = 1; screen < SCREENS; ++screen) {
            CHECK(show(0, screen) && set_ratios(LAYER_RATIO + screen, value, others));
            CHECK(dot() == mixed(rgb555(screen_word[0]), rgb555(screen_word[screen]), top, second));
        }
        CHECK(show(0, SCREENS) && set(0x0f0, 1));
        for (unsigned bank = 0; bank < 8; ++bank) {
            put_sprite(bank << 11 | 1);
            CHECK(set_ratios(bank, value, others) && dot() == mixed(rgb555(screen_word[0]), sprite, top, second));
        }
        put_sprite(0);
        CHECK(set_ratios(BACK_RATIO, value, others) && dot() == mixed(rgb555(screen_word[0]), back, top, second));
        CHECK((dot() & 255) == ratio_table[i].white);
        CHECK(set(0x0e8, 1) && set_ratios(LINE_RATIO, value, others));
        CHECK(dot() == mixed(rgb555(screen_word[0]), line, top, second));

        /* The top image keeps its own ratio over the line color screen. */
        CHECK(set(0x0ec, ALL_SCREENS | LINE) && set_ratios(LAYER_RATIO, value, others));
        CHECK(dot() == mixed(rgb555(screen_word[0]), line, top, second));
#ifdef SATURNLLR_GPU_VIDEO
        CHECK(set_ratios(LINE_RATIO, value, others) && saturn_vdp2_gpu_prepare(&video, 0, 0, &frame));
        CHECK(frame.registers.line_mix == (others << 8 | value)); /* The shader converts this register. */
#endif

        /* The extended ratio is fixed at 2:2 (table 12.2), and adding ignores every ratio (page 241). */
        CHECK(set(0x0e8, 0) && set(0x0ec, ALL_SCREENS | 0x400) && set(0x00e, 0) && set(0x0e4, 0x3210));
        CHECK(show(1, 2) && set_ratios(LAYER_RATIO + 1, value, others));
        CHECK(dot() == mixed(rgb555(screen_word[1]), half(rgb555(screen_word[2]), back), top, second));
        CHECK(set(0x0ec, ALL_SCREENS | ADD) && dot() == rgb555(screen_word[1] | screen_word[2]));
    }
    return 0;
}

/* VDP2 manual, sections 10.3, 11.2 and 12.3: a screen's priority and color calculation can go by the character
   or the bitmap, and by each dot's color code too. */
static int special_functions(void)
{
    enum { NAMES = 0x10000, CHARACTER = 0x100, BITMAP = 0x20000, CODES = 0xc935, SPRITE_PRIORITY = 6 };
    static const Register maps[] = {
        {0x040, 0x0404}, {0x042, 0x0404}, {0x044, 0x0404}, {0x046, 0x0404}, {0x048, 0x0404}, {0x04a, 0x0404}, {0x04c, 0x0404},
        {0x04e, 0x0404}, {0x050, 0x0404}, {0x052, 0x0404}, {0x054, 0x0404}, {0x056, 0x0404}, {0x058, 0x0404}, {0x05a, 0x0404},
        {0x05c, 0x0404}, {0x05e, 0x0404}
    };
    enum { LONG_NAMES, SHORT_NAMES, BITMAPS, FORMATS };
    const uint32_t sprite = rgb555(SPRITE_WORD), back = rgb555(BACK_WORD);
    for (unsigned format = 0; format < FORMATS; ++format) {
        for (unsigned screen = 0; screen < SCREENS; ++screen) {
            if (format == BITMAPS && (screen == 2 || screen == 3))
                continue; /* These have no bitmaps. */
            CHECK(flat_scene() && set_all(maps, sizeof(maps)) && set(0x026, CODES) && set(0x0ec, 1u << screen));
            CHECK(show(screen, SCREENS) && set_ratios(LAYER_RATIO + screen, 15, 0) && set(0x0e0, 0) && set(0x0f0, SPRITE_PRIORITY));
            if (format == BITMAPS)
                CHECK(set(screen == 4 ? 0x02a : 0x028, screen == 0 ? 0x0012 : 0x1200) && set(0x03c, 0x0011) && set(0x03e, 0x0001));
            for (unsigned run = 0; run < 6 * 8; ++run) {
                const unsigned pen = run / 8 * 3, color_bit = run >> 1 & 1, priority_bit = run >> 2 & 1, second_code = run & 1;
                const unsigned code = (format == BITMAPS ? 0x40 : 0) + pen; /* With 256 colors only the low 4 bits count. */
                const unsigned index = 256 * screen + code, word = (screen_word[screen] ^ pen) | second_code << 15;
                const bool matches = (CODES >> (second_code ? 8 : 0)) >> (pen >> 1) & 1;
                const uint32_t color = rgb555(word), calculated = mixed(color, back, 16, 16);
                CHECK(store_color(index, (uint16_t)word) && set(0x024, (uint16_t)(second_code << screen)));
                for (unsigned i = 0; i < 32; ++i)
                    CHECK(store(CHARACTER * 32 + i, 1, pen * 0x11));
                for (unsigned i = 0; i < 2; ++i) { /* The rotation screen shows its first dot everywhere. */
                    if (format == LONG_NAMES)
                        CHECK(store(NAMES + 4 * i, 4, priority_bit << 29 | color_bit << 28 | CHARACTER));
                    else if (format == SHORT_NAMES)
                        CHECK(store(NAMES / 2 + 2 * i, 2, CHARACTER));
                    else
                        CHECK(store(BITMAP + i * (DOT_Y * 512 + DOT_X), 1, code));
                }
                if (format == SHORT_NAMES)
                    CHECK(set(0x030 + 2 * screen, (uint16_t)(0x8000 | priority_bit << 9 | color_bit << 8)));
                if (format == BITMAPS)
                    CHECK(set(screen == 4 ? 0x02e : 0x02c, (uint16_t)((priority_bit << 5 | color_bit << 4) << (screen == 1 ? 8 : 0))));
                for (unsigned mode = 0; mode < 4; ++mode) {
                    const bool calculates = mode == 0 || (mode == 1 && color_bit) || (mode == 2 && color_bit && matches) ||
                                            (mode == 3 && word >> 15);
                    CHECK(set(0x0ee, (uint16_t)(mode << (2 * screen))) && dot() == (calculates ? calculated : color));
                }
                CHECK(set(0x0ee, 0) && set(0x0ec, 0));
                put_sprite(1); /* It wins a tie, so the screen shows with its priority's low bit alone. */
                for (unsigned mode = 1; mode < 3; ++mode) {
                    const bool above = priority_bit && (mode == 1 || matches);
                    CHECK(set(0x0ea, (uint16_t)(mode << (2 * screen))) && dot() == (above ? color : sprite));
                }
                put_sprite(0);
                CHECK(set(0x0ea, 0) && set(0x0ec, (uint16_t)(1u << screen)) && store_color(index, screen_word[screen]));
            }
            /* No mode 3 for the priority, and no selection by dot for RGB colors. */
            CHECK(set(0x0ea, (uint16_t)(3u << (2 * screen))) && accepted() == 0 && set(0x0ea, 0) && accepted() == 1);
        }
    }
    CHECK(flat_scene() && show(0, SCREENS) && set(0x028, 0x0030) && set(0x0ec, 1) && set(0x026, CODES) && accepted() == 1);
    CHECK(set(0x0ee, 1) && accepted() == 1 && set(0x0ee, 2) && accepted() == 0);
    CHECK(set(0x0ee, 3) && accepted() == 1 && set(0x0ea, 2) && accepted() == 0);
    return 0;
}

/* The NiGHTS screen that lists a dream's scores: NBG1 calculates by dot, with no color code selected. */
static int nights_dream_data(void)
{
    static const Register registers[] = {
        {0x000, 0x8101}, {0x00e, 0x138c}, {0x010, 0x77ff}, {0x012, 0xffff}, {0x014, 0x55ff}, {0x016, 0xffff},
        {0x018, 0x3104}, {0x01a, 0xffff}, {0x01c, 0xffff}, {0x01e, 0xffff}, {0x020, 0x000b}, {0x028, 0x1100},
        {0x02a, 0x0130}, {0x078, 0x0001}, {0x088, 0x0001}, {0x09a, 0x0006}, {0x09c, 0x0002}, {0x09e, 0xf280},
        {0x0a0, 0x12f2}, {0x0a2, 0xf900}, {0x0a4, 0x0002}, {0x0a6, 0xfc00}, {0x0d0, 0x008f}, {0x0e0, 0x1223},
        {0x0ec, 0x0002}, {0x0ee, 0x0008}, {0x0f8, 0x0607}, {0x0fa, 0x0107}, {0x0fc, 0x0001}
    };
    saturn_vdp2_power_on(&video);
    CHECK(set_all(registers, sizeof(registers)) && accepted() == 1);
    return 0;
}

/* VDP2 manual, page 207: which sprite dots calculate. The color data's MSB is the top bit of the color RAM
   entry (figure 3.9), not of the frame buffer word. */
static int sprite_calculation_condition(void)
{
    enum { SPRITE = 0x40, MIXED_FORMATS = 0x20, SPRITE_WINDOW = 0x10, PRIORITY = 3, RGB_WORD = 0xd2a6 };
    const uint32_t behind = rgb555(screen_word[0]), palette = rgb555(SPRITE_WORD), direct = rgb555(RGB_WORD);
    CHECK(flat_scene() && show(SCREENS, 0) && set_ratios(0, 7, 7) && set(0x0ec, SPRITE));
    CHECK(set(0x0f0, 0x0100 | PRIORITY) && set(0x0f2, PRIORITY)); /* Bank 1 is behind the screen. */

    /* 0: at most the number, 1: equal, 2: at least. RGB dots have the priority of register 0. */
    for (unsigned condition = 0; condition < 3; ++condition) {
        for (unsigned number = 0; number < 8; ++number) {
            const bool calculates = condition == 0 ? PRIORITY <= number : condition == 1 ? PRIORITY == number : PRIORITY >= number;
            CHECK(set(0x0e0, (uint16_t)(condition << 12 | number << 8 | MIXED_FORMATS)));
            put_sprite(1);
            CHECK(dot() == (calculates ? mixed(palette, behind, 24, 8) : palette));
            put_sprite(RGB_WORD);
            CHECK(dot() == (calculates ? mixed(direct, behind, 24, 8) : direct));
        }
    }

    /* 3: the color data's MSB, in each color RAM mode. The number does not matter. */
    static const struct { uint16_t control; unsigned word; } dots[] = {
        {MIXED_FORMATS, 1}, {MIXED_FORMATS | 2, 1}, {0, 1}, /* Without RGB dots, the frame buffer's top bit is */
        {0, 0x8001},                                        /* a priority bit in types 0 and 1 */
        {SPRITE_WINDOW | 2, 1}, {SPRITE_WINDOW | 2, 0x8001} /* and the sprite window's in types 2 to 7. */
    };
    for (unsigned mode = 0; mode < 3; ++mode) {
        for (unsigned msb = 0; msb < 2; ++msb) {
            CHECK(set(0x00e, (uint16_t)(mode << 12)));
            const unsigned entry = (mode == 1 ? SPRITE_PEN : SPRITE_PEN & 0x3ff) * (mode == 2 ? 4 : 2);
            const uint32_t color = mode == 2 ? 0x123456 : palette;
            const uint32_t under = mode == 2 ? 0x654321 : behind;
            CHECK(mode < 2 ? saturn_vdp2_write(&video, 0x05f00000 + entry, 2, SPRITE_WORD | msb << 15)
                           : saturn_vdp2_write(&video, 0x05f00000 + entry, 4, color | msb << 31));
            CHECK(mode < 2 || saturn_vdp2_write(&video, 0x05f00000, 4, under));
            for (unsigned number = 0; number < 8; number += 7) {
                for (unsigned i = 0; i < sizeof(dots) / sizeof(*dots); ++i) {
                    CHECK(set(0x0e0, (uint16_t)(0x3000 | number << 8 | dots[i].control)));
                    put_sprite(dots[i].word);
                    CHECK(dot() == (msb ? mixed(color, under, 24, 8) : color));
                }
                CHECK(set(0x0e0, (uint16_t)(0x3000 | number << 8 | MIXED_FORMATS)));
                put_sprite(RGB_WORD);
                CHECK(dot() == mixed(direct, under, 24, 8));
            }
        }
    }
    CHECK(set(0x0ec, 0) && dot() == direct); /* Without the sprite enable bit nothing calculates. */
    return 0;
}

static uint32_t darkened(uint32_t color)
{
    return (color >> 1) & 0x7f7f7f;
}

/* VDP2 manual, section 14.1. */
static int sprite_shadows(void)
{
    enum { TRANSPARENT_SHADOW = 0x100, WINDOW = 0x10, MIXED_FORMATS = 0x20, SPRITE = 0x40 };
    static const uint16_t normal_shadow[8] = {0x7fe, 0x7fe, 0x7fe, 0x7fe, 0x3fe, 0x7fe, 0x3fe, 0x1fe};
    const uint32_t sprite = rgb555(SPRITE_WORD);
    for (unsigned type = 0; type < 8; ++type) {
        CHECK(flat_scene() && set(0x0e0, (uint16_t)type) && set(0x0f0, 0x0107) && set(0x0f2, 0x0101));
        CHECK(store(BACK, 2, 0x5294));
        /* Dark where the front screen takes shadows, whichever they are. The last one is the back screen. */
        for (unsigned screen = 0; screen <= SCREENS; ++screen) {
            const uint32_t lit = rgb555(screen < SCREENS ? screen_word[screen] : 0x5294);
            CHECK(show(screen, screen ? 0 : 1) && (screen < SCREENS || show(SCREENS, SCREENS)));
            for (unsigned enabled = 0; enabled < 2; ++enabled) {
                CHECK(set(0x0e2, (uint16_t)(enabled ? 1u << screen : 0x3f & ~(1u << screen))));
                put_sprite(normal_shadow[type]);
                CHECK(dot() == (enabled ? darkened(lit) : lit));
                put_sprite(normal_shadow[type] & ~2u);
                CHECK(dot() == rgb555(0)); /* The next lower code is a color. */
                if (type < 2)
                    continue;
                put_sprite(0x8000 | normal_shadow[type]);
                CHECK(dot() == (enabled ? darkened(lit) : lit));
                put_sprite(0x8000);
                CHECK(dot() == lit);
                CHECK(set(0x0e2, (uint16_t)(TRANSPARENT_SHADOW | (enabled ? 1u << screen : 0x3f & ~(1u << screen)))));
                CHECK(dot() == (enabled ? darkened(lit) : lit));
                CHECK(set(0x0e0, (uint16_t)(WINDOW | type)) && dot() == lit && set(0x0e0, (uint16_t)type));
            }
        }
        /* A marked sprite darkens itself, whatever the enable bits. */
        CHECK(show(0, SCREENS) && set(0x0e2, 0));
        put_sprite(1);
        CHECK(dot() == sprite);
        put_sprite(0x8001);
        CHECK(type < 2 || dot() == darkened(sprite));
        CHECK(type < 2 || (set(0x0e0, (uint16_t)(WINDOW | type)) && dot() == sprite));
        CHECK(set(0x0e0, (uint16_t)(MIXED_FORMATS | type)) && dot() == rgb555(1));
    }

    /* A shadow behind a screen, or with priority 0, does nothing. */
    CHECK(flat_scene() && set(0x0e0, 3) && set(0x0e2, 0x13f) && show(2, 1));
    for (unsigned priority = 0; priority < 8; ++priority) {
        const uint32_t lit = rgb555(screen_word[2]);
        CHECK(set(0x0f0, (uint16_t)priority));
        put_sprite(0x7fe);
        CHECK(dot() == (priority >= 6 ? darkened(lit) : lit));
        put_sprite(0x8000);
        CHECK(dot() == (priority >= 6 ? darkened(lit) : lit));
    }
    /* The result of a color calculation is darkened. */
    CHECK(set(0x0ec, 4) && set_ratios(LAYER_RATIO + 2, 7, 0));
    CHECK(dot() == darkened(mixed(rgb555(screen_word[2]), rgb555(screen_word[1]), 24, 8)));
    CHECK(set(0x0ec, SPRITE) && set(0x0e0, 0x0703) && set_ratios(0, 7, 0));
    put_sprite(0x8001);
    CHECK(dot() == darkened(mixed(sprite, rgb555(screen_word[2]), 24, 8)));
#ifdef SATURNLLR_GPU_VIDEO
    static SaturnVdp2GpuFrame frame;
    CHECK(saturn_vdp2_gpu_prepare(&video, 0, 0, &frame) && frame.registers.shadow_control == 0x13f);
#endif
    return 0;
}

/* VDP2 manual, pages 250 to 254. The two registers move every color part the other way, and some past its limits. */
static const int offset_value[2][3] = {{40, -100, 200}, {-90, 15, -256}};

static bool set_color_offsets(unsigned enabled, unsigned second_register)
{
    bool ok = set(0x110, (uint16_t)enabled) && set(0x112, (uint16_t)second_register);
    for (unsigned i = 0; i < 6; ++i)
        ok = ok && set(0x114 + 2 * i, (uint16_t)(offset_value[i / 3][i % 3] & 0x1ff));
    return ok;
}

static uint32_t shifted(uint32_t color, const int offset[3])
{
    uint32_t result = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const int part = (int)(color >> (8 * i) & 255) + offset[i];
        result |= (uint32_t)(part < 0 ? 0 : part > 255 ? 255 : part) << (8 * i);
    }
    return result;
}

static uint32_t added(uint32_t a, uint32_t b)
{
    uint32_t result = 0;
    for (unsigned shift = 0; shift < 24; shift += 8) {
        const unsigned sum = (a >> shift & 255) + (b >> shift & 255);
        result |= (sum > 255 ? 255 : sum) << shift;
    }
    return result;
}

/* Section 13.1: the offset is added to the result of the color calculation, and the bits of the top image
   select it. Page 256: the shadow comes after both. */
static int color_offset_after_calculation(void)
{
    enum { ALL = 0x5f, BACK_IMAGE = 5, SPRITE_IMAGE = 6, IMAGES = 7, BACK_TINT = 0x2d4b, SHADOW = 0x7fe };
    static const struct { bool top, others, second; } settings[] = {
        {true, false, false}, {true, true, true}, {true, true, false}, {false, true, false}
    };
    static const int none[3] = {0};
    const uint32_t back = rgb555(BACK_TINT), line = rgb555(LINE_WORD);
    CHECK(flat_scene() && store(BACK, 2, BACK_TINT) && set_ratios(16, 7, 7) && set(0x0e2, 0x3f));
    for (unsigned n = 0; n < sizeof(settings) / sizeof(*settings); ++n) {
        const int *const offset = settings[n].top ? offset_value[settings[n].second] : none;
#define SELECT(image) set_color_offsets((settings[n].top ? 1u << (image) : 0) | (settings[n].others ? 0x7f & ~(1u << (image)) : 0), \
                                        settings[n].second ? 1u << (image) : 0x7f & ~(1u << (image)))
        for (unsigned top = 0; top < IMAGES; ++top) {
            const uint32_t color = top < SCREENS ? rgb555(screen_word[top]) : top == BACK_IMAGE ? back : rgb555(SPRITE_WORD);
            CHECK(SELECT(top) && set(0x0f0, top == SPRITE_IMAGE ? 7 : 1) && set(0x0ec, ALL));
            if (top == BACK_IMAGE) { /* Nothing is behind it. */
                put_sprite(0);
                CHECK(show(SCREENS, SCREENS) && dot() == shifted(back, offset));
                put_sprite(SHADOW);
                CHECK(dot() == darkened(shifted(back, offset)));
                CHECK(set(0x000, 0x0100) && dot() == shifted(back, offset) && set(0x000, 0x8000));
                continue;
            }
            /* Behind it: a scroll screen, a sprite or the back screen. */
            for (unsigned behind = 0; behind < (top < SCREENS ? 3u : 2u); ++behind) {
                const unsigned screen = behind ? SCREENS : (top + 1) % SCREENS;
                const bool sprite = top < SCREENS && behind == 1;
                const uint32_t second = !behind ? rgb555(screen_word[screen]) : sprite ? rgb555(SPRITE_WORD) : back;
                CHECK(show(top < SCREENS ? top : SCREENS, screen) && set(0x0e0, 0x0700));
                put_sprite(top == SPRITE_IMAGE || sprite ? 1 : 0);
                CHECK(set(0x0ec, 0) && dot() == shifted(color, offset));
                CHECK(set(0x0ec, ALL) && dot() == shifted(mixed(color, second, 24, 8), offset));
                CHECK(set(0x0ec, ALL | 0x200) && dot() == shifted(mixed(color, second, 24, 8), offset));
                CHECK(set(0x0ec, ALL | 0x100) && dot() == shifted(added(color, second), offset));
                CHECK(set(0x0ec, ALL | 0x400));
                CHECK(dot() == shifted(mixed(color, !behind || sprite ? half(second, back) : second, 24, 8), offset));
                CHECK(set(0x0e8, 0x3f) && set(0x0ec, ALL) && dot() == shifted(mixed(color, line, 24, 8), offset));
                CHECK(set(0x0ec, ALL | 0x100) && dot() == shifted(added(color, line), offset) && set(0x0e8, 0));
                if (top < SCREENS && behind != 1) {
                    CHECK(set(0x0f0, 7));
                    put_sprite(SHADOW);
                } else if (top == SPRITE_IMAGE) {
                    CHECK(set(0x0e0, 0x0702));
                    put_sprite(0x8001);
                } else {
                    continue;
                }
                CHECK(dot() == darkened(shifted(added(color, second), offset)));
                CHECK(set(0x0f0, top == SPRITE_IMAGE ? 7 : 1));
            }
        }
    }
#undef SELECT

    /* In high resolution, also where table 12.1 rules the calculation out. */
    enum { X = 77, Y = 5 };
    unsigned width, height;
    CHECK(high_scene(0x8003) && set(0x0ec, 1) && set(0x108, 7) && set_color_offsets(1, 0));
    const uint32_t top = pen_color(bitmap_pen(X + 3, Y));
    CHECK(saturn_vdp2_render(&video, sprites, rgb, sizeof(rgb), &width, &height));
    CHECK(shown(width, X, Y) == shifted(mixed(top, rgb555(BACK_COLOR), 24, 8), offset_value[0]));
    CHECK(set(0x0e8, 1) && saturn_vdp2_render(&video, sprites, rgb, sizeof(rgb), &width, &height));
    CHECK(shown(width, X, Y) == shifted(top, offset_value[0]));
#ifdef SATURNLLR_GPU_VIDEO
    static SaturnVdp2GpuFrame frame;
    CHECK(set_color_offsets(0x55, 0x60) && store(BACK, 2, BACK_TINT) && saturn_vdp2_gpu_prepare(&video, 0, 0, &frame));
    CHECK(frame.backdrop[Y].back_color == back);
    for (unsigned image = 0; image < IMAGES; ++image)
        for (unsigned part = 0; part < 3; ++part)
            CHECK(frame.registers.color_offset[image][part] == (image & 1 ? 0 : offset_value[image == SPRITE_IMAGE][part]));
#endif
    return 0;
}

/* The rotation screen keeps the horizontal resolution of the normal modes. */
static int high_resolution_rotation(void)
{
    enum { PARAMETERS = 0x70000, DOTS = 704, ONE = 0x10000 };
    static const unsigned identity[] = {0x10, 0x14, 0x1c, 0x2c, 0x4c, 0x50};
    static const Register registers[] = {
        {0x010, 0xffff}, {0x020, 0x1010}, {0x02a, 0x1200}, {0x0bc, PARAMETERS >> 17},
        {0x0be, PARAMETERS >> 1 & 0xffff}, {0x0f8, 0}, {0x0fc, 7}
    };
    unsigned width, height;
    CHECK(high_scene(0x8003) && set_all(registers, sizeof(registers)));
    for (unsigned i = 0; i < sizeof(identity) / sizeof(*identity); ++i)
        CHECK(store(PARAMETERS + identity[i], 4, ONE));
    for (unsigned y = 0; y < 256; ++y)
        for (unsigned x = 0; x < 512; ++x)
            video.vram[y * 512 + x] = (uint8_t)(x + y);
    CHECK(accepted() == 1);
    CHECK(saturn_vdp2_render_wide(&video, sprites, NULL, MARGIN, 0x10, rgb, sizeof(rgb), &width, &height));
    CHECK(width == DOTS + 4 * MARGIN);
    for (unsigned column = 0; column < width; ++column)
        CHECK(shown(width, column, 6) == pen_color((column / 2 - MARGIN + 6) & 255));
    CHECK(set(0x022, 0x0110) && only_normal_accepts(0x8003) && set(0x022, 0)); /* Its mosaic width. */
    CHECK(set(0x02a, 0x4200) && only_normal_accepts(0x8003)); /* 16.77 million colors. */
    return 0;
}

/* A rotation screen that reads its scale from the second half of the color memory: one entry for each line or each dot. */
static int coefficients_in_color_memory(void)
{
    enum { PARAMETERS = 0x70000, ONE = 0x10000, FIRST = 0x40 };
    static const unsigned identity[] = {0x10, 0x14, 0x1c, 0x2c, 0x4c, 0x50};
    static const Register registers[] = {
        {0x00e, 0x9000}, {0x010, 0xffff}, {0x020, 0x1010}, {0x02a, 0x1200}, {0x0bc, PARAMETERS >> 17},
        {0x0be, PARAMETERS >> 1 & 0xffff}, {0x0f8, 0}, {0x0fc, 7}
    };
    for (unsigned way = 0; way < 4; ++way) {
        const bool words = way & 1, dots = way & 2;
        const unsigned bytes = words ? 2 : 4;
        CHECK(high_scene(0x8000) && set_all(registers, sizeof(registers)) && set(0x0b4, words ? 3 : 1));
        for (unsigned i = 0; i < sizeof(identity) / sizeof(*identity); ++i)
            CHECK(store(PARAMETERS + identity[i], 4, ONE));
        CHECK(store(PARAMETERS + 0x54, 4, FIRST * ONE) && store(PARAMETERS + (dots ? 0x5c : 0x58), 4, ONE));
        for (unsigned y = 0; y < 256; ++y)
            for (unsigned x = 0; x < 512; ++x)
                video.vram[y * 512 + x] = (uint8_t)(x + y);
        for (unsigned i = 0; i < WIDTH; ++i) { /* Every fifth entry is transparent. */
            const uint32_t scale = i % 5 == 4 ? UINT32_C(1) << (8 * bytes - 1) : (1 + i % 3) * (words ? 0x400 : ONE);
            for (unsigned part = 0; part < bytes; part += 2)
                CHECK(saturn_vdp2_write(&video, 0x05f00800 + (FIRST + i) * bytes + part, 2, scale >> (8 * (bytes - 2 - part)) & 0xffff));
        }
        CHECK(accepted() == 1 && render(0));
        for (unsigned y = 0; y < HEIGHT; ++y)
            for (unsigned x = 0; x < WIDTH; ++x) {
                const unsigned entry = dots ? x : y, scale = 1 + entry % 3;
                CHECK(shown(WIDTH, x, y) == (entry % 5 == 4 ? rgb555(BACK_COLOR) : pen_color((x * scale + y * scale) & 255)));
            }
        CHECK(set(0x00e, 0x8000) && accepted() == 0); /* Only beside 2,048 colors. */
    }
    return 0;
}

static int high_resolution_limits(void)
{
    CHECK(high_scene(0x8003));
    CHECK(set(0x010, 0xffff) && set(0x012, 0x44ff) && only_normal_accepts(0x8003)); /* Reads at T4 and T5 only. */
    CHECK(set(0x010, 0xff44) && set(0x012, 0xffff) && accepted() == 1);
    CHECK(set(0x010, 0x4fff) && accepted() == 0 && set(0x0f8, 0) && accepted() == 1 && set(0x0f8, 7));
    CHECK(set(0x010, 0x44ff) && set(0x098, 1) && accepted() == 0); /* Reduction doubles the reads. */
    CHECK(set(0x010, 0x4444) && accepted() == 1 && set(0x098, 0));
    CHECK(set(0x028, 0x0042) && only_normal_accepts(0x8003) && set(0x028, 0x001a));

    CHECK(set(0x018, 0xcfff) && set(0x09a, 1) && set(0x09c, TABLE >> 17) && only_normal_accepts(0x8003));
    CHECK(set(0x022, 1) && accepted() == 1); /* Mosaic disables vertical cell scroll. */
    CHECK(set(0x022, 0) && set(0x09a, 0) && accepted() == 1);

    /* The register write already refuses these modes. */
    static const unsigned unsupported[] = {0x80, 0xc0, 0x40, 0x20, 4};
    for (unsigned i = 0; i < sizeof(unsupported) / sizeof(*unsupported); ++i) {
        CHECK(!set(0x000, 0x8003 | unsupported[i]));
        video.tvmd = (uint16_t)(0x8003 | unsupported[i]);
        CHECK(accepted() == 0);
        video.tvmd = (uint16_t)(0x8000 | unsupported[i]);
        CHECK(accepted() == 0);
    }
    return 0;
}

/* The NiGHTS setup that first used 704 dots. NBG1 has 256 colors and 16 by 16 dot characters, NBG2 16 colors
   and 8 by 8. The recorded registers did not include the priorities (0f8 and 0fa), which are chosen here. */
static int nights_title(void)
{
    static const Register registers[] = {
        {0x000, 0x8103}, {0x00e, 0x138c}, {0x010, 0x55ff}, {0x012, 0xffff}, {0x014, 0x55ff}, {0x016, 0xffff},
        {0x018, 0x126f}, {0x01a, 0xffff}, {0x01c, 0xffff}, {0x01e, 0xffff}, {0x020, 0x0006}, {0x028, 0x1110},
        {0x02a, 0x1110}, {0x03a, 0x0004}, {0x078, 0x0001}, {0x088, 0x0001}, {0x09c, 0x0002}, {0x09e, 0xf280},
        {0x0a0, 0x0002}, {0x0a2, 0xf900}, {0x0a4, 0x0002}, {0x0a6, 0xfc00}, {0x0d8, 0x8002}, {0x0dc, 0x8002},
        {0x0e0, 0x3023}, {0x0ec, 0x0040}, {0x0f8, 0x0100}, {0x0fa, 0x0002}
    };
    unsigned width, height;
    saturn_vdp2_power_on(&video);
    CHECK(set_all(registers, sizeof(registers)) && accepted() == 1);
    CHECK(saturn_vdp2_render(&video, sprites, rgb, sizeof(rgb), &width, &height) && width == 704 && height == 224);
#ifdef SATURNLLR_GPU_VIDEO
    static SaturnVdp2GpuFrame frame;
    CHECK(saturn_vdp2_gpu_prepare(&video, 0, 0, &frame));
    CHECK(frame.registers.enabled == 6 && frame.registers.native_width == 704);
    CHECK(frame.layers[1].bits_per_pixel == 8 && frame.layers[1].cell_size == 16 && frame.layers[1].pages_wide == 2);
    CHECK(frame.layers[2].bits_per_pixel == 4 && frame.layers[2].cell_size == 8 && frame.layers[2].pages_wide == 1);
#endif
    CHECK(set(0x014, 0xffff) && accepted() == 1); /* One bank with both character reads is enough. */
    CHECK(set(0x010, 0x5fff) && set(0x014, 0xf5ff) && accepted() == 0); /* Half of them in each is not. */
    CHECK(set(0x010, 0x55ff) && set(0x018, 0xf26f) && accepted() == 0); /* No NBG1 pattern names. */
    CHECK(set(0x018, 0x12ff) && accepted() == 0);                       /* No NBG2 characters. */
    CHECK(set(0x0fa, 0) && accepted() == 1);
    return 0;
}

/* A window that reaches a side of the picture covers the margin there. One of only the first dot is empty. */
static int windows_in_margins(void)
{
    static const struct { unsigned left, right; bool line, covers_left, covers_right; } window[] = {
        {0, 319, false, true, true}, {0, 319, true, true, true}, {0, 100, false, true, false},
        {200, 319, true, false, true}, {40, 90, false, false, false}, {0, 0, true, false, false}
    };
    enum { DOTS = WIDTH + 2 * MARGIN };
    for (unsigned i = 0; i < sizeof(window) / sizeof(*window); ++i) {
        const unsigned left = window[i].left, right = window[i].right;
        CHECK(high_scene(0x8000) && set(0x0c6, 0x1ff) && set(0x0d0, 2));
        CHECK(set(0x0c0, (uint16_t)(2 * left)) && set(0x0c4, (uint16_t)(2 * right)));
        if (window[i].line) {
            for (unsigned y = 0; y < HEIGHT; ++y)
                CHECK(store(LINES + 4 * y, 4, 2 * left << 16 | 2 * right));
            CHECK(set(0x0c0, 9) && set(0x0d8, 0x8000 | LINES >> 17) && set(0x0da, LINES >> 1 & 0xffff));
        }
        CHECK(accepted() == 1 && render(MARGIN));
        for (unsigned column = 0; column < DOTS; ++column) {
            const int x = (int)column - MARGIN;
            const bool inside = x < 0 ? window[i].covers_left : x >= WIDTH ? window[i].covers_right :
                                x >= (int)left && x <= (int)right && right;
            CHECK(shown(DOTS, column, 7) == (inside ? rgb555(BACK_COLOR) : pen_color(bitmap_pen((unsigned)(x + 3), 7))));
        }
        /* Without margins the picture is the console's, down to the dot of an empty window. */
        CHECK(accepted() == 1 && render(0));
        for (unsigned x = 0; x < WIDTH; ++x)
            CHECK(shown(WIDTH, x, 7) == (x >= left && x <= right ? rgb555(BACK_COLOR) : pen_color(bitmap_pen(x + 3, 7))));
    }
    return 0;
}

/* A title that fills its line windows out to the margins gets just those dots, with signed positions. Without margins
 * the same words are the console's 10 bits. */
static int exact_line_windows(void)
{
    static const struct { int left, right; bool empty; } window[] = {
        {-MARGIN, WIDTH - 1 + MARGIN, false}, {-7, 326, false}, {0, WIDTH - 1, false}, {-MARGIN, 3, false}, {318, WIDTH - 1 + MARGIN, false},
        {-MARGIN, -MARGIN, true}, {-MARGIN - 4, -MARGIN - 1, true}, {WIDTH - 1 + MARGIN, WIDTH - 1 + MARGIN, true}, {0, 0, true}, {90, 40, true}
    };
    enum { DOTS = WIDTH + 2 * MARGIN };
    for (unsigned i = 0; i < sizeof(window) / sizeof(*window); ++i) {
        const int left = window[i].left, right = window[i].right;
        CHECK(high_scene(0x8000) && set(0x0c6, 0x1ff) && set(0x0d0, 2));
        for (unsigned y = 0; y < HEIGHT; ++y)
            CHECK(store(LINES + 4 * y, 4, (uint32_t)(2 * left) << 16 | (uint16_t)(2 * right)));
        CHECK(set(0x0d8, 0x8000 | LINES >> 17) && set(0x0da, LINES >> 1 & 0xffff));
        unsigned width, height;
        CHECK(accepted() == 1 && saturn_vdp2_render_wide(&video, sprites, NULL, MARGIN, 3 | SATURN_WIDE_LINE_WINDOWS, rgb,
                                                         sizeof(rgb), &width, &height) && width == DOTS);
        for (unsigned column = 0; column < DOTS; ++column) {
            const int x = (int)column - MARGIN;
            const bool inside = !window[i].empty && x >= left && x <= right;
            CHECK(shown(DOTS, column, 7) == (inside ? rgb555(BACK_COLOR) : pen_color(bitmap_pen((unsigned)(x + 3), 7))));
        }
        CHECK(saturn_vdp2_render_wide(&video, sprites, NULL, 0, 3 | SATURN_WIDE_LINE_WINDOWS, rgb, sizeof(rgb), &width, &height));
        for (int x = 0; x < WIDTH; ++x) {
            const bool inside = x >= (left & 0x1ff) && x <= (right & 0x1ff);
            CHECK(shown(WIDTH, (unsigned)x, 7) == (inside ? rgb555(BACK_COLOR) : pen_color(bitmap_pen((unsigned)(x + 3), 7))));
        }
    }
    return 0;
}

/* A part of a screen that moves out with a side of the picture leaves its place, also where the screen repeats beside the picture. */
static int parts_move_out(void)
{
    enum { WIDE = 293, DOTS = WIDTH + 2 * WIDE, REPEAT = 512, TOP = 5, BOTTOM = 9 };
    static uint8_t picture[DOTS * HEIGHT * 3];
    static const SaturnWideHudLayout layout = {.layer = 0, .count = 2, .regions = {{250, TOP, 312, BOTTOM, 1}, {10, TOP + 1, 40, BOTTOM, -1}}};
    CHECK(high_scene(0x8000) && set(0x028, 0x0012)); /* A bitmap as wide as a plane. */
    for (unsigned y = 0; y < 256; ++y)
        for (unsigned x = 0; x < REPEAT; ++x)
            video.vram[y * REPEAT + x] = (uint8_t)bitmap_pen(x, y);
    video.wide_hud = &layout;
    unsigned width, height, moved = 0, left_out = 0;
    CHECK(saturn_vdp2_render_wide(&video, sprites, NULL, WIDE, 3, picture, sizeof(picture), &width, &height) && width == DOTS);
    for (unsigned y = TOP - 1; y <= BOTTOM; ++y) {
        for (unsigned column = 0; column < DOTS; ++column) {
            const int x = (int)column - WIDE;
            int source = x;
            bool hidden = false, taken = false;
            for (unsigned i = 0; i < layout.count && !taken; ++i) {
                const SaturnWideHudRegion *r = &layout.regions[i];
                const int from = x - r->anchor * WIDE;
                if (y < r->top || y >= r->bottom)
                    continue;
                if (from >= (int)r->left && from < (int)r->right) {
                    source = from;
                    taken = true;
                } else if ((unsigned)(x + REPEAT - (int)r->left) % REPEAT < r->right - r->left)
                    hidden = true;
            }
            moved += taken;
            left_out += hidden && !taken;
            const uint8_t *dot = picture + 3 * (y * DOTS + column);
            const uint32_t expected = hidden && !taken ? rgb555(BACK_COLOR) : pen_color(bitmap_pen((unsigned)(source + 3 + REPEAT) % REPEAT, y));
            CHECK((dot[0] | (uint32_t)dot[1] << 8 | (uint32_t)dot[2] << 16) == expected);
        }
    }
    CHECK(moved == 62 * 4 + 30 * 3 && left_out > moved);
    video.wide_hud = NULL;
    return 0;
}

int main(void)
{
    return vertical_cell_scroll() || tallest_map() || contiguous_bitmap() || layers_beside_the_picture() || high_resolution_dots() ||
           high_resolution_windows() || high_resolution_color_calculation() || color_calculation_ratio() ||
           sprite_calculation_condition() || sprite_shadows() || color_offset_after_calculation() ||
           high_resolution_rotation() || coefficients_in_color_memory() || high_resolution_limits() ||
           nights_title() || special_functions() || nights_dream_data() || windows_in_margins() || exact_line_windows() ||
           parts_move_out();
}
