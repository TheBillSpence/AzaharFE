// AzaharFE host-native JIT regression tests. No ROMs, firmware or device data.
// Exercises the pinned Dynarmic A32 -> ARM64 backend on an Apple Silicon runner.
// The independent interpreter below intentionally implements only this fixture.
#include <array>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iomanip>
#include <iostream>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <sys/mman.h>

#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/exclusive_monitor.h>
#include <dynarmic/interface/optimization_flags.h>
#include "../../src/core/arm/dynarmic/ios_jit_budget.h"
#include "../../src/core/arm/dynarmic/ios_leaf_ir.h"
#include "../../src/core/arm/ios_native_preview.h"
#include "../../src/core/arm/dynarmic/ios_jit_optimizations.h"

namespace {
using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
constexpr u32 kCode = 0x1000;
constexpr u32 kData = 0x2000;
constexpr std::size_t kMemorySize = 0x4000;
constexpr u32 kFlagsAndMode = 0xF000003F;

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}
std::string Hex(u32 value) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result = "0x00000000";
    for (int i = 0; i < 8; ++i) result[9 - i] = digits[(value >> (i * 4)) & 15];
    return result;
}
struct GuestMemory {
    std::array<u8, kMemorySize> bytes{};
    bool out_of_bounds = false;
    u8 Read8(u32 address) {
        if (address >= bytes.size()) { out_of_bounds = true; return 0; }
        return bytes[address];
    }
    u16 Read16(u32 address) {
        return static_cast<u16>(Read8(address) | (u16(Read8(address + 1)) << 8));
    }
    u32 Read32(u32 address) {
        return u32(Read16(address)) | (u32(Read16(address + 2)) << 16);
    }
    u64 Read64(u32 address) {
        return u64(Read32(address)) | (u64(Read32(address + 4)) << 32);
    }
    void Write8(u32 address, u8 value) {
        if (address >= bytes.size()) { out_of_bounds = true; return; }
        bytes[address] = value;
    }
    void Write16(u32 address, u16 value) {
        Write8(address, static_cast<u8>(value));
        Write8(address + 1, static_cast<u8>(value >> 8));
    }
    void Write32(u32 address, u32 value) {
        Write16(address, static_cast<u16>(value));
        Write16(address + 2, static_cast<u16>(value >> 16));
    }
    void Write64(u32 address, u64 value) {
        Write32(address, static_cast<u32>(value));
        Write32(address + 4, static_cast<u32>(value >> 32));
    }
};

class Environment final : public Dynarmic::A32::UserCallbacks {
public:
    GuestMemory memory;
    u64 ticks_left = 0;
    u64 ticks_charged = 0;
    unsigned add_ticks_calls = 0;
    unsigned remaining_calls = 0;
    unsigned data_reads = 0;
    unsigned data_writes = 0;
    unsigned svc_calls = 0;
    u32 last_svc = 0;
    Dynarmic::A32::Jit* halt_at_svc = nullptr;
    bool unexpected_exception = false;
    bool native_leaf = false;
    unsigned translated = 0;
    bool PreCodeReadHook(bool thumb, u32 pc, Dynarmic::A32::IREmitter& ir) override {
        if (!native_leaf || thumb || pc >= kMemorySize) return true;
        if (!Core::NativeLeaf::Emit(ir, *this, pc, memory.bytes.data() + (pc & ~4095u))) return true;
        ++translated;
        return false;
    }

    std::optional<u32> MemoryReadCode(u32 address) override {
        if (address > kMemorySize - 4) {
            memory.out_of_bounds = true;
            return std::nullopt;
        }
        return memory.Read32(address);
    }
    u8 MemoryRead8(u32 address) override { return memory.Read8(address); }
    u16 MemoryRead16(u32 address) override { return memory.Read16(address); }
    u32 MemoryRead32(u32 address) override { ++data_reads; return memory.Read32(address); }
    u64 MemoryRead64(u32 address) override { return memory.Read64(address); }
    void MemoryWrite8(u32 address, u8 value) override { memory.Write8(address, value); }
    void MemoryWrite16(u32 address, u16 value) override { memory.Write16(address, value); }
    void MemoryWrite32(u32 address, u32 value) override { ++data_writes; memory.Write32(address, value); }
    void MemoryWrite64(u32 address, u64 value) override { memory.Write64(address, value); }
    bool MemoryWriteExclusive32(u32 address, u32 value, u32 expected) override {
        if (memory.Read32(address) != expected) return false;
        memory.Write32(address, value);
        return true;
    }
    void InterpreterFallback(u32, std::size_t) override { std::terminate(); }
    void CallSVC(u32 svc) override {
        ++svc_calls;
        last_svc = svc;
        if (halt_at_svc) halt_at_svc->HaltExecution();
    }
    void ExceptionRaised(u32, Dynarmic::A32::Exception) override {
        unexpected_exception = true;
    }
    void AddTicks(u64 ticks) override {
        ++add_ticks_calls;
        ticks_charged += ticks;
        ticks_left = ticks > ticks_left ? 0 : ticks_left - ticks;
    }
    u64 GetTicksRemaining() override {
        ++remaining_calls;
        return ticks_left;
    }
};

