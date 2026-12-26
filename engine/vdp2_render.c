#include "vdp2.h"
#include "perf.h"
#include "vdp1.h"
#include "memory.h"
#ifdef SATURNLLR_GPU_VIDEO
#include "vdp2_gpu_frame.h"
#endif

#include <string.h>

enum {
    DISPLAY_ENABLE = 0x8000, BACK_COLOR_BORDER = 0x0100, RGB_SPRITES = 0x0020, SPRITE_WINDOW = 0x0010,
    UNSUPPORTED_SCAN = 0x00e4, /* Interlace, the PAL and prohibited heights and the exclusive monitor modes. */
    EXTENDED_CALCULATION = 0x0400, TRANSPARENT_SHADOW = 0x0100,
    CELL_SCROLL_Y = 1, LINE_SCROLL_X = 2, LINE_SCROLL_Y = 4, LINE_ZOOM_X = 8,
    SPRITE_FRAME_WIDTH = 512, ROTATION_LAYER = 4, SPRITE_LAYER = 5, FIXED_ONE = 65536,
    SPECIAL_PRIORITY = 1, SPECIAL_COLOR = 2, SPECIAL_DOT = 4, /* The special function bits of a dot. */
    COLOR_OFFSETS = 7, SPRITE_COLOR_OFFSET = 6 /* The screens in the order of registers 110 and 112. Number 5 is the back. */
};

typedef struct {
    int64_t origin[2], horizontal[2], vertical[2], translation[2];
    int scale[2], coefficient_dx, coefficient_dy;
    unsigned coefficient_offset, coefficient_bytes, coefficient_mode, coefficient_banks;
    uint32_t coefficient_start;
    bool coefficient_colors;           /* the table is in the second half of the colour memory */
} Vdp2Rotation;

typedef struct {
    unsigned base, map[16], width, height, cell_size, name_bytes, pages_wide, pages_high, maps_wide;
    unsigned palette, bits_per_pixel, color_mode, priority, mix, scroll_flags, scroll_table;
    unsigned screen_over, screen_over_name, special_color;
    unsigned special_priority, special_bits, special_code, window; /* special_bits: a bitmap's, from the enum above. */
    unsigned mosaic_x, mosaic_y;
    unsigned cell_scroll_table, cell_scroll_step, cell_scroll_delay; /* No step: no vertical cell scroll. */
    int scroll_x, scroll_y, step_x, step_y;
    uint16_t pattern_control;
    bool bitmap, opaque, rotates;
    Vdp2Rotation rotation;
} Vdp2Layer;

static uint16_t reg(const SaturnVdp2 *video, unsigned offset)
{
    return video->registers[offset / 2];
}

static uint32_t vram_at(const SaturnVdp2 *video, unsigned address, unsigned size)
{
    return saturn_read_be(video->vram + (address & (sizeof(video->vram) - 1)), size);
}

static int signed_field(unsigned value, unsigned bits)
{
    const unsigned sign = 1u << (bits - 1);
    return (int)((value & (sign * 2 - 1)) ^ sign) - (int)sign;
}

static bool scan_supported(const SaturnVdp2 *video, unsigned margin)
{
    return !(video->tvmd & UNSUPPORTED_SCAN) && margin <= SATURN_WIDE_MAX_MARGIN;
}

static int native_width(const SaturnVdp2 *video)
{
    return (video->tvmd & 1 ? 352 : 320) << saturn_vdp2_high_resolution(video);
}

/* The normal-resolution dot that covers a high-resolution one, also left of the display. */
static int normal_dot(int x)
{
    return (x + 2 * SATURN_WIDE_MAX_MARGIN) / 2 - SATURN_WIDE_MAX_MARGIN;
}

/* The column that a layer shows at x, which can lie beside the picture. */
static int side_column(int x, int width, unsigned side_layers, unsigned layer)
{
    if (side_layers & (1u << (layer + SATURN_WIDE_MIRROR)))
        return x < 0 ? -1 - x : x >= width ? 2 * width - 1 - x : x;
    if (side_layers & (1u << (layer + SATURN_WIDE_EDGE)))
        return x < 0 ? 0 : x >= width ? width - 1 : x;
    return x;
}

static unsigned table_address(const SaturnVdp2 *video, unsigned offset)
{
    return (((reg(video, offset) & 7u) << 16) | reg(video, offset + 2)) * 2;
}

static void color_offset(const SaturnVdp2 *video, unsigned selector, int value[3])
{
    if (reg(video, 0x110) & (1u << selector)) {
        const unsigned bank = (reg(video, 0x112) & (1u << selector)) ? 0x11a : 0x114;
        for (unsigned component = 0; component < 3; ++component)
            value[component] = signed_field(reg(video, bank + 2 * component), 9);
    }
}

static int64_t fixed_floor(int64_t value)
{
    return value / FIXED_ONE - (value < 0 && value % FIXED_ONE != 0);
}

static int64_t project(const int matrix[3], const int vector[3])
{
    int64_t output = 0;
    for (unsigned i = 0; i < 3; ++i)
        output += fixed_floor((int64_t)matrix[i] * vector[i]);
    return output;
}

static void prepare_rotation(const SaturnVdp2 *video, unsigned select, Vdp2Rotation *rotation)
{
    const unsigned table = (table_address(video, 0x0bc) & ~0x83u) | select * 0x80;
    const unsigned coefficient = reg(video, 0x0b4) >> (8 * select);
    if (coefficient & 1) {
        rotation->coefficient_bytes = (coefficient & 2) ? 2 : 4;
        rotation->coefficient_mode = (coefficient >> 2) & 3;
        rotation->coefficient_colors = (video->ram_control & 0x8000) != 0;
        rotation->coefficient_offset = ((reg(video, 0x0b6) >> (8 * select)) & 7) << 16;
        rotation->coefficient_start = vram_at(video, table + 0x54, 4) & ~63u;
        rotation->coefficient_dy = signed_field(vram_at(video, table + 0x58, 4) & ~63u, 26);
        for (unsigned bank = 0; bank < 4; ++bank) {
            const bool split = (video->ram_control & (0x0100u << (bank / 2))) != 0;
            const unsigned role_bank = split ? bank : bank & ~1u;
            if (((video->ram_control >> (2 * role_bank)) & 3) == 1)
                rotation->coefficient_banks |= 1u << bank;
        }
        /* Per-dot reads require a VRAM bank assigned to coefficients. Otherwise the line's first fetch is held. The colour memory needs none. */
        if (rotation->coefficient_banks || rotation->coefficient_colors)
            rotation->coefficient_dx = signed_field(vram_at(video, table + 0x5c, 4) & ~63u, 26);
    }
    int shifted_start[3], shifted_view[3], center[3];
    for (unsigned i = 0; i < 3; ++i) {
        const int view = signed_field(vram_at(video, table + 0x34 + i * 2, 2), 14) * FIXED_ONE;
        center[i] = signed_field(vram_at(video, table + 0x3c + i * 2, 2), 14) * FIXED_ONE;
        shifted_start[i] = signed_field(vram_at(video, table + i * 4, 4) & ~63u, 29) - view;
        shifted_view[i] = view - center[i];
    }
    const int vertical[3] = {
        signed_field(vram_at(video, table + 0x0c, 4) & ~63u, 19),
        signed_field(vram_at(video, table + 0x10, 4) & ~63u, 19), 0
    };
    const int horizontal[3] = {
        signed_field(vram_at(video, table + 0x14, 4) & ~63u, 19),
        signed_field(vram_at(video, table + 0x18, 4) & ~63u, 19), 0
    };
    for (unsigned axis = 0; axis < 2; ++axis) {
        int matrix[3];
        for (unsigned i = 0; i < 3; ++i)
            matrix[i] = signed_field(vram_at(video, table + 0x1c + axis * 12 + i * 4, 4) & ~63u, 20);
        const int shift = signed_field(vram_at(video, table + 0x44 + axis * 4, 4) & ~63u, 30);
        rotation->scale[axis] = signed_field(vram_at(video, table + 0x4c + axis * 4, 4), 24);
        rotation->origin[axis] = project(matrix, shifted_start);
        rotation->translation[axis] = project(matrix, shifted_view) + center[axis] + shift;
        rotation->vertical[axis] = project(matrix, vertical);
        rotation->horizontal[axis] = project(matrix, horizontal);
        if (!rotation->coefficient_bytes) {
            const int scale = rotation->scale[axis];
            rotation->origin[axis] = fixed_floor(scale * rotation->origin[axis]) + rotation->translation[axis];
            rotation->vertical[axis] = fixed_floor(scale * rotation->vertical[axis]);
            rotation->horizontal[axis] = fixed_floor(scale * rotation->horizontal[axis]);
        }
    }
}

