/* VDP1 coordinates. The software build checks the drawn dots, the GPU build the commands its shader gets. */
#include "vdp1.h"
#ifdef SATURNLLR_GPU_VIDEO
#include "vdp1_gpu_frame.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "%s: %s\n", scene, #test); return 1; } } while (0)

enum { WIDTH = 352, HEIGHT = 224, LUT = 0x10000, CHARACTER = 0x20000, SOLID = 0x83e0, NO_LINK = 0, END = 0x3000 };
enum { NORMAL, SCALED, DISTORTED, POLYGON = 4, POLYLINE, LINE, USER_CLIP_CORNERS = 8, SYSTEM_CLIP, LOCAL };
enum { CLUT = 0x08, HALF_TRANSPARENT = 0x03, NO_END_CODES = 0x80, CLIPPED = 0x400, HIGH_SPEED = 0x1000 };

typedef struct { int x, y; } Point;
typedef uint16_t Words[16];

static SaturnVdp1 video;
static const char *scene = "";
static unsigned next_command;
static unsigned odd_texels; /* Which texels high speed shrink shows. */

static void store(unsigned address, unsigned word)
{
    video.vram[address] = (uint8_t)(word >> 8);
    video.vram[address + 1] = (uint8_t)word;
}

static unsigned pen_at(unsigned column, unsigned row)
{
    return 1 + (column * 5 + row * 3) % 14; /* Neither transparent nor an end code. */
}

static void begin(const char *name)
{
    scene = name;
    saturn_vdp1_power_on(&video);
    next_command = 0;
    saturn_vdp1_write(&video, 0x05d00002, 2, odd_texels << 4, 0);
}

static void add(const Words words)
{
    for (unsigned i = 0; i < 16; ++i)
        store(next_command + i * 2, words[i]);
    next_command += 32;
}

static void clip(unsigned right, unsigned bottom)
{
    add((Words){[0] = SYSTEM_CLIP, [10] = (uint16_t)right, [11] = (uint16_t)bottom});
}

/* The character and color table of a CLUT command, with a different pen at each neighboring dot. */
static void texture(const Words words)
{
    const unsigned columns = (words[5] >> 8 & 63) * 8, rows = words[5] & 255;
    for (unsigned row = 0; row < rows; ++row)
        for (unsigned column = 0; column < columns; column += 2)
            video.vram[words[4] * 8 + (row * columns + column) / 2] =
                (uint8_t)(pen_at(column, row) << 4 | pen_at(column + 1, row));
    for (unsigned pen = 0; pen < 16; ++pen)
        store(words[3] * 8 + pen * 2, 0x8000 | pen << 6 | pen);
}

#ifdef SATURNLLR_GPU_VIDEO
static SaturnVdp1GpuCommand drawn[8];
static unsigned drawn_count;
#endif

static SaturnVdp1Result draw(void)
{
    store(next_command, 0x8000);
#ifdef SATURNLLR_GPU_VIDEO
    return saturn_vdp1_gpu_decode(&video, drawn, sizeof(drawn) / sizeof(*drawn), &drawn_count);
#else
    memset(video.framebuffer, 0, sizeof(video.framebuffer));
    return saturn_vdp1_write(&video, 0x05d00004, 2, 1, 0) ? saturn_vdp1_advance(&video, UINT64_C(1) << 40, false)
                                                         : SATURN_VDP1_UNSUPPORTED;
#endif
}

#ifndef SATURNLLR_GPU_VIDEO
static unsigned dot(int x, int y)
{
    const uint8_t *word = video.framebuffer[video.draw_buffer] + (y * 512 + x) * 2;
    return (unsigned)(word[0] << 8 | word[1]);
}

/* The texel of each dot of a stretched line: ST-013-R3, figure 6.5. */
static unsigned texel_at(unsigned dot, unsigned dots, unsigned texels)
{
    if (dots < texels)
        return (2 * dot + 1) * texels / (2 * dots);
    return (2 * dot * (texels - 1) + dots - 2) / (2 * (dots - 1)); /* The nearest one, or the first of two. */
}
#endif

