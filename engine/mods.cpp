#include "saturnllr/mods.h"
#include <cstring>

namespace {
struct Transaction {
    SaturnMachine *machine;
    SaturnCue *disc;
    const SaturnModHooks *hooks;
};
int begin(void *user)
{
    auto &t = *static_cast<Transaction *>(user);
    if (!saturn_machine_mod_begin(t.machine)) return 0;
    if (t.hooks && t.hooks->begin && !t.hooks->begin(t.hooks->user)) {
        saturn_machine_mod_finish(t.machine,false);
        return 0;
    }
    return 1;
}
int read(void *user, const char *space, uint64_t address, uint8_t *bytes, size_t size)
{
    auto &t = *static_cast<Transaction *>(user);
    if (!std::strcmp(space, "ram")) return saturn_machine_mod_read(t.machine,address,bytes,size);
    if (!std::strcmp(space, "image") || !std::strcmp(space, "cartridge"))
        return saturn_cue_image_read(t.disc,address,bytes,size);
    return 0;
}
int write(void *user, const char *space, uint64_t address, const uint8_t *bytes, size_t size)
{
    auto &t = *static_cast<Transaction *>(user);
    if (!std::strcmp(space, "ram")) return saturn_machine_mod_write(t.machine,address,bytes,size);
    if (!std::strcmp(space, "image") || !std::strcmp(space, "cartridge"))
        return saturn_cue_image_write(t.disc,address,bytes,size);
    return 0;
}
int hook(void *user, const char *id)
{
    auto &t = *static_cast<Transaction *>(user);
    return t.hooks && t.hooks->apply && t.hooks->apply(t.hooks->user,id);
}
void finish(void *user, int committed)
{
    auto &t = *static_cast<Transaction *>(user);
    if (t.hooks && t.hooks->finish) t.hooks->finish(t.hooks->user,committed);
    saturn_machine_mod_finish(t.machine,committed != 0);
}
}

int saturn_apply_mod_plan(SaturnMachine *machine, SaturnCue *disc, rmod_context *context,
                         const char *game_id, const char *original_image_sha256,
                         const rmod_patch *patches, size_t count, const rmod_hook *hooks, size_t hook_count,
                         const SaturnModHooks *host_hooks, uint8_t fingerprint[32])
{
    if (!machine || !context || (hook_count && (!host_hooks || !host_hooks->begin || !host_hooks->finish)))
        return 0;
    Transaction transaction{machine,disc,host_hooks};
    /* The core checks its committed target and plan identity before begin.
       The caller binds the exact target when committing its catalog/plan. */
    const rmod_engine host{&transaction, game_id, original_image_sha256, begin, read, write, hook, finish};
    return rmod_apply(context,patches,count,hooks,hook_count,&host,fingerprint);
}
