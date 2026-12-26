#include "saturnllr/boot_export.h"
#include <cstring>
#include <iostream>

namespace fs = std::filesystem;
static void check(bool value) { if (!value) throw std::runtime_error("Boot export contract failed"); }
template<class F> static void rejected(F action) {
    bool failed = false;
    try { action(); } catch (const std::exception &) { failed = true; }
    check(failed);
}
static std::vector<uint8_t> bytes(const fs::path &path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}
static void both(uint8_t *p, uint32_t n) {
    for (unsigned i=0; i<4; ++i) { p[i]=uint8_t(n>>(8*i)); p[4+i]=uint8_t(n>>(24-8*i)); }
}
static unsigned record(uint8_t *p, uint32_t lba, uint32_t size, const char *name, unsigned n, uint8_t flags) {
    const auto length=33+(n|1); p[0]=uint8_t(length); both(p+2,lba); both(p+10,size);
    p[25]=flags; p[32]=uint8_t(n); std::memcpy(p+33,name,n); return length;
}
int main() { try {
    // What an earlier run left here. An export never writes over anything.
    for (const char *name : {"exported","files","invalid","failed","short-output","short.bin"}) fs::remove_all(name);
    std::vector<uint8_t> raw(32*2352);
    for (unsigned i=0; i<32; ++i) { auto p=raw.data()+i*2352; std::memset(p+1,255,10); p[15]=1; }
    auto data=[&](unsigned lba) { return raw.data()+lba*2352+16; };
    std::memset(data(0),' ',2048); std::memcpy(data(0),"SEGA SEGASATURN",15);
    data(0)[0xe0]=data(0)[0xe1]=data(0)[0xe3]=0; data(0)[0xe2]=0x10;
    auto p=data(16); p[0]=1; std::memcpy(p+1,"CD001",5); p[6]=1; p[129]=p[130]=8;
    record(p+156,20,2048,"\0",1,2);
    unsigned at=0; at+=record(data(20),20,2048,"\0",1,2); at+=record(data(20)+at,20,2048,"\1",1,2);
    record(data(20)+at,24,2051,"FIRST.BIN;1",11,0);
    for (unsigned i=0; i<2048; ++i) data(24)[i]=uint8_t(i);
    std::memcpy(data(25),"end",3);
    { std::ofstream file("track.bin",std::ios::binary); file.write(reinterpret_cast<const char *>(raw.data()),raw.size()); }
    std::ofstream("disc.cue") << "FILE \"track.bin\" BINARY\nTRACK 01 MODE1/2352\nINDEX 01 00:00:00\n";
    const auto original=bytes("track.bin"), cue=bytes("disc.cue");
    saturnllr::Disc disc("disc.cue");
    const auto header=disc.read_saturn_header(); const auto boot=disc.first_read_file();
    saturnllr::export_boot_inputs(disc,header,boot,"exported");
    auto first=bytes("exported/first-read.bin");
    check(first.size()==2051 && std::equal(first.begin(),first.begin()+2048,data(24)));
    check(std::equal(first.end()-3,first.end(),data(25)));
    auto initial=bytes("exported/initial-program.bin"); check(initial.size()==4096);
    check(std::equal(initial.begin(),initial.begin()+2048,data(0)));
    check(std::equal(initial.begin()+2048,initial.end(),data(1)));
    rejected([&] { saturnllr::export_boot_inputs(disc,header,boot,"exported"); });
    check(bytes("exported/first-read.bin")==first);
    for (const auto &extent : std::vector<saturnllr::BootInputExtent>{{"bad",31,2049},{"bad",UINT32_MAX,1},
                                                                  {"bad",0,0},{"../escape",0,1}}) {
        rejected([&] { saturnllr::export_boot_extents(disc,{extent},"invalid"); });
        check(!fs::exists("invalid"));
    }
    check(bytes("track.bin")==original && bytes("disc.cue")==cue);
    // A second selected extent fails after a completed first file. Roll back
    // the new output directory, preserving the original image byte for byte.
    raw[25*2352+15]=2;
    { std::ofstream file("broken.bin",std::ios::binary); file.write(reinterpret_cast<const char *>(raw.data()),raw.size()); }
    std::ofstream("broken.cue") << "FILE \"broken.bin\" BINARY\nTRACK 01 MODE1/2352\nINDEX 01 00:00:00\n";
    saturnllr::export_root_files(disc,{"FIRST.BIN"},"files");
    check(bytes("files/FIRST.BIN")==first);
    for (const char *name : {"FIRST.BIN;1","OTHER.BIN",""}) {
        rejected([&] { saturnllr::export_root_files(disc,{name},"none"); });
        check(!fs::exists("none"));
    }
    const auto broken_original=bytes("broken.bin");
    saturnllr::Disc broken("broken.cue");
    rejected([&] { saturnllr::export_boot_inputs(broken,header,boot,"failed"); });
    check(!fs::exists("failed") && bytes("broken.bin")==broken_original);
    // A truncated backing file is a read error, never a short successful export.
    fs::copy_file("track.bin","short.bin");
    std::ofstream("short.cue") << "FILE \"short.bin\" BINARY\nTRACK 01 MODE1/2352\nINDEX 01 00:00:00\n";
    saturnllr::Disc short_disc("short.cue"); fs::resize_file("short.bin",2352);
    rejected([&] { saturnllr::export_boot_inputs(short_disc,header,boot,"short-output"); });
    check(!fs::exists("short-output"));
    std::cout << "Saturn boot export exact-byte/bounds/rollback/input-preservation checks passed\n";
    return 0;
} catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; } }