Dynarmic::A32::UserConfig ConservativeConfig(Environment& env) {
    Dynarmic::A32::UserConfig config{};
    config.callbacks = &env;
    config.code_cache_size = 16 * 1024 * 1024;
    config.optimizations &= ~(Dynarmic::OptimizationFlag::BlockLinking |
                              Dynarmic::OptimizationFlag::ReturnStackBuffer |
                              Dynarmic::OptimizationFlag::FastDispatch);
    config.enable_cycle_counting = true;
    config.always_little_endian = true;
    return config;
}
void InitCPU(Dynarmic::A32::Jit& cpu, u32 iterations = 5) {
    cpu.Regs().fill(0);
    cpu.Regs()[2] = kData;
    cpu.Regs()[4] = iterations;
    cpu.Regs()[15] = kCode;
    cpu.SetCpsr(0x10);  // ARM state, user mode.
}
void WriteLoopProgram(GuestMemory& mem) {
    // Deterministic ARM-state fixture: 5x add/store/load/decrement,
    // a conditional branch, then a finite NOP and an idle self-branch.
    constexpr u32 instructions[] = {
        0xE3A00000,  // mov r0, #0
        0xE3A01001,  // mov r1, #1
        0xE0800001,  // add r0, r0, r1
        0xE5820000,  // str r0, [r2]
        0xE5923000,  // ldr r3, [r2]
        0xE2544001,  // subs r4, r4, #1
        0x1AFFFFFA,  // bne kCode + 8
        0xE1A00000,  // mov r0, r0
        0xEAFFFFFE,  // b .
    };
    for (std::size_t i = 0; i < std::size(instructions); ++i)
        mem.Write32(kCode + static_cast<u32>(i * 4), instructions[i]);
}