/* The timing slots (bit n: Tn) in which one bank carries out an access command. */
static unsigned access_slots(const SaturnVdp2 *video, unsigned bank, unsigned command)
{
    if (!(video->ram_control & (0x0100u << (bank / 2))))
        bank &= ~1u; /* An undivided VRAM follows the first bank's pattern. */
    if ((reg(video, 0x020) & 0x10) && ((video->ram_control >> (2 * bank)) & 3))
        return 0; /* The rotation screen owns this bank. */
    /* A high-resolution cycle ends after T3. */
    const unsigned count = saturn_vdp2_high_resolution(video) ? 4 : 8;
    unsigned slots = 0;
    for (unsigned slot = 0; slot < count; ++slot)
        if (((reg(video, 0x010 + 4 * bank + 2 * (slot / 4)) >> (12 - 4 * (slot & 3))) & 15) == command)
            slots |= 1u << slot;
    return slots;
}

static unsigned most_reads(const SaturnVdp2 *video, unsigned command)
{
    unsigned most = 0;
    for (unsigned bank = 0; bank < 4; ++bank) {
        unsigned reads = 0;
        for (unsigned slots = access_slots(video, bank, command); slots; slots &= slots - 1)
            ++reads;
        if (reads > most)
            most = reads;
    }
    return most;
}

/* High resolution halves the cycle, so a pattern left over from normal resolution can lack the
   reads a screen needs (VDP2 manual, tables 3.2 and 3.3). What it then shows is not documented. */
static bool image_reads_present(const SaturnVdp2 *video, unsigned index, const Vdp2Layer *layer)
{
    static const unsigned color_reads[] = {1, 2, 4, 4};
    const unsigned reduction = index < 2 ? (reg(video, 0x098) >> (8 * index)) & 3 : 0;
    const unsigned zoom = reduction & 2 ? 4 : reduction ? 2 : 1;
    return most_reads(video, 4 + index) >= color_reads[layer->color_mode] * zoom &&
           (layer->bitmap || most_reads(video, index) >= zoom);
}

/* Each cell column adds a table entry to the layer's vertical scroll. Hardware reads one entry per
   layer and cycle, and both layers share one table in the order of their reads. */
static bool prepare_cell_scroll(const SaturnVdp2 *video, unsigned index, Vdp2Layer *layer)
{
    unsigned slots[2] = {0};
    for (unsigned i = 0; i < 2; ++i)
        if ((reg(video, 0x020) & (1u << i)) && (reg(video, 0x09a) & (CELL_SCROLL_Y << (8 * i))))
            for (unsigned bank = 0; bank < 4; ++bank)
                slots[i] |= access_slots(video, bank, 12 + i);
    const unsigned slot = slots[index], other = slots[index ^ 1];
    /* Without a read the last value stays, and repeated reads skip entries.
       The effect of a late NBG1 read is not established either. */
    if (!slot || (slot & (slot - 1)) || (other & (other - 1)) || (index && slot > 4))
        return false;
    /* Mosaic replaces cell scroll. Whether that layer still consumes entries is not established. */
    if (other && (reg(video, 0x022) & (1u << (index ^ 1))))
        return false;
    layer->cell_scroll_step = other ? 8 : 4;
    layer->cell_scroll_table = (table_address(video, 0x09c) & ~3u) + (other && other < slot ? 4 : 0);
    /* NBG0 reads after T1 arrive late: T2 repeats the first entry, and T3-T7 lag two columns. */
    layer->cell_scroll_delay = index || slot <= 2 ? 0 : slot == 4 ? 1 : 2;
    /* The table's bank makes the reads. It has one command per slot, so the layers cannot read together. */
    const unsigned last = layer->cell_scroll_table + (unsigned)native_width(video) / 8 * layer->cell_scroll_step;
    return access_slots(video, (layer->cell_scroll_table >> 17) & 3, 12 + index) == slot &&
           access_slots(video, (last >> 17) & 3, 12 + index) == slot;
}

/* Color calculation ratio registers (VDP2 manual, pages 212 and 244): value n mixes the top and
   second images 31-n to n+1, in 32nds. */
static unsigned top_weight(unsigned ratio)
{
    return 31 - (ratio & 31);
}

