#include "iop_stdio.h"

#include "../core/iop_cpu.h"
#include "../core/iop_memory.h"
#include "ps2x/iop/iop_host.h"

#include <algorithm>
#include <cstdio>
#include <string_view>
#include <string>

namespace ps2x::iop::detail
{
    std::string IopStdio::format(const IopMemory &memory, const IopCpuState &cpu, unsigned formatArgument)
    {
        unsigned next = formatArgument + 1u;
        const auto argument = [&]() -> uint32_t
        {
            const unsigned index = next++;
            return index < 4u ? cpu.gpr[4u + index] : memory.read32(cpu.gpr[29] + index * 4u);
        };
        const std::string text = memory.readString(cpu.gpr[4u + formatArgument], 2048u);
        std::string out;
        for (size_t i = 0; i < text.size(); ++i)
        {
            if (text[i] != '%' || i + 1 >= text.size())
            {
                out += text[i];
                continue;
            }
            size_t end = i + 1;
            while (end < text.size() && std::string_view("-+ #0123456789.lhz").find(text[end]) != std::string_view::npos)
                ++end;
            if (end >= text.size())
                break;
            std::string spec = text.substr(i, end - i);
            spec.erase(std::remove_if(spec.begin(), spec.end(), [](char c) { return c == 'l' || c == 'h' || c == 'z'; }),
                       spec.end());
            const char conversion = text[end];
            char buffer[256];
            switch (conversion)
            {
            case '%':
                out += '%';
                break;
            case 's':
                out += memory.readString(argument(), 512u);
                break;
            case 'c':
                out += static_cast<char>(argument() & 0xFFu);
                break;
            case 'd':
            case 'i':
                std::snprintf(buffer, sizeof(buffer), (spec + 'd').c_str(), static_cast<int32_t>(argument()));
                out += buffer;
                break;
            case 'u':
            case 'x':
            case 'X':
            case 'o':
                std::snprintf(buffer, sizeof(buffer), (spec + conversion).c_str(), static_cast<unsigned>(argument()));
                out += buffer;
                break;
            case 'p':
                std::snprintf(buffer, sizeof(buffer), "0x%08x", static_cast<unsigned>(argument()));
                out += buffer;
                break;
            default:
                out += text.substr(i, end - i + 1);
                break;
            }
            i = end;
        }
        return out;
    }

    IopStdio::IopStdio(IopHost &host, IopMemory &memory) noexcept
        : m_host(host), m_memory(memory)
    {
    }

    bool IopStdio::dispatchImport(uint16_t ordinal, IopCpuState &cpu)
    {
        const uint32_t a0 = cpu.gpr[4];
        const uint32_t a1 = cpu.gpr[5];
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };
        const auto logString = [&](std::string_view prefix, uint32_t address, uint32_t resultBias = 0u)
        {
            const std::string text = m_memory.readString(address, 2048u);
            m_host.log(LogLevel::Info, std::string(prefix) + text);
            setV0(static_cast<uint32_t>(text.size()) + resultBias);
        };

        switch (ordinal)
        {
        case 4: // printf
        {
            const std::string text = format(m_memory, cpu, 0u);
            m_host.log(LogLevel::Info, "[IOP printf] " + text);
            setV0(static_cast<uint32_t>(text.size()));
            return true;
        }
        case 5: // getchar
        case 10:
            setV0(0xFFFFFFFFu);
            return true;
        case 6: // putchar
            m_host.log(LogLevel::Info, std::string("[IOP putchar] ") + static_cast<char>(a0 & 0xFFu));
            setV0(a0 & 0xFFu);
            return true;
        case 7: // puts
            logString("[IOP puts] ", a0, 1u);
            return true;
        case 8: // gets
        case 13:
            setV0(0u);
            return true;
        case 9: // fdprintf
            logString("[IOP fdprintf] ", a1);
            return true;
        case 11:
            setV0(a0 & 0xFFu);
            return true;
        case 12: // fdputs
            logString("[IOP fdputs] ", a0);
            return true;
        case 14: // vfdprintf
            logString("[IOP vfdprintf] ", a1);
            return true;
        default:
            return false;
        }
    }
}
