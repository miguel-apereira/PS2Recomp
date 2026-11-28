#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

// Files the runtime reads from the host (the ELF, IOP modules loaded from
// cdrom0:, read-only files the guest opens) can come from somewhere other
// than the disk: a host may keep the game's data in its own container. When
// an overlay is set, every such read asks it first, with the host path the
// runtime resolved (for example <cdRoot>/MCMAN.IRX), and only falls back to
// the disk for paths it does not serve.
namespace ps2x
{
    class HostFileOverlay
    {
    public:
        virtual ~HostFileOverlay() = default;

        // True if path is served here; size is then its length in bytes.
        virtual bool fileSize(const std::filesystem::path &path, uint64_t &size) = 0;
        // Reads exactly bytes bytes at offset (within the file). Thread safe.
        virtual bool readFile(const std::filesystem::path &path, uint64_t offset, void *destination,
                              size_t bytes) = 0;
    };

    // Set before the runtime starts; null removes it.
    void setHostFileOverlay(std::shared_ptr<HostFileOverlay> overlay);
    std::shared_ptr<HostFileOverlay> hostFileOverlay();

    // A whole file from the overlay, if it serves the path. False if it does
    // not or the read fails (served is then true).
    bool readOverlayFile(const std::filesystem::path &path, std::vector<uint8_t> &bytes, bool &served);
}
