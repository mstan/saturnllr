#include "code_images.h"
#include "execution_map.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

enum { BANK_BYTES = 1024 * 1024, PAGE_SHIFT = 12 };

static bool bit(const uint8_t *bits, size_t word)
{
    return bits[word >> 3] >> (word & 7) & 1;
}

static void set_bit(uint8_t *bits, size_t word)
{
    bits[word >> 3] |= (uint8_t)(1u << (word & 7));
}

static uint16_t ram_word(const SaturnCodeImages *images, const SaturnCodeWindow *window, size_t word)
{
    const uint8_t *bytes = images->ram[window->bank] + (window->base & (BANK_BYTES - 1)) + 2 * word;
    return (uint16_t)((uint16_t)bytes[0] << 8 | bytes[1]);
}

static void free_image(SaturnCodeImage *image)
{
    if (image) {
        free(image->executed);
        free(image->patched);
        free(image->words);
        free(image->targets);
        free(image);
    }
}

void saturn_code_images_free(SaturnCodeImages *images)
{
    for (unsigned i = 0; i < images->image_count; ++i)
        free_image(images->images[i]);
    memset(images, 0, sizeof(*images));
}

bool saturn_code_images_window(SaturnCodeImages *images, uint32_t base, size_t size,
                               const uint8_t *low_ram, const uint8_t *high_ram)
{
    const unsigned bank = base >= 0x06000000;
    const uint32_t start = bank ? 0x06000000 : 0x00200000, offset = base - start;
    if (!size || ((base | size) & 1) || base < start || offset >= BANK_BYTES || size > BANK_BYTES - offset ||
        images->window_count == SATURN_CODE_WINDOWS)
        return false;
    images->ram[0] = low_ram;
    images->ram[1] = high_ram;
    for (uint32_t page = offset >> PAGE_SHIFT; page <= (offset + size - 1) >> PAGE_SHIFT; ++page)
        images->pages[bank][page] |= UINT32_C(1) << images->window_count;
    images->windows[images->window_count++] = (SaturnCodeWindow){.base = base, .size = (uint32_t)size, .bank = bank};
    return true;
}

static void rebuild_guard(SaturnCodeImages *images)
{
    memset(images->guard, 0, sizeof(images->guard));
    for (unsigned i = 0; i < images->window_count; ++i) {
        const SaturnCodeWindow *window = &images->windows[i];
        const size_t first = (window->base & (BANK_BYTES - 1)) / 2;
        for (size_t word = 0; window->current && word < window->size / 2; ++word)
            if (bit(window->current->executed, word) && !bit(window->current->patched, word))
                set_bit(images->guard[window->bank], first + word);
    }
}

/* How many identifying words differ from memory. Stops once the count exceeds limit. */
static size_t differences(const SaturnCodeImages *images, const SaturnCodeWindow *window,
                          const SaturnCodeImage *image, size_t limit)
{
    size_t count = 0;
    for (size_t word = 0; word < window->size / 2 && count <= limit; ++word)
        count += bit(image->executed, word) && !bit(image->patched, word) &&
                 image->words[word].value != ram_word(images, window, word);
    return count;
}

static SaturnCodeImage *new_image(SaturnCodeImages *images, unsigned index)
{
    const SaturnCodeWindow *window = &images->windows[index];
    SaturnCodeImage *image = images->image_count < SATURN_CODE_IMAGES ? calloc(1, sizeof(*image)) : NULL;
    if (!image)
        return NULL;
    const size_t words = window->size / 2;
    *image = (SaturnCodeImage){.window = index, .first_field = images->field, .last_field = images->field, .samples = 1,
                               .executed = calloc((words + 7) / 8, 1), .patched = calloc((words + 7) / 8, 1),
                               .words = malloc(words * sizeof(*image->words))};
    if (!image->executed || !image->patched || !image->words) {
        free_image(image);
        return NULL;
    }
    for (size_t word = 0; word < words; ++word) {
        const uint16_t value = ram_word(images, window, word);
        image->words[word] = (SaturnCodeWord){value, value, 1, 1};
    }
    return images->images[images->image_count++] = image;
}

/* The image now in memory. Only a change to one of its executed words can end it. */
static SaturnCodeImage *current_image(SaturnCodeImages *images, unsigned index)
{
    SaturnCodeWindow *window = &images->windows[index];
    SaturnCodeImage *image = window->current;
    if ((image && !window->changed) || images->failed)
        return image;
    window->changed = false;
    const size_t changed = image ? differences(images, window, image, SATURN_CODE_PATCHED_WORDS) : 0;
    if (image && !changed)
        return image;

    /* An earlier program can be back. Prefer the best attested one. */
    SaturnCodeImage *next = NULL;
    for (unsigned i = 0; i < images->image_count; ++i) {
        SaturnCodeImage *known = images->images[i];
        if (known->window == index && known != image && known->executed_words && (!next || known->executed_words > next->executed_words) &&
            !differences(images, window, known, 0))
            next = known;
    }
    if (!next && image && changed + image->patched_words <= SATURN_CODE_PATCHED_WORDS &&
        16 * (changed + image->patched_words) <= image->executed_words) {
        for (size_t word = 0; word < window->size / 2; ++word) {
            if (bit(image->executed, word) && !bit(image->patched, word) &&
                image->words[word].value != ram_word(images, window, word)) {
                set_bit(image->patched, word);
                ++image->patched_words;
            }
        }
        next = image;
    }
    if (!next)
        next = new_image(images, index);
    images->failed |= !next;
    window->current = next;
    rebuild_guard(images);
    return next;
}

