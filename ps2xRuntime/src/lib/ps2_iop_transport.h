#pragma once

#include "ps2_runtime.h"
#include "ps2_iop_host.h"
#include "ps2x/iop/iop_subsystem.h"

#include <filesystem>
#include <utility>

class PS2IopTransport
{
public:
    [[nodiscard]] static ps2x::iop::RpcAbi selectRpcAbi(
        const PS2Runtime *runtime,
        const ps2x::iop::RpcAbiRequest &request)
    {
        return runtime
                   ? runtime->selectIopRpcAbi(request)
                   : ps2x::iop::RpcAbi::RuntimeDefault;
    }

    [[nodiscard]] static ps2x::iop::RpcResult handleRpc(
        PS2Runtime *runtime,
        uint8_t *rdram,
        R5900Context *context,
        ps2x::iop::RpcRequest request)
    {
        return runtime
                   ? runtime->handleIopRpc(rdram, context, std::move(request))
                   : ps2x::iop::RpcResult{};
    }

    [[nodiscard]] static bool canBindRpc(const PS2Runtime *runtime, uint32_t sid)
    {
        return !runtime || runtime->canBindIopRpc(sid);
    }

    // True only when an IRX running in the emulated IOP serves the SID (an HLE route does not count).
    [[nodiscard]] static bool hasEmulatedRpcServer(const PS2Runtime *runtime, uint32_t sid)
    {
        return runtime && runtime->m_iopSubsystem->hasEmulatedRpcServer(sid);
    }

    static void notifyTransfer(
        PS2Runtime *runtime,
        uint8_t *rdram,
        const ps2x::iop::SifTransfer &transfer)
    {
        if (runtime)
        {
            runtime->notifyIopSifTransfer(rdram, transfer);
        }
    }

    [[nodiscard]] static bool findDiscSector(PS2Runtime *runtime,
                                             const std::filesystem::path &hostFile,
                                             uint32_t &sector)
    {
        if (!runtime)
        {
            return false;
        }
        auto scope = runtime->m_iopHost->enterCall(nullptr);
        return runtime->m_iopSubsystem->findDiscSector(hostFile, sector);
    }

    static void reset(PS2Runtime *runtime)
    {
        if (runtime)
        {
            runtime->resetIop();
        }
    }
};
