#include "cd_block.h"
#include "scu.h"
#include "vdp2.h"

#include <stdio.h>

#define CHECK(test) do { if (!(test)) { fputs(#test "\n", stderr); return 1; } } while (0)

int main(void)
{
    SaturnScu scu;
    saturn_scu_power_on(&scu);
    uint32_t value;
    CHECK(saturn_scu_read(&scu, 0x05fe00a0, 4, &value) && value == 0xbfff);
    CHECK(saturn_scu_write(&scu, 0x05fe00b8, 4, 0xff));
    CHECK(saturn_scu_read(&scu, 0x05fe00b8, 4, &value) && value == 0x1f);
    CHECK(!saturn_scu_write(&scu, 0x05fe00c0, 4, 0xff));
    CHECK(saturn_scu_write(&scu, 0x05fe0014, 4, 7));
    CHECK(!saturn_scu_write(&scu, 0x05fe0010, 4, 0x101));
    scu.irq_pending = SCU_IRQ_SMPC | 1;
    CHECK(saturn_scu_write(&scu, 0x05fe00a4, 4, ~((uint32_t)SCU_IRQ_SMPC)));
    CHECK(saturn_scu_read(&scu, 0x05fe00a4, 4, &value) && value == 1);

    static SaturnVdp2 video;
    CHECK(saturn_vdp2_read(&video, 0x05f80004, 2, 0, &value) && value == 0xa);
    CHECK(saturn_vdp2_write(&video, 0x05f80000, 2, 0x8000));
    CHECK(saturn_vdp2_read(&video, 0x05f80004, 2, 0, &value) && value == 2);
    CHECK(saturn_vdp2_read(&video, 0x05f80004, 2, 320 * 4, &value) && value == 6);
    CHECK(saturn_vdp2_read(&video, 0x05f80004, 2, 427 * 4 * 224, &value) && value == 0xa);
    CHECK(saturn_vdp2_read(&video, 0x05f80004, 2, 427 * 4 * 263, &value) && value == 2);
    CHECK(!saturn_vdp2_write(&video, 0x05f80000, 2, 0x80c0));

    SaturnCdBlock cd;
    saturn_cd_reset(&cd, NULL);
    CHECK(saturn_cd_read(&cd, 0x05890018, 2, &value) && value == 0x0043);
    CHECK(saturn_cd_write(&cd, 0x05890024, 2, 0, 20));
    CHECK(saturn_cd_read(&cd, 0x05890008, 2, &value) && !(value & 1));
    saturn_cd_advance(&cd, 531);
    CHECK(saturn_cd_read(&cd, 0x05890018, 2, &value) && value == 0x0043);
    saturn_cd_advance(&cd, 532);
    CHECK(saturn_cd_read(&cd, 0x05890018, 2, &value) && (value >> 8) == 7);
    CHECK(saturn_cd_read(&cd, 0x05890008, 2, &value) && (value & 1));

    const SaturnDiscLayout layout = {.track_count = 2, .start_fad = {150, 7195},
                                    .leadout_fad = 10586, .data_track = {true, false}};
    saturn_cd_reset(&cd, &layout);
    CHECK(saturn_cd_write(&cd, 0x05890018, 2, 0x0200, 0));
    CHECK(saturn_cd_write(&cd, 0x05890024, 2, 0, 0));
    saturn_cd_advance(&cd, 512);
    CHECK(saturn_cd_read(&cd, 0x0589001c, 2, &value) && value == 204);
    CHECK(saturn_cd_read(&cd, 0x05818000, 4, &value) && value == 0x41000096);
    CHECK(saturn_cd_read(&cd, 0x05818000, 4, &value) && value == (0x01000000 | 7195u));
    CHECK(saturn_cd_write(&cd, 0x05890018, 2, 0x0600, 600));
    CHECK(saturn_cd_write(&cd, 0x05890024, 2, 0, 600));
    saturn_cd_advance(&cd, 1112);
    CHECK(saturn_cd_read(&cd, 0x0589001c, 2, &value) && value == 4);
    CHECK(!saturn_cd_read(&cd, 0x05818000, 4, &value));
    return 0;
}