static SaturnCodeWindow *window_at(SaturnCodeImages *images, unsigned index, unsigned bank, uint32_t offset)
{
    SaturnCodeWindow *window = &images->windows[index];
    return window->bank == bank && offset - (window->base & (BANK_BYTES - 1)) < window->size ? window : NULL;
}

void saturn_code_images_execute(SaturnCodeImages *images, unsigned bank, uint32_t offset, uint16_t word)
{
    uint32_t left = images->pages[bank][offset >> PAGE_SHIFT];
    for (unsigned i = 0; left; ++i, left >>= 1) {
        SaturnCodeWindow *window = left & 1 ? window_at(images, i, bank, offset) : NULL;
        SaturnCodeImage *image = window ? current_image(images, i) : NULL;
        if (!image)
            continue;
        window->active = true;
        const size_t at = (offset - (window->base & (BANK_BYTES - 1))) / 2;
        if (bit(image->executed, at))
            continue;
        if (ram_word(images, window, at) != word) {
            ++images->stale_fetches; /* An SH-2 cache line outlived the program it came from. */
            continue;
        }
        set_bit(image->executed, at);
        ++image->executed_words;
        image->words[at].value = word;
        set_bit(images->guard[bank], offset / 2);
    }
}

void saturn_code_images_changed(SaturnCodeImages *images, unsigned bank, uint32_t offset)
{
    uint32_t left = images->pages[bank][offset >> PAGE_SHIFT];
    for (unsigned i = 0; left; ++i, left >>= 1) {
        SaturnCodeWindow *window = left & 1 ? window_at(images, i, bank, offset) : NULL;
        if (window && window->current) {
            const size_t at = (offset - (window->base & (BANK_BYTES - 1))) / 2;
            window->changed |= bit(window->current->executed, at) && !bit(window->current->patched, at);
        }
    }
}

static bool locate(uint32_t pc, unsigned *bank, uint32_t *offset)
{
    const uint32_t physical = pc & UINT32_C(0x07ffffff);
    *bank = physical >= 0x06000000;
    *offset = physical & (BANK_BYTES - 1);
    return *bank || (physical >= 0x00200000 && physical < 0x00400000);
}

static size_t edge_slot(const SaturnExecutionTarget *targets, size_t slots, const SaturnExecutionTarget *edge)
{
    uint64_t key = (uint64_t)edge->source << 32 | edge->target;
    key ^= (uint64_t)edge->word << 17 ^ (uint64_t)edge->kind * UINT64_C(0x9e3779b97f4a7c15);
    key = (key ^ (key >> 33)) * UINT64_C(0xff51afd7ed558ccd);
    size_t slot = (size_t)(key >> 32) & (slots - 1);
    while (targets[slot].kind && (targets[slot].source != edge->source || targets[slot].target != edge->target ||
                                  targets[slot].word != edge->word || targets[slot].kind != edge->kind))
        slot = (slot + 1) & (slots - 1);
    return slot;
}

static bool add_edge(SaturnCodeImage *image, const SaturnExecutionTarget *edge)
{
    if (2 * image->target_count >= image->target_slots) {
        const size_t slots = image->target_slots ? 2 * image->target_slots : 256;
        SaturnExecutionTarget *targets = calloc(slots, sizeof(*targets));
        if (!targets)
            return false;
        for (size_t i = 0; i < image->target_slots; ++i)
            if (image->targets[i].kind)
                targets[edge_slot(targets, slots, &image->targets[i])] = image->targets[i];
        free(image->targets);
        image->targets = targets;
        image->target_slots = slots;
    }
    const size_t slot = edge_slot(image->targets, image->target_slots, edge);
    image->target_count += !image->targets[slot].kind;
    image->targets[slot] = *edge;
    return true;
}

void saturn_code_images_transfer(SaturnCodeImages *images, SaturnExecutionTarget edge, bool executed_source)
{
    /* The source just executed in the current image. The target executes next, in
       whichever program memory holds now. */
    for (unsigned end = 0; end < 2; ++end) {
        unsigned bank;
        uint32_t offset;
        if ((!end && !executed_source) || !locate(end ? edge.target : edge.source, &bank, &offset))
            continue;
        uint32_t left = images->pages[bank][offset >> PAGE_SHIFT];
        for (unsigned i = 0; left; ++i, left >>= 1) {
            SaturnCodeWindow *window = left & 1 ? window_at(images, i, bank, offset) : NULL;
            SaturnCodeImage *image = !window ? NULL : end ? current_image(images, i) : window->current;
            if (image)
                images->failed |= !add_edge(image, &edge);
        }
    }
}