/* The only drawn command has these corners, and every dot follows from them. */
static bool shows(const Words words, const Point corner[4])
{
    const unsigned type = words[0] & 15;
#ifdef SATURNLLR_GPU_VIDEO
    if (drawn_count != 1 || drawn[0].type != type)
        return false;
    for (unsigned i = 0; i < (type == LINE ? 2u : 4u); ++i)
        if (drawn[0].x[i] != corner[i].x || drawn[0].y[i] != corner[i].y)
            return false;
    return true;
#else
    const Point a = corner[0], c = corner[2];
    const int columns = abs(c.x - a.x) + 1, rows = abs(c.y - a.y) + 1;
    for (int y = 0; y < HEIGHT; ++y) {
        for (int x = 0; x < WIDTH; ++x) {
            const int u = c.x < a.x ? a.x - x : x - a.x, v = c.y < a.y ? a.y - y : y - a.y;
            const bool inside = u >= 0 && u < columns && v >= 0 && v < rows;
            unsigned expected = 0;
            if (type == LINE) {
                expected = x - a.x == y - a.y ? SOLID : 0; /* Used at 45 degrees only. */
            } else if (type == POLYLINE) {
                expected = inside && (!u || u == columns - 1 || !v || v == rows - 1) ? SOLID : 0;
            } else if (type == POLYGON) {
                expected = inside ? SOLID : 0;
            } else if (inside) {
                const int width = (words[5] >> 8 & 63) * 8, height = words[5] & 255;
                const int row = v * height / rows;
                const unsigned pen = pen_at(texel_at((unsigned)(words[0] & 0x10 ? columns - 1 - u : u),
                                                     (unsigned)columns, (unsigned)width),
                                            (unsigned)(words[0] & 0x20 ? height - 1 - row : row));
                expected = 0x8000 | pen << 6 | pen;
            }
            if (dot(x, y) != expected)
                return fprintf(stderr, "dot %d,%d: %04x, expected %04x\n", x, y, dot(x, y), expected), false;
        }
    }
    return true;
#endif
}

/* Commands of NiGHTS stages, from VRAM dumped where they were rejected. Only their links are left out. */
static int stage_sprites(void)
{
    static const struct { const char *name; Words words; Point a, c; } sprites[] = {
        {"stage 1, field 1878", {0x0021, NO_LINK, 0x008b, 0x2380, 0x54e0, 0x051c, 0xfbfe, 0x0078, 0x005f, 0x0064, 0xfd0f, 0x0137},
         {-1026, 120}, {-753, 311}},
        {"stage 1, field 1898", {0x0001, NO_LINK, 0x008b, 0x2340, 0x54e0, 0x051c, 0x039a, 0x006c, 0x0076, 0xfffd, 0x0483, 0x0110},
         {922, 108}, {1155, 272}},
        {"stage 2, field 1902", {0x0001, NO_LINK, 0x008b, 0x2340, 0x5528, 0x051c, 0x0393, 0x00ab, 0x0006, 0x0006, 0x047e, 0x014f},
         {915, 171}, {1150, 335}},
        /* Display width 1225 and height 964 about a center. */
        {"stage 1, field 2886", {0x0a01, NO_LINK, 0x1088, 0x2980, 0x6b70, 0x137a, 0x0181, 0xfe9b, 0x04c9, 0x03c4},
         {385 - 612, -357 - 482}, {385 - 612 + 1225, -357 - 482 + 964}},
    };
    for (unsigned i = 0; i < sizeof(sprites) / sizeof(*sprites); ++i) {
        const Point a = sprites[i].a, c = sprites[i].c;
        begin(sprites[i].name);
        clip(WIDTH - 1, HEIGHT - 1);
        add(sprites[i].words);
        texture(sprites[i].words);
        CHECK(draw() == SATURN_VDP1_DRAW_END);
        CHECK(shows(sprites[i].words, (const Point[4]){a, {c.x, a.y}, c, {a.x, c.y}}));
        /* The same sprite moved into view: 11 bits would have wrapped it. */
        begin(sprites[i].name);
        clip(WIDTH - 1, HEIGHT - 1);
        const int dx = 100 - a.x, dy = 50 - a.y;
        if (dx > 1023 || dy > 1023)
            continue;
        add((Words){[0] = LOCAL, [6] = (uint16_t)dx, [7] = (uint16_t)dy});
        add(sprites[i].words);
        texture(sprites[i].words);
        CHECK(draw() == SATURN_VDP1_DRAW_END);
        CHECK(shows(sprites[i].words, (const Point[4]){{100, 50}, {c.x + dx, 50}, {c.x + dx, c.y + dy}, {100, c.y + dy}}));
    }
    return 0;
}

static int shape(const char *name, const Words words, const Point corner[4])
{
    begin(name);
    clip(WIDTH - 1, HEIGHT - 1);
    add(words);
    if ((words[0] & 15) < POLYGON)
        texture(words);
    CHECK(draw() == SATURN_VDP1_DRAW_END);
    CHECK(shows(words, corner));
    return 0;
}

