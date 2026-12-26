#include "replay_session.h"
#include "recomp_persistence/atomic_file.h"

#include <inttypes.h>
#include <string.h>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

static const uint64_t hash_start = UINT64_C(14695981039346656037);

static uint64_t hash_bytes(uint64_t hash, const void *data, size_t size)
{
    const uint8_t *bytes = data;
    for (size_t i = 0; i < size; ++i)
        hash = (hash ^ bytes[i]) * UINT64_C(1099511628211);
    return hash;
}

static bool hash_executable(const char *exe, uint64_t *hash)
{
#if defined(_WIN32)
    char path[4096];
    const DWORD length = GetModuleFileNameA(NULL, path, sizeof(path));
    if (length && length < sizeof(path))
        exe = path;
#elif defined(__linux__)
    exe = "/proc/self/exe";
#elif defined(__APPLE__)
    char path[4096];
    uint32_t length = sizeof(path);
    if (_NSGetExecutablePath(path, &length) == 0)
        exe = path;
#endif
    FILE *file = fopen(exe, "rb");
    if (!file)
        return false;
    uint8_t buffer[65536];
    size_t size;
    *hash = hash_start;
    while ((size = fread(buffer, 1, sizeof(buffer), file)) != 0)
        *hash = hash_bytes(*hash, buffer, size);
    const bool ok = !ferror(file);
    fclose(file);
    return ok;
}

static bool hash_disc(const SaturnDiscSource *disc, uint64_t *hash)
{
    *hash = hash_start;
    if (!disc)
        return true;
    const SaturnDiscLayout *layout = &disc->layout;
    for (unsigned i = 0; i < layout->track_count; ++i) {
        const uint32_t first = layout->start_fad[i];
        const uint32_t end = i + 1 < layout->track_count ? layout->start_fad[i + 1] : layout->leadout_fad;
        const unsigned samples = layout->data_track[i] && end - first >= 17 ? 17 : 1;
        /* Fingerprint the logical track layout and sample sectors without scanning the disc at boot. */
        const char key[] = {(char)(first >> 16), (char)(first >> 8), (char)first,
                            (char)(end >> 16), (char)(end >> 8), (char)end, (char)layout->data_track[i]};
        *hash = hash_bytes(*hash, key, sizeof(key));
        for (unsigned n = 0; n < samples; ++n) {
            uint8_t sector[SATURN_CD_RAW_BYTES];
            const uint32_t fad = first + (end - first - 1) * n / samples;
            if (!disc->read_sector(disc->user, fad, sector))
                return false;
            *hash = hash_bytes(*hash, sector, sizeof(sector));
        }
    }
    return true;
}

static bool session_path(char *path, size_t size, const char *directory, const char *file)
{
    const int length = snprintf(path, size, "%s/%s", directory, file);
    return length >= 0 && (size_t)length < size;
}

void saturn_replay_session_close(SaturnReplaySession *session)
{
    if (session->viewports && fclose(session->viewports) != 0)
        fputs("Could not finish the Saturn diagnostic viewport log\n", stderr);
    session->viewports = NULL;
}

bool saturn_replay_session_open(SaturnReplaySession *session, const char *directory, bool playback,
                                const char *exe, const uint8_t *bios, const SaturnDiscSource *disc)
{
    char path[4096];
    uint64_t build, media;
    if (!session_path(session->battery, sizeof(session->battery), directory, "boot.battery") ||
        !session_path(session->pads, sizeof(session->pads), directory, "input.csv") ||
        !session_path(path, sizeof(path), directory, "viewport.csv") ||
        !hash_executable(exe, &build) || !hash_disc(disc, &media))
        return false;

    char identity[96], line[128];
    snprintf(identity, sizeof(identity), "SATURN-REPLAY-2,%016" PRIx64 ",%016" PRIx64 ",%016" PRIx64 "\n",
             build, hash_bytes(hash_start, bios, SATURN_BIOS_SIZE), media);
    session->viewports = playback ? fopen(path,"r") : recomp_file_open_exclusive(path,0);
    if (!session->viewports)
        return false;
    static const char columns[] = "field,width,height\n";
    if (playback) {
        unsigned fit;
        if (fgets(line, sizeof(line), session->viewports) && !strcmp(line, identity) &&
            fgets(line, sizeof(line), session->viewports) &&
            sscanf(line, "fit=%1u,scale=%1u,samples=%2u,fine=%1u", &fit, &session->scale, &session->samples,
                   &session->fine_lines) == 4 && session->fine_lines <= 1 &&
            fit <= 1 && session->scale >= 1 && session->scale <= 8 && session->samples >= 1 &&
            session->samples <= 16 && !(session->samples & (session->samples - 1)) &&
            fgets(line, sizeof(line), session->viewports) &&
            sscanf(line, "driver=%23[a-z0-9]", session->driver) == 1 &&
            fgets(line, sizeof(line), session->viewports) && !strcmp(line, columns)) {
            session->fit = fit != 0;
            return true;
        }
    } else if (fputs(identity, session->viewports) >= 0 &&
               fprintf(session->viewports, "fit=%u,scale=%u,samples=%u,fine=%u\n",
                       (unsigned)session->fit, session->scale, session->samples, session->fine_lines) > 0 &&
               fprintf(session->viewports, "driver=%s\n", session->driver) > 0 &&
               fputs(columns, session->viewports) >= 0 && fflush(session->viewports) == 0) {
        return true;
    }
    saturn_replay_session_close(session);
    return false;
}

bool saturn_replay_read_viewport(SaturnReplaySession *session, uint64_t field,
                                 unsigned *width, unsigned *height)
{
    char line[80], canonical[80];
    if (!fgets(line, sizeof(line), session->viewports)) {
        fprintf(stderr, "Saturn diagnostic recording ended before field %" PRIu64 "\n", field);
        return false;
    }
    uint64_t number;
    if (sscanf(line, "%20" SCNu64 ",%5u,%5u", &number, width, height) == 3 &&
        number == field && *width <= 32768 && *height <= 32768 &&
        (!!*width == !!*height) && (session->fit || !*width)) {
        snprintf(canonical, sizeof(canonical), "%" PRIu64 ",%u,%u\n", number, *width, *height);
        if (!strcmp(canonical, line))
            return true;
    }
    fprintf(stderr, "Invalid Saturn diagnostic viewport at field %" PRIu64 "\n", field);
    return false;
}

bool saturn_replay_record_viewport(SaturnReplaySession *session, uint64_t field,
                                   unsigned width, unsigned height, FILE *pads)
{
    return pads && fprintf(session->viewports, "%" PRIu64 ",%u,%u\n", field, width, height) > 0 &&
           (field % 120 != 0 || (fflush(pads) == 0 && fflush(session->viewports) == 0));
}
