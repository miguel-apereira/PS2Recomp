#include "ps2recomp/Translators/vu_translator.h"
#include "ps2recomp/code_generator.h"
#include "ps2recomp/codegen_helpers.h"
#include "ps2recomp/instructions.h"
#include "ps2recomp/types.h"

#include <fmt/format.h>
#include <sstream>
#include <cmath>


namespace ps2recomp
{
    VuTranslator::VuTranslator(CodeGenerator &codeGenerator)
        : m_codeGenerator(codeGenerator)
    {
    }

    namespace
    {
        // What a VU0 macro instruction (format COP2_CO) does besides computing: whether it is an FMAC operation,
        // which sets the MAC and status flags from its result, whether that result goes to ACC, and the VF
        // register it writes (-1: none).
        struct MacroEffect
        {
            bool fmac = false;
            bool toAcc = false;
            int vfWritten = -1;
        };

        MacroEffect macroEffect(const Instruction &inst)
        {
            MacroEffect effect;
            if (inst.rs < COP2_CO)
                return effect;

            const uint8_t special1_func = static_cast<uint8_t>(inst.function & 0x3F);
            if (special1_func >= 0x3C)
            {
                const uint8_t vu_func = static_cast<uint8_t>((((inst.raw >> 6) & 0x1F) << 2) | (inst.raw & 0x3));
                switch (vu_func)
                {
                case VU0_S2_VADDAx: case VU0_S2_VADDAy: case VU0_S2_VADDAz: case VU0_S2_VADDAw:
                case VU0_S2_VSUBAx: case VU0_S2_VSUBAy: case VU0_S2_VSUBAz: case VU0_S2_VSUBAw:
                case VU0_S2_VMADDAx: case VU0_S2_VMADDAy: case VU0_S2_VMADDAz: case VU0_S2_VMADDAw:
                case VU0_S2_VMSUBAx: case VU0_S2_VMSUBAy: case VU0_S2_VMSUBAz: case VU0_S2_VMSUBAw:
                case VU0_S2_VMULAx: case VU0_S2_VMULAy: case VU0_S2_VMULAz: case VU0_S2_VMULAw:
                case VU0_S2_VADDA: case VU0_S2_VADDAq: case VU0_S2_VADDAi:
                case VU0_S2_VSUBA: case VU0_S2_VSUBAq: case VU0_S2_VSUBAi:
                case VU0_S2_VMADDA: case VU0_S2_VMADDAq: case VU0_S2_VMADDAi:
                case VU0_S2_VMSUBA: case VU0_S2_VMSUBAq: case VU0_S2_VMSUBAi:
                case VU0_S2_VMULA: case VU0_S2_VMULAq: case VU0_S2_VMULAi:
                case VU0_S2_VOPMULA:
                    effect.fmac = true;
                    effect.toAcc = true;
                    break;
                case VU0_S2_VITOF0: case VU0_S2_VITOF4: case VU0_S2_VITOF12: case VU0_S2_VITOF15:
                case VU0_S2_VFTOI0: case VU0_S2_VFTOI4: case VU0_S2_VFTOI12: case VU0_S2_VFTOI15:
                case VU0_S2_VABS: case VU0_S2_VMOVE: case VU0_S2_VMR32:
                case VU0_S2_VLQI: case VU0_S2_VLQD: case VU0_S2_VMFIR:
                case VU0_S2_VRNEXT: case VU0_S2_VRGET:
                    effect.vfWritten = inst.rt;
                    break;
                default:
                    break;
                }
            }
            else
            {
                switch (special1_func)
                {
                case VU0_S1_VADDx: case VU0_S1_VADDy: case VU0_S1_VADDz: case VU0_S1_VADDw:
                case VU0_S1_VSUBx: case VU0_S1_VSUBy: case VU0_S1_VSUBz: case VU0_S1_VSUBw:
                case VU0_S1_VMADDx: case VU0_S1_VMADDy: case VU0_S1_VMADDz: case VU0_S1_VMADDw:
                case VU0_S1_VMSUBx: case VU0_S1_VMSUBy: case VU0_S1_VMSUBz: case VU0_S1_VMSUBw:
                case VU0_S1_VMULx: case VU0_S1_VMULy: case VU0_S1_VMULz: case VU0_S1_VMULw:
                case VU0_S1_VADD: case VU0_S1_VADDq: case VU0_S1_VADDi:
                case VU0_S1_VSUB: case VU0_S1_VSUBq: case VU0_S1_VSUBi:
                case VU0_S1_VMUL: case VU0_S1_VMULq: case VU0_S1_VMULi:
                case VU0_S1_VMADD: case VU0_S1_VMADDq: case VU0_S1_VMADDi:
                case VU0_S1_VMSUB: case VU0_S1_VMSUBq: case VU0_S1_VMSUBi:
                case VU0_S1_VOPMSUB:
                    effect.fmac = true;
                    effect.vfWritten = inst.sa;
                    break;
                case VU0_S1_VMAXx: case VU0_S1_VMAXy: case VU0_S1_VMAXz: case VU0_S1_VMAXw:
                case VU0_S1_VMINIx: case VU0_S1_VMINIy: case VU0_S1_VMINIz: case VU0_S1_VMINIw:
                case VU0_S1_VMAX: case VU0_S1_VMAXi: case VU0_S1_VMINI: case VU0_S1_VMINIi:
                    effect.vfWritten = inst.sa;
                    break;
                default:
                    break;
                }
            }
            return effect;
        }
    }