#define TEXTURED(control, size) (control), NO_LINK, CLUT | NO_END_CODES, LUT / 8, CHARACTER / 8, (size)
#define FLAT(type) (type), NO_LINK, 0, SOLID, 0, 0
#define W(value) (uint16_t)(value)

/* Every drawing command takes 13-bit signed vertices, so each of these has an edge in view. */
static int each_command(void)
{
    static const Point box[4] = {{-3000, -2000}, {100, -2000}, {100, 50}, {-3000, 50}};
    static const Point far_box[4] = {{60, 40}, {4095, 40}, {4095, 4095}, {60, 4095}};
    static const Point zoomed[4] = {{40, 30}, {4000, 30}, {4000, 3000}, {40, 3000}};
    const Words scaled = {TEXTURED(SCALED, 0x0418), W(-3000), W(-2000), 0, 0, 100, 50};
    const Words distorted = {TEXTURED(DISTORTED, 0x0418), W(-3000), W(-2000), 100, W(-2000), 100, 50, W(-3000), 50};
    const Words polygon = {FLAT(POLYGON), W(-3000), W(-2000), 100, W(-2000), 100, 50, W(-3000), 50};
    const Words polyline = {FLAT(POLYLINE), W(-3000), W(-2000), 100, W(-2000), 100, 50, W(-3000), 50};
    CHECK(!shape("scaled sprite", scaled, box));
    CHECK(!shape("distorted sprite", distorted, box));
    CHECK(!shape("polygon", polygon, box));
    CHECK(!shape("polyline", polyline, box));
    /* The top three bits are not looked at. */
    const Words unextended = {FLAT(POLYGON), 0x1448, 0x1830, 0xe064, 0x1830, 0x2064, 0x4032, 0x7448, 0x8032};
    CHECK(!shape("upper bits", unextended, box));

    const Words far_scaled = {TEXTURED(SCALED, 0x0418), 60, 40, 0, 0, 4095, 4095};
    const Words far_distorted = {TEXTURED(DISTORTED, 0x0418), 60, 40, 4095, 40, 4095, 4095, 60, 4095};
    const Words far_polygon = {FLAT(POLYGON), 60, 40, 4095, 40, 4095, 4095, 60, 4095};
    CHECK(!shape("far scaled sprite", far_scaled, far_box));
    CHECK(!shape("far distorted sprite", far_distorted, far_box));
    CHECK(!shape("far polygon", far_polygon, far_box));
    const Words diagonal = {FLAT(LINE), W(-4096), W(-4086), 4085, 4095};
    CHECK(!shape("line", diagonal, (const Point[4]){{-4096, -4086}, {4085, 4095}, {0, 0}, {0, 0}}));

    const Words upper_left = {TEXTURED(0x500 | SCALED, 0x0418), 40, 30, 3960, 2970};
    const Words center = {TEXTURED(0xa00 | SCALED, 0x0418), 2020, 1515, 3960, 2970};
    const Words lower_right = {TEXTURED(0xf00 | SCALED, 0x0418), 4000, 3000, 3960, 2970};
    CHECK(!shape("zoom from upper left", upper_left, zoomed));
    CHECK(!shape("zoom from center", center, zoomed));
    CHECK(!shape("zoom from lower right", lower_right, zoomed));

    /* A normal sprite has one vertex, so local coordinates bring it into view. */
    static const Point placed[4] = {{100, 60}, {131, 60}, {131, 83}, {100, 83}};
    const Words normal = {TEXTURED(NORMAL, 0x0418), 1100, W(-900)};
    begin("normal sprite");
    clip(WIDTH - 1, HEIGHT - 1);
    add((Words){[0] = LOCAL, [6] = W(-1000), [7] = 960});
    add(normal);
    texture(normal);
    CHECK(draw() == SATURN_VDP1_DRAW_END);
    CHECK(shows(normal, placed));
    begin("local coordinates");
    clip(WIDTH - 1, HEIGHT - 1);
    add((Words){[0] = LOCAL, [6] = 0x03ff, [7] = 0xfc00});
    const Words moved = {TEXTURED(NORMAL, 0x0418), W(100 - 1023), 60 + 1024};
    add(moved);
    texture(moved);
    CHECK(draw() == SATURN_VDP1_DRAW_END);
    CHECK(shows(moved, placed));
    return 0;
}

