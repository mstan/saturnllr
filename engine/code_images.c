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
        free(image->changed);
        free(image->words);
        free(image->targets);
        free(image->held);
        free(image->writes);
        free(image);
    }
}

void saturn_code_images_free(SaturnCodeImages *images)
{
    for (unsigned i = 0; i < images->image_count; ++i)
        free_image(images->images[i]);
    for (unsigned i = 0; i < images->window_count; ++i) {
        free(images->windows[i].pending);
        free(images->windows[i].touched);
    }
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
    uint8_t *touched = calloc((size + 15) / 16, 1);
    if (!touched)
        return false;
    images->ram[0] = low_ram;
    images->ram[1] = high_ram;
    for (uint32_t page = offset >> PAGE_SHIFT; page <= (offset + size - 1) >> PAGE_SHIFT; ++page)
        images->pages[bank][page] |= UINT64_C(1) << images->window_count;
    images->windows[images->window_count++] = (SaturnCodeWindow){.base = base, .size = (uint32_t)size, .bank = bank, .touched = touched};
    return true;
}

static void rebuild_guard(SaturnCodeImages *images)
{
    memset(images->guard, 0, sizeof(images->guard));
    for (unsigned i = 0; i < images->window_count; ++i) {
        const SaturnCodeWindow *window = &images->windows[i];
        const size_t first = (window->base & (BANK_BYTES - 1)) / 2;
        for (size_t word = 0; window->current && word < window->size / 2; ++word)
            if (bit(window->current->executed, word))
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
                               .changed = calloc((words + 7) / 8, 1),
                               .words = malloc(words * sizeof(*image->words))};
    if (!image->executed || !image->patched || !image->changed || !image->words) {
        free_image(image);
        return NULL;
    }
    for (size_t word = 0; word < words; ++word) {
        const uint16_t value = ram_word(images, window, word);
        image->words[word] = (SaturnCodeWord){value, value, 1, 1};
    }
    return images->images[images->image_count++] = image;
}

/* A patched word had this value while its program ran. */
static void hold(SaturnCodeImage *image, size_t word, uint16_t value)
{
    for (size_t i = 0; i < image->held_count; ++i)
        if (image->held[i].word == word && image->held[i].value == value)
            return;
    if (image->held_count == SATURN_CODE_HELD_VALUES ||
        (!image->held && !(image->held = malloc(SATURN_CODE_HELD_VALUES * sizeof(*image->held))))) {
        image->held_lost = true;
        return;
    }
    image->held[image->held_count].word = (uint32_t)word;
    image->held[image->held_count++].value = value;
}

/* The window runs again. Stores to a program that goes on are its patches, or its writers
   storing what is there. Those before another program were its load. */
static void settle_stores(SaturnCodeImages *images, SaturnCodeWindow *window, SaturnCodeImage *image, bool same)
{
    const bool stored = window->pending_count || window->pending_lost || window->pending_quiet_lost;
    if (same && stored && !image->writes && !(image->writes = calloc(1, sizeof(*image->writes)))) {
        images->failed = true;
        return;
    }
    /* A few words that changed and were back before anyone ran them are patches too: each store
       takes the module away. More than a program can patch were its own load, again. */
    size_t passing = 0;
    for (size_t i = 0; same && i < window->pending_count; ++i)
        passing += window->pending[i].before != window->pending[i].after &&
                   !bit(image->patched, (window->pending[i].address - window->base) / 2);
    const bool reloaded = passing > SATURN_CODE_PATCHED_WORDS || window->pending_lost;
    for (size_t i = 0; same && i < window->pending_count; ++i) {
        const SaturnCodeWrite *store = &window->pending[i];
        const size_t word = (store->address - window->base) / 2;
        const bool patched = bit(image->patched, word);
        if (patched)
            hold(image, word, ram_word(images, window, word));
        if (patched || store->before == store->after || !reloaded)
            saturn_code_writes_add(image->writes, store);
    }
    if (same && stored) {
        image->writes->lost += window->pending_lost;
        image->writes->quiet_lost += window->pending_quiet_lost;
    }
    for (size_t at = window->touched_first / 8; 8 * at < window->touched_last; ++at) {
        if (same)
            image->changed[at] |= window->touched[at];
        window->touched[at] = 0;
    }
    window->touched_first = window->touched_last = 0;
    window->pending_count = 0;
    window->pending_lost = window->pending_quiet_lost = 0;
}

