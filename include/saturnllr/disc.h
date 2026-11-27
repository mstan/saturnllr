#ifndef SATURNLLR_DISC_H
#define SATURNLLR_DISC_H
#include "saturnllr/disc_layout.h"
#include <recomp_image/cached_cue.hpp>
namespace saturnllr {
using TrackType = recomp_image::TrackType;
using Track = recomp_image::Track;
using DiscFile = recomp_image::DiscFile;
using RawSector = recomp_image::RawSector;
using DataSector = recomp_image::DataSector;
struct DiscHeader {
    std::string product, revision, region, title;
    uint32_t initial_program_size, first_read_address;
};

class Disc : public recomp_image::CachedCueDisc {
public:
    using CachedCueDisc::CachedCueDisc;
    DiscHeader read_saturn_header();
    DiscFile first_read_file();
};
}
#endif