/* ST-013-R3, page 6: a second coordinate left of or above the first inverts the character, and the read
   direction can invert it back. */
static int inverted_sprites(void)
{
    static const Point a = {200, 150}, c[3] = {{61, 150 + 47}, {200 + 90, 33}, {61, 33}};
    for (unsigned i = 0; i < 3; ++i)
        for (unsigned flips = 0; flips < 4; ++flips) {
            const Words words = {TEXTURED(SCALED | flips << 4, 0x0418), W(a.x), W(a.y), 0, 0, W(c[i].x), W(c[i].y)};
            CHECK(!shape("inverted sprite", words, (const Point[4]){a, {c[i].x, a.y}, c[i], {a.x, c[i].y}}));
        }
    const Words offscreen = {TEXTURED(SCALED, 0x0418), 1100, 1200, 0, 0, W(-1300), W(-1100)};
    CHECK(!shape("large inverted sprite", offscreen,
                 (const Point[4]){{1100, 1200}, {-1300, 1200}, {-1300, -1100}, {1100, -1100}}));
    return 0;
}

/* One row of a sprite, stretched to the given number of dots and drawn over two lines. The texels are digits,
   and so are the dots expected from the left edge, with 0 where nothing is drawn. */
static int texel_row(const char *name, unsigned control, unsigned mode, const char *texels, const char *expected)
{
    enum { X = 40, Y = 30 };
    const unsigned width = (unsigned)strlen(texels), dots = (unsigned)strlen(expected);
    const uint16_t right = (uint16_t)(X + dots - 1);
    Words words = {TEXTURED(control, (uint16_t)(width / 8 << 8 | 1)), X, Y, right, Y, right, Y + 1, X, Y + 1};
    words[2] = (uint16_t)(CLUT | mode);
    if ((control & 15) == SCALED)
        words[8] = words[9] = 0;
    begin(name);
    clip(WIDTH - 1, HEIGHT - 1);
    add(words);
    texture(words);
    for (unsigned i = 0; i < width; ++i) {
        const unsigned pen = (unsigned)(texels[i] <= '9' ? texels[i] - '0' : texels[i] - 'a' + 10);
        uint8_t *const pair = &video.vram[CHARACTER + i / 2];
        *pair = (uint8_t)(i & 1 ? (*pair & 0xf0) | pen : pen << 4);
    }
    CHECK(draw() == SATURN_VDP1_DRAW_END);
#ifdef SATURNLLR_GPU_VIDEO
    CHECK(drawn_count == 1 && drawn[0].x[0] == X && drawn[0].x[2] == right);
    CHECK(!(drawn[0].flags & SATURN_VDP1_GPU_END_CODES) == ((mode & NO_END_CODES) != 0));
    CHECK(!(drawn[0].flags & SATURN_VDP1_GPU_HIGH_SPEED_SHRINK) == !(mode & HIGH_SPEED));
    CHECK(!(drawn[0].flags & SATURN_VDP1_GPU_ODD_TEXELS) == !odd_texels);
#else
    for (unsigned line = 0; line < 2; ++line) {
        char shown[33] = "";
        for (unsigned i = 0; i < dots; ++i) {
            const unsigned color = dot(X + (int)i, Y + (int)line);
            shown[i] = "0123456789abcdef"[color & 15];
            CHECK(color == (color ? 0x8000 | (color & 15) << 6 | (color & 15) : 0));
        }
        if (strcmp(shown, expected))
            return fprintf(stderr, "%s, type %u, line %u: %s, expected %s\n", name, control, line, shown, expected), 1;
        CHECK(!dot(X - 1, Y + (int)line) && !dot(right + 1, Y + (int)line));
    }
#endif
    return 0;
}

/* ST-013-R3, pages 82 and 86: the second end code read ends a line, except under high speed shrink. */
static int end_codes(void)
{
    static const char outlined[] = "ff33ff5555555500", skipped[] = "1f1f345678912345";
    for (unsigned type = SCALED; type <= DISTORTED; ++type) {
        CHECK(!texel_row("end codes under high speed shrink", type, HIGH_SPEED, outlined, "03055550"));
        CHECK(!texel_row("flipped end codes under high speed shrink", type | 0x10, HIGH_SPEED, outlined, "05555030"));
        CHECK(!texel_row("disabled end codes", type, HIGH_SPEED | NO_END_CODES, outlined, "f3f55550"));
        CHECK(!texel_row("end codes without high speed shrink", type, 0, outlined, "00000000"));
        CHECK(!texel_row("end codes at full size", type, HIGH_SPEED, outlined, "0000000000000000"));
        CHECK(!texel_row("one end code at full size", type, HIGH_SPEED, "1f22222222222f33", "1022222222222000"));
        CHECK(!texel_row("end codes in enlarged sprite", type, HIGH_SPEED, outlined, "000000000000000000000000"));
    }
    /* A smaller sprite reads the texels it does not show. */
    CHECK(!texel_row("end codes left out", SCALED, 0, skipped, "1000"));
    CHECK(!texel_row("end codes left out", DISTORTED, 0, skipped, "1000"));
    return 0;
}