// A deliberately small, independent reference interpreter: it DOES NOT
// invoke Dynarmic or reuse its decoded IR. Unknown opcodes fail closed.
struct ReferenceCPU {
    GuestMemory memory;
    std::array<u32, 16> regs{};
    u32 cpsr = 0x10;
    void Init(u32 iterations = 5) {
        regs[2] = kData;
        regs[4] = iterations;
        regs[15] = kCode;
    }
    void Step() {
        const u32 pc = regs[15];
        const u32 opcode = memory.Read32(pc);
        u32 next_pc = pc + 4;
        switch (opcode) {
        case 0xE3A00000: regs[0] = 0; break;
        case 0xE3A01001: regs[1] = 1; break;
        case 0xE0800001: regs[0] += regs[1]; break;
        case 0xE2800001: ++regs[0]; break;
        case 0xEAFFFFFB: next_pc = kCode; break;
        case 0xEAFFFFFD: next_pc = kCode; break;
        case 0xE5820000: memory.Write32(regs[2], regs[0]); break;
        case 0xE5923000: regs[3] = memory.Read32(regs[2]); break;
        case 0xE2544001: {
            const u32 before = regs[4];
            const u32 result = before - 1;
            regs[4] = result;
            cpsr &= ~0xF0000000u;
            if (result & 0x80000000u) cpsr |= 0x80000000u;  // N
            if (result == 0) cpsr |= 0x40000000u;            // Z
            if (before >= 1) cpsr |= 0x20000000u;            // C
            if (((before ^ 1u) & (before ^ result) & 0x80000000u) != 0)
                cpsr |= 0x10000000u;                         // V
            break;
        }
        case 0x1AFFFFFA:
            if ((cpsr & 0x40000000u) == 0) next_pc = kCode + 8;
            break;
        case 0xE1A00000: break;  // MOV r0, r0
        case 0xEAFFFFFE: next_pc = pc; break;  // B .
        default: throw std::runtime_error("Reference interpreter unsupported " +
                                          Hex(opcode) + " at " + Hex(pc));
        }
        regs[15] = next_pc;
    }
};
void TestParity() {
    Environment env;
    WriteLoopProgram(env.memory);
    ReferenceCPU reference;
    reference.memory = env.memory;
    reference.Init();
    Dynarmic::A32::Jit cpu(ConservativeConfig(env));
    InitCPU(cpu);
    // 32 steps walk through the loop, exit and park branch.
    // Every individual step compares all 16 registers, CPSR and memory.
    for (unsigned step = 0; step < 32; ++step) {
        reference.Step();
        env.ticks_left = 1;
        cpu.Step();
        for (std::size_t r = 0; r < 16; ++r) {
            Require(cpu.Regs()[r] == reference.regs[r],
                    "step " + std::to_string(step + 1) + " r" + std::to_string(r) +
                    " JIT=" + Hex(cpu.Regs()[r]) +
                    " reference=" + Hex(reference.regs[r]));
        }
        Require((cpu.Cpsr() & kFlagsAndMode) == (reference.cpsr & kFlagsAndMode),
                "CPSR diverged at step " + std::to_string(step + 1));
        Require(env.memory.bytes == reference.memory.bytes,
                "memory diverged at step " + std::to_string(step + 1));
        Require(!env.memory.out_of_bounds && !env.unexpected_exception,
                "unexpected memory fault or ARM exception during parity test");
    }
    Require(cpu.Regs()[0] == 5 && cpu.Regs()[3] == 5 &&
            env.memory.Read32(kData) == 5, "loop result incorrect");
    std::cout << "PASS ARM32 Step/independent interpreter parity (32 steps)\n";
}
void TestBudget() {
    Environment env;
    WriteLoopProgram(env.memory);
    Dynarmic::A32::Jit cpu(ConservativeConfig(env));
    InitCPU(cpu);
    for (u64 budget : {u64{32}, u64{64}, u64{256}}) {
        env.ticks_left = budget;
        const u64 before = env.ticks_charged;
        cpu.Run();  // Must return to the host after the cycle budget.
        Require(env.ticks_left == 0, "Run did not exhaust cycle budget");
        const u64 charged = env.ticks_charged - before;
        // The longest block of this fixture is seven one-tick instructions.
        Require(charged >= budget && charged - budget < 7, "unexpected cycle charge");
        Require(env.add_ticks_calls > 0 && env.remaining_calls > 0,
                "timer callbacks not reached");
        Require(!env.unexpected_exception && !env.memory.out_of_bounds,
                "unexpected exception during Run");
    }
    Require(cpu.Regs()[0] == 5 && cpu.Regs()[3] == 5 &&
            env.memory.Read32(kData) == 5 && cpu.Regs()[4] == 0,
            "Run diverged from known ARM32 fixture result");
    std::cout << "PASS continuous Run returns for 32/64/256 guest ticks\n";
}
void TestSVC() {
    Environment env;
    env.memory.Write32(kCode, 0xE3A00001);      // mov r0, #1
    env.memory.Write32(kCode + 4, 0xEF000021);  // svc #0x21
    env.memory.Write32(kCode + 8, 0xE2800002);  // add r0, r0, #2
    env.memory.Write32(kCode + 12, 0xEAFFFFFE); // b .
    Dynarmic::A32::Jit cpu(ConservativeConfig(env));
    InitCPU(cpu);
    env.halt_at_svc = &cpu;
    env.ticks_left = 64;
    cpu.Run();
    Require(env.svc_calls == 1 && env.last_svc == 0x21,
            "SVC 0x21 host callback not observed");
    Require(cpu.Regs()[0] == 1, "guest executed past SVC safe-exit request");
    Require(!env.unexpected_exception, "unexpected SVC exception");
    env.halt_at_svc = nullptr;
    env.ticks_left = 16;
    cpu.Run();
    Require(cpu.Regs()[0] == 3, "guest did not resume correctly after SVC");
    Require(env.svc_calls == 1, "SVC callback executed more than once");
    std::cout << "PASS SVC 0x21 host-call safe-exit and resumed execution\n";
}
void TestNativeLeaf() {
    Environment reference, experiment;
    experiment.native_leaf = true;
    Dynarmic::A32::Jit slow(ConservativeConfig(reference)), fast(ConservativeConfig(experiment));
    const u32 ret = kCode + 0x100;
    const auto run = [&](Environment& env, Dynarmic::A32::Jit& cpu, u32 a, u32 b, bool step) {
        env.memory.Write32(kCode, a);
        env.memory.Write32(kCode + 4, b);
        env.memory.Write32(kCode + 8, 0xe12fff1e);
        env.memory.Write32(ret, 0xeafffffe);
        cpu.InvalidateCacheRange(kCode + 4, 4);
        InitCPU(cpu);
        cpu.Regs()[0] = 0xffffff80;
        cpu.Regs()[3] = 0x12345678;
        cpu.Regs()[14] = ret;
        cpu.SetCpsr(0xb0000010);
        env.ticks_charged = 0;
        env.ticks_left = step ? 1 : 3;
        if (step) cpu.Step();
        else cpu.Run();
    };
    const auto check = [&](u32 a, u32 b, bool expect, bool step = false) {
        const auto before = experiment.translated;
        run(reference, slow, a, b, step);
        run(experiment, fast, a, b, step);
        Require(experiment.translated == before + unsigned(expect), "leaf match/fallback");
        Require(slow.Regs() == fast.Regs() && slow.Cpsr() == fast.Cpsr(), "leaf state mismatch");
        Require(fast.Regs()[15] == (step ? kCode + 4 : ret), "leaf return address mismatch");
        Require(experiment.ticks_charged == reference.ticks_charged &&
                !experiment.unexpected_exception && !experiment.memory.out_of_bounds,
                "leaf tick or memory mismatch");
    };
    check(0xe2800003, 0xe2400001, true);
    check(0xe2800003, 0xe2400006, true); // interior word invalidated
    check(0xe2800003, 0xe2400006, false, true);
    check(0xe1a00c00, 0xe1a00c40, true);
    check(0xe1a00800, 0xe1a00820, true);
    check(0xe3a000ff, 0xe3800cff, true);
    check(0xe2200005, 0xe2200007, true);
    check(0xe2900003, 0xe2400001, false); // flag-setting ADD
    // BL to the following instruction, ADD r0,r3,#3, SUB r0,r0,#1, BX LR
    const u32 code[] = {0xebffffff, 0xe2830003, 0xe2400001, 0xe12fff1e};
    Core::NativePreview::Publish(Core::NativePreview::Scan(0x0004000000081e00ULL, kCode - 4,
        reinterpret_cast<const std::uint8_t*>(code), sizeof(code)));
    check(0xe2830003, 0xe2400001, true);
    check(0xe2830003, 0xe2400001, false, true);
    check(0xe2830003, 0xe2400002, false);
    Require(Core::NativePreview::jit_hits.load() == 1, "prepared JIT hit count");
    Core::NativePreview::Reset();
    check(0xe2830003, 0xe2400001, false);
    std::cout << "PASS native leaf parity, invalidation, flags, stepping and ticks\n";
}

