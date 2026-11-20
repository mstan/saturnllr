#ifndef SATURNLLR_DISC_H
#define SATURNLLR_DISC_H

#include "saturnllr/disc_layout.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace saturnllr {

enum class TrackType { mode1, audio };

struct Track {
    TrackType type;
    uint32_t pregap_lba, start_lba, end_lba;
};

struct DiscHeader {
    std::string product, revision, region, title;
    uint32_t initial_program_size, first_read_address;
};

struct DiscFile {
    std::string name;
    uint32_t lba, size;
};

using RawSector = std::array<uint8_t, SATURN_CD_RAW_BYTES>;
using DataSector = std::array<uint8_t, 2048>;

// Supports a single session of one BINARY file per track and embedded pregaps.
class Disc {
public:
    explicit Disc(const std::filesystem::path &cue);

    const std::vector<Track> &tracks() const { return tracks_; }
    RawSector read_raw(uint32_t lba);
    void read_raw(uint32_t lba, uint8_t sector[SATURN_CD_RAW_BYTES]);
    DataSector read_mode1(uint32_t lba);
    DiscHeader read_saturn_header();
    DiscFile first_read_file();

private:
    const Track &track_at(uint32_t lba) const;
    std::vector<Track> tracks_;
    std::vector<std::ifstream> files_;
};

} // namespace saturnllr
#endif