static bool prepare_layer(const SaturnVdp2 *video, unsigned index, Vdp2Layer *layer)
{
    const bool rotates = index == ROTATION_LAYER, high = saturn_vdp2_high_resolution(video);
    const unsigned select = rotates ? reg(video, 0x0b0) & 3 : 0;
    if (select > 1)
        return false;
    const unsigned config = rotates ? reg(video, 0x02a) >> 8 :
                            index < 2 ? (reg(video, 0x028) >> (8 * index)) & 0xff :
                            (reg(video, 0x02a) >> (4 * (index - 2))) & 3;
    const unsigned depth = index < 2 || rotates ? (config >> 4) & 7 : (config >> 1) & 1;
    const unsigned map_bank = rotates ? (reg(video, 0x03e) >> (4 * select)) & 7 :
                              (reg(video, 0x03c) >> (4 * index)) & 7;
    const unsigned size = (config >> 2) & 3;
    const unsigned plane_control = reg(video, 0x03a) >> (2 * index + 4 * select);
    const unsigned plane = plane_control & 3;
    if (depth > 4 || plane == 2)
        return false;
    if (high && depth == 4)
        return false; /* High resolution prohibits 16.77 million colors. */
    layer->special_priority = (reg(video, 0x0ea) >> (2 * index)) & 3;
    if (layer->special_priority > 2 || (layer->special_priority == 2 && depth >= 3))
        return false; /* Mode 3 does not exist, and an RGB screen may not select by dot color code (page 228). */
    layer->special_code = (reg(video, 0x026) >> (8 * ((reg(video, 0x024) >> index) & 1))) & 0xff;
    if (rotates && ((reg(video, 0x0b4) >> (8 * select)) & 1) &&
        (((video->ram_control & 0x8000) && (video->ram_control & 0x3000) != 0x1000) || ((reg(video, 0x0b4) >> (8 * select)) & 0x10)))
        return false; /* A table in the colour memory is read in its plain 2,048-colour layout only (Quake); per-pixel line colors need separate fetches. */
    layer->rotates = rotates;
    const unsigned mosaic = reg(video, 0x022);
    if (mosaic & (1u << index)) {
        if (high && rotates)
            return false; /* The unit of the area's width is not established. */
        layer->mosaic_x = ((mosaic >> 8) & 15) + 1;
        if (!rotates)
            layer->mosaic_y = (mosaic >> 12) + 1;
    }
    layer->screen_over = rotates ? (plane_control >> 2) & 3 : 0;
    layer->screen_over_name = reg(video, 0x0b8 + 2 * select);
    static const unsigned bits_per_pixel[] = {4, 8, 16, 16, 32};
    layer->bits_per_pixel = bits_per_pixel[depth];
    layer->color_mode = depth;
    layer->opaque = (reg(video, 0x020) & (0x100u << index)) != 0;
    layer->priority = rotates ? reg(video, 0x0fc) & 7 :
                      (reg(video, 0x0f8 + (index & 2)) >> (8 * (index & 1))) & 7;
    /* A second image lends its ratio whether or not it calculates itself (manual, pages 235 and 242). */
    layer->mix = top_weight(rotates ? reg(video, 0x10c) : reg(video, 0x108 + (index & 2)) >> (8 * (index & 1)));
    if (reg(video, 0x0ec) & (1u << index)) {
        layer->special_color = (reg(video, 0x0ee) >> (2 * index)) & 3;
        if (layer->special_color == 2 && depth >= 3)
            return false; /* As above (pages 245 to 247). */
    }
    layer->palette = (rotates ? reg(video, 0x0e6) & 7 : (reg(video, 0x0e4) >> (4 * index)) & 7) * 256;

    layer->bitmap = (index < 2 || rotates) && (config & 2);
    if (layer->bitmap && layer->screen_over == 1)
        return false;
    if (layer->bitmap) {
        layer->width = rotates ? 512 : 512u << (size >> 1);
        layer->height = 256u << (size & 1);
        layer->base = map_bank * 0x20000;
        const unsigned bitmap_palette = rotates ? reg(video, 0x02e) : reg(video, 0x02c) >> (8 * index);
        layer->palette += (bitmap_palette & 7) * 256;
        layer->special_bits = (bitmap_palette >> 5 & 1 ? SPECIAL_PRIORITY : 0) | (bitmap_palette >> 4 & 1 ? SPECIAL_COLOR : 0);
    } else {
        layer->pattern_control = reg(video, 0x030 + 2 * index);
        layer->name_bytes = (layer->pattern_control & 0x8000) ? 2 : 4;
        layer->cell_size = config & 1 ? 16 : 8;
        layer->pages_wide = plane ? 2 : 1;
        layer->pages_high = (plane & 2) ? 2 : 1;
        layer->maps_wide = rotates ? 4 : 2;
        const unsigned names_per_row = 512 / layer->cell_size;
        const unsigned page_bytes = names_per_row * names_per_row * layer->name_bytes;
        const unsigned pages = layer->pages_wide * layer->pages_high;
        const unsigned maps = layer->maps_wide * layer->maps_wide;
        const unsigned map_register = rotates ? 0x050 + select * 16 : 0x040 + 4 * index;
        for (unsigned i = 0; i < maps; ++i) {
            const unsigned map = reg(video, map_register + (i & ~1u));
            const unsigned page_number = (map_bank << 6) | ((map >> (8 * (i & 1))) & 63);
            layer->map[i] = (page_number & ~(pages - 1)) * page_bytes;
        }
        layer->width = 512 * layer->maps_wide * layer->pages_wide;
        layer->height = 512 * layer->maps_wide * layer->pages_high;
    }

    layer->step_x = layer->step_y = 256;
    if (rotates) {
        prepare_rotation(video, select, &layer->rotation);
    } else if (index < 2) {
        const unsigned scroll = 0x070 + 16 * index;
        layer->scroll_x = (reg(video, scroll) & 0x7ff) * 256 + (reg(video, scroll + 2) >> 8);
        layer->scroll_y = (reg(video, scroll + 4) & 0x7ff) * 256 + (reg(video, scroll + 6) >> 8);
        layer->step_x = (reg(video, scroll + 8) & 7) * 256 + (reg(video, scroll + 10) >> 8);
        layer->step_y = (reg(video, scroll + 12) & 7) * 256 + (reg(video, scroll + 14) >> 8);
        layer->scroll_flags = (reg(video, 0x09a) >> (8 * index)) & 0x3f;
        /* High resolution has no vertical cell scroll. */
        if ((layer->scroll_flags & CELL_SCROLL_Y) && !layer->mosaic_x &&
            (high || !prepare_cell_scroll(video, index, layer)))
            return false;
        layer->scroll_table = table_address(video, 0x0a0 + 4 * index) & ~3u;
    } else {
        layer->scroll_x = (reg(video, 0x090 + 4 * (index - 2)) & 0x7ff) * 256;
        layer->scroll_y = (reg(video, 0x092 + 4 * (index - 2)) & 0x7ff) * 256;
    }
    if (high && !rotates && (layer->priority || layer->special_priority) &&
        !image_reads_present(video, index, layer))
        return false;
    return true;
}

typedef struct {
    int64_t x, y, step_x, step_y;
    uint32_t coefficient;
    bool transparent;
} Vdp2Line;

static bool read_coefficient(const SaturnVdp2 *video, const Vdp2Rotation *rotation,
                             uint32_t address, int *scale_x, int *scale_y, int64_t *translate_x)
{
    const unsigned bytes = rotation->coefficient_bytes;
    const unsigned index = rotation->coefficient_offset + (address >> 16);
    uint32_t data;
    if (rotation->coefficient_colors) {
        /* Quake writes its table, a growing scale and then transparent lines, from 0x800 of the colour memory on; its colours fill the first half. */
        data = saturn_read_be(video->cram + 0x800 + ((index * bytes) & 0x7ff), bytes);
    } else {
        const unsigned byte_address = (index * bytes) & (sizeof(video->vram) - 1);
        const bool bank_available = !rotation->coefficient_banks ||
                                    (rotation->coefficient_banks & (1u << (byte_address / 0x20000)));
        data = bank_available ? vram_at(video, byte_address, bytes) : 0;
    }
    if (data & (UINT32_C(1) << (8 * bytes - 1)))
        return false;
    const unsigned bits = bytes == 2 ? 15 : 24;
    int value = signed_field(data, bits);
    if (rotation->coefficient_mode == 3) {
        *translate_x = (int64_t)value * (bytes == 2 ? 16384 : 256);
    } else {
        if (bytes == 2)
            value *= 64;
        if (rotation->coefficient_mode != 2)
            *scale_x = value;
        if (rotation->coefficient_mode != 1)
            *scale_y = value;
    }
    return true;
}

static Vdp2Line prepare_line(const SaturnVdp2 *video, const Vdp2Layer *layer, unsigned y)
{
    if (layer->mosaic_y > 1)
        y -= y % layer->mosaic_y;
    if (layer->rotates) {
        const Vdp2Rotation *rot = &layer->rotation;
        Vdp2Line line = {.x = rot->origin[0] + y * rot->vertical[0], .y = rot->origin[1] + y * rot->vertical[1],
                         .step_x = rot->horizontal[0], .step_y = rot->horizontal[1]};
        if (rot->coefficient_bytes) {
            line.coefficient = rot->coefficient_start + (uint32_t)((int64_t)y * rot->coefficient_dy);
            if (!rot->coefficient_dx) {
                int kx = rot->scale[0], ky = rot->scale[1];
                int64_t translation = rot->translation[0];
                line.transparent = !read_coefficient(video, rot, line.coefficient, &kx, &ky, &translation);
                line.x = fixed_floor(line.x * kx) + translation;
                line.y = fixed_floor(line.y * ky) + rot->translation[1];
                line.step_x = fixed_floor(line.step_x * kx);
                line.step_y = fixed_floor(line.step_y * ky);
            }
        }
        return line;
    }
    Vdp2Line line = {.x = layer->scroll_x, .y = layer->scroll_y + (int)y * layer->step_y, .step_x = layer->step_x};
    const unsigned flags = layer->scroll_flags;
    if (flags & 14) {
        const unsigned interval = 1u << (flags >> 4);
        const unsigned fields = !!(flags & LINE_SCROLL_X) + !!(flags & LINE_SCROLL_Y) + !!(flags & LINE_ZOOM_X);
        unsigned data = layer->scroll_table + (y / interval) * fields * 4;
        if (flags & LINE_SCROLL_X) {
            line.x += signed_field(vram_at(video, data, 4) >> 8, 19);
            data += 4;
        }
        if (flags & LINE_SCROLL_Y) {
            line.y = layer->scroll_y + signed_field(vram_at(video, data, 4) >> 8, 19) +
                     (int)(y & (interval - 1)) * layer->step_y;
            data += 4;
        }
        if (flags & LINE_ZOOM_X)
            line.step_x = (int)((vram_at(video, data, 4) >> 8) & 0x7ff);
    }
    return (Vdp2Line){.x = line.x * 256, .y = line.y * 256, .step_x = line.step_x * 256};
}