/* The image now in memory. Only a change to one of its executed words can end it. */
static SaturnCodeImage *current_image(SaturnCodeImages *images, unsigned index)
{
    SaturnCodeWindow *window = &images->windows[index];
    SaturnCodeImage *image = window->current;
    if ((image && !window->changed && !window->pending_count && !window->touched_last) || images->failed)
        return image;
    const size_t changed = image && window->changed ? differences(images, window, image, SATURN_CODE_PATCHED_WORDS) : 0;
    window->changed = false;
    if (image && !changed) {
        settle_stores(images, window, image, true);
        return image;
    }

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
                hold(image, word, image->words[word].value);
                hold(image, word, ram_word(images, window, word));
            }
        }
        next = image;
    }
    if (!next)
        next = new_image(images, index);
    images->failed |= !next;
    if (next && next != image)
        for (size_t word = 0; next->patched_words && word < window->size / 2; ++word)
            if (bit(next->patched, word))
                hold(next, word, ram_word(images, window, word));
    settle_stores(images, window, next, next && next == image);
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
    uint64_t left = images->pages[bank][offset >> PAGE_SHIFT];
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

static bool same_writer(const SaturnCodeWrite *a, const SaturnCodeWrite *b)
{
    return a->address == b->address && a->before == b->before && a->after == b->after && a->writer == b->writer && a->pc == b->pc;
}

void saturn_code_images_written(SaturnCodeImages *images, unsigned bank, uint32_t offset, const SaturnCodeWrite *store)
{
    const bool quiet = store->before == store->after;
    uint64_t left = images->pages[bank][offset >> PAGE_SHIFT];
    for (unsigned i = 0; left; ++i, left >>= 1) {
        SaturnCodeWindow *window = left & 1 ? window_at(images, i, bank, offset) : NULL;
        if (!window || !window->current)
            continue;
        const size_t at = (offset - (window->base & (BANK_BYTES - 1))) / 2;
        if (!bit(window->current->executed, at))
            continue;
        window->changed |= !quiet && !bit(window->current->patched, at);
        if (!window->pending && !(window->pending = malloc(SATURN_CODE_PENDING_STORES * sizeof(*window->pending)))) {
            images->failed = true;
            continue;
        }
        size_t row = 0;
        while (row < window->pending_count && !same_writer(&window->pending[row], store))
            ++row;
        /* A loader's stores of equal words leave room for changes. */
        if (row < window->pending_count)
            ++window->pending[row].hits;
        else if (window->pending_count < SATURN_CODE_PENDING_STORES / (quiet ? 2 : 1))
            window->pending[window->pending_count++] = *store;
        else
            ++*(quiet ? &window->pending_quiet_lost : &window->pending_lost);
    }
}

