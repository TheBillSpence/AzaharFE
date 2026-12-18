// SPDX-License-Identifier: MIT
// Interface declarations adapted from fearkov/3dsrecomp abi/recomp.h
// d143f2c51834bd89f32c0ac79465f1855d7d6f8e. See tools/ios-aot/NOTICE.txt.
#pragma once
#include <stdint.h>

namespace Core::AOT {


typedef struct Context Context;
/* runs the guest from r15, gives back where it went on return
   (the value written to pc, Thumb in bit 0) or Stopped when the host takes over, exit says why */
typedef uint32_t (*Code)(Context *);

/* how many self answered svc addrs the code keeps, see Context */
constexpr unsigned TrailSize = 64;

/* what code returns when it stopped for the host, an addr no code returns to (odd and past everything) */
constexpr uint32_t Stopped = 0xFFFFFFFFu;

typedef struct Host {
    uint8_t (*read8)(Context *, uint32_t);
    uint16_t (*read16)(Context *, uint32_t);
    uint32_t (*read32)(Context *, uint32_t);
    void (*write8)(Context *, uint32_t, uint8_t);
    void (*write16)(Context *, uint32_t, uint16_t);
    void (*write32)(Context *, uint32_t, uint32_t);
    /* runs one instruction the recompiler punted to the interpreter
       when it branches or fails the host sets exit and r15 */
    void (*interpret)(Context *, uint32_t address, uint32_t opcode);
    /* code for an addr (bit 0 means Thumb) or null */
    Code (*lookup)(Context *, uint32_t address);
    /* runs an svc w/ r15 after it, code goes on from there
       a host w/ more to do first (switching threads say) sets exit to EXIT_UNWIND
       one that runs it in its own loop sets exit to EXIT_SVC and svc to the number */
    void (*svc)(Context *, uint32_t number);
} Host;

/* why the code handed control back */
enum {
    EXIT_NONE,
    /* an svc left for later, number in svc, r15 after it */
    EXIT_SVC,
    /* budget ran out, r15 says where to resume */
    EXIT_BUDGET,
    /* anything else, host carries on from r15 */
    EXIT_UNWIND,
};

struct Context {
    uint32_t r[16];
    uint8_t n, z, c, v, q, thumb, ge;
    /* did ldrex mark exclusive_address */
    uint8_t exclusive;
    int32_t budget;
    uint32_t exit;
    uint32_t svc;
    /* what pre v6 code counted calls in, host zeroes it b4 each call */
    uint32_t depth;
    uint32_t exclusive_address;
    /* the readonly thread id reg, holds the thread's TLS addr */
    uint32_t tls;
    /* host ptr per 4 KiB page, null when the host has to handle the access */
    uint8_t *const *read_pages;
    uint8_t *const *write_pages;
    /* VFP regs s0 to s31 (dN lives in s2N and s2N+1) plus fpscr, the interpreter uses these too */
    uint32_t *vfp;
    uint32_t *fpscr;
    const Host *host;
    void *user;
    /* lowest addr the C stack may reach, funcs check it on the way in and unwind past it */
    uintptr_t stack_limit;
    /* from v7 the code answers GetSystemTick itself (SVC_TICK)
       tick is tick_end minus the budget and costs tick_cost of it
       only at tick_at (addr after the svc, bit 0 for Thumb) while budget > tick_floor, counting in ticks, last one in tick_last
       a host that never sets tick_at gets every one thru svc */
    uint64_t tick_end;
    uint64_t tick_last;
    int32_t tick_floor;
    int32_t tick_cost;
    uint32_t tick_at;
    uint32_t ticks;
    /* from v8 the code also takes and drops the one mutex the host lends it (SVC_WAIT, SVC_RELEASE)
       WaitSynchronizationN on held alone at wait_at takes it once more, ReleaseMutex on held at release_at drops it once
       holding counts how many times the thread has it, all while budget > held_floor (INT32_MAX when nothing's lent)
       each svc the code answers itself (ticks too) logs the addr after it in trail
       latest at (done minus 1) mod TrailSize, done counts them, its tick b4 the cost goes in tick_last */
    uint32_t wait_at;
    uint32_t release_at;
    uint32_t held;
    uint32_t holding;
    int32_t held_floor;
    uint32_t done;
    uint32_t trail[TrailSize];
};

typedef struct Entry {
    uint32_t address;
    Code code;
} Entry;
constexpr uint32_t Version = 8;
} // namespace Core::AOT