    std::string VuTranslator::translate(const Instruction &inst)
    {
        std::string code = translateWithoutEpilogue(inst);
        const bool withFlags = !m_codeGenerator.m_unreadVu0Flags.contains(inst.address);
        const std::string epilogue = macroEpilogue(inst, withFlags);
        // (An instruction whose flags are left out keeps its braces: the output differs by the flag call alone.)
        if (epilogue.empty() && withFlags)
            return code;
        return "{ " + code + epilogue + " }";
    }

    VuTranslator::FlagUse VuTranslator::flagUse(const Instruction &inst)
    {
        if (inst.opcode != OPCODE_COP2)
            return FlagUse::None;
        if (inst.rs == COP2_CFC2)
            return (inst.rd == 16 || inst.rd == 17) ? FlagUse::Reads : FlagUse::None;
        // A control register write can do more than store (FBRST resets VU0, CMSAR1 starts VU1).
        if (inst.rs == COP2_CTC2)
            return FlagUse::Reads;
        if (inst.rs < COP2_CO)
            return FlagUse::None;
        const uint8_t special1_func = static_cast<uint8_t>(inst.function & 0x3F);
        if (special1_func == VU0_S1_VCALLMS || special1_func == VU0_S1_VCALLMSR)
            return FlagUse::Reads;
        // An operation with no lanes leaves the flags as they were.
        return (macroEffect(inst).fmac && inst.vectorInfo.vectorField != 0) ? FlagUse::Sets : FlagUse::None;
    }

    // What a VU0 macro instruction does besides writing its result: an FMAC operation sets the MAC and status
    // flags, and vf0 stays (0,0,0,1) whatever is written to it. The game relies on both: it runs
    // VADDx.xyzw vf0, vf10, vf0x only to read the sign flags back with CFC2, and hundreds of other macro
    // instructions read vf0 afterwards.
    // withFlags off leaves the flags out: for an instruction whose flags the next FMAC operation replaces
    // before anything can read them (see FunctionEmitter).
    std::string VuTranslator::macroEpilogue(const Instruction &inst, bool withFlags)
    {
        const uint8_t format = inst.rs;
        if (format == COP2_QMTC2)
            return inst.rd == 0 ? " ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);" : "";
        if (format < COP2_CO)
            return "";

        const MacroEffect effect = macroEffect(inst);
        std::string out;
        if (effect.fmac && withFlags)
        {
            if (effect.toAcc)
                out += fmt::format(" ps2_vu0_fmac_flags(ctx->vu0_mac_flags, ctx->vu0_status, ctx->vu0_acc, {});",
                                   inst.vectorInfo.vectorField);
            else
                out += fmt::format(" ps2_vu0_fmac_flags(ctx->vu0_mac_flags, ctx->vu0_status, ctx->vu0_vf[{}], {});",
                                   effect.vfWritten, inst.vectorInfo.vectorField);
        }
        if (effect.vfWritten == 0)
            out += " ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);";
        return out;
    }

