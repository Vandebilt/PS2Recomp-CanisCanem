#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>

namespace ps2x::iop
{
    class IopHost;
}

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopKernel;
    class IopMemory;

    class IopCdvd
    {
    public:
        struct CompletionCallback
        {
            uint32_t address = 0u;
            uint32_t gp = 0u;
            uint32_t reason = 0u;
        };

        IopCdvd(IopHost &host, IopMemory &memory, IopKernel &kernel);
        ~IopCdvd();

        IopCdvd(const IopCdvd &) = delete;
        IopCdvd &operator=(const IopCdvd &) = delete;

        void reset() noexcept;

        [[nodiscard]] bool dispatchImport(uint16_t ordinal, IopCpuState &cpu);
        [[nodiscard]] std::optional<CompletionCallback> takeCompletionCallback() noexcept;
        // The sector this drive numbers a file under the CD root with. False when the file is
        // unknown, or when a disc image supplies the numbering instead.
        [[nodiscard]] bool findSectorForHostFile(const std::filesystem::path &hostFile, uint32_t &sector);

    private:
        class Impl;
        std::unique_ptr<Impl> m_impl;
    };
}
