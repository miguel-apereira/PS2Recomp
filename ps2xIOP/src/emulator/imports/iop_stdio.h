#pragma once

#include <cstdint>
#include <string>

namespace ps2x::iop
{
    class IopHost;
}

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopMemory;

    class IopStdio
    {
    public:
        IopStdio(IopHost &host, IopMemory &memory) noexcept;

        [[nodiscard]] bool dispatchImport(uint16_t ordinal, IopCpuState &cpu);

        // A guest printf's text: the format at argument formatArgument, its
        // values in the arguments after it (registers a0-a3, then the stack).
        [[nodiscard]] static std::string format(const IopMemory &memory, const IopCpuState &cpu,
                                                unsigned formatArgument);

    private:
        IopHost &m_host;
        IopMemory &m_memory;
    };
}
