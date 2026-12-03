#include "perf_report.h"
#include "saturnllr/machine.h"

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>

bool saturn_perf_parse_window(const char *text, SaturnPerfWindow *window)
{
    char *end;
    errno = 0;
    if (*text < '0' || *text > '9')
        return false;
    const uint64_t first = strtoull(text, &end, 10);
    if (errno || !first || *end != ':' || end[1] < '0' || end[1] > '9')
        return false;
    const uint64_t count = strtoull(end + 1, &end, 10);
    if (errno || !count || *end || count - 1 > UINT64_MAX - first)
        return false;
    *window = (SaturnPerfWindow){first, count};
    return true;
}

static void write_field(FILE *out, const SaturnPerfFrame *row, double ns_per_tick, double boundary_ticks)
{
    fprintf(out, "    {\"field\":%" PRIu64 ",\"wall_ns\":%.0f,\"simulation_ns\":%.0f,"
                 "\"begin_tick\":%" PRIu64 ",\"end_tick\":%" PRIu64 ","
                 "\"turns\":%" PRIu64 ",\"sampled_turns\":%" PRIu64 ",\"board_passes\":%" PRIu64,
            row->field, (double)row->wall_ticks * ns_per_tick, (double)row->simulation_ticks * ns_per_tick,
            row->begin_tick, row->end_tick, row->turns, row->sampled_turns, row->board_passes);
    fprintf(out, ",\"sh2_native_instructions\":[%" PRIu64 ",%" PRIu64 "],\"sh2_interrupts\":[%" PRIu64 ",%" PRIu64 "]"
                 ",\"sound_instructions\":%" PRIu64 ",\"pad_polls\":%" PRIu64 ",\"vdp1_changes\":%" PRIu64
                 ",\"vdp1_commands\":%" PRIu64 ",\"vdp1_dots\":%" PRIu64 ",\"composed_layer_pixels\":%" PRIu64
                 ",\"sound_samples\":%" PRIu64 ",\"active_slot_samples\":%" PRIu64 ",\"sectors\":%" PRIu64
                 ",\"vdp1_framebuffer_reads\":%" PRIu64 ",\"vdp2_visible_register_writes\":%" PRIu64,
            row->sh2_native_instructions[0], row->sh2_native_instructions[1], row->sh2_interrupts[0], row->sh2_interrupts[1],
            row->sound_instructions, row->pad_polls, row->vdp1_changes, row->vdp1_commands, row->vdp1_dots,
            row->composed_layer_pixels, row->sound_samples, row->active_slots, row->sectors,
            row->vdp1_framebuffer_reads, row->vdp2_visible_register_writes);
    fprintf(out, ",\"sh2_interpreted_instructions\":[%" PRIu64 ",%" PRIu64 "]"
                 ",\"sh2_fallback_episodes\":[%" PRIu64 ",%" PRIu64 "]"
                 ",\"sh2_in_fallback\":[%" PRIu64 ",%" PRIu64 "]",
            row->sh2_interpreted_instructions[0], row->sh2_interpreted_instructions[1],
            row->sh2_fallback_episodes[0], row->sh2_fallback_episodes[1],
            row->sh2_in_fallback[0], row->sh2_in_fallback[1]);
    fputs(",\"mmio\":{", out);
    for (unsigned i = SATURN_PERF_BUS_SMPC; i <= SATURN_PERF_BUS_SH2; ++i)
        fprintf(out, "%s\"%s\":%" PRIu64, i == SATURN_PERF_BUS_SMPC ? "" : ",",
                saturn_perf_bucket_name((SaturnPerfBucket)i), row->mmio[i - SATURN_PERF_BUS_SMPC]);
    fputs("},\"exclusive_ns\":{", out);
    double raw[SATURN_PERF_VDP1_DRAW], raw_total = 0.0, exact_sim = 0.0;
    for (unsigned i = 0; i < SATURN_PERF_VDP1_DRAW; ++i) {
        const double compensated = (double)row->ticks[i] - boundary_ticks * row->sampled_boundaries[i];
        raw[i] = compensated > 0.0 ? compensated : 0.0;
        raw_total += raw[i];
    }
    for (unsigned i = SATURN_PERF_VDP1_DRAW; i < SATURN_PERF_COMPOSE; ++i)
        exact_sim += (double)row->ticks[i];
    const double available = row->simulation_ticks > exact_sim ? (double)row->simulation_ticks - exact_sim : 0.0;
    double sample_scale = row->sampled_turns ? (double)row->turns / (double)row->sampled_turns : 0.0;
    /* Samples may be biased by host descheduling, so never attribute more
       than the measured simulation time outside the exact spans. */
    if (raw_total * sample_scale > available)
        sample_scale = available / raw_total;
    for (unsigned i = 0; i < SATURN_PERF_BUCKETS; ++i) {
        const double ticks = i < SATURN_PERF_VDP1_DRAW ? raw[i] * sample_scale : (double)row->ticks[i];
        fprintf(out, "%s\"%s\":%.0f", i ? "," : "", saturn_perf_bucket_name((SaturnPerfBucket)i),
                ticks * ns_per_tick);
    }
    fprintf(out, "},\"unattributed_simulation_ns\":%.0f}", (available - raw_total * sample_scale) * ns_per_tick);
}