    std::string VuTranslator::translateWithoutEpilogue(const Instruction &inst)
    {
        uint8_t format = inst.rs; // Use parsed rs field for COP2 format
        uint8_t rt = inst.rt;
        uint8_t rd = inst.rd;
        uint8_t sa = inst.sa;

        switch (format)
        {
        case COP2_QMFC2:
            return fmt::format("SET_GPR_VEC(ctx, {}, _mm_castps_si128(ctx->vu0_vf[{}]));", rt, rd);
        case COP2_CFC2:
        {
            // CFC2/CTC2 use the same 5-bit register field for VI0..VI15 and the VU special control registers.
            if (rd < 16)
            {
                return fmt::format("SET_GPR_U32(ctx, {}, static_cast<uint32_t>(ctx->vi[{}]));", rt, rd);
            }

            switch (rd)
            {
            case VU0_CR_STATUS:
                return fmt::format("SET_GPR_U32(ctx, {}, ctx->vu0_status);", rt);
            case VU0_CR_MAC:
                return fmt::format("SET_GPR_U32(ctx, {}, ctx->vu0_mac_flags);", rt);
            case VU0_CR_CLIP:
                return fmt::format("SET_GPR_U32(ctx, {}, ctx->vu0_clip_flags & 0x00FFFFFFu);", rt);
            case VU0_CR_R:
                return fmt::format("SET_GPR_U32(ctx, {}, static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_castps_si128(ctx->vu0_r))));", rt);
            case VU0_CR_I:
                return fmt::format("{{ uint32_t bits; std::memcpy(&bits, &ctx->vu0_i, sizeof(bits)); SET_GPR_U32(ctx, {}, bits); }}", rt);
            case VU0_CR_Q:
                return fmt::format("{{ uint32_t bits; std::memcpy(&bits, &ctx->vu0_q, sizeof(bits)); SET_GPR_U32(ctx, {}, bits); }}", rt);
            case VU0_CR_TPC:
                return fmt::format("SET_GPR_U32(ctx, {}, ctx->vu0_tpc >> 3);", rt);
            case VU0_CR_CMSAR0:
                return fmt::format("SET_GPR_U32(ctx, {}, ctx->vu0_cmsar0);", rt);
            case VU0_CR_FBRST:
                return fmt::format("SET_GPR_U32(ctx, {}, ctx->vu0_fbrst);", rt);
            case VU0_CR_VPU_STAT:
                return fmt::format("SET_GPR_U32(ctx, {}, ctx->vu0_vpu_stat);", rt);
            case VU0_CR_CMSAR1:
                return fmt::format("SET_GPR_U32(ctx, {}, ctx->vu0_cmsar1);", rt);
            default:
                return fmt::format("// Unimplemented CFC2 VU control register: {}", rd);
            }
        }
        case COP2_QMTC2:
            return fmt::format("ctx->vu0_vf[{}] = _mm_castsi128_ps(GPR_VEC(ctx, {}));", rd, rt);
        case COP2_CTC2:
        {
            if (rd < 16)
            {
                if (rd == 0)
                {
                    return "// CTC2 write to VI0 ignored";
                }
                return fmt::format("ctx->vi[{}] = static_cast<uint16_t>(GPR_U32(ctx, {}));", rd, rt);
            }

            switch (rd)
            {
            case VU0_CR_STATUS:
                // Only the sticky flags (bits 6-11) can be written.
                return fmt::format("ctx->vu0_status = static_cast<uint16_t>((ctx->vu0_status & 0x3Fu) | (GPR_U32(ctx, {}) & 0xFC0u));", rt);
            case VU0_CR_MAC:
            case VU0_CR_TPC:
            case VU0_CR_VPU_STAT:
                return fmt::format("// CTC2 write to read-only VU control register {} ignored", rd);
            case VU0_CR_CLIP:
                return fmt::format("ctx->vu0_clip_flags = GPR_U32(ctx, {}) & 0x00FFFFFFu;", rt);
            case VU0_CR_R:
                return fmt::format("ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(GPR_U32(ctx, {}))));", rt);
            case VU0_CR_I:
                return fmt::format("{{ uint32_t tmp = GPR_U32(ctx, {}); std::memcpy(&ctx->vu0_i, &tmp, sizeof(tmp)); }}", rt);
            case VU0_CR_Q:
                return fmt::format("{{ uint32_t tmp = GPR_U32(ctx, {}); std::memcpy(&ctx->vu0_q, &tmp, sizeof(tmp)); }}", rt);
            case VU0_CR_CMSAR0:
                return fmt::format("ctx->vu0_cmsar0 = GPR_U32(ctx, {});", rt);
            case VU0_CR_FBRST:
                return fmt::format("ctx->vu0_fbrst = GPR_U32(ctx, {}) & 0x00000C0Cu;", rt);
            case VU0_CR_CMSAR1:
                return fmt::format("ctx->vu0_cmsar1 = GPR_U32(ctx, {});", rt);
            default:
                return fmt::format("// Unimplemented CTC2 VU control register: {}", rd);
            }
        }
        case COP2_BC:
            return fmt::format("// BC2 (Condition: 0x{:X}) - Handled by branch logic", rt);
        case COP2_CO:
        case COP2_CO + 1:
        case COP2_CO + 2:
        case COP2_CO + 3:
        case COP2_CO + 4:
        case COP2_CO + 5:
        case COP2_CO + 6:
        case COP2_CO + 7:
        case COP2_CO + 8:
        case COP2_CO + 9:
        case COP2_CO + 10:
        case COP2_CO + 11:
        case COP2_CO + 12:
        case COP2_CO + 13:
        case COP2_CO + 14:
        case COP2_CO + 15:
        {
            const uint8_t special1_func = static_cast<uint8_t>(inst.function & 0x3F);
            if (special1_func >= 0x3C) // Special2 Table
            {
                const uint8_t vu_func = static_cast<uint8_t>((((inst.raw >> 6) & 0x1F) << 2) | (inst.raw & 0x3));
                switch (vu_func)
                {
                case VU0_S2_VADDAx:
                case VU0_S2_VADDAy:
                case VU0_S2_VADDAz:
                case VU0_S2_VADDAw:
                    return m_codeGenerator.translateVU_VADDA_Field(inst);
                case VU0_S2_VSUBAx:
                case VU0_S2_VSUBAy:
                case VU0_S2_VSUBAz:
                case VU0_S2_VSUBAw:
                    return m_codeGenerator.translateVU_VSUBA_Field(inst);
                case VU0_S2_VMADDAx:
                case VU0_S2_VMADDAy:
                case VU0_S2_VMADDAz:
                case VU0_S2_VMADDAw:
                    return m_codeGenerator.translateVU_VMADDA_Field(inst);
                case VU0_S2_VMSUBAx:
                case VU0_S2_VMSUBAy:
                case VU0_S2_VMSUBAz:
                case VU0_S2_VMSUBAw:
                    return m_codeGenerator.translateVU_VMSUBA_Field(inst);
                case VU0_S2_VMULAx:
                case VU0_S2_VMULAy:
                case VU0_S2_VMULAz:
                case VU0_S2_VMULAw:
                    return m_codeGenerator.translateVU_VMULA_Field(inst);
                case VU0_S2_VADDA:
                    return m_codeGenerator.translateVU_VADDA(inst);
                case VU0_S2_VADDAq:
                    return m_codeGenerator.translateVU_VADDAq(inst);
                case VU0_S2_VADDAi:
                    return m_codeGenerator.translateVU_VADDAi(inst);
                case VU0_S2_VMADDA:
                    return m_codeGenerator.translateVU_VMADDA(inst);
                case VU0_S2_VMADDAq:
                    return m_codeGenerator.translateVU_VMADDAq(inst);
                case VU0_S2_VMADDAi:
                    return m_codeGenerator.translateVU_VMADDAi(inst);
                case VU0_S2_VSUBA:
                    return m_codeGenerator.translateVU_VSUBA(inst);
                case VU0_S2_VSUBAq:
                    return m_codeGenerator.translateVU_VSUBAq(inst);
                case VU0_S2_VSUBAi:
                    return m_codeGenerator.translateVU_VSUBAi(inst);
                case VU0_S2_VMSUBA:
                    return m_codeGenerator.translateVU_VMSUBA(inst);
                case VU0_S2_VMSUBAq:
                    return m_codeGenerator.translateVU_VMSUBAq(inst);
                case VU0_S2_VMSUBAi:
                    return m_codeGenerator.translateVU_VMSUBAi(inst);
                case VU0_S2_VMULA:
                    return m_codeGenerator.translateVU_VMULA(inst);
                case VU0_S2_VMULAq:
                    return m_codeGenerator.translateVU_VMULAq(inst);
                case VU0_S2_VMULAi:
                    return m_codeGenerator.translateVU_VMULAi(inst);
                case VU0_S2_VOPMULA:
                    return m_codeGenerator.translateVU_VOPMULA(inst);
                case VU0_S2_VITOF0:
                    return m_codeGenerator.translateVU_VITOF(inst, 0);
                case VU0_S2_VITOF4:
                    return m_codeGenerator.translateVU_VITOF(inst, 4);
                case VU0_S2_VITOF12:
                    return m_codeGenerator.translateVU_VITOF(inst, 12);
                case VU0_S2_VITOF15:
                    return m_codeGenerator.translateVU_VITOF(inst, 15);
                case VU0_S2_VFTOI0:
                    return m_codeGenerator.translateVU_VFTOI(inst, 0);
                case VU0_S2_VFTOI4:
                    return m_codeGenerator.translateVU_VFTOI(inst, 4);
                case VU0_S2_VFTOI12:
                    return m_codeGenerator.translateVU_VFTOI(inst, 12);
                case VU0_S2_VFTOI15:
                    return m_codeGenerator.translateVU_VFTOI(inst, 15);
                case VU0_S2_VLQI:
                    return m_codeGenerator.translateVU_VLQI(inst);
                case VU0_S2_VSQI:
                    return m_codeGenerator.translateVU_VSQI(inst);
                case VU0_S2_VLQD:
                    return m_codeGenerator.translateVU_VLQD(inst);
                case VU0_S2_VSQD:
                    return m_codeGenerator.translateVU_VSQD(inst);
                case VU0_S2_VDIV:
                    return m_codeGenerator.translateVU_VDIV(inst);
                case VU0_S2_VSQRT:
                    return m_codeGenerator.translateVU_VSQRT(inst);
                case VU0_S2_VRSQRT:
                    return m_codeGenerator.translateVU_VRSQRT(inst);
                case VU0_S2_VWAITQ:
                    return fmt::format("// VWAITQ (Q already resolved in this runtime)");
                case VU0_S2_VMTIR:
                    return m_codeGenerator.translateVU_VMTIR(inst);
                case VU0_S2_VMFIR:
                    return m_codeGenerator.translateVU_VMFIR(inst);
                case VU0_S2_VILWR:
                    return m_codeGenerator.translateVU_VILWR(inst);
                case VU0_S2_VISWR:
                    return m_codeGenerator.translateVU_VISWR(inst);
                case VU0_S2_VABS:
                {
                    uint8_t dest_mask = inst.vectorInfo.vectorField;
                    return fmt::format("{{ __m128 res = _mm_and_ps(ctx->vu0_vf[{}], _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF))); "
                                       "__m128i mask = _mm_set_epi32({}, {}, {}, {}); "
                                       "ctx->vu0_vf[{}] = _mm_blendv_ps(ctx->vu0_vf[{}], res, _mm_castsi128_ps(mask)); }}",
                                       inst.rd,
                                       (dest_mask & 0x1) ? -1 : 0, (dest_mask & 0x2) ? -1 : 0,
                                       (dest_mask & 0x4) ? -1 : 0, (dest_mask & 0x8) ? -1 : 0,
                                       inst.rt, inst.rt);
                }
                case VU0_S2_VMOVE:
                {
                    uint8_t dest_mask = inst.vectorInfo.vectorField;
                    return fmt::format(
                        "{{ __m128i mask = _mm_set_epi32({}, {}, {}, {}); "
                        "ctx->vu0_vf[{}] = _mm_blendv_ps(ctx->vu0_vf[{}], ctx->vu0_vf[{}], _mm_castsi128_ps(mask)); }}",
                        (dest_mask & 0x1) ? -1 : 0,
                        (dest_mask & 0x2) ? -1 : 0,
                        (dest_mask & 0x4) ? -1 : 0,
                        (dest_mask & 0x8) ? -1 : 0,
                        inst.rt, inst.rt, inst.rd);
                }
                case VU0_S2_VMR32:
                {
                    uint8_t dest_mask = inst.vectorInfo.vectorField;
                    return fmt::format(
                        "{{ __m128 res = _mm_shuffle_ps(ctx->vu0_vf[{}], ctx->vu0_vf[{}], _MM_SHUFFLE(0,3,2,1)); "
                        "__m128i mask = _mm_set_epi32({}, {}, {}, {}); "
                        "ctx->vu0_vf[{}] = _mm_blendv_ps(ctx->vu0_vf[{}], res, _mm_castsi128_ps(mask)); }}",
                        inst.rd, inst.rd,
                        (dest_mask & 0x1) ? -1 : 0,
                        (dest_mask & 0x2) ? -1 : 0,
                        (dest_mask & 0x4) ? -1 : 0,
                        (dest_mask & 0x8) ? -1 : 0,
                        inst.rt, inst.rt);
                }
                case VU0_S2_VCLIPw:
                    // The six new bits go in at the bottom and the older ones move up, 24 bits in all.
                    return fmt::format("ctx->vu0_clip_flags = ((ctx->vu0_clip_flags << 6) | ps2_vclip(ctx->vu0_vf[{}], ctx->vu0_vf[{}])) & 0xFFFFFF;",
                                       inst.rd, inst.rt);
                case VU0_S2_VNOP:
                    return fmt::format("// NOP operation, no action needed for VU0");
                case VU0_S2_VRNEXT:
                    return m_codeGenerator.translateVU_VRNEXT(inst);
                case VU0_S2_VRGET:
                    return m_codeGenerator.translateVU_VRGET(inst);
                case VU0_S2_VRINIT:
                    return m_codeGenerator.translateVU_VRINIT(inst);
                case VU0_S2_VRXOR:
                    return m_codeGenerator.translateVU_VRXOR(inst);
                default:
                    return m_codeGenerator.emitUnhandledInstruction(inst, fmt::format("Unhandled VU0 Special2 function: 0x{:X}", vu_func));
                }
            }

            // Special1 Table (function-based)
            switch (special1_func)
            {
            case VU0_S1_VADDx:
            case VU0_S1_VADDy:
            case VU0_S1_VADDz:
            case VU0_S1_VADDw:
                return m_codeGenerator.translateVU_VADD_Field(inst);
            case VU0_S1_VSUBx:
            case VU0_S1_VSUBy:
            case VU0_S1_VSUBz:
            case VU0_S1_VSUBw:
                return m_codeGenerator.translateVU_VSUB_Field(inst);
            case VU0_S1_VMULx:
            case VU0_S1_VMULy:
            case VU0_S1_VMULz:
            case VU0_S1_VMULw:
                return m_codeGenerator.translateVU_VMUL_Field(inst);
            case VU0_S1_VADD:
                return m_codeGenerator.translateVU_VADD(inst);
            case VU0_S1_VSUB:
                return m_codeGenerator.translateVU_VSUB(inst);
            case VU0_S1_VMUL:
                return m_codeGenerator.translateVU_VMUL(inst);
            case VU0_S1_VIADD:
                return m_codeGenerator.translateVU_VIADD(inst);
            case VU0_S1_VISUB:
                return m_codeGenerator.translateVU_VISUB(inst);
            case VU0_S1_VIADDI:
                return m_codeGenerator.translateVU_VIADDI(inst);
            case VU0_S1_VIAND:
                return m_codeGenerator.translateVU_VIAND(inst);
            case VU0_S1_VIOR:
                return m_codeGenerator.translateVU_VIOR(inst);
            case VU0_S1_VCALLMS:
                return m_codeGenerator.translateVU_VCALLMS(inst);
            case VU0_S1_VCALLMSR:
                return m_codeGenerator.translateVU_VCALLMSR(inst);
            case VU0_S1_VADDq:
                return m_codeGenerator.translateVU_VADDq(inst);
            case VU0_S1_VSUBq:
                return m_codeGenerator.translateVU_VSUBq(inst);
            case VU0_S1_VMULq:
                return m_codeGenerator.translateVU_VMULq(inst);
            case VU0_S1_VADDi:
                return m_codeGenerator.translateVU_VADDi(inst);
            case VU0_S1_VSUBi:
                return m_codeGenerator.translateVU_VSUBi(inst);
            case VU0_S1_VMULi:
                return m_codeGenerator.translateVU_VMULi(inst);
            case VU0_S1_VMADDx:
            case VU0_S1_VMADDy:
            case VU0_S1_VMADDz:
            case VU0_S1_VMADDw:
                return m_codeGenerator.translateVU_VMADD_Field(inst);
            case VU0_S1_VMSUBx:
            case VU0_S1_VMSUBy:
            case VU0_S1_VMSUBz:
            case VU0_S1_VMSUBw:
                return m_codeGenerator.translateVU_VMSUB_Field(inst);
            case VU0_S1_VMAXx:
            case VU0_S1_VMAXy:
            case VU0_S1_VMAXz:
            case VU0_S1_VMAXw:
                return m_codeGenerator.translateVU_VMAX_Field(inst);
            case VU0_S1_VMINIx:
            case VU0_S1_VMINIy:
            case VU0_S1_VMINIz:
            case VU0_S1_VMINIw:
                return m_codeGenerator.translateVU_VMINI_Field(inst);
            case VU0_S1_VMAXi:
                return m_codeGenerator.translateVU_VMAXi(inst);
            case VU0_S1_VMINIi:
                return m_codeGenerator.translateVU_VMINIi(inst);
            case VU0_S1_VMADD:
                return m_codeGenerator.translateVU_VMADD(inst);
            case VU0_S1_VMADDq:
                return m_codeGenerator.translateVU_VMADDq(inst);
            case VU0_S1_VMADDi:
                return m_codeGenerator.translateVU_VMADDi(inst);
            case VU0_S1_VMAX:
                return m_codeGenerator.translateVU_VMAX(inst);
            case VU0_S1_VOPMSUB:
                return m_codeGenerator.translateVU_VOPMSUB(inst);
            case VU0_S1_VMINI:
                return m_codeGenerator.translateVU_VMINI(inst);
            case VU0_S1_VMSUB:
                return m_codeGenerator.translateVU_VMSUB(inst);
            case VU0_S1_VMSUBq:
                return m_codeGenerator.translateVU_VMSUBq(inst);
            case VU0_S1_VMSUBi:
                return m_codeGenerator.translateVU_VMSUBi(inst);
            default:
                return m_codeGenerator.emitUnhandledInstruction(inst, fmt::format("Unhandled VU0 Special1 function: 0x{:X}", special1_func));
            }
        }
        default:
            return m_codeGenerator.emitUnhandledInstruction(inst, fmt::format("Unhandled COP2 format: 0x{:X}", format));
        }
    }

}
