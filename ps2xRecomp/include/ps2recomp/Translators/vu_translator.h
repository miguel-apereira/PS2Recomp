#ifndef PS2RECOMP_VU_TRANSLATOR_H
#define PS2RECOMP_VU_TRANSLATOR_H

#include <string>

namespace ps2recomp
{
    struct Instruction;
    class CodeGenerator;

    class VuTranslator
    {
    public:
        explicit VuTranslator(CodeGenerator &codeGenerator);
        std::string translate(const Instruction &inst);

        // What an instruction does to VU0's MAC and status flags, for finding the flags nothing can read
        // (FunctionEmitter). Sets: an FMAC operation that writes at least one lane, which replaces the MAC flags
        // and the Z, S, U, O bits of the status flag whole. Reads: CFC2 of the status or MAC register, any
        // CTC2, and VCALLMS/VCALLMSR, whose microprogram starts with these flags.
        enum class FlagUse
        {
            None,
            Sets,
            Reads
        };
        static FlagUse flagUse(const Instruction &inst);

    private:
        std::string translateWithoutEpilogue(const Instruction &inst);
        static std::string macroEpilogue(const Instruction &inst, bool withFlags);

        CodeGenerator &m_codeGenerator;
    };
}

#endif // PS2RECOMP_VU_TRANSLATOR_H