/* ST-013-R3, figure 6.5 (page 82): which of 8 texels, here 1 to 8, a line of 3 to 10 dots shows. */
static int sampled_texels(void)
{
    static const char texels[] = "12345678";
    static const char *const every[] = {"257", "2468", "13568", "134578", "1235678", "12345678", "123445678", "1233456678"};
    static const char *const even[] = {"157", "1357", "13357", "133557", "1133557"};
    static const char *const odd[] = {"268", "2468", "24468", "244668", "2244668"};
    static const char *const flipped_even[] = {"751", "7531", "75331", "755331", "7553311"};
    for (unsigned type = SCALED; type <= DISTORTED; ++type) {
        for (unsigned i = 0; i < 8; ++i) {
            char backwards[11] = "";
            const size_t dots = strlen(every[i]);
            for (size_t j = 0; j < dots; ++j)
                backwards[j] = every[i][dots - 1 - j];
            CHECK(!texel_row("every texel", type, 0, texels, every[i]));
            CHECK(!texel_row("every texel, flipped", type | 0x10, 0, texels, backwards));
            for (odd_texels = 0; odd_texels < 2; ++odd_texels)
                CHECK(!texel_row("high speed shrink", type, HIGH_SPEED, texels,
                                 i >= 5 ? every[i] : odd_texels ? odd[i] : even[i]));
            odd_texels = 0;
            if (i < 5)
                CHECK(!texel_row("high speed shrink, flipped", type | 0x10, HIGH_SPEED, texels, flipped_even[i]));
        }
    }
    return 0;
}

static int clipping(void)
{
    const Words polygon = {FLAT(POLYGON), 0, 0, 511, 0, 511, 255, 0, 255};
    Words clipped;
    memcpy(clipped, polygon, sizeof(clipped));
    clipped[2] = CLIPPED;
    begin("largest documented clip");
    clip(1023, 511);
    add((Words){[0] = USER_CLIP_CORNERS, [6] = 0, [7] = 0, [10] = 1023, [11] = 511});
    add(clipped);
    CHECK(draw() == SATURN_VDP1_DRAW_END);
#ifdef SATURNLLR_GPU_VIDEO
    CHECK(drawn_count == 1 && drawn[0].system_right == 1023 && drawn[0].system_bottom == 511 &&
          !drawn[0].user_left && !drawn[0].user_top && drawn[0].user_right == 1023 && drawn[0].user_bottom == 511);
#else
    CHECK(dot(0, 0) == SOLID && dot(511, 255) == SOLID);
#endif
    begin("clip beyond 11 bits");
    clip(0x1fff, 0xffff);
    add((Words){[0] = USER_CLIP_CORNERS, [6] = 100, [7] = 50, [10] = 0x07ff, [11] = 0x1400});
    add(clipped);
    CHECK(draw() == SATURN_VDP1_DRAW_END);
#ifdef SATURNLLR_GPU_VIDEO
    CHECK(drawn_count == 1 && drawn[0].system_right == 0x1fff && drawn[0].system_bottom == 0x1fff &&
          drawn[0].user_left == 100 && drawn[0].user_top == 50 && drawn[0].user_right == 0x7ff &&
          drawn[0].user_bottom == 0x1400);
#else
    CHECK(!dot(99, 50) && !dot(100, 49) && dot(100, 50) == SOLID && dot(511, 255) == SOLID);
#endif
    return 0;
}

