#ifndef SATURNLLR_BOOT_EXPORT_H
#define SATURNLLR_BOOT_EXPORT_H

#include "saturnllr/disc.h"
#include <algorithm>
#include <fstream>
#include <set>
#include <stdexcept>

namespace saturnllr {

struct BootInputExtent {
    std::string filename;
    uint32_t lba, size;
};

// Developer input preparation only. Admission of a retail pressing belongs to
// the consumer; the original CUE and track files are never opened for writing.
inline void export_boot_extents(Disc &disc, const std::vector<BootInputExtent> &extents,
                                const std::filesystem::path &destination)
{
    if (extents.empty())
        throw std::runtime_error("No boot inputs selected");
    std::set<std::string> names;
    for (const auto &extent : extents) {
        auto name = extent.filename;
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : static_cast<char>(c);
        });
        if (extent.filename.empty() || extent.filename == "." || extent.filename == ".." ||
            extent.filename.find_first_of("/\\:") != std::string::npos ||
            !names.insert(name).second)
            throw std::runtime_error("Invalid or duplicate boot input filename");
        const uint64_t end = uint64_t(extent.lba) + (uint64_t(extent.size) + 2047) / 2048;
        if (!extent.size || !std::any_of(disc.tracks().begin(), disc.tracks().end(), [&](const auto &track) {
                return track.type == TrackType::mode1 && extent.lba >= track.start_lba && end <= track.end_lba;
            }))
            throw std::runtime_error("Boot input extent is outside the data track");
    }
    if (!std::filesystem::create_directory(destination))
        throw std::runtime_error("Boot input directory already exists");
    std::vector<std::filesystem::path> created;
    try {
        for (const auto &extent : extents) {
            const auto path = destination / extent.filename;
            std::ofstream output(path, std::ios::binary);
            if (!output)
                throw std::runtime_error("Cannot create boot input");
            created.push_back(path);
            uint32_t lba = extent.lba, remaining = extent.size;
            while (remaining) {
                const auto sector = disc.read_mode1(lba++);
                const auto length = std::min<size_t>(remaining, sector.size());
                output.write(reinterpret_cast<const char *>(sector.data()), length);
                if (!output)
                    throw std::runtime_error("Could not write boot input");
                remaining -= static_cast<uint32_t>(length);
            }
            output.close();
            if (!output)
                throw std::runtime_error("Could not write boot input");
        }
    } catch (...) {
        // Remove only files this call created. Never recursively erase a path
        // supplied by a caller or an unrelated file that appeared meanwhile.
        std::error_code ignored;
        for (const auto &path : created)
            std::filesystem::remove(path, ignored);
        std::filesystem::remove(destination, ignored);
        throw;
    }
}

inline void export_boot_inputs(Disc &disc, const DiscHeader &header, const DiscFile &first_read,
                               const std::filesystem::path &destination)
{
    export_boot_extents(disc, {{"initial-program.bin", 0, header.initial_program_size},
                              {"first-read.bin", first_read.lba, first_read.size}}, destination);
}

/* Files of the root directory, by their names without a version. */
inline void export_root_files(Disc &disc, const std::vector<std::string> &names, const std::filesystem::path &destination)
{
    const auto root = disc.root_directory();
    const auto files = disc.read_directory(root.lba, root.size, 2, UINT32_MAX);
    std::vector<BootInputExtent> extents;
    for (const auto &name : names) {
        const auto file = std::find_if(files.begin(), files.end(), [&](const DiscFile &item) {
            return !(item.attributes & 2) && item.name.substr(0, item.name.find(';')) == name;
        });
        if (file == files.end())
            throw std::runtime_error("The disc has no file " + name);
        extents.push_back({name, file->lba, file->size});
    }
    export_boot_extents(disc, extents, destination);
}

} // namespace saturnllr
#endif
