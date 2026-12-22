// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

#if defined(IOS) && defined(AZAHAR_SUPER_EXPERIMENTAL) && defined(__aarch64__)
#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <memory>
#include <new>
#include <vector>
#include <oaknut/oaknut.hpp>
#include "citra_libretro/environment.h"
#include "video_core/renderer_software/ios_fragment_jit.h"
#include "video_core/renderer_software/sw_framebuffer.h"

namespace SwRenderer {

// Native color output merger: compile blend equations, factors, logic ops,
// and write masks. Framebuffer address/format access stays in Framebuffer.
class IOSOutputJit {
    using Regs = Pica::FramebufferRegs;
    using Factor = Regs::BlendFactor;
    using Equation = Regs::BlendEquation;
    using Logic = Regs::LogicOp;
    using Color = Common::Vec4<u8>;
    using Key = std::array<u32, 9>;
    using Function = u32 (*)(u32, u32, u32);

public:
    struct Program {
        std::shared_ptr<oaknut::CodeBlock> block;
        Function run = nullptr;
    };

    const Program* Get(const Regs& regs) {
        const auto& om = regs.output_merger;
        const auto& p = om.alpha_blending;
        const bool enabled = om.alphablend_enable != 0;
        const Key key{enabled,
                      static_cast<u32>(om.logic_op.Value()),
                      static_cast<u32>(p.blend_equation_rgb.Value()),
                      static_cast<u32>(p.blend_equation_a.Value()),
                      static_cast<u32>(p.factor_source_rgb.Value()),
                      static_cast<u32>(p.factor_dest_rgb.Value()),
                      static_cast<u32>(p.factor_source_a.Value()),
                      static_cast<u32>(p.factor_dest_a.Value()),
                      (om.depth_color_mask >> 8) & 15};
        // Opaque copy already has a zero-destination-read C++ fast path.
        if (!enabled && om.logic_op == Logic::Copy && key[8] == 15) {
            return nullptr;
        }
        if (has_key && key == last_key) {
            return last;
        }
        has_key = true;
        last_key = key;
        last = nullptr;
        auto it = programs.find(key);
        if (it == programs.end()) {
            if (programs.size() >= 1024) {
                return nullptr;
            }
            Program program;
            try {
                program = Compile(key);
            } catch (const std::bad_alloc&) {
                LibRetro::DisplayMessage(
                    "SUPER27 output merger allocation failed; using reference");
            }
            it = programs.emplace(key, std::move(program)).first;
        }
        last = it->second.run ? &it->second : nullptr;
        return last;
    }

    static Color Run(const Program& p, Color source, Color dest, u32 constant) {
        return Unpack(p.run(IOSFragmentJit::Pack(source), IOSFragmentJit::Pack(dest), constant));
    }

private:
    static Color Unpack(u32 value) {
        return {static_cast<u8>(value), static_cast<u8>(value >> 8), static_cast<u8>(value >> 16),
                static_cast<u8>(value >> 24)};
    }

    static Color Reference(const Key& key, Color src, Color dst, Color constant) {
        Color result{};
        if (key[0]) {
            const auto factor = [&](unsigned c, Factor f) -> u8 {
                const unsigned n = static_cast<unsigned>(f);
                if (n < 2) {
                    return n ? 255 : 0;
                }
                if (f == Factor::SourceAlphaSaturate) {
                    return c == 3 ? 255 : std::min<u8>(src.a(), 255 - dst.a());
                }
                const auto& color = n <= 3 || (n >= 6 && n <= 7)   ? src
                                    : n <= 5 || (n >= 8 && n <= 9) ? dst
                                                                   : constant;
                const u8 value = color[(n >= 6 && n <= 9) || n >= 12 ? 3 : c];
                return n & 1 ? 255 - value : value;
            };
            Color sf{}, df{};
            for (unsigned c = 0; c < 4; ++c) {
                sf[c] = factor(c, static_cast<Factor>(key[c == 3 ? 6 : 4]));
                df[c] = factor(c, static_cast<Factor>(key[c == 3 ? 7 : 5]));
            }
            result = EvaluateBlendEquation(src, sf, dst, df, static_cast<Equation>(key[2]));
            result.a() = EvaluateBlendEquation(src, sf, dst, df, static_cast<Equation>(key[3])).a();
        } else {
            for (unsigned c = 0; c < 4; ++c) {
                result[c] = LogicOp(src[c], dst[c], static_cast<Logic>(key[1]));
            }
        }
        for (unsigned c = 0; c < 4; ++c) {
            if (!(key[8] & (1U << c))) {
                result[c] = dst[c];
            }
        }
        return result;
    }