/* Table columns follow the source cells crossed since the left edge. With a horizontal increment
   other than 1, or an unaligned line in a reduction mode, references disagree on the column. */
static bool cell_scroll_columns_known(const SaturnVdp2 *video, unsigned index, const Vdp2Layer *layer)
{
    const bool reduction = ((reg(video, 0x098) >> (8 * index)) & 3) != 0;
    const unsigned height = video->tvmd & 0x10 ? 240 : 224;
    for (unsigned y = 0; layer->cell_scroll_step && y < height; ++y) {
        const Vdp2Line line = prepare_line(video, layer, y);
        if (line.step_x != FIXED_ONE || (reduction && (fixed_floor(line.x) & 7)))
            return false;
    }
    return true;
}

static int cell_scroll(const SaturnVdp2 *video, const Vdp2Layer *layer, const Vdp2Line *scan, int x)
{
    /* Widescreen margins have no entries of their own. They continue the nearest displayed column. */
    const int width = native_width(video);
    x = x < 0 ? 0 : x >= width ? width - 1 : x;
    const int64_t left = fixed_floor(scan->x) & ~INT64_C(7);
    int column = (int)((fixed_floor(scan->x + x * scan->step_x) - left) / 8) - (int)layer->cell_scroll_delay;
    if (column < 0) /* A two-column lag still holds the previous line's last entry. */
        column = layer->cell_scroll_delay == 1 ? 0 : width / 8;
    const unsigned entry = layer->cell_scroll_table + (unsigned)column * layer->cell_scroll_step;
    return (int)((vram_at(video, entry, 4) >> 8) & 0x7ffff); /* 11.8 bits, as in the scroll registers. */
}

static bool source_coordinates(const SaturnVdp2 *video, const Vdp2Layer *layer, const Vdp2Line *scan,
                               int x, int64_t *sx, int64_t *sy)
{
    if (layer->mosaic_x > 1) {
        const int size = (int)layer->mosaic_x;
        const int remainder = x % size;
        x -= remainder < 0 ? remainder + size : remainder;
    }
    int64_t fx = scan->x + x * scan->step_x, fy = scan->y + x * scan->step_y;
    const Vdp2Rotation *rot = &layer->rotation;
    if (rot->coefficient_bytes && rot->coefficient_dx) {
        int kx = rot->scale[0], ky = rot->scale[1];
        int64_t translation = rot->translation[0];
        const uint32_t address = scan->coefficient + (uint32_t)((int64_t)x * rot->coefficient_dx);
        if (!read_coefficient(video, rot, address, &kx, &ky, &translation))
            return false;
        fx = fixed_floor(fx * kx) + translation;
        fy = fixed_floor(fy * ky) + rot->translation[1];
    }
    if (layer->cell_scroll_step)
        fy += cell_scroll(video, layer, scan, x) * 256;
    *sx = fixed_floor(fx);
    *sy = fixed_floor(fy);
    return true;
}

static unsigned tile_pixel_address(const SaturnVdp2 *video, const Vdp2Layer *layer,
                                   unsigned x, unsigned y, bool repeat_name, unsigned *palette, unsigned *pixel,
                                   unsigned *special)
{
    const unsigned plane_width = layer->pages_wide * 512;
    const unsigned plane_height = layer->pages_high * 512;
    unsigned address = layer->map[(y / plane_height) * layer->maps_wide + (x / plane_width)];
    x &= plane_width - 1;
    y &= plane_height - 1;
    const unsigned row = 512 / layer->cell_size;
    const unsigned page = (y / 512) * layer->pages_wide + x / 512;
    address += (page * row * row + ((y & 511) / layer->cell_size) * row +
                (x & 511) / layer->cell_size) * layer->name_bytes;
    const unsigned name = repeat_name ? layer->screen_over_name : vram_at(video, address, 2);
    unsigned character;
    unsigned flip;
    unsigned palette_number;
    if (!repeat_name && layer->name_bytes == 4) {
        character = vram_at(video, address + 2, 2) & 0x7fff;
        flip = name >> 14;
        palette_number = name & 0x7f;
        *special = (name >> 13 & 1 ? SPECIAL_PRIORITY : 0) | (name >> 12 & 1 ? SPECIAL_COLOR : 0);
    } else {
        const unsigned auxiliary = layer->pattern_control & 0x1f;
        *special = (layer->pattern_control >> 9 & 1 ? SPECIAL_PRIORITY : 0) |
                   (layer->pattern_control >> 8 & 1 ? SPECIAL_COLOR : 0);
        const bool twelve_bits = (layer->pattern_control & 0x4000) != 0;
        const unsigned low = name & (twelve_bits ? 0x0fff : 0x03ff);
        flip = twelve_bits ? 0 : (name >> 10) & 3;
        if (layer->cell_size == 8)
            character = low | ((auxiliary & (twelve_bits ? 0x1c : 0x1f)) << 10);
        else
            character = (low << 2) | ((auxiliary & (twelve_bits ? 0x10 : 0x1c)) << 10) | (auxiliary & 3);
        palette_number = layer->bits_per_pixel == 8 ? ((name >> 12) & 7) << 4 :
                         (name >> 12) | (layer->pattern_control & 0xe0) >> 1;
    }
    x &= layer->cell_size - 1;
    y &= layer->cell_size - 1;
    if (flip & 1)
        x = layer->cell_size - 1 - x;
    if (flip & 2)
        y = layer->cell_size - 1 - y;
    if (layer->cell_size == 16)
        character += ((y / 8) * 2 + x / 8) * (layer->bits_per_pixel / 4);
    if (layer->color_mode < 2)
        *palette += (layer->bits_per_pixel == 8 ? palette_number & 0x70 : palette_number) * 16;
    *pixel = (y & 7) * 8 + (x & 7);
    return character * 32;
}

static uint32_t rgb555(unsigned word)
{
    const unsigned high = ((word << 3) & 0xf8) | ((word << 6) & 0xf800) | ((word << 9) & 0xf80000);
    return high | ((high >> 5) & 0x070707);
}

typedef struct { uint32_t rgb; bool special; } Vdp2Color;

static Vdp2Color palette_color(const SaturnVdp2 *video, unsigned index)
{
    const unsigned mode = (video->ram_control >> 12) & 3;
    if (mode == 2) {
        const unsigned offset = (index & 0x3ff) * 2;
        const uint32_t high = saturn_read_be(video->cram + offset, 2);
        return (Vdp2Color){(high & 255) << 16 | saturn_read_be(video->cram + 0x800 + offset, 2),
                           (high & 0x8000) != 0};
    }
    const unsigned mask = mode == 1 ? 0x7ff : 0x3ff;
    const uint32_t word = saturn_read_be(video->cram + (index & mask) * 2, 2);
    return (Vdp2Color){rgb555(word), (word & 0x8000) != 0};
}

