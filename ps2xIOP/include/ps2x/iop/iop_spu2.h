#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace ps2x::iop
{
    // A host-side SPU2 (the PS2's sound chip). A host that has one hands it
    // to the IOP through IopHost::spu2(); the IOP then sends it every access
    // to the chip's registers (0x1F900000-0x1F9007FF) and every transfer
    // started on its two DMA channels (IOP channel 4 for core 0, channel 7
    // for core 1). Without one the registers are plain memory and transfers
    // complete at once, as before.
    //
    // The device may run on its own thread (the audio thread, at the real
    // sample rate): the IOP calls it from the EE thread, so it locks itself.
    class IopSpu2
    {
    public:
        virtual ~IopSpu2() = default;

        // offset is from 0x1F900000, even, below 0x800.
        virtual uint16_t readRegister(uint32_t offset) = 0;
        virtual void writeRegister(uint32_t offset, uint16_t value) = 0;

        // CHCR started a transfer on a core's channel: madr and bcr are the
        // channel's registers, ram is IOP RAM. A manual transfer (to or from
        // sound RAM at the core's TSA) is done before this returns, and the
        // IOP raises its interrupt as for any DMA: return false. An AutoDMA
        // transfer (ADMAS set for the core) plays out at the chip's rate:
        // return true, and the transfer ends when completedTransfers()
        // reports it.
        virtual bool startTransfer(int core, uint32_t madr, uint32_t bcr, uint32_t chcr, std::span<uint8_t> ram) = 0;
        // An AutoDMA transfer in progress, and where it has got to (MADR).
        virtual bool transferActive(int core) const = 0;
        virtual uint32_t transferAddress(int core) const = 0;
        // Cores whose AutoDMA transfer ended since the last call (bit 0 core
        // 0, bit 1 core 1): the IOP clears CHCR.STR and raises the channel's
        // interrupt.
        virtual uint32_t completedTransfers() = 0;
    };
}
