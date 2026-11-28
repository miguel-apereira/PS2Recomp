#include "ps2_host_files.h"

#include <mutex>

namespace ps2x
{
    namespace
    {
        std::mutex g_overlayMutex;
        std::shared_ptr<HostFileOverlay> g_overlay;
    }

    void setHostFileOverlay(std::shared_ptr<HostFileOverlay> overlay)
    {
        std::lock_guard<std::mutex> lock(g_overlayMutex);
        g_overlay = std::move(overlay);
    }

    std::shared_ptr<HostFileOverlay> hostFileOverlay()
    {
        std::lock_guard<std::mutex> lock(g_overlayMutex);
        return g_overlay;
    }

    bool readOverlayFile(const std::filesystem::path &path, std::vector<uint8_t> &bytes, bool &served)
    {
        served = false;
        const std::shared_ptr<HostFileOverlay> overlay = hostFileOverlay();
        uint64_t size = 0u;
        if (!overlay || !overlay->fileSize(path, size))
            return false;
        served = true;
        if (size > (uint64_t{1} << 31))
            return false;
        bytes.resize(static_cast<size_t>(size));
        return size == 0u || overlay->readFile(path, 0u, bytes.data(), bytes.size());
    }
}