/* Each bit of a special function code stands for two values of a dot color code's lowest four bits (section 10.3). */
static unsigned special_dot(const Vdp2Layer *layer, unsigned dot_code)
{
    return layer->special_code >> (dot_code >> 1 & 7) & 1 ? SPECIAL_DOT : 0;
}

static bool background_pixel(const SaturnVdp2 *video, const Vdp2Layer *layer,
                             int64_t sx, int64_t sy, Vdp2Color *color, unsigned *special)
{
    const unsigned size_x = layer->screen_over == 3 ? 512 : layer->width;
    const unsigned size_y = layer->screen_over == 3 ? 512 : layer->height;
    const bool outside = sx < 0 || sy < 0 || sx >= size_x || sy >= size_y;
    if (outside && layer->screen_over >= 2)
        return false;
    const bool repeat_name = outside && layer->screen_over == 1;
    const unsigned x = (unsigned)sx & (layer->width - 1), y = (unsigned)sy & (layer->height - 1);
    unsigned palette = layer->palette;
    unsigned pixel = y * layer->width + x;
    *special = layer->special_bits;
    const unsigned source = layer->bitmap ? layer->base :
                            tile_pixel_address(video, layer, x, y, repeat_name, &palette, &pixel, special);
    if (layer->color_mode >= 2) {
        const unsigned bytes = layer->bits_per_pixel / 8;
        const uint32_t data = vram_at(video, source + pixel * bytes, bytes);
        if (layer->color_mode == 2) {
            const unsigned index = data & 0x7ff;
            if (!index && !layer->opaque)
                return false;
            *special |= special_dot(layer, index);
            *color = palette_color(video, palette + index);
        } else {
            const bool shown = (data & (UINT32_C(1) << (layer->bits_per_pixel - 1))) != 0;
            if (!shown && !layer->opaque)
                return false;
            *color = (Vdp2Color){layer->color_mode == 3 ? rgb555(data) : data & 0xffffff, shown};
        }
        return true;
    }
    unsigned pen;
    if (layer->bits_per_pixel == 8) {
        pen = vram_at(video, source + pixel, 1);
    } else {
        const unsigned packed = vram_at(video, source + pixel / 2, 1);
        pen = (packed >> ((pixel & 1) ? 0 : 4)) & 15;
    }
    if (pen == 0 && !layer->opaque)
        return false;
    *special |= special_dot(layer, pen);
    *color = palette_color(video, palette + pen);
    return true;
}

/* VDP2 manual, section 13.1: "the color offset value is added to the color data resulting from color
   calculations", and the limits of that sum are 00H and FFH. */
static uint32_t adjusted_color(uint32_t color, const int offset[3])
{
    uint32_t result = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const int adjusted = (int)((color >> (i * 8)) & 255) + offset[i];
        const unsigned output = adjusted < 0 ? 0 : adjusted > 255 ? 255 : (unsigned)adjusted;
        result |= output << (8 * i);
    }
    return result;
}

/* VDP2 manual, section 14.1: a shadow dot darkens itself, or is transparent and darkens what is behind it. */
typedef enum { NO_SHADOW, SPRITE_SHADOW, SHADOW_BEHIND } Vdp2Shadow;

typedef struct {
    uint32_t color;
    unsigned rank, ratio, layer;
    bool direct, calculate;
    Vdp2Shadow shadow;
} Vdp2Pixel;

/* The sprites and the back screen share a layer number, but only the back screen has no priority. */
static unsigned color_offset_index(const Vdp2Pixel *top)
{
    return top->layer == SPRITE_LAYER && top->rank ? SPRITE_COLOR_OFFSET : top->layer;
}

static void insert_pixel(Vdp2Pixel stack[3], Vdp2Pixel pixel)
{
    for (unsigned i = 0; i < 3; ++i) {
        if (pixel.rank > stack[i].rank) {
            const Vdp2Pixel previous = stack[i];
            stack[i] = pixel;
            pixel = previous;
        }
    }
}

static uint32_t blend(uint32_t top, uint32_t bottom, unsigned ratio, bool add)
{
    uint32_t result = 0;
    for (unsigned shift = 0; shift < 24; shift += 8) {
        const unsigned a = (top >> shift) & 255, b = (bottom >> shift) & 255;
        const unsigned sum = add ? a + b : (a * ratio + b * (32 - ratio)) / 32;
        result |= (sum > 255 ? 255 : sum) << shift;
    }
    return result;
}

static unsigned sprite_bank_register(const SaturnVdp2 *video, unsigned base, unsigned bank)
{
    return reg(video, base + (bank & ~1u)) >> (8 * (bank & 1));
}

static unsigned sprite_rank(unsigned priority)
{
    return priority ? priority * 8 + 6 : 0;
}

static Vdp2Pixel sprite_pixel(const SaturnVdp2 *video, unsigned data, unsigned control)
{
    static const struct { unsigned color_bits, priority_shift, priority_mask; } format[] = {
        {11, 14, 3}, {11, 13, 7}, {11, 14, 1}, {11, 13, 3},
        {10, 13, 3}, {11, 12, 7}, {10, 12, 7}, {9, 12, 7}
    };
    const unsigned type = control & 7;
    const bool direct = (control & RGB_SPRITES) && (data & 0x8000);
    /* The top bit of types 2 to 7 marks a shadow, or the sprite window when that is in use. */
    const bool marked = type >= 2 && !direct && !(control & SPRITE_WINDOW) && (data & 0x8000);
    if (type >= 2 && !direct)
        data &= 0x7fff;
    const unsigned mask = (1u << format[type].color_bits) - 1;
    const unsigned pen = data & mask;
    const unsigned index = direct ? 0 : (data >> format[type].priority_shift) & format[type].priority_mask;
    if (!direct && (pen == mask - 1 || (!data && marked && (reg(video, 0x0e2) & TRANSPARENT_SHADOW))))
        return (Vdp2Pixel){.rank = sprite_rank(sprite_bank_register(video, 0x0f0, index) & 7), .shadow = SHADOW_BEHIND};
    if (!data)
        return (Vdp2Pixel){0};
    const unsigned ratio_mask = (1u << (format[type].priority_shift - format[type].color_bits)) - 1;
    const unsigned ratio_index = direct ? 0 : (data >> format[type].color_bits) & ratio_mask;
    const unsigned priority = sprite_bank_register(video, 0x0f0, index) & 7;
    const unsigned cmp = (control >> 8) & 7;
    const unsigned palette = ((reg(video, 0x0e6) >> 4) & 7) * 256;
    const Vdp2Color color = direct ? (Vdp2Color){rgb555(data), true} : palette_color(video, palette + pen);
    bool calculate;
    switch ((control >> 12) & 3) {
    case 0: calculate = priority <= cmp; break;
    case 1: calculate = priority == cmp; break;
    case 2: calculate = priority >= cmp; break;
    default: calculate = color.special; break; /* The color data's top bit. RGB dots always calculate (page 207). */
    }
    return (Vdp2Pixel){color.rgb, sprite_rank(priority),
                       top_weight(sprite_bank_register(video, 0x100, ratio_index)), SPRITE_LAYER, direct,
                       calculate && (reg(video, 0x0ec) & 0x40), marked ? SPRITE_SHADOW : NO_SHADOW};
}

