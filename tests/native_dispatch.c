#include "native_dispatch.h"
#include "sh2_recomp/operations.h"

#include <stdio.h>

#define CHECK(test) do { if (!(test)) { fputs(#test "\n", stderr); return 1; } } while (0)

static Sh2StepResult firmware_op(Sh2Context *cpu)
{
    return sh2_retire(cpu, 1);
}

static Sh2StepResult overlay_op(Sh2Context *cpu)
{
    return sh2_retire(cpu, 2);
}

static Sh2StepResult later_op(Sh2Context *cpu)
{
    return sh2_retire(cpu, 3);
}

int main(void)
{
    static const Sh2NativeEntry firmware[] = {
        {0x00000100, 0x0009, firmware_op}, {0x00000102, 0x000b, firmware_op},
    };
    static const Sh2NativeEntry first_overlay[] = {
        {0x00201000, 0x0009, overlay_op}, {0x06008000, 0xe003, overlay_op},
        {0x06008002, 0x000b, overlay_op},
    };
    static const Sh2NativeEntry later_overlay[] = {
        {0x06008000, 0xe003, later_op}, {0x06008002, 0xe004, later_op},
    };
    static const Sh2Catalog fw = {firmware, 2}, first = {first_overlay, 3}, later = {later_overlay, 2};
    static const Sh2Catalog *const overlays[] = {&first, &later};
    static const SaturnFirmwareCopy copies[] = {{0x06008000, 0x100, 4}};
    SaturnNativeDispatch *dispatch = saturn_native_dispatch_create(&fw, copies, 1, overlays, 2);
    CHECK(dispatch);
    CHECK(saturn_native_dispatch_lookup(dispatch, 0x100, 0x0009) == firmware_op);
    CHECK(saturn_native_dispatch_lookup(dispatch, 0x06008000, 0x0009) == firmware_op);
    CHECK(saturn_native_dispatch_lookup(dispatch, 0x06008000, 0xe003) == overlay_op);
    CHECK(saturn_native_dispatch_lookup(dispatch, 0x06008002, 0x000b) == firmware_op);
    CHECK(saturn_native_dispatch_lookup(dispatch, 0x06008002, 0xe004) == later_op);
    CHECK(saturn_native_dispatch_lookup(dispatch, 0x06008002, 0xe003) == NULL);
    CHECK(saturn_native_dispatch_lookup(dispatch, 0x06008004, 0x0009) == NULL);
    CHECK(saturn_native_dispatch_lookup(dispatch, 0x00201000, 0x0009) == overlay_op);
    saturn_native_dispatch_destroy(dispatch);
    return 0;
}
