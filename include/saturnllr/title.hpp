#ifndef SATURNLLR_TITLE_HPP
#define SATURNLLR_TITLE_HPP

#include "saturnllr/disc.h"
#include <algorithm>
#include <stdexcept>

struct SaturnTitleData {
    const char *id, *name, *profile_namespace, *region, *product, *revision, *disc_region;
    const char *first_read_name, *bios_sha256, *cover, *bios_name, *track_layout;
    unsigned first_read_address, first_read_bytes, track_count, players;
    bool widescreen, firmware;
};

#include "saturn_title_data.h"

namespace saturnllr {
inline DiscFile validate_title_disc(Disc &disc, const DiscHeader &header)
{
    const auto &tracks = disc.tracks();
    if (header.product != saturn_title.product || header.revision != saturn_title.revision ||
        header.region != saturn_title.disc_region ||
        header.first_read_address != saturn_title.first_read_address ||
        tracks.size() != saturn_title.track_count ||
        !std::equal(tracks.begin(), tracks.end(), saturn_title.track_layout, [](const auto &track, char mode) {
            return mode == (track.type == TrackType::mode1 ? '1' : track.type == TrackType::mode2 ? '2' : 'A');
        }))
        throw std::runtime_error("This disc does not match the supported edition.");
    const auto boot = disc.first_read_file();
    if (boot.name != saturn_title.first_read_name || boot.size != saturn_title.first_read_bytes)
        throw std::runtime_error("The disc's startup program does not match this edition.");
    return boot;
}
}
#endif