void saturn_code_images_touched(SaturnCodeImages *images, unsigned bank, uint32_t offset)
{
    uint64_t left = images->pages[bank][offset >> PAGE_SHIFT];
    for (unsigned i = 0; left; ++i, left >>= 1) {
        SaturnCodeWindow *window = left & 1 ? window_at(images, i, bank, offset) : NULL;
        if (!window || !window->current)
            continue;
        const size_t at = (offset - (window->base & (BANK_BYTES - 1))) / 2;
        set_bit(window->touched, at);
        if (!window->touched_last || at < window->touched_first)
            window->touched_first = at;
        if (at >= window->touched_last)
            window->touched_last = at + 1;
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
        uint64_t left = images->pages[bank][offset >> PAGE_SHIFT];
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

typedef enum { SPAN_EXECUTED, SPAN_UNSETTLED, SPAN_CHANGED } Span;

static bool selected(const SaturnCodeImage *image, size_t word, Span kind)
{
    return kind == SPAN_EXECUTED ? bit(image->executed, word) : kind == SPAN_UNSETTLED ? unsettled(image, word) :
           bit(image->changed, word);
}

static void write_spans(FILE *out, const SaturnCodeWindow *window, const SaturnCodeImage *image, Span kind)
{
    const char *comma = "";
    for (size_t word = 0; word < window->size / 2; ++word) {
        if (!selected(image, word, kind))
            continue;
        const size_t first = word;
        while (word < window->size / 2 && selected(image, word, kind))
            ++word;
        fprintf(out, "%s[\"%08" PRIx32 "\",\"%08" PRIx32 "\"]", comma,
                window->base + (uint32_t)(2 * first), window->base + (uint32_t)(2 * word));
        comma = ",";
    }
}

/* The patched words with every value they held, and the stores to executed words. */
static void write_stores(FILE *out, const SaturnCodeWindow *window, const SaturnCodeImage *image)
{
    static const char *const writers[] = {"master-sh2", "slave-sh2", "master-dmac", "slave-dmac", "scu-dma", "mod"};
    const char *comma = "";
    fputs("  \"written\":[", out);
    for (size_t word = 0; image->patched_words && word < window->size / 2; ++word) {
        if (!bit(image->patched, word))
            continue;
        fprintf(out, "%s\n    {\"address\":\"%08" PRIx32 "\",\"values\":[\"%04x\"", comma, window->base + (uint32_t)(2 * word),
                (unsigned)image->words[word].value);
        for (size_t i = 0; i < image->held_count; ++i)
            if (image->held[i].word == word && image->held[i].value != image->words[word].value)
                fprintf(out, ",\"%04x\"", (unsigned)image->held[i].value);
        fputs("]}", out);
        comma = ",";
    }
    const SaturnCodeWrites *writes = image->writes;
    fprintf(out, "],\n  \"written_truncated\":%s,\n  \"writes\":[", image->held_lost ? "true" : "false");
    comma = "";
    for (size_t i = 0; writes && i < writes->count; ++i) {
        const SaturnCodeWrite *row = &writes->rows[i];
        fprintf(out, "%s\n    {\"address\":\"%08" PRIx32 "\",\"before\":\"%04x\",\"after\":\"%04x\",\"writer\":\"%s\",\"pc\":", comma,
                row->address, (unsigned)row->before, (unsigned)row->after, writers[row->writer]);
        if (row->pc_state == SATURN_WRITER_PC_NONE)
            fputs("null", out);
        else
            fprintf(out, "\"%08" PRIx32 "\"", row->pc);
        fprintf(out, ",\"first_field\":%" PRIu64 ",\"last_field\":%" PRIu64 ",\"hits\":%" PRIu64 "}", row->first_field, row->last_field,
                row->hits);
        comma = ",";
    }
    fprintf(out, "],\n  \"writes_lost\":%" PRIu64 ",\n  \"same_value_writes_lost\":%" PRIu64 ",\n", writes ? writes->lost : 0,
            writes ? writes->quiet_lost : 0);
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
    write_spans(map, window, image, SPAN_UNSETTLED);
    fputs("],\n    \"changed_ranges_end_exclusive\":[", map);
    write_spans(map, window, image, SPAN_CHANGED);
    fputs("]},\n  \"executed_ranges_end_exclusive\":{\"bios\":[],\"low_wram\":[", map);
    if (!window->bank)
        write_spans(map, window, image, SPAN_EXECUTED);
    fputs("],\"high_wram\":[", map);
    if (window->bank)
        write_spans(map, window, image, SPAN_EXECUTED);
    fputs("]},\n", map);
    write_stores(map, window, image);
    fputs("  \"variants_truncated\":false,\n  \"ram_words\":[", map);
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
