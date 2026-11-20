#include "saturnllr/disc.h"

#include <algorithm>
#include <iomanip>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>

namespace saturnllr {
namespace {

std::optional<uint32_t> read_msf(const std::string &text)
{
    if (text.size() != 8 || text[2] != ':' || text[5] != ':')
        return std::nullopt;
    unsigned groups[3] = {};
    for (unsigned i = 0; i < 3; ++i) {
        const char tens = text[3 * i], units = text[3 * i + 1];
        if (tens < '0' || tens > '9' || units < '0' || units > '9')
            return std::nullopt;
        groups[i] = 10 * (tens - '0') + units - '0';
    }
    if (groups[1] >= 60 || groups[2] >= 75)
        return std::nullopt;
    return (groups[0] * 60 + groups[1]) * 75 + groups[2];
}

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

uint32_t iso_number(const uint8_t *data)
{
    uint32_t little = 0, big = 0;
    for (unsigned i = 0; i < 4; ++i) {
        little |= static_cast<uint32_t>(data[i]) << (8 * i);
        big = (big << 8) | data[i + 4];
    }
    if (little != big)
        throw std::runtime_error("Inconsistent ISO 9660 number");
    return big;
}

} // namespace

Disc::Disc(const std::filesystem::path &cue)
{
    std::ifstream input(cue);
    if (!input)
        throw std::runtime_error("Cannot open CUE sheet");

    std::filesystem::path bin;
    std::optional<TrackType> track_type;
    bool index_zero = false;
    uint32_t next_lba = 0;
    size_t line_number = 0;
    for (std::string line; std::getline(input, line);) {
        ++line_number;
        const auto invalid = [line_number]() {
            return std::runtime_error("Invalid or unsupported CUE line " + std::to_string(line_number));
        };
        std::istringstream tokens(line);
        std::string key;
        tokens >> key;
        if (key.empty() || key == "REM")
            continue;
        if (key == "FILE") {
            std::string name, format;
            if (!bin.empty() || !(tokens >> std::quoted(name) >> format) ||
                name.empty() || format != "BINARY")
                throw invalid();
            bin = cue.parent_path() / std::filesystem::u8path(name);
        } else if (key == "TRACK") {
            unsigned number;
            std::string type;
            if (bin.empty() || track_type || !(tokens >> number >> type) ||
                number != tracks_.size() + 1 || number > 99)
                throw invalid();
            if (type == "AUDIO")
                track_type = TrackType::audio;
            else if (type == "MODE1/2352")
                track_type = TrackType::mode1;
            else
                throw invalid();
        } else if (key == "INDEX") {
            unsigned index;
            std::string time;
            if (!track_type || !(tokens >> index >> time))
                throw invalid();
            const auto start = read_msf(time);
            if (!start)
                throw invalid();
            if (index == 0 && !index_zero && *start == 0) {
                index_zero = true;
            } else if (index == 1 && (index_zero || *start == 0)) {
                std::ifstream track(bin, std::ios::binary | std::ios::ate);
                if (!track)
                    throw std::runtime_error("Cannot open CUE track file on line " + std::to_string(line_number));
                const auto bytes = track.tellg();
                const auto sector_size = static_cast<std::streamoff>(RawSector{}.size());
                if (bytes <= 0 || bytes % sector_size != 0)
                    throw invalid();
                const auto sectors = static_cast<uint64_t>(bytes / sector_size);
                if (sectors <= *start || sectors > std::numeric_limits<uint32_t>::max() - next_lba ||
                    (tracks_.empty() && *start != 0))
                    throw invalid();
                const auto end = next_lba + static_cast<uint32_t>(sectors);
                tracks_.push_back({*track_type, next_lba, next_lba + *start, end});
                files_.push_back(std::move(track));
                next_lba = end;
                track_type.reset();
                index_zero = false;
                bin.clear();
            } else {
                throw invalid();
            }
        } else {
            throw invalid();
        }
        std::string trailing;
        if (tokens >> trailing)
            throw invalid();
    }
    if (input.bad() || tracks_.empty() || !bin.empty())
        throw std::runtime_error("Incomplete CUE sheet");
}

const Track &Disc::track_at(uint32_t lba) const
{
    const auto track = std::upper_bound(tracks_.begin(), tracks_.end(), lba,
        [](uint32_t address, const Track &entry) { return address < entry.end_lba; });
    if (track == tracks_.end())
        throw std::out_of_range("Sector is past the final track");
    return *track;
}

RawSector Disc::read_raw(uint32_t lba)
{
    RawSector sector;
    read_raw(lba, sector.data());
    return sector;
}

void Disc::read_raw(uint32_t lba, uint8_t sector[SATURN_CD_RAW_BYTES])
{
    const auto &track = track_at(lba);
    auto &file = files_[&track - tracks_.data()];
    const auto offset = static_cast<std::streamoff>(lba - track.pregap_lba) * SATURN_CD_RAW_BYTES;
    file.clear();
    file.seekg(offset);
    if (!file.read(reinterpret_cast<char *>(sector), SATURN_CD_RAW_BYTES))
        throw std::runtime_error("Short read from CUE track");
}

DataSector Disc::read_mode1(uint32_t lba)
{
    const auto &track = track_at(lba);
    if (track.type != TrackType::mode1 || lba < track.start_lba)
        throw std::out_of_range("Sector is outside a MODE1 data track");
    const auto sector = read_raw(lba);
    constexpr std::array<uint8_t, 12> sync = {0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 0};
    if (!std::equal(sync.begin(), sync.end(), sector.begin()) || sector[15] != 1)
        throw std::runtime_error("Invalid raw MODE1 sector");
    DataSector data;
    std::copy_n(sector.begin() + 16, data.size(), data.begin());
    return data;
}

DiscHeader Disc::read_saturn_header()
{
    const auto sector = read_mode1(0);
    if (field(sector, 0, 16) != "SEGA SEGASATURN")
        throw std::runtime_error("Missing Saturn System ID on track 1");
    const auto size = big_endian_word(sector, 0xe0);
    if (size < 0x1000 || size > 0x8000 || (size & 3) ||
        (size + DataSector{}.size() - 1) / DataSector{}.size() > tracks_.front().end_lba)
        throw std::runtime_error("Invalid Saturn Initial Program size");
    return {field(sector, 0x20, 10), field(sector, 0x2a, 6),
            field(sector, 0x40, 10), field(sector, 0x60, 112),
            size, big_endian_word(sector, 0xf0)};
}

DiscFile Disc::first_read_file()
{
    constexpr size_t sector_size = DataSector{}.size();
    const auto pvd = read_mode1(16);
    if (pvd[0] != 1 || field(pvd, 1, 5) != "CD001" || pvd[6] != 1 ||
        pvd[128] != 0 || pvd[129] != 8 || pvd[130] != 8 || pvd[131] != 0)
        throw std::runtime_error("Missing 2048-byte ISO 9660 primary volume");
    const auto *root = &pvd[156];
    const uint32_t data_end = tracks_.front().end_lba;
    const auto in_data_track = [data_end](uint32_t lba, uint32_t bytes) {
        return bytes && lba < data_end &&
               (uint64_t(bytes) + sector_size - 1) / sector_size <= data_end - lba;
    };
    const uint32_t root_lba = iso_number(root + 2), root_size = iso_number(root + 10);
    if (root[0] < 34 || root[1] || !(root[25] & 2) || !in_data_track(root_lba, root_size))
        throw std::runtime_error("Invalid ISO 9660 root directory");

    // Saturn boot file identifier 2 is the third directory record, after . and ..
    unsigned identifier = 0;
    for (uint64_t relative = 0; relative < root_size; relative += sector_size) {
        const auto page = read_mode1(root_lba + static_cast<uint32_t>(relative / sector_size));
        const auto used = std::min<uint64_t>(sector_size, root_size - relative);
        for (size_t start = 0; start < used && page[start]; start += page[start]) {
            const auto *entry = &page[start];
            if (entry[0] < 34 || entry[0] > used - start ||
                !entry[32] || entry[32] > entry[0] - 33)
                throw std::runtime_error("Malformed ISO 9660 root directory entry");
            if (identifier < 2 && (entry[32] != 1 || entry[33] != identifier || !(entry[25] & 2)))
                throw std::runtime_error("Missing ISO 9660 root self or parent entry");
            if (identifier++ == 2) {
                const uint32_t lba = iso_number(entry + 2), bytes = iso_number(entry + 10);
                if (entry[1] || (entry[25] & 0x82) || entry[26] || entry[27] ||
                    !in_data_track(lba, bytes))
                    throw std::runtime_error("Unsupported Saturn first-read file extent");
                return {std::string(entry + 33, entry + 33 + entry[32]), lba, bytes};
            }
        }
    }
    throw std::runtime_error("Missing Saturn first-read file");
}

} // namespace saturnllr

struct SaturnCue {
    explicit SaturnCue(const std::filesystem::path &path) : disc(path) {}
    saturnllr::Disc disc;
    SaturnDiscSource source{};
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
        cue->disc.read_raw(fad - SATURN_CD_FAD_OFFSET, sector);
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

void saturn_cue_close(SaturnCue *cue)
{
    delete cue;
}