void TestNativeMemory() {
    namespace Native = Core::NativePreview;
    Environment reference, experiment;
    experiment.native_leaf = true;
    Dynarmic::A32::Jit slow(ConservativeConfig(reference)), fast(ConservativeConfig(experiment));
    const u32 ret = kCode + 0x100;
    // r2 points at guest data. Seed both sides independently on every invocation.
    const auto check = [&](std::initializer_list<u32> body, bool writes, bool measure,
                           bool changed = false, bool step = false) {
        std::array<u32, 13> image{};
        image[0] = 0xebffffff;
        unsigned n = 0;
        for (const auto op : body) image[++n] = op;
        image[++n] = 0xe12fff1e;
        Native::Reset();
        auto plan = Native::Scan(0x0004000000081e00ULL, kCode - 4,
            reinterpret_cast<const u8*>(image.data()), sizeof(image));
        Require(plan.entries.size() == 1 && plan.reads == unsigned(!writes) &&
                plan.writes == unsigned(writes), "prepared memory plan");
        Native::Publish(std::move(plan));
        Native::measure.store(measure);
        if (changed) image[1] ^= 4; // change the immediate, keep the access in bounds
        const auto run = [&](Environment& env, Dynarmic::A32::Jit& cpu, unsigned seed) {
            InitCPU(cpu);
            cpu.SetCpsr(0xb0000010);
            cpu.Regs()[0] = 0x8765fedcu ^ seed;
            cpu.Regs()[1] = 0x8e7f8000u + seed;
            cpu.Regs()[2] = kData + 16;
            cpu.Regs()[14] = ret;
            for (unsigned i = 0; i < n; ++i) env.memory.Write32(kCode + 4 * i, image[i + 1]);
            for (unsigned i = 0; i < 12; ++i) env.memory.Write32(kData + 4 * i, 0x807ffeabu ^ (seed + i));
            env.memory.Write32(ret, 0xeafffffe);
            env.ticks_charged = 0;
            env.ticks_left = step ? 1 : n;
            if (step) cpu.Step();
            else cpu.Run();
        };
        slow.InvalidateCacheRange(kCode, 4);
        fast.InvalidateCacheRange(kCode, 4);
        const unsigned iterations = step ? 1 : 40;
        for (unsigned i = 0; i < iterations; ++i) {
            run(reference, slow, i);
            run(experiment, fast, i);
            Require(fast.Regs() == slow.Regs() && fast.Cpsr() == slow.Cpsr(), "memory register parity");
            Require(reference.memory.bytes == experiment.memory.bytes, "memory side effects");
            Require(!experiment.unexpected_exception && !experiment.memory.out_of_bounds &&
                    experiment.ticks_charged == reference.ticks_charged &&
                    experiment.ticks_charged == (step ? 1u : n), "memory timing or bounds");
        }
        const bool expected = !step && !changed;
        Require(Native::memory_jit.load() == unsigned(expected), "memory guard or cache reuse");
        const unsigned hits = expected && measure ? iterations : 0;
        Require(Native::read_runs.load() == (writes ? 0u : hits) &&
                Native::write_runs.load() == (writes ? hits : 0u), "dynamic memory counts");
    };
    check({0xe5920004}, false, false);
    check({0xe5920004}, false, true);
    check({0xe5920004}, false, true, true);
    check({0xe5920004}, false, true, false, true);
    check({0xe5820008}, true, true);
    check({0xe5523001, 0xe5c23007, 0xe5d20007}, true, false);
    check({0xe1c210b2, 0xe1d230b2, 0xe1d240d3, 0xe1d200f2}, true, true);
    check({0xe5123004, 0xe2833004, 0xe2433001, 0xe5823004, 0xe5920004}, true, true);
    check({0xe5923000, 0xe1a04003, 0xe0045001, 0xe3856002, 0xe0267000, 0xe3c7000f}, false, true);
    Native::Reset();
    std::cout << "PASS memory preview register, flags, timing, stores, cache, profiling, mutation and step parity\n";
}

void TestInvalidate() {
    Environment env;
    env.memory.Write32(kCode, 0xE3A00001);      // mov r0, #1
    env.memory.Write32(kCode + 4, 0xEAFFFFFE);  // b .
    Dynarmic::A32::Jit cpu(ConservativeConfig(env));
    InitCPU(cpu);
    env.ticks_left = 1;
    cpu.Step();
    Require(cpu.Regs()[0] == 1, "initial code was not executed");
    env.memory.Write32(kCode, 0xE3A00007);  // mov r0, #7
    cpu.InvalidateCacheRange(kCode, 4);
    cpu.Regs()[15] = kCode;
    env.ticks_left = 1;
    cpu.Step();
    Require(cpu.Regs()[0] == 7, "guest code cache invalidation did not work");
    std::cout << "PASS invalidate recompiled ARM32 code and re-execute\n";
}

void CheckParity(const Dynarmic::A32::Jit& cpu, const Environment& env,
                 const ReferenceCPU& reference, const std::string& where) {
    Require(cpu.Regs() == reference.regs, "register mismatch at " + where);
    Require((cpu.Cpsr() & kFlagsAndMode) == (reference.cpsr & kFlagsAndMode),
            "CPSR mismatch at " + where);
    Require(env.memory.bytes == reference.memory.bytes, "memory mismatch at " + where);
    Require(!env.unexpected_exception && !env.memory.out_of_bounds &&
            !reference.memory.out_of_bounds, "unexpected fault at " + where);
}

void TestParityLong() {
    constexpr u32 iterations = 1024;
    Environment env;
    WriteLoopProgram(env.memory);
    ReferenceCPU reference;
    reference.memory = env.memory;
    reference.Init(iterations);
    Dynarmic::A32::Jit cpu(ConservativeConfig(env));
    InitCPU(cpu, iterations);
    for (unsigned step = 0; step < 2048; ++step) {
        reference.Step();
        env.ticks_left = 1;
        cpu.Step();
        CheckParity(cpu, env, reference, "step " + std::to_string(step + 1));
    }
    Require(cpu.Regs()[0] == 410 && cpu.Regs()[3] == 409 &&
                env.memory.Read32(kData) == 409 && cpu.Regs()[4] == iterations - 409,
            "extended fixture did not stay active for 2048 steps");
}

// A four-instruction basic block with one tick per instruction. Returning at
// a block boundary permits at most three extra instructions per Run call.
void WriteActiveLoop(GuestMemory& memory) {
    memory.Write32(kCode,      0xE2800001);  // add r0, r0, #1
    memory.Write32(kCode + 4,  0xE5820000);  // str r0, [r2]
    memory.Write32(kCode + 8,  0xE5923000);  // ldr r3, [r2]
    memory.Write32(kCode + 12, 0xEAFFFFFB);  // b kCode
}

