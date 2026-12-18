// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/arm/aot/abi.h"

using namespace Core::AOT;
static uint32_t ARM(Context* c) {
    if (c->budget < 3) {
        c->exit = EXIT_BUDGET;
        return Stopped;
    }
    c->budget -= 3;
    c->host->write32(c, 0x4000, c->tls);
    c->r[0] = c->host->read32(c, 0x4000) + 1;
    c->vfp[3] = *c->fpscr;
    c->z = !c->z;
    c->thumb = 1;
    c->r[15] = 0x1004;
    return 0x1005;
}
static uint32_t Thumb(Context* c) {
    --c->budget;
    c->r[15] += 2;
    c->host->svc(c, 0x28);
    return Stopped;
}
static uint32_t Slow(Context* c) {
    --c->budget;
    c->host->interpret(c, 0x1006, 0);
    return Stopped;
}
extern "C" {
extern const uint32_t recomp_abi = Version;
extern const uint64_t az_title = 0x00040000abcdef00ULL;
extern const uint32_t az_layout[] = {1, sizeof(Context), sizeof(Host), 0x1000, 8196};
extern const uint64_t az_text_hash = 0x203858a2746893f5ULL; // 8196 zero bytes
extern const uint32_t recomp_entry_count = 5;
extern const Entry recomp_entries[] = {{0x1000, ARM}, {0x1005, Thumb}, {0x1007, Slow},
                                      {0x1fff, Thumb}, {0x3000, ARM}};
}
