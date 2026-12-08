#pragma once

#include "ps2x/iop/iop_types.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ps2x::iop
{
    enum class HostPathKind : uint32_t
    {
        ElfDirectory = 0,
        CdRoot = 1,
        CdImage = 2,
        HostRoot = 3,
        MemoryCardRoot = 4,
    };

    enum class LogLevel : uint32_t
    {
        Debug = 0,
        Info = 1,
        Warning = 2,
        Error = 3,
    };

    enum class MemoryCardOperation : uint32_t
    {
        Init,
        GetInfo,
        Open,
        Close,
        Seek,
        Read,
        Write,
        Flush,
        Chdir,
        GetDir,
        SetFileInfo,
        Delete,
        Format,
        Unformat,
        Mkdir,
    };

    struct MemoryCardRequest
    {
        MemoryCardOperation operation = MemoryCardOperation::Init;
        // The fifth argument is carried in $t0 by the EE n32 ABI
        std::array<uint32_t, 5> arguments{};
    };

    class Ps2DiscImage;

    class IopHost
    {
    public:
        virtual ~IopHost() = default;

        virtual bool readGuest(uint32_t address, void *destination, size_t size) const = 0;
        virtual bool writeGuest(uint32_t address, const void *source, size_t size) = 0;
        virtual bool zeroGuest(uint32_t address, size_t size) = 0;
        virtual bool normalizeGuestAddress(uint32_t address, uint32_t &normalized) const = 0;

        // IOP RAM is a distinct address space from the EE guest. TODO remove this later
        virtual bool readIopMemory(uint32_t address, void *destination, size_t size) const
        {
            (void)address;
            (void)destination;
            (void)size;
            return false;
        }
        virtual bool writeIopMemory(uint32_t address, const void *source, size_t size)
        {
            (void)address;
            (void)source;
            (void)size;
            return false;
        }
        virtual bool zeroIopMemory(uint32_t address, size_t size)
        {
            (void)address;
            (void)size;
            return false;
        }
        virtual bool normalizeIopAddress(uint32_t address, uint32_t &normalized) const
        {
            (void)address;
            normalized = 0u;
            return false;
        }
        virtual uint32_t allocateIopHandle(IopHandleKind kind) = 0;
        virtual uint32_t allocateGuest(uint32_t size, uint32_t alignment) = 0;
        virtual void freeGuest(uint32_t address) = 0;

        virtual void audioCommand(uint32_t sid, uint32_t function, GuestBuffer send, GuestBuffer receive) = 0;
        // 48 kHz interleaved stereo produced by the emulated SPU2, delivered as IOP time advances.
        virtual void audioOutput(const int16_t *samples, size_t frames)
        {
            (void)samples;
            (void)frames;
        }

        virtual std::shared_ptr<Ps2DiscImage> sharedDiscImage() const { return nullptr; }
        virtual std::string hostPath(HostPathKind kind) const = 0;
        virtual std::string translateGuestPath(std::string_view path) const = 0;
        virtual uint64_t openHostFile(std::string_view path) = 0;
        virtual bool hostFileSize(uint64_t handle, uint64_t &size) const = 0;
        virtual bool readHostFile(uint64_t handle,
                                  uint64_t offset,
                                  void *destination,
                                  size_t size,
                                  size_t &bytesRead) = 0;
        virtual void closeHostFile(uint64_t handle) = 0;

        virtual int32_t memoryCard(const MemoryCardRequest &request) = 0;

        virtual bool hasGuestFunction(uint32_t address) const = 0;
        virtual bool invokeGuestFunction(uint64_t callToken,
                                         uint32_t address,
                                         uint32_t a0,
                                         uint32_t a1,
                                         uint32_t a2,
                                         uint32_t a3,
                                         uint32_t *resultAddress) = 0;

        // Deliver an IOP -> EE SIF command packet. The default keeps hosts
        // which do not emulate the EE command dispatcher source-compatible.
        virtual bool sendSifCommand(uint32_t commandId,
                                    const void *packet,
                                    size_t packetSize)
        {
            (void)commandId;
            (void)packet;
            (void)packetSize;
            return false;
        }

        // [DoD] IOP client -> EE server: look up an RPC server the EE registered (sceSifRegisterRpc) by SID.
        // server/buff/cbuff are EE addresses for the IOP's t_SifRpcClientData (server, buff, cbuff).
        virtual bool lookupEeRpcServer(uint32_t sid, uint32_t &server, uint32_t &buff, uint32_t &cbuff) const
        {
            (void)sid;
            server = buff = cbuff = 0u;
            return false;
        }

        // IOP client -> EE server RPC call (sceSifCallRpc, sifcmd ordinal 16).
        // Default keeps hosts that do not emulate EE-side RPC servers source-compatible.
        virtual bool callEeRpcServer(uint32_t serverAddr,
                                     uint32_t rpcNum,
                                     const void *sendData,
                                     size_t sendSize,
                                     void *recvData,
                                     size_t recvSize,
                                     size_t &replySize)
        {
            (void)serverAddr;
            (void)rpcNum;
            (void)sendData;
            (void)sendSize;
            (void)recvData;
            (void)recvSize;
            replySize = 0u;
            return false;
        }

        // [Fixer] The same call without waiting, for hosts whose EE runs on another thread. beginEeRpcCall queues it
        // and returns a token, or 0 when the host only has callEeRpcServer (the IOP then uses that). The IOP polls the
        // token between its threads: Pending, or Done with ok and the reply (the host then forgets the token). The
        // calling IOP thread sleeps meanwhile, so the IOP keeps running and the EE server may use it.
        enum class EeRpcPoll : uint8_t
        {
            Unknown,
            Pending,
            Done,
        };
        virtual uint64_t beginEeRpcCall(uint32_t serverAddr,
                                        uint32_t rpcNum,
                                        const void *sendData,
                                        size_t sendSize,
                                        size_t recvSize)
        {
            (void)serverAddr;
            (void)rpcNum;
            (void)sendData;
            (void)sendSize;
            (void)recvSize;
            return 0u;
        }
        virtual EeRpcPoll pollEeRpcCall(uint64_t token, bool &ok, std::vector<uint8_t> &reply)
        {
            (void)token;
            ok = false;
            reply.clear();
            return EeRpcPoll::Unknown;
        }
        // The IOP no longer wants the reply (IOP reset): a call not yet started never runs.
        virtual void forgetEeRpcCall(uint64_t token) { (void)token; }

        virtual void log(LogLevel level, std::string_view message) = 0;
    };
}
