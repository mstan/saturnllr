#include "boot_direct.h"
#include "memory.h"
#include "smpc.h"

#include <string.h>

enum {
    HIGH_RAM = 0x06000000, HIGH_RAM_END = 0x06100000,
    IP_OFFSET = 0x2000, SYSTEM_ID_BYTES = 0x100,
    SECURITY_BYTES = 0xd00, AREA_BYTES = 0x20, MAX_AREAS = 8,
    DATA_BYTES = 2048, MODE1_USER_DATA = 16,
    FIRST_READ_LIMIT = 0x060ff000
};

static uint64_t fingerprint(const uint8_t *data, size_t size)
{
    uint64_t hash = UINT64_C(0xcbf29ce484222325);
    while (size--)
        hash = (hash ^ *data++) * UINT64_C(0x100000001b3);
    return hash;
}

static bool copy_data(const SaturnDiscSource *disc, uint32_t fad, uint8_t *out, size_t size)
{
    static const uint8_t sync[] = {0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 0};
    const uint32_t end = disc->layout.track_count > 1 ? disc->layout.start_fad[1] : disc->layout.leadout_fad;
    if (fad < disc->layout.start_fad[0] || fad >= end || (size + DATA_BYTES - 1) / DATA_BYTES > end - fad)
        return false;
    for (; size; ++fad) {
        uint8_t transfer[SATURN_CD_RAW_BYTES];
        const uint8_t *raw;
        if (disc->view_sector)
            raw = disc->view_sector(disc->user, fad);
        else
            raw = disc->read_sector(disc->user, fad, transfer) ? transfer : NULL;
        if (!raw || memcmp(raw, sync, sizeof(sync)) || raw[15] != 1)
            return false;
        const size_t count = size < DATA_BYTES ? size : DATA_BYTES;
        memcpy(out, raw + MODE1_USER_DATA, count);
        out += count;
        size -= count;
    }
    return true;
}

static const char *load_first_read(const SaturnDiscSource *disc, uint8_t *high_ram, uint32_t ip_size,
                                   uint32_t address, uint32_t requested)
{
    /* The console loads the IP, then the first-read file over whatever follows. A file may therefore start in the IP's
     * all-zero tail: memory ends the same (Sega Rally declares a 0x8000-byte IP whose data stops before 0x06004000). */
    uint32_t ip_used = ip_size;
    while (ip_used > SYSTEM_ID_BYTES && !high_ram[IP_OFFSET + ip_used - 1])
        --ip_used;
    if ((address & 3) || address < HIGH_RAM + IP_OFFSET + ip_used || address >= FIRST_READ_LIMIT)
        return "invalid first-read destination";
    SaturnDiscFileInfo files[SATURN_DISC_DIRECTORY_WINDOW];
    unsigned count;
    bool more;
    if (!disc->read_directory || !disc->read_directory(disc->user, NULL, 2, files, &count, &more) || !count)
        return "missing ISO 9660 first-read file";
    const SaturnDiscFileInfo *file = &files[2];
    const uint32_t size = requested ? requested : file->size;
    if ((file->attributes & 0x82) || file->unit || file->gap || !size || size > file->size ||
        size > FIRST_READ_LIMIT - address)
        return "invalid first-read file extent";
    if (!copy_data(disc, file->fad, high_ram + (address - HIGH_RAM), size))
        return "could not read the first-read payload from track 1";
    return NULL;
}

