#include "ps2recomp/Emitters/function_emitter.h"
#include "ps2recomp/code_generator.h"
#include "ps2recomp/gif_dma_kick_analyzer.h"
#include "ps2recomp/instructions.h"
#include "ps2recomp/r5900_decoder.h"
#include "ps2recomp/recompiler_reporter.h"
#include "ps2recomp/Translators/vu_translator.h"
#include "ps2recomp/types.h"

#include <algorithm>
#include <sstream>
#include <stdexcept>
#include <unordered_set>

namespace ps2recomp
{
    namespace
    {
        Instruction makeSyntheticDelaySlot(uint32_t address)
        {
            Instruction inst{};
            inst.address = address;
            inst.raw = 0;
            inst.opcode = OPCODE_SPECIAL;
            inst.function = SPECIAL_SLL;
            return inst;
        }

        // Whether an instruction can do nothing with VU0's MAC and status flags but leave them where they are:
        // it only computes or moves data, and control goes on to the instruction after it. Everything else
        // (a branch, jump or call, a syscall, a trap, COP0, an opcode not listed) counts as a possible reader.
        // COP2 is decided by VuTranslator::flagUse.
        bool keepsVu0Flags(const Instruction &inst)
        {
            if (inst.hasDelaySlot)
                return false;
            switch (inst.opcode)
            {
            case OPCODE_SPECIAL:
                switch (inst.function)
                {
                case SPECIAL_JR: case SPECIAL_JALR: case SPECIAL_SYSCALL: case SPECIAL_BREAK:
                case SPECIAL_TGE: case SPECIAL_TGEU: case SPECIAL_TLT: case SPECIAL_TLTU:
                case SPECIAL_TEQ: case SPECIAL_TNE:
                    return false;
                default:
                    return true;
                }
            case OPCODE_ADDI: case OPCODE_ADDIU: case OPCODE_SLTI: case OPCODE_SLTIU:
            case OPCODE_ANDI: case OPCODE_ORI: case OPCODE_XORI: case OPCODE_LUI:
            case OPCODE_DADDI: case OPCODE_DADDIU: case OPCODE_LDL: case OPCODE_LDR:
            case OPCODE_COP1: case OPCODE_MMI: case OPCODE_LQ: case OPCODE_SQ:
            case OPCODE_LB: case OPCODE_LH: case OPCODE_LWL: case OPCODE_LW: case OPCODE_LBU: case OPCODE_LHU:
            case OPCODE_LWR: case OPCODE_LWU:
            case OPCODE_SB: case OPCODE_SH: case OPCODE_SWL: case OPCODE_SW: case OPCODE_SDL: case OPCODE_SDR:
            case OPCODE_SWR: case OPCODE_CACHE: case OPCODE_LWC1: case OPCODE_PREF: case OPCODE_LQC2:
            case OPCODE_LD: case OPCODE_SWC1: case OPCODE_SQC2: case OPCODE_SD:
                return true;
            default:
                return false;
            }
        }

        // The VU0 macro FMAC instructions whose MAC and status flags nothing can read, by address.
        //
        // An FMAC instruction replaces the MAC flags and the Z, S, U, O bits of the status flag whole. So the
        // flags of one are lost unread when the instructions after it, one after the other with no way in or
        // out between them, reach the next FMAC instruction before anything that could read the flags. Only
        // such straight runs are looked at, backwards from their ends: a branch, a call, its delay slot, a
        // label, a gap in the addresses and the end of the function all end a run with the flags wanted.
        // What is lost with them is their share of the sticky status bits: RecompilerConfig::skipUnreadVu0Flags.
        void collectUnreadVu0Flags(const std::vector<Instruction> &instructions,
                                   const std::unordered_set<uint32_t> &labels,
                                   std::unordered_set<uint32_t> &unread)
        {
            // Whether the flags, as they are before the instruction after this one, are replaced unread.
            bool replaced = false;
            for (size_t i = instructions.size(); i-- > 0;)
            {
                const Instruction &inst = instructions[i];
                const bool hasNext = i + 1 < instructions.size() &&
                                     instructions[i + 1].address == inst.address + MIPS_INSTRUCTION_SIZE;
                if (!hasNext || labels.contains(instructions[i + 1].address))
                    replaced = false;
                const bool inDelaySlot = i > 0 && instructions[i - 1].hasDelaySlot;
                if (inDelaySlot || inst.hasDelaySlot)
                {
                    replaced = false;
                    continue;
                }

                switch (VuTranslator::flagUse(inst))
                {
                case VuTranslator::FlagUse::Sets:
                    if (replaced)
                        unread.insert(inst.address);
                    replaced = true;
                    break;
                case VuTranslator::FlagUse::Reads:
                    replaced = false;
                    break;
                default:
                    if (inst.opcode != OPCODE_COP2 && !keepsVu0Flags(inst))
                        replaced = false;
                    break;
                }
            }
        }
    }