/* Beside the picture. Vertices keep their 13 bits there, and a clip rectangle as wide as the picture has no sides. */
static int margins(void)
{
    enum { LEFT = -SATURN_WIDE_MAX_MARGIN, LAST = SATURN_VDP1_WIDE_RIGHT - 1, TOP = 40, BOTTOM = 60 };
    static const struct {
        const char *name;
        int left, right;                     /* The polygon, around a local origin of 176, as titles draw. */
        unsigned system_right, user_left, user_right, mode;
        bool wide, inside;                   /* Shows beside the picture, and in it. */
    } cases[] = {
        {"margins at the ends of 13 bits", -4096, 3919, 351, 0, 351, 0, true, true},
        {"margins within 11 bits", -1024, 847, 351, 0, 351, CLIPPED, true, true},
        {"margins under a wider system clip", -1024, 847, 511, 0, 351, CLIPPED, true, true},
        {"margins outside a full-width view", -1024, 847, 351, 0, 351, CLIPPED | 0x200, false, false},
        {"margins of a narrower view", -1024, 847, 351, 8, 351, CLIPPED, false, true},
        {"margins of a view that ends early", -1024, 847, 351, 0, 343, CLIPPED, false, true},
        {"margins of a narrower system clip", -1024, 847, 343, 0, 351, CLIPPED, false, true},
        {"margins of a narrower system clip alone", -1024, 847, 343, 0, 351, 0, false, true},
        {"margins past the right of a console frame", 340, 460, 351, 0, 351, 0, true, false},
        {"margins left of the picture", -460, -190, 351, 0, 351, 0, true, false},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
        begin(cases[i].name);
#ifndef SATURNLLR_GPU_VIDEO
        static uint8_t wide[2 * SATURN_VDP1_WIDE_FRAME_SIZE];
        memset(wide, 0, sizeof(wide));
        video.wide_frames = wide;
        video.wide_native_width = WIDTH;
#endif
        clip(cases[i].system_right, HEIGHT - 1);
        add((Words){[0] = USER_CLIP_CORNERS, [6] = (uint16_t)cases[i].user_left, [10] = (uint16_t)cases[i].user_right, [11] = HEIGHT - 1});
        add((Words){[0] = LOCAL, [6] = 176});
        Words polygon = {FLAT(POLYGON), W(cases[i].left), TOP, W(cases[i].right), TOP, W(cases[i].right), BOTTOM, W(cases[i].left), BOTTOM};
        polygon[2] = (uint16_t)cases[i].mode;
        add(polygon);
        CHECK(draw() == SATURN_VDP1_DRAW_END);
#ifndef SATURNLLR_GPU_VIDEO
        const uint8_t *frame = wide + video.draw_buffer * SATURN_VDP1_WIDE_FRAME_SIZE;
        for (int x = LEFT; x <= LAST; ++x) {
            const uint8_t *word = frame + (TOP * SATURN_VDP1_WIDE_WIDTH + x - LEFT) * 2;
            const bool picture = x >= 0 && x < WIDTH;
            CHECK((word[0] << 8 | word[1]) == (!picture && cases[i].wide && x >= 176 + cases[i].left && x <= 176 + cases[i].right ? SOLID : 0));
            word = frame + ((BOTTOM + 1) * SATURN_VDP1_WIDE_WIDTH + x - LEFT) * 2;
            CHECK(!word[0] && !word[1]);
        }
        CHECK(dot(176, TOP) == (cases[i].inside ? SOLID : 0));
        CHECK(!dot(WIDTH, TOP) || cases[i].system_right > WIDTH);
        video.wide_frames = NULL;
#endif
    }
    return 0;
}