const char *saturn_boot_direct(const SaturnDiscSource *disc, const uint8_t *bios,
                               uint8_t *high_ram, Sh2State *master)
{
    /* These offsets describe the US MPR-17933 bootstrap layout. Other ROMs
       need their own layout before they can enter through this provider. */
    if (fingerprint(bios, SATURN_BIOS_SIZE) != UINT64_C(0xf7fb2311f627e24b))
        return "unsupported BIOS for direct boot (expected US MPR-17933)";
    if ((!disc->view_sector && !disc->read_sector) || !disc->layout.data_track[0])
        return "track 1 is not a readable MODE1 data track";

    uint8_t *ip = high_ram + IP_OFFSET;
    const uint32_t fad = disc->layout.start_fad[0];
    if (!copy_data(disc, fad, ip, DATA_BYTES) || memcmp(ip, "SEGA SEGASATURN ", 16))
        return "invalid Saturn System ID on track 1";
    if (!memchr(ip + 0x40, SATURN_SMPC_NORTH_AMERICA_AREA, 10))
        return "disc region does not match the North American console";
    const uint32_t ip_size = saturn_read_be(ip + 0xe0, 4);
    if (ip_size < 0x1000 || ip_size > 0x8000 || (ip_size & 3) ||
        !copy_data(disc, fad + 1, ip + DATA_BYTES, ip_size - DATA_BYTES))
        return "invalid or unreadable Saturn Initial Program";
    if (fingerprint(ip + SYSTEM_ID_BYTES, SECURITY_BYTES) != UINT64_C(0xe056f7985d43eb3c))
        return "unsupported Saturn IP security block";
    static const char area_symbols[] = "JTUBKAEL";
    unsigned areas = 0, declared = 0;
    for (unsigned i = 0; i < 10; ++i) {
        if (ip[0x40 + i] == ' ')
            continue;
        const char *symbol = strchr(area_symbols, ip[0x40 + i]);
        if (!symbol || !*symbol)
            return "invalid Saturn IP area list";
        const unsigned bit = 1u << (unsigned)(symbol - area_symbols);
        if (declared & bit)
            return "duplicate Saturn IP area";
        declared |= bit;
        ++areas;
    }
    const unsigned application = SYSTEM_ID_BYTES + SECURITY_BYTES + areas * AREA_BYTES;
    if (!areas || areas > MAX_AREAS || application + 2 > ip_size)
        return "missing Saturn Application Initial Program";
    bool matching_area = false;
    for (unsigned i = 0; i < areas; ++i)
        if (fingerprint(ip + SYSTEM_ID_BYTES + SECURITY_BYTES + i * AREA_BYTES, AREA_BYTES) ==
            UINT64_C(0x37e24fc8375f15e7)) {
            matching_area = true;
            break;
        }
    if (!matching_area)
        return "missing North American Saturn IP area block";

    const uint32_t master_stack = saturn_read_be(ip + 0xe8, 4);
    const uint32_t slave_stack = saturn_read_be(ip + 0xec, 4);
    if ((master_stack && (master_stack < 0x0600b000 || master_stack > HIGH_RAM_END || (master_stack & 3))) ||
        (slave_stack && (slave_stack < 0x0600a200 || slave_stack > HIGH_RAM_END || (slave_stack & 3))))
        return "invalid SH-2 stack address in Saturn System ID";
    /* Master/slave vectors, WRAM system service entry points and their ROM
       code. The firmware stays the owner of services used after boot. */
    memcpy(high_ram, bios + 0x600, 0xb00);
    memcpy(high_ram + 0x1100, bios + 0x1100, 0x700);
    memcpy(high_ram + 0x20000, bios + 0x40000, 0x1000);
    memcpy(high_ram + 0xc00, ip, SYSTEM_ID_BYTES);
    memcpy(high_ram + 0x2a0, ip + 0xe0, 0x20);
    /* The ROM template holds the SCU dispatch stubs and priority masks,
       while reset installs the default handlers for vectors 0x40–0x5f. */
    const uint32_t spurious_interrupt = saturn_read_be(high_ram + 0x308, 4);
    for (unsigned i = 0; i < 32; ++i)
        saturn_write_be(high_ram + 0xa00 + 4 * i, 4, spurious_interrupt);

    const uint32_t first_read_address = saturn_read_be(ip + 0xf0, 4);
    if (first_read_address) {
        const char *error = load_first_read(disc, high_ram, ip_size, first_read_address, saturn_read_be(ip + 0xf4, 4));
        if (error)
            return error;
    }

    /* The validated security and area blocks precede the original AIP. The
       firmware's license presentation and wait loop are outside this path. */
    const uint32_t entry = HIGH_RAM + IP_OFFSET + application;
    saturn_write_be(high_ram + 0x21c, 4, SATURN_SMPC_NORTH_AMERICA_REGION);
    /* The slave ROM polls this mailbox before entering the work-RAM service. */
    saturn_write_be(high_ram + 0x240, 4, UINT32_C(0x32524459)); /* 2RDY */
    saturn_write_be(high_ram + 0x248, 4, IP_OFFSET);
    saturn_write_be(high_ram + 0x254, 4, entry);
    saturn_write_be(high_ram + 0x26c, 4, SATURN_CD_PLAYER_ENTRY); /* SYS_EXECDMP */
    saturn_write_be(high_ram + 0x284, 4, 0x1c90); /* MPR-17933 IP CD service. */
    /* Both ROM services are called by the post-IP system setup at 060006b0. */
    saturn_write_be(high_ram + 0x328, 4, 0x04c8);
    saturn_write_be(high_ram + 0x32c, 4, 0x1800);
    master->pc = entry;
    master->r[15] = master_stack ? master_stack : HIGH_RAM + IP_OFFSET;
    master->vbr = HIGH_RAM;
    /* The AIP enables display interrupts through the SCU mask. The reset
       mask in SR would prevent its installed handlers from running. */
    master->sr = 0;
    return NULL;
}