void saturn_code_images_field(SaturnCodeImages *images, uint64_t field)
{
    images->field = field;
    for (unsigned i = 0; i < images->window_count; ++i) {
        SaturnCodeWindow *window = &images->windows[i];
        SaturnCodeImage *image = window->current;
        /* Between a write to its code and the next execution, nobody knows which program this is. */
        if (window->active && image && !window->changed) {
            image->last_field = field;
            ++image->samples;
            for (size_t word = 0; word < window->size / 2; ++word) {
                SaturnCodeWord *held = &image->words[word];
                const uint16_t value = ram_word(images, window, word);
                held->run = value != held->last ? 1 : (uint16_t)(held->run + (held->run != UINT16_MAX));
                held->last = value;
                if (held->run > held->longest) {
                    held->longest = held->run;
                    if (!bit(image->executed, word) || bit(image->patched, word))
                        held->value = value;
                }
            }
        }
        window->active = false;
    }
}

static int compare_edges(const void *left, const void *right)
{
    const SaturnExecutionTarget *a = left, *b = right;
    if (a->source != b->source)
        return a->source < b->source ? -1 : 1;
    if (a->target != b->target)
        return a->target < b->target ? -1 : 1;
    return a->kind != b->kind ? a->kind - b->kind : a->word - b->word;
}

/* Held for less than half of the image's samples: data, or a program still loading. */
static bool unsettled(const SaturnCodeImage *image, size_t word)
{
    const unsigned samples = image->samples < UINT16_MAX ? image->samples : UINT16_MAX;
    return !bit(image->executed, word) && 2u * image->words[word].longest < samples;
}

static bool selected(const SaturnCodeImage *image, size_t word, bool executed)
{
    return executed ? bit(image->executed, word) : unsettled(image, word);
}

static void write_spans(FILE *out, const SaturnCodeWindow *window, const SaturnCodeImage *image, bool executed)
{
    const char *comma = "";
    for (size_t word = 0; word < window->size / 2; ++word) {
        if (!selected(image, word, executed))
            continue;
        const size_t first = word;
        while (word < window->size / 2 && selected(image, word, executed))
            ++word;
        fprintf(out, "%s[\"%08" PRIx32 "\",\"%08" PRIx32 "\"]", comma,
                window->base + (uint32_t)(2 * first), window->base + (uint32_t)(2 * word));
        comma = ",";
    }
}

bool saturn_code_image_write(const SaturnCodeImages *images, unsigned index, FILE *bytes, FILE *map)
{
    const SaturnCodeImage *image = images->images[index];
    const SaturnCodeWindow *window = &images->windows[image->window];
    SaturnExecutionTarget *edges = malloc((image->target_count + 1) * sizeof(*edges));
    if (!edges)
        return false;
    size_t count = 0;
    for (size_t i = 0; i < image->target_slots; ++i)
        if (image->targets[i].kind)
            edges[count++] = image->targets[i];
    if (count)
        qsort(edges, count, sizeof(*edges), compare_edges);

    for (size_t word = 0; word < window->size / 2; ++word) {
        fputc(image->words[word].value >> 8, bytes);
        fputc(image->words[word].value & 255, bytes);
    }
    fprintf(map, "{\n  \"schema\":2,\n  \"image\":{\"base\":\"%08" PRIx32 "\",\"size\":%" PRIu32 ",\"first_field\":%" PRIu64
            ",\"last_field\":%" PRIu64 ",\"samples\":%u,\"executed_words\":%zu,\"patched\":[", window->base, window->size,
            image->first_field, image->last_field, image->samples, image->executed_words);
    const char *comma = "";
    for (size_t word = 0; word < window->size / 2; ++word) {
        if (bit(image->patched, word)) {
            fprintf(map, "%s\"%08" PRIx32 "\"", comma, window->base + (uint32_t)(2 * word));
            comma = ",";
        }
    }
    fputs("],\n    \"unsettled_ranges_end_exclusive\":[", map);
    write_spans(map, window, image, false);
    fputs("]},\n  \"executed_ranges_end_exclusive\":{\"bios\":[],\"low_wram\":[", map);
    if (!window->bank)
        write_spans(map, window, image, true);
    fputs("],\"high_wram\":[", map);
    if (window->bank)
        write_spans(map, window, image, true);
    fputs("]},\n  \"variants_truncated\":false,\n  \"ram_words\":[", map);
    comma = "";
    for (size_t word = 0; word < window->size / 2; ++word) {
        if (bit(image->executed, word)) {
            fprintf(map, "%s[\"%08" PRIx32 "\",\"%04x\"]", comma, window->base + (uint32_t)(2 * word),
                    (unsigned)image->words[word].value);
            comma = ",";
        }
    }
    fputs("],\n  \"targets_truncated\":false,\n  \"targets\":[", map);
    saturn_execution_write_targets(map, edges, count);
    fputs("\n  ]\n}\n", map);
    free(edges);
    return !images->failed && !ferror(bytes) && !ferror(map);
}
