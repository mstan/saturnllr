#include "saturnllr/disc.h"
#include <algorithm>
#include <stdexcept>
#include <map>
namespace saturnllr {
namespace {
std::string field(const DataSector &sector, size_t offset, size_t length)
{
    std::string value(sector.begin() + offset, sector.begin() + offset + length);
    const auto last = value.find_last_not_of(' ');
    value.resize(last == std::string::npos ? 0 : last + 1);
    if (std::any_of(value.begin(), value.end(), [](unsigned char c) {
            return c < 0x20 || c > 0x7e;
        }))
        throw std::runtime_error("Invalid text in Saturn disc header");
    return value;
}

uint32_t big_endian_word(const DataSector &sector, size_t offset)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value = (value << 8) | sector[offset + i];
    return value;
}

}
DiscHeader Disc::read_saturn_header()
{
    const auto sector = read_mode1(0);
    if (field(sector, 0, 16) != "SEGA SEGASATURN")
        throw std::runtime_error("Missing Saturn System ID on track 1");
    const auto size = big_endian_word(sector, 0xe0);
    if (size < 0x1000 || size > 0x8000 || (size & 3) ||
        (size + DataSector{}.size() - 1) / DataSector{}.size() > tracks().front().end_lba)
        throw std::runtime_error("Invalid Saturn Initial Program size");
    return {field(sector, 0x20, 10), field(sector, 0x2a, 6),
            field(sector, 0x40, 10), field(sector, 0x60, 112),
            size, big_endian_word(sector, 0xf0)};
}

DiscFile Disc::first_read_file()
{
    const auto root = root_directory();
    auto entries = read_directory(root.lba, root.size, 2, 3);
    if (entries.size() != 3)
        throw std::runtime_error("Missing Saturn first-read file");
    auto file = std::move(entries[2]);
    if ((file.attributes & 0x82) || file.unit || file.gap || !file.size || !in_data_track(file.lba, file.size))
        throw std::runtime_error("Unsupported Saturn first-read file extent");
    return file;
}

}


struct SaturnCue {
    explicit SaturnCue(const std::filesystem::path &path) : disc(path) {}
    saturnllr::Disc disc;
    SaturnDiscSource source{};
    std::map<uint32_t, saturnllr::RawSector> overlays;
};

static bool cue_layout(const saturnllr::Disc &disc, SaturnDiscLayout &layout)
{
    const auto &tracks = disc.tracks();
    if (tracks.back().end_lba >= 0xffffff - SATURN_CD_FAD_OFFSET)
        return false;
    SaturnDiscLayout result{};
    result.track_count = static_cast<unsigned>(tracks.size());
    result.leadout_fad = tracks.back().end_lba + SATURN_CD_FAD_OFFSET;
    for (unsigned i = 0; i < result.track_count; ++i) {
        result.start_fad[i] = tracks[i].start_lba + SATURN_CD_FAD_OFFSET;
        result.data_track[i] = tracks[i].type == saturnllr::TrackType::mode1;
    }
    layout = result;
    return true;
}

bool saturn_disc_cue_layout(const char *path, SaturnDiscLayout *layout)
{
    if (!path || !layout)
        return false;
    try {
        return cue_layout(saturnllr::Disc(std::filesystem::u8path(path)), *layout);
    } catch (const std::exception &) {
        return false;
    }
}