void RunActiveBudget(Dynarmic::A32::Jit& cpu, Environment& env, ReferenceCPU& reference,
                     u64 budget) {
    const auto before = env.ticks_charged;
    env.ticks_left = budget;
    cpu.Run();
    const auto charged = env.ticks_charged - before;
    Require(env.ticks_left == 0 && charged >= budget && charged - budget < 4,
            "budget " + std::to_string(budget) + " charged " + std::to_string(charged));
    for (u64 i = 0; i < charged; ++i) reference.Step();
    CheckParity(cpu, env, reference, "Run with budget " + std::to_string(budget));
}

// Mirror the iPhone's one-time ALU/branch microbenchmark, without launching a game.
// Verify that both dispatcher modes obey timing limits and independent ARM state.
void TestIOSMicrobenchmarkFixture() {
    for (const auto& mode : {"safe", "fast"}) {
        Environment env;
        env.memory.Write32(kCode, 0xE2800001); // ADD r0, r0, #1
        env.memory.Write32(kCode + 4, 0xEAFFFFFD); // B 0x1000
        ReferenceCPU reference;
        reference.memory = env.memory;
        reference.Init();
        auto config = ConservativeConfig(env);
        config.optimizations =
            Core::SelectIOSJitOptimizations(Dynarmic::A32::UserConfig{}.optimizations, mode);
        Dynarmic::A32::Jit cpu(config);
        InitCPU(cpu);
        for (u64 budget : {u64{4096}, u64{65536}, u64{262144}}) {
            RunActiveBudget(cpu, env, reference, budget);
        }
    }
}

void TestBudgetStress() {
    Environment env;
    WriteActiveLoop(env.memory);
    ReferenceCPU reference;
    reference.memory = env.memory;
    reference.Init();
    Dynarmic::A32::Jit cpu(ConservativeConfig(env));
    InitCPU(cpu);
    constexpr std::array<u64, 8> budgets = {1, 65, 256, 1024, 4096, 16384, 65536, 262144};
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (u64 budget : budgets) RunActiveBudget(cpu, env, reference, budget);
    }
    // Build #45's fast mode keeps scheduler limits but raises the gameplay
    // cap to reduce JIT dispatch returns. Validate both cap calculations and
    // actual uninterrupted generated ARM64 execution up to the new limit.
    Require(Core::PostStartupJitCap(false, true) == 4096,
            "fast mode pre-video cap changed unexpectedly");
    Require(Core::PostStartupJitCap(true, true) == 262144,
            "fast mode post-video cap changed unexpectedly");
    Require(Core::LimitJitBudget(300000, Core::PostStartupJitCap(true, true)) == 262144,
            "fast mode did not cap a large scheduler deadline");
    for (u64 requested : {u64{4096}, u64{65536}, u64{262144}}) {
        RunActiveBudget(cpu, env, reference, requested);
    }
    // Switch caps on the same active CPU, with scheduler events on either side of each cap.
    constexpr std::array<int, 10> deadlines = {-1, 0, 1, 255, 256, 257, 16383, 16384, 16385, 375000};
    constexpr std::array<u64, 10> before_video = {0, 0, 1, 255, 256, 256, 256, 256, 256, 256};
    constexpr std::array<u64, 10> during_video = {0, 0, 1, 255, 256, 257, 16383, 16384, 16384, 16384};
    for (bool video_started : {false, true}) {
        const auto cap = Core::PostStartupJitCap(video_started);
        const auto& expected = video_started ? during_video : before_video;
        for (size_t i = 0; i < deadlines.size(); ++i) {
            const auto budget = Core::LimitJitBudget(deadlines[i], cap);
            Require(budget == expected[i], "incorrect budget at deadline " + std::to_string(deadlines[i]));
            if (budget) RunActiveBudget(cpu, env, reference, budget);
        }
    }
}

void TestStepRunTransition() {
    Environment env;
    WriteActiveLoop(env.memory);
    ReferenceCPU reference;
    reference.memory = env.memory;
    reference.Init();
    Dynarmic::A32::Jit cpu(ConservativeConfig(env));
    InitCPU(cpu);
    for (u64 budget : {u64{64}, u64{257}, u64{4096}, u64{16384}}) {
        for (unsigned i = 0; i < 3; ++i) {
            env.ticks_left = 1;
            cpu.Step();
            reference.Step();
            CheckParity(cpu, env, reference, "Step at mode transition");
        }
        RunActiveBudget(cpu, env, reference, budget);
    }
}


using PageTable = std::unique_ptr<std::array<u8*, Dynarmic::A32::UserConfig::NUM_PAGE_TABLE_ENTRIES>>;

auto ModeConfig(Environment& env, const std::string& mode, PageTable& pages) {
    auto config = ConservativeConfig(env);
    config.optimizations = Core::SelectIOSJitOptimizations(
        Dynarmic::A32::UserConfig{}.optimizations, mode);
    config.code_cache_size = Core::IOSJitCacheSize(mode);
    config.unsafe_optimizations = Core::IOSJitRelaxedFP(mode);
    if (Core::IOSJitDirectMemory(mode)) {
        // Map only the active RAM data page; missing pages use callbacks.
        pages = std::make_unique<std::array<u8*, Dynarmic::A32::UserConfig::NUM_PAGE_TABLE_ENTRIES>>();
        pages->fill(nullptr);
        (*pages)[kData >> Dynarmic::A32::UserConfig::PAGE_BITS] =
            env.memory.bytes.data() + kData;
        config.page_table = pages.get();
        config.detect_misaligned_access_via_page_table = 16 | 32 | 64;
        config.only_detect_misalignment_via_page_table_on_page_boundary = true;
    }
    return config;
}

