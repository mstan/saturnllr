#ifndef SATURNLLR_MODS_H
#define SATURNLLR_MODS_H
#include "saturnllr/machine.h"
#include "recomp_mod.h"
#ifdef __cplusplus
extern "C" {
#endif

/* The runtime owns serialization: apply while the machine is paused or
   before its first frame, never from a second thread running guest code.
   The context is committed by recomp-mod-core against the original target.
   ram uses guest physical addresses; image/cartridge uses LBA*2352+byte.
   Original disc files are never writable patch targets. */
typedef struct SaturnModHooks {
    void *user;
    int (*begin)(void *);
    int (*apply)(void *, const char *id);
    void (*finish)(void *, int committed);
} SaturnModHooks;
int saturn_apply_mod_plan(SaturnMachine *, SaturnCue *, rmod_context *,
                         const char *game_id, const char *original_image_sha256,
                         const rmod_patch *, size_t, const rmod_hook *, size_t,
                         const SaturnModHooks *, uint8_t fingerprint[32]);

/* Side-effect-free RAM access for the shared transaction adapter. */
bool saturn_machine_mod_read(SaturnMachine *, uint64_t address, uint8_t *, size_t);
bool saturn_machine_mod_write(SaturnMachine *, uint64_t address, const uint8_t *, size_t);
bool saturn_machine_mod_begin(SaturnMachine *);
void saturn_machine_mod_finish(SaturnMachine *, bool committed);
#ifdef __cplusplus
}
#endif
#endif