/* Sprites as wide as half the picture or more go on beside it from the side that they reach. Nothing else shows there. */
static int sprite_edges(void)
{
    enum { LEFT = -SATURN_WIDE_MAX_MARGIN, LAST = SATURN_VDP1_WIDE_RIGHT - 1, TOP = 40, FLIPPED = 0x10 };
    static const struct {
        const char *name;
        int x, columns, control;
        bool option, left, right;
    } cases[] = {
        {"full-width sprite", 0, WIDTH, 0, true, true, true},
        {"flipped full-width sprite", 0, WIDTH, FLIPPED, true, true, true},
        {"left half", 0, WIDTH / 2, 0, true, true, false},
        {"right half", WIDTH / 2, WIDTH / 2, 0, true, false, true},
        {"wider than the picture", -8, WIDTH + 16, 0, true, true, true},
        {"small sprite at the left", 0, 64, 0, true, false, false},
        {"small sprite at the right", WIDTH - 64, 64, 0, true, false, false},
        {"wide sprite short of both sides", 8, WIDTH - 16, 0, true, false, false},
        {"small sprite over the left side", -16, 64, 0, true, false, false},
        {"small sprite over the right side", WIDTH - 16, 64, 0, true, false, false},
        {"full-width sprite elsewhere", 0, WIDTH, 0, false, false, false},
        {"small sprite over the side elsewhere", -16, 64, 0, false, false, false},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
        begin(cases[i].name);
        video.wide_native_width = WIDTH;
        video.wide_sprite_edges = cases[i].option;
#ifndef SATURNLLR_GPU_VIDEO
        static uint8_t wide[2 * SATURN_VDP1_WIDE_FRAME_SIZE];
        memset(wide, 0, sizeof(wide));
        video.wide_frames = wide;
#endif
        clip(WIDTH - 1, HEIGHT - 1);
        Words sprite = {TEXTURED(cases[i].control, cases[i].columns / 8 << 8 | 4), W(cases[i].x), TOP};
        texture(sprite);
        add(sprite);
        CHECK(draw() == SATURN_VDP1_DRAW_END);
#ifndef SATURNLLR_GPU_VIDEO
        const uint8_t *frame = wide + video.draw_buffer * SATURN_VDP1_WIDE_FRAME_SIZE;
        const int last = cases[i].x + cases[i].columns - 1;
        for (int x = LEFT; x <= LAST; ++x) {
            if (x >= 0 && x < WIDTH)
                continue;
            const uint8_t *word = frame + (TOP * SATURN_VDP1_WIDE_WIDTH + x - LEFT) * 2;
            const int column = x < cases[i].x ? (cases[i].left ? 0 : -1) :
                               x > last ? (cases[i].right ? cases[i].columns - 1 : -1) :
                               cases[i].option && !cases[i].left && !cases[i].right ? -1 : x - cases[i].x;
            const unsigned source = (unsigned)(cases[i].control ? cases[i].columns - 1 - column : column);
            const unsigned pen = pen_at(source, 0);
            CHECK((unsigned)(word[0] << 8 | word[1]) == (column < 0 ? 0 : 0x8000 | pen << 6 | pen));
        }
        video.wide_frames = NULL;
#endif
        video.wide_sprite_edges = false;
    }
    return 0;
}

/* Nothing establishes what these draw. */
static int unsupported(void)
{
    static const struct { const char *name; int local_x, local_y; Words words; } cases[] = {
        {"vertex and local X", 1000, 0, {FLAT(LINE), 3096, 0, 0, 0}},
        {"vertex and local Y", 0, -1000, {FLAT(POLYGON), 0, 0, 10, 0, 10, W(-3097), 0, 0}},
        {"distorted sprite and local X", -1000, 0, {TEXTURED(DISTORTED, 0x0418), W(-3097), 0, 9, 0, 9, 9, 0, 9}},
        {"zoom past the vertex range", 0, 0, {TEXTURED(0x500 | SCALED, 0x0418), 2000, 0, 2096, 9}},
        {"negative display width", 0, 0, {TEXTURED(0x500 | SCALED, 0x0418), 0, 0, W(-1), 9}},
        {"negative display height", 0, 0, {TEXTURED(0xa00 | SCALED, 0x0418), 0, 0, 9, 0x1000}},
        {"prohibited zoom point", 0, 0, {TEXTURED(0x100 | SCALED, 0x0418), 0, 0, 9, 9}},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
        begin(cases[i].name);
        clip(WIDTH - 1, HEIGHT - 1);
        add((Words){[0] = LOCAL, [6] = W(cases[i].local_x), [7] = W(cases[i].local_y)});
        add(cases[i].words);
        CHECK(draw() == SATURN_VDP1_UNSUPPORTED);
    }
    /* A line has no more than two vertices to add up. */
    begin("sum at the limit");
    clip(WIDTH - 1, HEIGHT - 1);
    add((Words){[0] = LOCAL, [6] = 1000, [7] = W(-1000)});
    add((Words){FLAT(LINE), 3095, W(-3096), 0, 0, 4095, W(-4096)});
    CHECK(draw() == SATURN_VDP1_DRAW_END);
    return 0;
}