void TestOptimizationMode(const std::string& mode) {
    Require(mode == "linked" || mode == "fast" || Core::IOSJitSkipProbes(mode),
            "unknown speed preset");
    Environment env;
    WriteActiveLoop(env.memory);
    ReferenceCPU reference;
    reference.memory = env.memory;
    reference.Init();

    PageTable pages;
    auto config = ModeConfig(env, mode, pages);
    Dynarmic::A32::Jit cpu(config);
    InitCPU(cpu);

    // One process per mode. CI timeout catches a non-returning JIT dispatch.
    for (u64 budget : {u64{1}, u64{65}, u64{256}, u64{1024}, u64{4096},
                       u64{16384}}) {
        RunActiveBudget(cpu, env, reference, budget);
    }
    if (mode == "fast" || Core::IOSJitSkipProbes(mode)) {
        // Stress the same high budget selected for on-device Fast Dispatch.
        RunActiveBudget(cpu, env, reference, Core::PostStartupJitCap(true, true));
    }
    if (Core::IOSJitHyper(mode)) {
        Require(Core::IOSJitUseStartupProbes(mode), "hyper must retain startup probes");
        Require(Core::HyperJitCap(false) == 65536, "hyper startup budget");
        Require(Core::LimitJitBudget(1100000, Core::HyperJitCap(true)) == 1100000,
                "hyper scheduler deadline was truncated");
        Require(Core::LimitJitBudget(-1, Core::HyperJitCap(true)) == 0,
                "hyper ignored expired deadline");
        Require(config.code_cache_size == 128 * 1024 * 1024 && config.page_table,
                "hyper config does not match device");
        Require(!config.HasOptimization(Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor),
                "exclusive monitor must remain enabled");
        RunActiveBudget(cpu, env, reference, 1100000);
    }
    for (unsigned i = 0; i < 16; ++i) {
        env.ticks_left = 1;
        cpu.Step();
        reference.Step();
        CheckParity(cpu, env, reference, "opt-" + mode + " step " + std::to_string(i));
    }
    Require(!env.unexpected_exception && !env.memory.out_of_bounds,
            "unexpected fault in speed preset " + mode);
    std::cout << "PASS " << mode << " optimized Run/Step state and budgets\n";
}

void TestCacheRollover() {
    Environment env;
    env.memory.Write32(kCode, 0xeb000006); // BL kCode + 0x20
    env.memory.Write32(kCode + 4, 0xe3a0002a); // MOV r0,#42
    env.memory.Write32(kCode + 8, 0xeafffffe); // idle branch
    env.memory.Write32(kCode + 0x20, 0xe3a01007); // MOV r1,#7
    env.memory.Write32(kCode + 0x24, 0xe12fff1e); // BX LR
    static unsigned clears = 0, emitted = 0;
    clears = emitted = 0;
    auto config = ConservativeConfig(env);
    config.code_cache_size = 1024 * 1024; // Force rollover on every new block.
    config.optimizations = Core::SelectIOSJitOptimizations(
        Dynarmic::A32::UserConfig{}.optimizations, "fastmem");
    config.azahar_cache_event = [](std::size_t, std::size_t, bool cleared) {
        if (cleared) ++clears;
        else ++emitted;
    };
    Dynarmic::A32::Jit cpu(config);
    InitCPU(cpu);
    env.ticks_left = 32;
    cpu.Run();
    Require(cpu.Regs()[0] == 42 && cpu.Regs()[1] == 7 && !env.unexpected_exception,
            "return stack or dispatch pointer survived cache rollover");
    Require(clears >= 2 && emitted >= 2, "cache rollover was not exercised");
    env.memory.Write32(kCode + 4, 0xe3a0002b);
    cpu.InvalidateCacheRange(kCode + 4, 4);
    InitCPU(cpu);
    env.ticks_left = 32;
    cpu.Run();
    Require(cpu.Regs()[0] == 43 && cpu.Regs()[1] == 7,
            "dispatch returned stale code after invalidation");
    std::cout << "PASS cache rollover, RSB reset and dispatch invalidation\n";
}