    Program Compile(const Key& key) {
        using namespace oaknut;
        using namespace oaknut::util;
        if (key[0] && (key[2] > 4 || key[3] > 4 || key[4] > 14 || key[5] > 14 || key[6] > 14 ||
                       key[7] > 14)) {
            return {};
        }
        std::vector<u32> code;
        VectorCodeGenerator out(code);
        // W0/W1/W2 = source/destination/blend constant, W3 = result.
        if (!key[0]) {
            switch (static_cast<Logic>(key[1])) {
            case Logic::Clear:
                out.MOV(W3, WZR);
                break;
            case Logic::And:
                out.AND(W3, W0, W1);
                break;
            case Logic::AndReverse:
                out.MVN(W8, W1);
                out.AND(W3, W0, W8);
                break;
            case Logic::Copy:
                out.MOV(W3, W0);
                break;
            case Logic::Set:
                out.MVN(W3, WZR);
                break;
            case Logic::CopyInverted:
                out.MVN(W3, W0);
                break;
            case Logic::NoOp:
                out.MOV(W3, W1);
                break;
            case Logic::Invert:
                out.MVN(W3, W1);
                break;
            case Logic::Nand:
                out.AND(W3, W0, W1);
                out.MVN(W3, W3);
                break;
            case Logic::Or:
                out.ORR(W3, W0, W1);
                break;
            case Logic::Nor:
                out.ORR(W3, W0, W1);
                out.MVN(W3, W3);
                break;
            case Logic::Xor:
                out.EOR(W3, W0, W1);
                break;
            case Logic::Equiv:
                out.EOR(W3, W0, W1);
                out.MVN(W3, W3);
                break;
            case Logic::AndInverted:
                out.MVN(W8, W0);
                out.AND(W3, W8, W1);
                break;
            case Logic::OrReverse:
                out.MVN(W8, W1);
                out.ORR(W3, W0, W8);
                break;
            case Logic::OrInverted:
                out.MVN(W8, W0);
                out.ORR(W3, W8, W1);
                break;
            }
            u32 mask = 0;
            for (unsigned c = 0; c < 4; ++c) {
                if (key[8] & (1U << c)) {
                    mask |= 255U << (c * 8);
                }
            }
            out.MOV(W8, mask);
            out.AND(W3, W3, W8);
            out.MVN(W8, W8);
            out.AND(W8, W1, W8);
            out.ORR(W0, W3, W8);
        } else {
            out.MOV(W3, WZR);
            out.MOV(W9, 255);
            out.MOV(W10, 65025);
            const auto factor = [&](WReg dst, Factor f, unsigned c) {
                const unsigned n = static_cast<unsigned>(f);
                if (n < 2) {
                    out.MOV(dst, n ? 255 : 0);
                } else if (f == Factor::SourceAlphaSaturate) {
                    if (c == 3) {
                        out.MOV(dst, 255);
                    } else {
                        out.UBFX(dst, W0, 24, 8);
                        out.UBFX(W8, W1, 24, 8);
                        out.SUB(W8, W9, W8);
                        out.CMP(dst, W8);
                        out.CSEL(dst, dst, W8, Cond::LE);
                    }
                } else {
                    const auto reg = n <= 3 || (n >= 6 && n <= 7)   ? W0
                                     : n <= 5 || (n >= 8 && n <= 9) ? W1
                                                                    : W2;
                    out.UBFX(dst, reg, ((n >= 6 && n <= 9) || n >= 12 ? 3 : c) * 8, 8);
                    if (n & 1) {
                        out.SUB(dst, W9, dst);
                    }
                }
            };
            for (unsigned c = 0; c < 4; ++c) {
                if (!(key[8] & (1U << c))) {
                    out.UBFX(W4, W1, c * 8, 8);
                } else {
                    factor(W6, static_cast<Factor>(key[c == 3 ? 6 : 4]), c);
                    factor(W7, static_cast<Factor>(key[c == 3 ? 7 : 5]), c);
                    out.UBFX(W4, W0, c * 8, 8);
                    out.UBFX(W5, W1, c * 8, 8);
                    out.MUL(W4, W4, W6);
                    out.MUL(W5, W5, W7);
                    switch (static_cast<Equation>(key[c == 3 ? 3 : 2])) {
                    case Equation::Add:
                        out.ADD(W4, W4, W5);
                        break;
                    case Equation::Subtract:
                        out.SUB(W4, W4, W5);
                        break;
                    case Equation::ReverseSubtract:
                        out.SUB(W4, W5, W4);
                        break;
                    case Equation::Min:
                        out.CMP(W4, W5);
                        out.CSEL(W4, W4, W5, Cond::LE);
                        break;
                    case Equation::Max:
                        out.CMP(W4, W5);
                        out.CSEL(W4, W4, W5, Cond::GE);
                        break;
                    }
                    out.CMP(W4, 0);
                    out.CSEL(W4, WZR, W4, Cond::LT);
                    out.CMP(W4, W10);
                    out.CSEL(W4, W10, W4, Cond::GT);
                    // Exact bounded divide by 255, after saturation.
                    out.ADD(W4, W4, 1);
                    out.LSR(W8, W4, 8);
                    out.ADD(W4, W4, W8);
                    out.LSR(W4, W4, 8);
                }
                if (c) {
                    out.LSL(W4, W4, c * 8);
                }
                out.ORR(W3, W3, W4);
            }
            out.MOV(W0, W3);
        }
        out.RET();
        const auto bytes = code.size() * sizeof(u32);
        auto slice = pool.Allocate(bytes);
        auto* rx = reinterpret_cast<std::byte*>(slice.block->ptr()) + slice.offset;
        auto* rw = reinterpret_cast<std::byte*>(slice.block->wptr()) + slice.offset;
        slice.block->unprotect();
        std::memcpy(rw, code.data(), bytes);
        slice.block->protect();
        slice.block->invalidate(reinterpret_cast<u32*>(rx), bytes);
        Program program{std::move(slice.block), reinterpret_cast<Function>(rx)};
        u32 seed = 0xfacede27U;
        const auto random = [&] {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            return seed;
        };
        for (unsigned i = 0; i < 128; ++i) {
            const u32 src = i < 2 ? (i ? 0xffffffffU : 0U) : random();
            const u32 dst = i < 2 ? ~src : random();
            const u32 constant = random();
            const u32 expected =
                IOSFragmentJit::Pack(Reference(key, Unpack(src), Unpack(dst), Unpack(constant)));
            if (program.run(src, dst, constant) != expected) {
                LibRetro::DisplayMessage(
                    "SUPER27 output merger validation failed; using reference");
                return {};
            }
        }
        if (!reported) {
            reported = true;
            LibRetro::DisplayMessage("SUPER27 native output merger passed 128 reference tests");
        }
        return program;
    }

    Pica::Shader::IOSShaderCodePool pool;
    std::map<Key, Program> programs;
    Key last_key{};
    const Program* last = nullptr;
    bool has_key = false;
    bool reported = false;
};

} // namespace SwRenderer
#endif
