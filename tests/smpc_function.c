/* The SMPC as the function CPU build compiles it: its answers take the same time as in the instruction-by-instruction build. */
#include "smpc.h"

#include <stdio.h>

#define CHECK(test) do { if (!(test)) { fputs(#test "\n", stderr); return 1; } } while (0)

int main(void)
{
    static SaturnSmpc smpc;
    static const SaturnDigitalPad pads[2] = {{.pressed = SATURN_PAD_START, .connected = true}, {0}};
    uint32_t value;
    saturn_smpc_power_on(&smpc);
    CHECK(saturn_smpc_write(&smpc, 0x00100001, 1, 1, 0)); /* INTBACK: the status, then the pads. */
    CHECK(saturn_smpc_write(&smpc, 0x00100003, 1, 8, 0));
    CHECK(saturn_smpc_write(&smpc, 0x00100005, 1, 0xf0, 0));
    CHECK(saturn_smpc_write(&smpc, 0x0010001f, 1, 0x10, 0));
    CHECK(saturn_smpc_advance(&smpc, pads, true, 26873) == SATURN_SMPC_NONE);
    CHECK(saturn_smpc_read(&smpc, 0x00100063, 1, &value) && value == 1); /* Still busy. */
    CHECK(saturn_smpc_advance(&smpc, pads, true, 26874) == SATURN_SMPC_INTERRUPT);
    CHECK(saturn_smpc_write(&smpc, 0x00100001, 1, 0x80, 26875)); /* Continue. */
    CHECK(saturn_smpc_advance(&smpc, pads, true, 53748) == SATURN_SMPC_NONE);
    CHECK(saturn_smpc_advance(&smpc, pads, true, 53749) == SATURN_SMPC_INTERRUPT);
    CHECK(saturn_smpc_read(&smpc, 0x00100023, 1, &value) && value == 0x02); /* A digital pad... */
    CHECK(saturn_smpc_read(&smpc, 0x00100025, 1, &value) && value == 0xf7); /* ...with Start held. */
    return 0;
}