void TestGuardedFastmem() {
    Environment env;
    env.memory.Write32(kCode, 0xE5920000); // LDR r0,[r2]
    env.memory.Write32(kCode + 4, 0xE5823000); // STR r3,[r2]
    env.memory.Write32(kCode + 8, 0xEAFFFFFE);
    constexpr std::size_t window = std::size_t{1} << 32;
    void* mapping = mmap(nullptr, window, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    Require(mapping != MAP_FAILED, "reserve 4 GiB test fastmem");
    Require(mprotect(mapping, 16384, PROT_READ | PROT_WRITE) == 0, "map test RAM");
    auto* memory = static_cast<u8*>(mapping);
    auto guards = std::make_unique<std::array<u8, 1u << 18>>();
    guards->fill(0);
    (*guards)[0] = 1;
    Require(Core::IOSJitUseStartupProbes("fastmem"), "fastmem startup probes required");
    Require(Core::IOSJitCoreCacheSize("fastmem", false, 0) == 16 * 1024 * 1024,
            "empty address space cache");
    Require(Core::IOSJitCoreCacheSize("fastmem", true, 0) == 128 * 1024 * 1024,
            "primary game core cache");
    for (unsigned id = 1; id < 4; ++id) {
        Require(Core::IOSJitCoreCacheSize("fastmem", true, id) == 32 * 1024 * 1024,
                "secondary game core cache");
    }
    Require(Core::IOSJitCoreCacheSize("safe", true, 1) == 16 * 1024 * 1024,
            "do not enlarge smaller presets");
    auto config = ConservativeConfig(env);
    config.code_cache_size = Core::IOSJitCacheSize("fastmem");
    config.fastmem_pointer = reinterpret_cast<std::uintptr_t>(mapping);
    config.guarded_fastmem_table = reinterpret_cast<std::uintptr_t>(guards->data());
    config.recompile_on_fastmem_failure = false;
    config.optimizations = Core::SelectIOSJitOptimizations(
        Dynarmic::A32::UserConfig{}.optimizations, "fastmem");
    {
        Dynarmic::A32::Jit cpu(config);
        InitCPU(cpu);
        memory[kData] = 77;
        cpu.Regs()[3] = 99;
        auto step = [&] { env.ticks_left = 1; cpu.Step(); };
        step();
        Require(cpu.Regs()[0] == 77 && env.data_reads == 0, "fastmem LDR used callback");
        step();
        Require(memory[kData] == 99 && env.data_writes == 0, "fastmem STR used callback");
        // Reuse translated code after disabling the mapping.
        (*guards)[0] = 0;
        env.memory.Write32(kData, 42);
        cpu.Regs()[15] = kCode;
        step();
        Require(cpu.Regs()[0] == 42 && env.data_reads == 1, "guard did not fallback");
        cpu.Regs()[3] = 123;
        step();
        Require(env.memory.Read32(kData) == 123 && env.data_writes == 1,
                "guarded STR did not fallback");
        // The access straddles an inaccessible host page. The fixture's
        // out-of-range callback returns zero for bytes outside guest RAM.
        (*guards)[0] = 1;
        cpu.Regs()[15] = kCode;
        cpu.Regs()[2] = 16382;
        step();
        Require(env.data_reads == 2 && env.memory.out_of_bounds,
                "cross-host-page LDR did not fallback");
        // The same translated instruction must immediately use a re-enabled guard.
        cpu.Regs()[15] = kCode;
        cpu.Regs()[2] = kData;
        step();
        Require(cpu.Regs()[0] == 99 && env.data_reads == 2,
                "valid alias did not resume native access");
    }
    // Hybrid path: guard miss on a mapped 4 KiB page must not call C++.
    // Reuse the translated instructions after changing the raw page entry.
    auto pages = std::make_unique<std::array<u8*, Dynarmic::A32::UserConfig::NUM_PAGE_TABLE_ENTRIES>>();
    pages->fill(nullptr);
    (*pages)[kData >> 12] = env.memory.bytes.data() + kData;
    config.page_table = pages.get();
    config.detect_misaligned_access_via_page_table = 16 | 32 | 64;
    config.only_detect_misalignment_via_page_table_on_page_boundary = true;
    (*guards)[0] = 0;
    env.data_reads = env.data_writes = 0;
    {
        Dynarmic::A32::Jit cpu(config);
        InitCPU(cpu);
        env.memory.Write32(kData, 19);
        cpu.Regs()[3] = 29;
        auto step = [&] { env.ticks_left = 1; cpu.Step(); };
        step();
        Require(cpu.Regs()[0] == 19 && env.data_reads == 0, "4 KiB RAM read used callback");
        step();
        Require(env.memory.Read32(kData) == 29 && env.data_writes == 0, "4 KiB RAM write used callback");
        (*pages)[kData >> 12] = nullptr;
        cpu.Regs()[15] = kCode;
        step();
        Require(cpu.Regs()[0] == 29 && env.data_reads == 1, "null page did not call memory");
        cpu.Regs()[3] = 39;
        step();
        Require(env.memory.Read32(kData) == 39 && env.data_writes == 1, "null page write did not call memory");
        (*pages)[kData >> 12] = env.memory.bytes.data() + kData;
        cpu.Regs()[15] = kCode;
        cpu.Regs()[2] = kData + 4094;
        step();
        Require(env.data_reads == 2, "cross-4 KiB read did not call memory");
        step();
        Require(env.data_writes == 2, "cross-4 KiB write did not call memory");
        cpu.Regs()[15] = kCode;
        cpu.Regs()[2] = kData;
        (*guards)[0] = 1;
        step();
        Require(cpu.Regs()[0] == 99 && env.data_reads == 2, "16 KiB alias did not take priority");
    }
    munmap(mapping, window);
    std::cout << "PASS guarded 4 GiB ARM64 fastmem loads, stores and native 4 KiB fallback\n";
}

void TestExclusive(const std::string& mode) {
    Environment env;
    Dynarmic::ExclusiveMonitor monitor(2);
    PageTable pages;
    auto config = ModeConfig(env, mode, pages);
    config.global_monitor = &monitor;
    config.processor_id = 0;
    Dynarmic::A32::Jit cpu(config);
    InitCPU(cpu);
    // Synthetic ARM guest: load-exclusive, store-exclusive, idle.
    env.memory.Write32(kCode,      0xE1920F9F);  // ldrex r0, [r2]
    env.memory.Write32(kCode + 4,  0xE1821F93);  // strex r1, r3, [r2]
    env.memory.Write32(kCode + 8,  0xEAFFFFFE);  // b .
    env.memory.Write32(kData, 7);
    cpu.Regs()[3] = 11;
    auto step = [&] {
        env.ticks_left = 1;
        cpu.Step();
    };
    step();
    Require(cpu.Regs()[0] == 7 && cpu.Regs()[15] == kCode + 4, "LDREX did not return");
    step();
    Require(cpu.Regs()[1] == 0 && env.memory.Read32(kData) == 11, "STREX did not commit");

    cpu.Regs()[15] = kCode;
    step();
    Require(monitor.ReadAndMark<u32>(1, kData, [&] { return env.memory.Read32(kData); }) == 11,
            "second processor observed the wrong value");
    Require(monitor.DoExclusiveOperation<u32>(1, kData, [&](u32 expected) {
                return env.MemoryWriteExclusive32(kData, 13, expected);
            }), "second processor failed to acquire the reservation");
    step();
    Require(cpu.Regs()[1] == 1 && env.memory.Read32(kData) == 13,
            "STREX succeeded after losing its reservation");

    cpu.Regs()[15] = kCode;
    env.ticks_left = 16;
    cpu.Run();
    Require(cpu.Regs()[0] == 13 && cpu.Regs()[1] == 0 && env.memory.Read32(kData) == 11,
            "exclusive load/store pair failed during Run");
    Require(!env.unexpected_exception && !env.memory.out_of_bounds, "fault during exclusive pair");
}

void TestSVCChain() {
    Environment env;
    constexpr u32 code[] = {
        0xE3A00001,  // mov r0, #1
        0xEF000021,  // svc #0x21
        0xE2800002,  // add r0, r0, #2
        0xEF000021,  // svc #0x21
        0xE2800004,  // add r0, r0, #4
        0xEF000021,  // svc #0x21
        0xE2800008,  // add r0, r0, #8
        0xEAFFFFFE,  // b .
    };
    for (std::size_t i = 0; i < std::size(code); ++i)
        env.memory.Write32(kCode + static_cast<u32>(i * 4), code[i]);
    Dynarmic::A32::Jit cpu(ConservativeConfig(env));
    InitCPU(cpu);
    env.halt_at_svc = &cpu;
    constexpr u32 expected[] = {1, 3, 7};
    for (unsigned i = 0; i < 3; ++i) {
        env.ticks_left = 128;
        cpu.Run();
        Require(env.svc_calls == i + 1 && env.last_svc == 0x21 &&
                    cpu.Regs()[0] == expected[i],
                "SVC halt/resume chain failed at boundary " + std::to_string(i + 1));
        Require(!env.unexpected_exception && !env.memory.out_of_bounds,
                "SVC chain triggered a fault");
    }
    env.halt_at_svc = nullptr;
    env.ticks_left = 128;
    cpu.Run();
    Require(cpu.Regs()[0] == 15 && env.svc_calls == 3,
            "SVC chain failed to resume into final guest block");
    std::cout << "PASS repeated SVC 0x21 halt/resume chain\n";
}

void TestInvalidateStress() {
    Environment env;
    env.memory.Write32(kCode, 0xE3A00000);     // mov r0, #0
    env.memory.Write32(kCode + 4, 0xEAFFFFFE); // b .
    Dynarmic::A32::Jit cpu(ConservativeConfig(env));
    InitCPU(cpu);
    env.ticks_left = 1;
    cpu.Step();
    for (u32 value = 1; value <= 32; ++value) {
        env.memory.Write32(kCode, 0xE3A00000u | value);
        cpu.InvalidateCacheRange(kCode, 4);
        cpu.Regs()[15] = kCode;
        env.ticks_left = 1;
        cpu.Step();
        Require(cpu.Regs()[0] == value,
                "invalidated code executed stale immediate " + std::to_string(value));
    }
    Require(!env.unexpected_exception && !env.memory.out_of_bounds,
            "cache invalidation stress triggered a fault");
    std::cout << "PASS repeated guest-code invalidation (32 patches)\n";
}
}  // namespace