typedef struct {
    Vdp2Layer layers[SPRITE_LAYER];
    unsigned active[SPRITE_LAYER], count;
    unsigned color_calculation, sprite_control, line_enabled, line_mix, back_table, line_table;
    int window_left[2], window_right[2];
    unsigned window_top[2], window_bottom[2];
    unsigned window_shift; /* From a window position to a dot. */
    int width, margin; /* In display dots. The caller sets these. */
    bool exact_line_windows;
    int color_offset[COLOR_OFFSETS][3];
    bool sprites_enabled, back_per_line, line_per_line;
} Vdp2Scene;

static const unsigned tie_order[] = {4, 3, 2, 1, 5};

/* What a window covers beside the picture. An edge at a side of the picture reaches over the margin there, unless the
 * title fills its line windows out to the margins itself. A window of nothing but the first dot, or of nothing but the
 * last one at a side, is an empty one: games leave those on lines without a window, and a television hides the dot. */
static void window_beside(Vdp2Scene *scene, unsigned w, bool exact)
{
    int *left = &scene->window_left[w], *right = &scene->window_right[w];
    if (!scene->margin)
        return;
    const bool empty = (!*left && !*right) ||
                       (exact && (*right <= -scene->margin || *left >= scene->width - 1 + scene->margin));
    if (empty) {
        *left = 1;
        *right = 0;
    } else if (!exact && *right >= *left) {
        if (!*left)
            *left = INT16_MIN;
        if (*right + 1 >= scene->width)
            *right = INT16_MAX;
    }
}

static bool prepare_scene(const SaturnVdp2 *video, Vdp2Scene *scene)
{
    scene->sprites_enabled = (video->tvmd & DISPLAY_ENABLE) != 0;
    const unsigned enabled = scene->sprites_enabled ? reg(video, 0x020) : 0;
    scene->color_calculation = reg(video, 0x0ec);
    scene->sprite_control = reg(video, 0x0e0);
    const unsigned window_enables = (scene->sprite_control & SPRITE_WINDOW) ? 0x2a : 0x0a;
    if ((enabled & 0x20) || (video->ram_control & 0x3000) == 0x3000 ||
        (scene->color_calculation & 0x8000) || (reg(video, 0x0d6) & window_enables) ||
        (saturn_vdp2_high_resolution(video) && (scene->color_calculation & EXTENDED_CALCULATION)) ||
        (scene->sprites_enabled && ((scene->sprite_control & 8) || ((reg(video, 0x0d4) >> 8) & window_enables))))
        return false;

    for (unsigned i = 0; i < SPRITE_LAYER; ++i) {
        if (!(enabled & (1u << i)))
            continue;
        const unsigned window = (reg(video, 0x0d0 + (i & ~1u)) >> (8 * (i & 1))) & 0xff;
        if ((window & window_enables & ~0x0au) || !prepare_layer(video, i, &scene->layers[i]) ||
            !cell_scroll_columns_known(video, i, &scene->layers[i]))
            return false;
        scene->layers[i].window = window & 0x8f;
        /* With the special priority bit, a layer at priority 0 or 1 can still show priority-1 characters. */
        if (scene->layers[i].priority || scene->layers[i].special_priority)
            scene->active[scene->count++] = i;
    }
    /* Horizontal positions count high-resolution dots. Normal resolution ignores bit 0. */
    scene->window_shift = saturn_vdp2_high_resolution(video) ? 0 : 1;
    for (unsigned w = 0; w < 2; ++w) {
        scene->window_left[w] = (int)((reg(video, 0x0c0 + 8 * w) & 0x3ff) >> scene->window_shift);
        scene->window_top[w] = reg(video, 0x0c2 + 8 * w) & 0x1ff;
        scene->window_right[w] = (int)((reg(video, 0x0c4 + 8 * w) & 0x3ff) >> scene->window_shift);
        scene->window_bottom[w] = reg(video, 0x0c6 + 8 * w) & 0x1ff;
        window_beside(scene, w, false);
    }
    scene->back_table = table_address(video, 0x0ac);
    scene->back_per_line = (reg(video, 0x0ac) & 0x8000) != 0;
    scene->line_table = table_address(video, 0x0a8);
    scene->line_per_line = (reg(video, 0x0a8) & 0x8000) != 0;
    scene->line_enabled = reg(video, 0x0e8);
    scene->line_mix = reg(video, 0x10e);
    for (unsigned i = 0; i < COLOR_OFFSETS; ++i)
        color_offset(video, i, scene->color_offset[i]);
    return true;
}

/* A line window replaces the horizontal limits only. Use the same
   position conversion for the VRAM pair and the rectangular registers. */
static void window_line(const SaturnVdp2 *video, Vdp2Scene *scene, unsigned y)
{
    for (unsigned w = 0; w < 2; ++w) {
        const unsigned reg_offset = 0x0d8 + 4 * w;
        if (reg(video, reg_offset) & 0x8000) {
            const unsigned address = (table_address(video, reg_offset) & ~3u) + y * 4;
            const unsigned pair = vram_at(video, address, 4);
            const bool exact = scene->exact_line_windows && scene->margin;
            for (unsigned end = 0; end < 2; ++end) {
                const unsigned word = (end ? pair : pair >> 16) & 0xffff;
                /* The console uses 10 bits. A title's widened positions are signed. */
                const int position = exact ? (int)word - (word & 0x8000 ? 0x10000 : 0) : (int)(word & 0x3ff);
                *(end ? &scene->window_right[w] : &scene->window_left[w]) = position >> scene->window_shift;
            }
            window_beside(scene, w, exact);
        }
    }
}

static bool window_hides(const Vdp2Scene *scene, unsigned window, int x, unsigned y)
{
    /* Each enabled window marks its inside (area bit 0) or its outside (area bit 1) as transparent;
     * the marks combine by OR, or by AND when the logic bit (7) is set. */
    bool any = false, all = true;
    for (unsigned w = 0; w < 2; ++w) {
        if (!(window & (2u << (2 * w))))
            continue;
        const bool inside = x >= scene->window_left[w] && x <= scene->window_right[w] &&
                            y >= scene->window_top[w] && y <= scene->window_bottom[w];
        const bool marked = inside != ((window >> (2 * w)) & 1);
        any = any || marked;
        all = all && marked;
    }
    return (window & 0x80) ? all : any;
}

/* The special functions select per screen (mode 0), by the character's bit (1), or by that bit and the dot (2). */
static bool special_selected(unsigned mode, unsigned special, unsigned character_bit)
{
    return (special & character_bit) && (mode == 1 || (special & SPECIAL_DOT));
}

static unsigned pixel_priority(const Vdp2Layer *layer, unsigned special)
{
    return layer->special_priority ?
           (layer->priority & 6) | special_selected(layer->special_priority, special, SPECIAL_PRIORITY) : layer->priority;
}

static bool pixel_calculates(const Vdp2Layer *layer, const Vdp2Color *color, unsigned special)
{
    return !layer->special_color || (layer->special_color == 3 ? color->special :
                                     special_selected(layer->special_color, special, SPECIAL_COLOR));
}

static void backdrop_colors(const SaturnVdp2 *video, const Vdp2Scene *scene, unsigned y,
                            uint32_t *back, uint32_t *line)
{
    const unsigned back_word = vram_at(video, scene->back_table + (scene->back_per_line ? y * 2 : 0), 2);
    *back = rgb555(back_word);
    const unsigned index = vram_at(video, scene->line_table + (scene->line_per_line ? y * 2 : 0), 2) & 0x7ff;
    *line = scene->line_enabled ? palette_color(video, index).rgb : 0;
}