bool saturn_perf_report(FILE *output, const SaturnMachine *machine, SaturnHostSampler *sampler, SaturnPerfWindow window)
{
    const uint64_t last = saturn_machine_frame_count(machine);
    const uint64_t oldest = last >= SATURN_PERF_HISTORY ? last - SATURN_PERF_HISTORY + 1 : 1;
    const uint64_t requested_last = window.count ? window.first + (window.count - 1) : last;
    const uint64_t first = window.first >= oldest ? window.first : oldest;
    const uint64_t end = requested_last < last ? requested_last : last;
    const uint64_t count = end >= first ? end - first + 1 : 0;
    const uint64_t frequency = saturn_perf_frequency();
    const double ns_per_tick = 1000000000.0 / (double)frequency;
    const double boundary_ticks = saturn_machine_perf_boundary_ticks(machine);
    fprintf(output, "{\n  \"schema\":1,\n  \"clock_hz\":%" PRIu64 ",\n  \"ring_capacity\":%u,\n  \"completed_fields\":%" PRIu64
                    ",\n  \"retained_from_field\":%" PRIu64 ",\n  \"window_truncated\":%s,\n"
                    "  \"sample_boundary_ns\":%.3f,\n  \"sampled_buckets\":[",
            frequency, SATURN_PERF_HISTORY, last, oldest,
            window.first && (window.first < oldest || requested_last > last) ? "true" : "false",
            boundary_ticks * ns_per_tick);
    for (unsigned i = 0; i < SATURN_PERF_BUCKETS && saturn_perf_bucket_sampled((SaturnPerfBucket)i); ++i)
        fprintf(output, "%s\"%s\"", i ? "," : "", saturn_perf_bucket_name((SaturnPerfBucket)i));
    fputs("],\n  \"fields\":[\n", output);
    uint64_t wall_ticks = 0, changes = 0, begin_tick = 0, end_tick = 0;
    for (uint64_t i = 0; i < count; ++i) {
        SaturnPerfFrame row;
        if (!saturn_machine_perf_read(machine, first + i, &row))
            return false;
        if (i)
            fputs(",\n", output);
        write_field(output, &row, ns_per_tick, boundary_ticks);
        if (!i)
            begin_tick = row.begin_tick;
        end_tick = row.end_tick;
        wall_ticks += row.wall_ticks;
        changes += row.vdp1_changes;
    }
    fprintf(output, "\n  ],\n  \"vdp1_changes\":%" PRIu64 ",\n  \"fields_per_second\":", changes);
    if (wall_ticks)
        fprintf(output, "%.6f", (double)count * (double)frequency / (double)wall_ticks);
    else
        fputs("null", output);
    fputs(",\n  \"ms_per_vdp1_change\":", output);
    if (changes)
        fprintf(output, "%.6f", (double)wall_ticks * ns_per_tick / (1000000.0 * (double)changes));
    else
        fputs("null", output);
    fputs(",\n  \"host_sampler\":", output);
    const bool sampled = saturn_host_sampler_report(output, sampler, begin_tick, end_tick);
    fputs("\n}\n", output);
    return sampled && !ferror(output);
}
