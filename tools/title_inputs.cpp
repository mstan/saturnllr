#include "saturnllr/title.hpp"
#include "saturnllr/boot_export.h"

#include <algorithm>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string_view>

int main(int argc, char **argv)
{
    const std::string_view action = argc > 2 ? argv[2] : "";
    if (argc != 2 && (argc != 4 || action != "--extract-boot") && (argc < 5 || action != "--extract-files")) {
        std::cerr << "usage: saturn-title-inputs <disc.cue> [--extract-boot <new-directory>]\n"
                     "                                      [--extract-files <new-directory> <root file> ...]\n";
        return 2;
    }
    try {
        saturnllr::Disc disc(std::filesystem::u8path(argv[1]));
        const auto header = disc.read_saturn_header();
        const auto &tracks = disc.tracks();
        const auto boot = saturnllr::validate_title_disc(disc, header);
        if (action == "--extract-files") {
            saturnllr::export_root_files(disc, {argv + 4, argv + argc}, std::filesystem::u8path(argv[3]));
            return 0;
        }

        // Prove that each track is readable at its indexed start and end.
        for (const auto &track : tracks) {
            disc.read_raw(track.start_lba);
            disc.read_raw(track.end_lba - 1);
        }
        std::cout << header.title << "  " << header.product << ' ' << header.revision << '\n';
        std::cout << "Initial program " << header.initial_program_size << " bytes\n";
        std::cout << boot.name << "  LBA " << boot.lba << "  " << boot.size
                  << " bytes  load address 0x" << std::hex << std::setw(8)
                  << std::setfill('0') << header.first_read_address << std::dec << '\n';
        for (size_t i = 0; i < tracks.size(); ++i) {
            const auto &track = tracks[i];
            std::cout << "Track " << i + 1 << "  "
                      << (track.type == saturnllr::TrackType::audio ? "AUDIO" : "DATA")
                      << "  LBA " << track.start_lba << '\n';
        }
        std::cout << "Lead-out LBA " << tracks.back().end_lba << '\n';

        if (argc == 4) {
            const auto destination = std::filesystem::u8path(argv[3]);
            saturnllr::export_boot_inputs(disc, header, boot, destination);
        }
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