static const SaturnWideHudLayout *active_hud(const SaturnVdp2 *video, unsigned margin)
{
    const SaturnWideHudLayout *hud = video->wide_hud;
    return margin && hud && hud->count && hud->layer < SPRITE_LAYER && hud->count <= SATURN_WIDE_HUD_REGIONS ? hud : NULL;
}

/* After how many screen dots a scroll screen shows the same again: its map, or half of it where both halves are the same planes. */
static unsigned layer_repeat(const Vdp2Layer *layer)
{
    if (layer->rotates || layer->step_x <= 0)
        return 0;
    unsigned width = layer->width;
    if (!layer->bitmap && layer->maps_wide == 2 && layer->map[0] == layer->map[1] && layer->map[2] == layer->map[3])
        width /= 2;
    return width * 256 / (unsigned)layer->step_x;
}

#ifdef SATURNLLR_GPU_VIDEO
bool saturn_vdp2_gpu_prepare(const SaturnVdp2 *video, unsigned margin, unsigned side_layers,
                            SaturnVdp2GpuFrame *frame)
{
    if (!scan_supported(video, margin))
        return false;
    margin <<= saturn_vdp2_high_resolution(video);
    SaturnVdp2GpuRegisters *out = &frame->registers;
    *out = (SaturnVdp2GpuRegisters){
        .native_width = (uint32_t)native_width(video),
        .native_height = video->tvmd & 0x10 ? 240 : 224,
        .margin = margin,
        .side_layers = side_layers,
        .black = !(video->tvmd & (DISPLAY_ENABLE | BACK_COLOR_BORDER))
    };
    if (out->black)
        return true;

    const SaturnWideHudLayout *hud = active_hud(video, margin);
    if (hud) {
        out->hud_layer = hud->layer;
        out->hud_count = hud->count;
        for (unsigned i = 0; i < hud->count; ++i) {
            const SaturnWideHudRegion *r = &hud->regions[i];
            out->hud[i] = (SaturnVdp2GpuHudRegion){r->top << 16 | r->left,
                                                 r->bottom << 16 | r->right, r->anchor * (int)margin};
        }
    }
    Vdp2Scene scene = {.width = (int)out->native_width, .margin = (int)margin,
                       .exact_line_windows = (side_layers & SATURN_WIDE_LINE_WINDOWS) != 0};
    if (!prepare_scene(video, &scene))
        return false;
    if (hud)
        out->hud_repeat = layer_repeat(&scene.layers[hud->layer]);
    out->sprites_enabled = scene.sprites_enabled;
    out->color_ram_mode = (video->ram_control >> 12) & 3;
    out->color_calculation = scene.color_calculation;
    out->line_enabled = scene.line_enabled;
    out->line_mix = scene.line_mix;
    out->sprite_control = scene.sprite_control;
    out->sprite_palette = ((reg(video, 0x0e6) >> 4) & 7) * 256;
    out->high_resolution = saturn_vdp2_high_resolution(video);
    out->shadow_control = reg(video, 0x0e2);
    _Static_assert(SPECIAL_PRIORITY == SATURN_GPU_SPECIAL_PRIORITY && SPECIAL_COLOR == SATURN_GPU_SPECIAL_COLOR &&
                   SPECIAL_DOT == SATURN_GPU_SPECIAL_DOT, "VDP2 special function bits");
    _Static_assert(COLOR_OFFSETS == SATURN_GPU_COLOR_OFFSETS && SPRITE_COLOR_OFFSET == SATURN_GPU_SPRITE_COLOR_OFFSET,
                   "VDP2 color offset table");
    for (unsigned i = 0; i < COLOR_OFFSETS; ++i)
        for (unsigned component = 0; component < 3; ++component)
            out->color_offset[i][component] = scene.color_offset[i][component];
    for (unsigned w = 0; w < 2; ++w) {
        out->window[w] = (SaturnVdp2GpuWindow){scene.window_top[w], scene.window_bottom[w]};
    }
    for (unsigned bank = 0; bank < 8; ++bank) {
        out->sprite_priority[bank] = sprite_bank_register(video, 0x0f0, bank) & 7;
        out->sprite_ratio[bank] = top_weight(sprite_bank_register(video, 0x100, bank));
    }
    for (unsigned y = 0; y < out->native_height; ++y) {
        window_line(video, &scene, y);
        for (unsigned w = 0; w < 2; ++w)
            frame->backdrop[y].horizontal[w] = (uint32_t)scene.window_right[w] << 16 | (uint16_t)scene.window_left[w];
        backdrop_colors(video, &scene, y, &frame->backdrop[y].back_color, &frame->backdrop[y].line_color);
    }
    for (unsigned n = 0; n < scene.count; ++n) {
        const unsigned i = scene.active[n];
        const Vdp2Layer *layer = &scene.layers[i];
        const Vdp2Rotation *rot = &layer->rotation;
        SaturnVdp2GpuLayer *gpu = &frame->layers[i];
        out->enabled |= 1u << i;
        *gpu = (SaturnVdp2GpuLayer){
            .base = layer->base, .width = layer->width, .height = layer->height, .cell_size = layer->cell_size,
            .name_bytes = layer->name_bytes, .pages_wide = layer->pages_wide, .pages_high = layer->pages_high,
            .maps_wide = layer->maps_wide, .palette = layer->palette, .bits_per_pixel = layer->bits_per_pixel,
            .color_mode = layer->color_mode, .rank = layer->priority * 8 + tie_order[i], .mix = layer->mix,
            .screen_over = layer->screen_over, .screen_over_name = layer->screen_over_name,
            .pattern_control = layer->pattern_control,
            .flags = (layer->bitmap ? SATURN_GPU_LAYER_BITMAP : 0) |
                     (layer->opaque ? SATURN_GPU_LAYER_OPAQUE : 0) |
                     (rot->coefficient_colors ? SATURN_GPU_LAYER_COLOR_COEFFICIENTS : 0),
            .mosaic_x = layer->mosaic_x, .coefficient_bytes = rot->coefficient_bytes,
            .coefficient_banks = rot->coefficient_banks, .coefficient_mode = rot->coefficient_mode,
            .coefficient_offset = rot->coefficient_offset, .coefficient_dx = rot->coefficient_dx,
            .scale_x = (float)rot->scale[0] / FIXED_ONE, .scale_y = (float)rot->scale[1] / FIXED_ONE,
            .translation_x = (float)rot->translation[0] / FIXED_ONE,
            .translation_y = (float)rot->translation[1] / FIXED_ONE,
            .special = layer->special_priority | layer->special_color << 2 | layer->special_bits << 4 | layer->special_code << 8,
            .window = layer->window, .cell_scroll_table = layer->cell_scroll_table,
            .cell_scroll_step = layer->cell_scroll_step, .cell_scroll_delay = layer->cell_scroll_delay
        };
        for (unsigned m = 0; m < 16; ++m)
            gpu->map[m] = layer->map[m];
        for (unsigned y = 0; y < out->native_height; ++y) {
            const Vdp2Line line = prepare_line(video, layer, y);
            frame->lines[i * SATURN_GPU_VDP2_LINES + y] = (SaturnVdp2GpuLine){
                (float)line.x / FIXED_ONE, (float)line.y / FIXED_ONE,
                (float)line.step_x / FIXED_ONE, (float)line.step_y / FIXED_ONE,
                line.coefficient, line.transparent
            };
        }
    }
    return true;
}
#endif