    FunctionEmitter::FunctionEmitter(CodeGenerator &codeGenerator)
        : m_codeGenerator(codeGenerator)
    {
    }

    std::string FunctionEmitter::emit(
        const Function &function,
        const std::vector<Instruction> &instructions,
        bool useHeaders)
    {
        CodeGenerator &cg = m_codeGenerator;
        std::stringstream ss;
        cg.m_currentFunctionName = function.name;
        cg.m_referencedFunctionNames.clear();
        cg.m_referencedRuntimeHandlers.clear();
        const bool localDeclarations = useHeaders && cg.m_localFunctionDeclarations;

        if (useHeaders && !localDeclarations)
        {
            ss << "#include <stdexcept>\n";
            ss << "#include \"ps2_runtime_macros.h\"\n";
            ss << "#include \"ps2_runtime.h\"\n";
            ss << "#include <ps2_recompiled_functions.h>\n";
            ss << "#include <ps2_recompiled_stubs.h>\n\n";
            ss << "#include \"ps2_syscalls.h\"\n";
            ss << "#include \"ps2_stubs.h\"\n\n";
            ss << "#ifdef PS2_FUNCTION_LOG_TRACKER\n";
            ss << "#include \"ps2_log.h\"\n";
            ss << "#endif\n\n";
        }

        CodeGenerator::AnalysisResult analysisResult = cg.collectInternalBranchTargets(function, instructions);
        std::vector<uint32_t> resumeTargets(analysisResult.resumeEntryPoints.begin(),
                                            analysisResult.resumeEntryPoints.end());
        auto resumeIt = cg.m_resumeEntryTargetsByOwner.find(function.start);
        if (resumeIt != cg.m_resumeEntryTargetsByOwner.end())
        {
            resumeTargets.insert(resumeTargets.end(), resumeIt->second.begin(), resumeIt->second.end());
        }
        std::sort(resumeTargets.begin(), resumeTargets.end());
        resumeTargets.erase(std::unique(resumeTargets.begin(), resumeTargets.end()), resumeTargets.end());
        for (uint32_t target : resumeTargets)
        {
            analysisResult.entryPoints.insert(target);
        }

        const std::unordered_set<uint32_t> &internalTargets = analysisResult.entryPoints;
        cg.m_unreadVu0Flags.clear();
        if (cg.m_skipUnreadVu0Flags)
            collectUnreadVu0Flags(instructions, internalTargets, cg.m_unreadVu0Flags);
        ConstantRegisterState constantRegisters;
        GifDmaKickPlan gifDmaKickPlan{};
        ss << "// Function: " << function.name << "\n";
        ss << "// Address: 0x" << std::hex << function.start << " - 0x" << function.end << std::dec << "\n";

        std::string sanitizedName = cg.getFunctionName(function.start);
        if (sanitizedName.empty())
        {
            std::stringstream nameBuilder;
            nameBuilder << "Errorfunc_" << std::hex << function.start;
            sanitizedName = nameBuilder.str();
        }

        ss << "void " << sanitizedName << "(uint8_t* rdram, R5900Context* ctx, PS2Runtime *runtime) {\n";
        ss << "#ifdef PS2_FUNCTION_LOG_TRACKER\n";
        ss << "    PS_LOG_ENTRY(\"" << sanitizedName << "\");\n";
        ss << "#endif\n";
        ss << "\n";
        if (!resumeTargets.empty())
        {
            ss << "    switch (ctx->pc) {\n";
            for (uint32_t target : resumeTargets)
            {
                ss << "        case 0x" << std::hex << target << "u: goto label_" << target << ";\n"
                   << std::dec;
            }
            ss << "        default: break;\n";
            ss << "    }\n\n";
        }
        ss << "    ctx->pc = 0x" << std::hex << function.start << "u;\n"
           << std::dec;
        ss << "\n";

        bool lastInstructionWasControlFlow = false;

        for (size_t i = 0; i < instructions.size(); ++i)
        {
            const Instruction &inst = instructions[i];
            lastInstructionWasControlFlow = inst.hasDelaySlot;

            if (internalTargets.contains(inst.address))
            {
                constantRegisters.clear();
                ss << "label_" << std::hex << inst.address << std::dec << ":\n";
            }

            if (cg.m_emitInstructionComments)
            {
                ss << "    // 0x" << std::hex << inst.address << ": 0x" << inst.raw << std::dec;
                std::string disassembly = R5900Decoder::disassembleInstruction(inst);
                if (!disassembly.empty())
                {
                    ss << "  " << disassembly;
                }
                ss << "\n";
            }

            try
            {
                if (inst.hasDelaySlot)
                {
                    const bool hasDecodedDelaySlot =
                        i + 1 < instructions.size() &&
                        instructions[i + 1].address == inst.address + 4u;

                    Instruction syntheticDelaySlot{};
                    const Instruction *delaySlot = nullptr;
                    if (hasDecodedDelaySlot)
                    {
                        delaySlot = &instructions[i + 1];
                    }
                    else
                    {
                        syntheticDelaySlot = makeSyntheticDelaySlot(inst.address + 4u);
                        delaySlot = &syntheticDelaySlot;
                    }

                    if (hasDecodedDelaySlot && internalTargets.contains(delaySlot->address))
                    {
                        ss << "label_" << std::hex << delaySlot->address << std::dec << ":\n";
                    }

                    if (gifDmaKickPlan.valid &&
                        gifDmaKickPlan.completesInDelaySlot &&
                        gifDmaKickPlan.branchIndex == i &&
                        hasDecodedDelaySlot)
                    {
                        ss << cg.handleBranchDelaySlots(
                            inst,
                            *delaySlot,
                            function,
                            analysisResult,
                            gifDmaDelaySlotOverride(*delaySlot, gifDmaKickPlan, cg.m_emitInstructionComments));
                        gifDmaKickPlan = {};
                    }
                    else
                    {
                        ss << cg.handleBranchDelaySlots(inst, *delaySlot, function, analysisResult);
                    }

                    if (hasDecodedDelaySlot)
                    {
                        ++i; // Skip delay slot instruction (handled inside branch logic)
                    }
                    constantRegisters.clear();
                }
                else
                {
                    if (!gifDmaKickPlan.valid)
                    {
                        gifDmaKickPlan = tryBuildGifDmaKickPlan(instructions, i, constantRegisters, internalTargets);
                    }

                    if (gifDmaKickPlan.suppresses(i))
                    {
                        const size_t slot = gifDmaKickPlan.slotFor(i);
                        emitGifDmaCapture(ss, gifDmaKickPlan, slot, "    ");

                        if (gifDmaKickPlan.completesAt(i))
                        {
                            ss << "    ctx->pc = 0x" << std::hex << inst.address << "u;\n"
                               << std::dec;
                            ss << "    " << gifDmaKickCall(gifDmaKickPlan) << "\n";
                            gifDmaKickPlan = {};
                        }

                        updateConstantRegisters(inst, constantRegisters);
                        continue;
                    }

                    ss << "    ctx->pc = 0x" << std::hex << inst.address << "u;\n"
                       << std::dec;
                    const MemoryAccessHint memoryHint = resolveMemoryAccessHint(inst, constantRegisters);
                    ss << "    " << cg.translateInstruction(inst, memoryHint);
                    if (inst.isMmio)
                    {
                        ss << " // MMIO: 0x" << std::hex << inst.mmioAddress << std::dec;
                    }
                    ss << "\n";

                    updateConstantRegisters(inst, constantRegisters);
                }
            }
            catch (const std::exception &e)
            {
                if (cg.m_reporter)
                {
                    std::ostringstream msg;
                    msg << "translation failed: " << e.what() << " raw=0x" << std::hex << inst.raw;
                    cg.m_reporter->errorAt("codegen", function.name, inst.address, msg.str());
                }

                throw;
            }
        }

        // Fallthrough with no terminating branch: publish the next PC so the EE dispatcher does not re-enter this function.
        if (!instructions.empty() && !lastInstructionWasControlFlow)
        {
            ss << "    ctx->pc = 0x" << std::hex << function.end << "u;\n"
               << std::dec;
        }

        ss << "}\n";

        if (!localDeclarations)
        {
            return ss.str();
        }

        // The callees are only known once the body is written, so the
        // includes and declarations go in front of it now. Only the guest
        // macros and the slim runtime interface (ps2_guest_abi.h) are
        // included, never ps2_runtime.h, so runtime changes do not touch
        // generated code.
        std::stringstream file;
        file << "#include <stdexcept>\n";
        file << "#include \"ps2_guest_macros.h\"\n\n";
        file << "#ifdef PS2_FUNCTION_LOG_TRACKER\n";
        file << "#include \"ps2_log.h\"\n";
        file << "#endif\n\n";

        bool declaredAny = false;
        for (const std::string &handler : cg.m_referencedRuntimeHandlers)
        {
            file << CodeGenerator::runtimeHandlerDeclaration(handler);
            declaredAny = true;
        }
        for (const std::string &callee : cg.m_referencedFunctionNames)
        {
            if (callee == sanitizedName)
            {
                continue;
            }
            file << "void " << callee << "(uint8_t* rdram, R5900Context* ctx, PS2Runtime *runtime);\n";
            declaredAny = true;
        }
        if (declaredAny)
        {
            file << "\n";
        }

        file << ss.rdbuf();
        return file.str();
    }
}