#ifndef SATURNLLR_GPU_VIDEO
/* Lines that cannot be seen are not walked, but the draw takes as long as anywhere else. */
static int offscreen_time(void)
{
    static const Words shapes[] = {
        {TEXTURED(SCALED, 0x0418), 10, 20, 0, 0, 150, 101},
        {TEXTURED(DISTORTED, 0x0418), 10, 20, 151, 33, 129, 140, 3, 97},
        {FLAT(POLYGON), 10, 20, 151, 33, 129, 140, 3, 97},
        {FLAT(POLYLINE), 10, 20, 151, 33, 129, 140, 3, 97},
        {FLAT(LINE), 10, 20, 151, 33},
    };
    static const Point places[] = {{0, 0}, {-1000, 0}, {1000, 0}, {0, -1000}, {0, 1000}, {-90, 0}, {0, -80}, {430, 200}};
    static uint8_t margins[2 * SATURN_VDP1_WIDE_FRAME_SIZE];
    for (unsigned i = 0; i < sizeof(shapes) / sizeof(*shapes); ++i) {
        uint64_t clocks = 0;
        for (unsigned place = 0; place < 2 * sizeof(places) / sizeof(*places); ++place) {
            const Point local = places[place / 2];
            begin("offscreen time");
            video.wide_frames = place & 1 ? margins : NULL;
            clip(WIDTH - 1, HEIGHT - 1);
            add((Words){[0] = LOCAL, [6] = W(local.x), [7] = W(local.y)});
            add(shapes[i]);
            CHECK(draw() == SATURN_VDP1_DRAW_END);
            if (!place)
                clocks = video.draw_clock;
            CHECK(clocks > 100 && video.draw_clock == clocks);
        }
    }
    return 0;
}
#endif

/* What a title adds is drawn right before the command it goes with, for no time, and not with any other. */
static int added_drawing(void)
{
    static SaturnAddedDrawing extra;
    const Words over = {[0] = POLYGON, [3] = 0x801f, [6] = 10, [7] = 10, [8] = 20, [9] = 10, [10] = 20, [11] = 20, [12] = 10, [13] = 20};
    uint64_t clocks = 0;
    memset(&extra, 0, sizeof(extra));
    SaturnAddedList *list = &extra.lists[1];
    SaturnAddedPolygon *polygon = list->polygons;
    const uint16_t under[16] = {[0] = POLYGON, [2] = 4, [3] = SOLID, [6] = 15, [7] = 15, [8] = 30, [9] = 15, [10] = 30, [11] = 30,
                                [12] = 15, [13] = 30};
    for (unsigned i = 0; i < 32; ++i)
        polygon->command[i] = (uint8_t)(under[i / 2] >> (i & 1 ? 0 : 8));
    for (unsigned i = 0; i < 4; ++i)
        polygon->shade[i] = 16 | 16 << 5 | 16 << 10; /* No change of color. */
    for (unsigned pass = 0; pass < 3; ++pass) {
        begin("added drawing");
        clip(WIDTH - 1, HEIGHT - 1);
        add(over);
        /* The second place holds. In the last pass the first does not. */
        list->places[0] = (SaturnAddedPlace){.address = 32, .count = 1, .from = 12, .size = 12};
        memcpy(list->places[0].bytes, video.vram + 32 + 12, 12);
        list->places[0].bytes[11] ^= pass == 2;
        list->places[1] = (SaturnAddedPlace){.address = 64, .first = 1, .size = 2, .bytes = {0x80}};
        list->place_count = 2;
        list->number = 6;
        list->drawn = false;
        /* A newer list that the game has not sent yet. */
        extra.lists[3] = extra.lists[1];
        extra.lists[3].number = extra.numbers = 7;
        extra.lists[3].places[0].bytes[0] ^= 1;
        extra.lists[3].places[1].bytes[0] ^= 1;
        video.added = pass ? &extra : NULL;
        CHECK(draw() == SATURN_VDP1_DRAW_END);
        CHECK(extra.report.misplaced == (pass == 2) && !extra.report.left_out);
        CHECK(!pass || (extra.drawing == 2 && list->drawn && !extra.lists[3].drawn));
#ifdef SATURNLLR_GPU_VIDEO
        CHECK(drawn_count == (pass == 1 ? 2 : 1) && drawn[drawn_count - 1].color == 0x801f);
        CHECK(pass != 1 || (drawn[0].color == SOLID && drawn[0].x[0] == 15 && drawn[0].shade[3] == polygon->shade[3]));
#else
        CHECK(dot(17, 17) == 0x801f && dot(25, 25) == (pass == 1 ? SOLID : 0));
        if (!pass)
            clocks = video.draw_clock;
        CHECK(clocks == video.draw_clock);
#endif
    }
    (void)clocks;
    return 0;
}

int main(void)
{
    if (stage_sprites() || each_command() || inverted_sprites() || end_codes() || sampled_texels() ||
        clipping() || margins() || sprite_edges() || unsupported() || added_drawing())
        return 1;
#ifndef SATURNLLR_GPU_VIDEO
    if (offscreen_time())
        return 1;
#endif
    return 0;
}