bool saturn_vdp2_render_wide(const SaturnVdp2 *video, const uint8_t *sprites, const uint8_t *wide_sprites,
                             unsigned margin, unsigned side_layers, uint8_t *rgb,
                             size_t capacity, unsigned *width, unsigned *height)
{
    if (!scan_supported(video, margin))
        return false;
    const bool high = saturn_vdp2_high_resolution(video);
    margin <<= high;
    const int display_width = native_width(video);
    *width = (unsigned)display_width + 2 * margin;
    *height = video->tvmd & 0x10 ? 240 : 224;
    if (capacity < (size_t)*width * *height * 3)
        return false;
    if (!(video->tvmd & (DISPLAY_ENABLE | BACK_COLOR_BORDER))) {
        memset(rgb, 0, (size_t)*width * *height * 3);
        return true;
    }

    Vdp2Scene scene = {.width = display_width, .margin = (int)margin,
                       .exact_line_windows = (side_layers & SATURN_WIDE_LINE_WINDOWS) != 0};
    if (!prepare_scene(video, &scene))
        return false;
    const SaturnWideHudLayout *hud = active_hud(video, margin);
    const int hud_repeat = hud ? (int)layer_repeat(&scene.layers[hud->layer]) : 0;
    const unsigned color_calculation = scene.color_calculation;
    const unsigned line_mix = scene.line_mix;
    if (video->profile && video->profile->latest_field) {
        unsigned side_count = 0;
        for (unsigned n = 0; n < scene.count; ++n)
            side_count += (side_layers >> scene.active[n]) & 1;
        const unsigned sprite_layer = scene.sprites_enabled ? 1 : 0;
        const uint64_t layer_pixels = (uint64_t)*height * ((unsigned)display_width * (scene.count + sprite_layer + 1) +
                                       2 * margin * (side_count + sprite_layer + 1));
        SaturnPerfFrame *row = &video->profile->history[video->profile->latest_field % SATURN_PERF_HISTORY];
        row->composed_layer_pixels += layer_pixels;
    }
    for (unsigned y = 0; y < *height; ++y) {
        /* Only keep the regions intersecting this scanline. */
        const SaturnWideHudRegion *regions[SATURN_WIDE_HUD_REGIONS];
        unsigned region_count = 0;
        if (hud) {
            for (unsigned i = 0; i < hud->count; ++i)
                if (y >= hud->regions[i].top && y < hud->regions[i].bottom)
                    regions[region_count++] = &hud->regions[i];
        }
        window_line(video, &scene, y);
        uint32_t back_color, line_color;
        backdrop_colors(video, &scene, y, &back_color, &line_color);
        const Vdp2Pixel background = {back_color, 0, top_weight(line_mix >> 8), 5, true, false, NO_SHADOW};
        Vdp2Line lines[SPRITE_LAYER];
        for (unsigned n = 0; n < scene.count; ++n) {
            const unsigned i = scene.active[n];
            lines[i] = prepare_line(video, &scene.layers[i], y);
        }
        for (int x = -(int)margin; x < display_width + (int)margin; ++x, rgb += 3) {
            const bool side = (unsigned)x >= (unsigned)display_width;
            /* The VDP1 frame and the rotation screen keep their normal-resolution dots. */
            const int normal_x = high ? normal_dot(x) : x;
            Vdp2Pixel stack[3] = {background, background, background};
            for (unsigned n = 0; n < scene.count; ++n) {
                const unsigned i = scene.active[n];
                int sample_x = x;
                bool visible = !side || (side_layers & (1u << i));
                if (region_count && i == hud->layer) {
                    for (unsigned j = 0; j < region_count; ++j) {
                        const SaturnWideHudRegion *r = regions[j];
                        const int source_x = x - r->anchor * (int)margin;
                        if (source_x >= (int)r->left && source_x < (int)r->right) {
                            sample_x = source_x;
                            visible = true;
                            break;
                        }
                        int from_left = x - (int)r->left;
                        if (side && hud_repeat)
                            from_left = (from_left % hud_repeat + hud_repeat) % hud_repeat;
                        if (from_left >= 0 && from_left < (int)(r->right - r->left))
                            visible = false;
                    }
                }
                if (!visible)
                    continue;
                const Vdp2Layer *const layer = &scene.layers[i];
                if (window_hides(&scene, layer->window, x, y))
                    continue;
                const Vdp2Line *scan = &lines[i];
                int64_t sx, sy;
                Vdp2Color color;
                unsigned special = 0, priority;
                sample_x = side_column(sample_x, display_width, side_layers, i);
                if (high && layer->rotates)
                    sample_x = normal_dot(sample_x);
                if (!scan->transparent && source_coordinates(video, layer, scan, sample_x, &sx, &sy) &&
                    background_pixel(video, layer, sx, sy, &color, &special) &&
                    (priority = pixel_priority(layer, special)) != 0)
                    insert_pixel(stack, (Vdp2Pixel){color.rgb, priority * 8 + tie_order[i], layer->mix, i, layer->color_mode >= 3,
                                 (color_calculation & (1u << i)) && pixel_calculates(layer, &color, special),
                                 NO_SHADOW});
            }
            bool shadowed = false;
            if (scene.sprites_enabled) {
                unsigned sprite = 0;
                if (side && wide_sprites) {
                    const unsigned column = (unsigned)(normal_x + SATURN_WIDE_MAX_MARGIN);
                    sprite = saturn_read_be(wide_sprites + (y * SATURN_VDP1_WIDE_WIDTH + column) * 2, 2);
                } else if ((unsigned)normal_x < SPRITE_FRAME_WIDTH)
                    sprite = saturn_read_be(sprites + (y * SPRITE_FRAME_WIDTH + (unsigned)normal_x) * 2, 2);
                const Vdp2Pixel dot = sprite ? sprite_pixel(video, sprite, scene.sprite_control)
                                             : (Vdp2Pixel){0};
                if (dot.shadow == SHADOW_BEHIND) {
                    /* Only a shadow in front of everything shows, on the screens (bit 5: the back) that take one. */
                    shadowed = dot.rank > stack[0].rank && ((reg(video, 0x0e2) >> stack[0].layer) & 1);
                } else {
                    insert_pixel(stack, dot);
                    shadowed = stack[0].shadow == SPRITE_SHADOW;
                }
            }
            const Vdp2Pixel top = stack[0];
            uint32_t color = top.color;
            if (top.calculate) {
                Vdp2Pixel next = stack[1], below = stack[2];
                if (scene.line_enabled & (1u << top.layer)) {
                    below = next;
                    next = (Vdp2Pixel){line_color, 0, top_weight(line_mix), 0, false, (color_calculation & 0x20) != 0,
                                       NO_SHADOW};
                }
                if ((color_calculation & EXTENDED_CALCULATION) && next.calculate &&
                    (below.direct || (video->ram_control & 0x3000) == 0))
                    next.color = blend(next.color, below.color, 16, false);
                const unsigned ratio = (color_calculation & 0x200) ? next.ratio : top.ratio;
                /* In high resolution, color RAM modes 1 and 2 calculate only over an RGB second image. */
                if (!high || next.direct || !(video->ram_control & 0x3000))
                    color = blend(top.color, next.color, ratio, (color_calculation & 0x100) != 0);
            }
            /* The top image selects the offset for the result, which a shadow then halves (pages 250 and 256). */
            color = adjusted_color(color, scene.color_offset[color_offset_index(&top)]);
            if (shadowed)
                color = (color >> 1) & 0x7f7f7f;
            rgb[0] = (uint8_t)color;
            rgb[1] = (uint8_t)(color >> 8);
            rgb[2] = (uint8_t)(color >> 16);
        }
    }
    return true;
}

bool saturn_vdp2_render(const SaturnVdp2 *video, const uint8_t *sprites, uint8_t *rgb,
                        size_t capacity, unsigned *width, unsigned *height)
{
    return saturn_vdp2_render_wide(video, sprites, NULL, 0, 0, rgb, capacity, width, height);
}