static bool cue_read_sector(void *user, uint32_t fad, uint8_t sector[SATURN_CD_RAW_BYTES])
{
    const auto cue = static_cast<SaturnCue *>(user);
    if (fad < SATURN_CD_FAD_OFFSET || fad >= cue->source.layout.leadout_fad)
        return false;
    try {
        const uint32_t lba = fad - SATURN_CD_FAD_OFFSET;
        const auto overlay = cue->overlays.find(lba);
        if (overlay != cue->overlays.end())
            std::copy(overlay->second.begin(), overlay->second.end(), sector);
        else
            cue->disc.read_raw(lba, sector);
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

#ifdef SATURNLLR_DIRECT_DISC
static const uint8_t *cue_view_sector(void *user, uint32_t fad)
{
    const auto cue = static_cast<SaturnCue *>(user);
    if (fad < SATURN_CD_FAD_OFFSET || fad >= cue->source.layout.leadout_fad)
        return nullptr;
    const uint32_t lba = fad - SATURN_CD_FAD_OFFSET;
    const auto overlay = cue->overlays.find(lba);
    return overlay == cue->overlays.end() ? cue->disc.view_raw(lba) : overlay->second.data();
}
#endif

static bool cue_read_directory(void *user, const SaturnDiscFileInfo *directory, unsigned first,
                               SaturnDiscFileInfo *entries, unsigned *count, bool *more)
{
    auto &disc = static_cast<SaturnCue *>(user)->disc;
    if (directory && (directory->fad < SATURN_CD_FAD_OFFSET || !(directory->attributes & SATURN_DISC_DIRECTORY)))
        return false;
    try {
        const auto where = directory ? saturnllr::DiscFile{{}, directory->fad - SATURN_CD_FAD_OFFSET, directory->size} :
                                       disc.root_directory();
        const auto files = disc.read_directory(where.lba, where.size, first, SATURN_DISC_DIRECTORY_WINDOW + 1);
        const unsigned amount = static_cast<unsigned>(std::min<size_t>(files.size(), SATURN_DISC_DIRECTORY_WINDOW));
        for (unsigned i = 0; i < amount; ++i) {
            const auto &file = files[i];
            if (file.lba > UINT32_MAX - SATURN_CD_FAD_OFFSET)
                return false;
            entries[i] = {file.lba + SATURN_CD_FAD_OFFSET, file.size, file.unit, file.gap, file.number,
                          static_cast<uint8_t>(file.attributes & 0xfa)};
        }
        *count = amount - 2;
        *more = amount < files.size();
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

SaturnCue *saturn_cue_open(const char *path)
{
    if (!path)
        return nullptr;
    try {
        auto cue = std::make_unique<SaturnCue>(std::filesystem::u8path(path));
        if (!cue_layout(cue->disc, cue->source.layout))
            return nullptr;
        cue->source.read_sector = cue_read_sector;
#ifdef SATURNLLR_DIRECT_DISC
        cue->disc.cache_tracks();
        cue->source.view_sector = cue_view_sector;
#endif
        cue->source.read_directory = cue_read_directory;
        cue->source.user = cue.get();
        return cue.release();
    } catch (const std::exception &) {
        return nullptr;
    }
}

const SaturnDiscSource *saturn_cue_source(const SaturnCue *cue)
{
    return cue ? &cue->source : nullptr;
}

static bool image_extent(const SaturnCue *cue, uint64_t address, size_t size)
{
    if (!cue)
        return false;
    const uint64_t bytes = uint64_t(cue->source.layout.leadout_fad - SATURN_CD_FAD_OFFSET) * SATURN_CD_RAW_BYTES;
    return address <= bytes && size <= bytes - address;
}

bool saturn_cue_image_read(SaturnCue *cue, uint64_t address, uint8_t *bytes, size_t size)
{
    if ((!bytes && size) || !image_extent(cue, address, size))
        return false;
    while (size) {
        saturnllr::RawSector sector;
        const uint32_t lba = uint32_t(address / SATURN_CD_RAW_BYTES);
        const size_t offset = size_t(address % SATURN_CD_RAW_BYTES);
        const size_t amount = std::min(size, sector.size() - offset);
        if (!cue_read_sector(cue, lba + SATURN_CD_FAD_OFFSET, sector.data()))
            return false;
        std::copy_n(sector.data() + offset, amount, bytes);
        bytes += amount; address += amount; size -= amount;
    }
    return true;
}

bool saturn_cue_image_write(SaturnCue *cue, uint64_t address, const uint8_t *bytes, size_t size)
{
    if ((!bytes && size) || !image_extent(cue, address, size))
        return false;
    try {
        while (size) {
            const uint32_t lba = uint32_t(address / SATURN_CD_RAW_BYTES);
            auto found = cue->overlays.find(lba);
            if (found == cue->overlays.end())
                found = cue->overlays.emplace(lba, cue->disc.read_raw(lba)).first;
            const size_t offset = size_t(address % SATURN_CD_RAW_BYTES);
            const size_t amount = std::min(size, found->second.size() - offset);
            std::copy_n(bytes, amount, found->second.data() + offset);
            bytes += amount; address += amount; size -= amount;
        }
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

void saturn_cue_close(SaturnCue *cue)
{
    delete cue;
}