int main(int argc, char** argv) {
    try {
#if !defined(__aarch64__) && !defined(__arm64__)
        throw std::runtime_error("This harness MUST execute on native ARM64");
#endif
        Require(argc == 2, "usage: azahar_jit_harness parity|budget|svc|invalidate|parity_long|budget_stress|step_run|svc_chain|invalidate_stress|exclusive|opt_linked|opt_fast|opt_turbo|opt_direct|microbench");
        const std::string name{argv[1]};
        if (name == "native_leaf") TestNativeLeaf();
        else if (name == "native_memory") TestNativeMemory();
        else if (name == "parity") TestParity();
        else if (name == "budget") TestBudget();
        else if (name == "svc") TestSVC();
        else if (name == "invalidate") TestInvalidate();
        else if (name == "parity_long") TestParityLong();
        else if (name == "budget_stress") TestBudgetStress();
        else if (name == "step_run") TestStepRunTransition();
        else if (name == "svc_chain") TestSVCChain();
        else if (name == "invalidate_stress") TestInvalidateStress();
        else if (name == "exclusive") TestExclusive("safe");
        else if (name.starts_with("exclusive-")) TestExclusive(name.substr(10));
        else if (name == "opt_linked") TestOptimizationMode("linked");
        else if (name == "opt_fast") TestOptimizationMode("fast");
        else if (name == "opt_turbo") TestOptimizationMode("turbo");
        else if (name == "opt_direct") TestOptimizationMode("direct");
        else if (name == "opt_hyper") TestOptimizationMode("hyper");
        else if (name == "opt_hyperfp") TestOptimizationMode("hyperfp");
        else if (name == "guarded_fastmem") TestGuardedFastmem();
        else if (name == "cache_rollover") TestCacheRollover();
        else if (name == "microbench") TestIOSMicrobenchmarkFixture();
        else throw std::runtime_error("unknown test: " + name);
        return EXIT_SUCCESS;
    } catch (const std::exception& e) {
        std::cerr << "FAIL " << e.what() << '\n';
        return EXIT_FAILURE;
    }
}
