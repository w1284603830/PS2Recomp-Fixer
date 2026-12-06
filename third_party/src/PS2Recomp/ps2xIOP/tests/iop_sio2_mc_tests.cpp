#include "iop_compat_test_support.h"
#include "sio2_card_fixture.h"
#include "emulator/core/iop_sio2.h"

namespace
{
    using namespace sio2_test;
    using namespace ps2x::iop;
    constexpr uint32_t base = 0x10000, reg = 0x1F808200, inStride = 144, outStride = 20;
    constexpr uint32_t input1 = 0x1800, input2 = 0x2400;
    constexpr uint32_t output1 = 0x3000, output2 = 0x3200, output3 = 0x3300;
    constexpr uint32_t page = static_cast<uint32_t>(cluster(4) / mc::kPageDataBytes);

    // A guest module drives real MMIO stores and both dmacman imports. Its three
    // channel 11/12 transfers use 16, 4, and 4 descriptors without rewinding SEND3.
    class TransferModule
    {
    public:
        iop_test::Irx image{base, 0x3800};
        uint32_t pc = 0;
        void emit(uint32_t op) { image.words(pc, {op}); pc += 4; }
        void li(unsigned r, uint32_t value)
        {
            emit(0x3C000000u | r << 16 | (value >> 16));
            emit(0x34000000u | r << 21 | r << 16 | (value & 0xFFFF));
        }
        void regWrite(unsigned offset, uint32_t value)
        {
            li(25, reg);
            li(8, value);
            emit(0xAF280000u | offset); // sw t0,offset(t9)
        }
        void saveRegister(unsigned offset, uint32_t dest)
        {
            li(25, reg);
            emit(0x8F280000u | offset); // lw t0,offset(t9)
            emit(0);
            li(9, base + dest);
            emit(0xAD280000u); // sw t0,0(t1)
        }
        void packet(uint32_t buffer, unsigned index, int port, const Bytes &bytes, unsigned reply, bool writeDescriptor = true)
        {
            check(bytes.size() <= inStride && reply <= outStride, "fixture packet exceeds BCR");
            if (writeDescriptor)
                regWrite(4 * index, static_cast<uint32_t>(port | (bytes.size() << 8) | (reply << 18)));
            auto dst = image.bytes.begin() + 0x100 + buffer + index * inStride;
            std::fill_n(dst, inStride, 0xC9); // detect accidental use of DMA padding
            std::copy(bytes.begin(), bytes.end(), dst);
        }
        void dma(unsigned channel, uint32_t offset, unsigned words, unsigned blocks)
        {
            li(4, channel); li(5, base + offset); li(6, words); li(7, blocks);
            emit(0x0C000000u | ((base + 0x1014) >> 2)); emit(0); // dmac_request
            li(4, channel);
            emit(0x0C000000u | ((base + 0x101C) >> 2)); emit(0); // dmac_transfer
        }
        TransferModule()
        {
            image.words(0x1000, {0x41E00000,0,0x101,0x63616D64,0x006E616D, // "dmacman"
                                  0x03E00008,0x2400001C,0x03E00008,0x24000020,0,0});
            emit(0x27BDFFE0u); emit(0xAFBF001Cu);
            regWrite(0x68, 0x0C);
            Bytes pages[2];
            const auto raw = rawImage();
            for (int p = 0; p < 2; ++p)
            {
                pages[p].resize(mc::kPageBytes);
                std::copy_n(raw.data() + page * 512, 512, pages[p].data());
                std::memcpy(pages[p].data(), p ? "two!" : "one!", 4);
                mc::pageEcc(pages[p].data(), pages[p].data() + 512);
                packet(input1, p, p + 2, {0x81,0x22,static_cast<uint8_t>(page),0,0,0}, 8);
            }
            unsigned index = 2;
            for (size_t offset = 0; offset < mc::kPageBytes; offset += 128)
            {
                const auto n = std::min<size_t>(128, mc::kPageBytes - offset);
                for (int p = 0; p < 2; ++p)
                {
                    Bytes fragment{0x81,0x42,static_cast<uint8_t>(n)};
                    fragment.insert(fragment.end(), pages[p].begin() + offset, pages[p].begin() + offset + n);
                    packet(input1, index++, p, fragment, 8);
                }
            }
            for (int p = 0; p < 2; ++p)
                packet(input1, index++, p, {1,0x42,0,0,0,0,0,0,0}, 9);
            for (int p = 0; p < 2; ++p)
                packet(input1, index++, p + 2, {0x81,0x26}, 13);
            check(index == 16, "full queue");
            dma(11, input1, inStride / 4, 16);
            dma(12, output1, outStride / 4, 16);
            regWrite(0x68, 1);
            saveRegister(0x80, 0x3500);
            regWrite(0x80, 1);
            saveRegister(0x80, 0x3504);
            for (int p = 0; p < 2; ++p)
                packet(input2, p, p + 2, {0x81,0x23,static_cast<uint8_t>(page),0,0,0}, 8, false);
            for (int p = 0; p < 2; ++p)
                packet(input2, 2 + p, p, {0x81,0x43,4}, 10);
            regWrite(4 * 4, 0);
            for (auto dst : {output2, output3})
            {
                dma(11, input2, inStride / 4, 4);
                dma(12, dst, outStride / 4, 4);
            }
            saveRegister(0x6C, 0x3508);
            saveRegister(0x70, 0x350C);
            emit(0x8FBF001Cu); emit(0x27BD0020u); emit(0x03E00008); emit(0x24020001);
            check(pc < 0x1000, "module code fits before imports");
        }
    };

    void runTransfers(bool useTicks)
    {
        TempDir t;
        const auto a = t.path / "a.ps2", b = t.path / u8"卡 B.ps2";
        const auto seed = withSpare(rawImage());
        writeFile(a,seed); writeFile(b,seed);
        setEnv("PS2_SIO2_MC0", a); setEnv("PS2_SIO2_MC1", b);
        setEnv("PS2_MC_BACKUP","0");
        g_dodPadStateProvider = [](int p, uint8_t *data) {
            data[2] = 0xFF;
            data[3] = p ? 0xBF : 0xDF;
            return true;
        };
        iop_test::Host host;
        IopSubsystem system(host);
        // Host configuration uses the same locked slot as the environment path.
        check(system.clearMemoryCard(1) && system.configureMemoryCard(1, b), "host remount");
        TransferModule test;
        test.image.install(host);
        const auto started = system.loadModuleBuffer(0x1000);
        check(started.handled && started.startResult == 1, "synthetic module completed");
        auto ram = [&](uint32_t offset, size_t count) {
            Bytes data(count);
            check(system.readMemory(base + offset, data.data(), count), "read DMA result");
            return data;
        };
        for (unsigned p = 0; p < 2; ++p)
        {
            auto reply = ram(output1 + (12 + p) * outStride, 9);
            check(reply[0] == 255 && reply[1] == 0x41 && reply[2] == 0x5A &&
                  reply[3] == 0xFF && reply[4] == (p ? 0xBF : 0xDF), "distinct pad polls in DMA batch");
            reply = ram(output1 + (14 + p) * outStride, outStride);
            check(reply[2] == 0x2B && reply[11] == 0x52 && reply[12] == 0x55 && reply[13] == 0, "card reply and output BCR stride");
            for (auto dst : {output2, output3})
            {
                reply = ram(dst + (2 + p) * outStride, outStride);
                check(std::memcmp(reply.data()+4, p ? "two!" : "one!", 4) == 0 &&
                      reply[8] == (reply[4]^reply[5]^reply[6]^reply[7]) && reply[9] == 0x55, "DMA queue rewind and read XOR");
            }
        }
        check(ram(0x3500, 1)[0] == 1 && ram(0x3504, 1)[0] == 0, "CTRL interrupt set and W1C");
        check((ram(0x3508, 2)[1] & 0x10) && ram(0x350C, 1)[0] == 0x0F, "SIO2 port status registers");
        system.saveMemoryCardsAfterCrash();
        check(fs::exists(t.path / "a.crash.ps2") && fs::exists(t.path / u8"卡 B.crash.ps2"), "public crash hook");
        if (useTicks)
        {
            for (int i = 0; i < 49; ++i) system.tickMemoryCardFlush();
            check(readFile(a) == seed && readFile(b) == seed, "no early publication");
            system.tickMemoryCardFlush();
        }
        else system.shutdown();
        for (int p = 0; p < 2; ++p)
        {
            auto bytes = readFile(p ? b : a);
            check(mc::cardProblem(bytes.data(), bytes.size()).empty(), "wire-written page and spare ECC");
            mcfs::Card card(bytes.data(), bytes.size());
            std::string why;
            Bytes out;
            check(card.ok() && card.read("TOP", out, why) && out.size() == 4 &&
                  std::memcmp(out.data(), p ? "two!" : "one!", 4) == 0, "read guest-written file through mcfs");
            check(card.read("DIR/SAVE", out, why) && out == payload(), "other file intact");
        }
        system.shutdown();
        mc::RawMemoryCard reopened;
        check(reopened.open(b), "shutdown released card lock");
        g_dodPadStateProvider = nullptr;
    }
}

int main()
{
    const iop_test::Test tests[] = {
        {"guest SIO2 MMIO, DMA 11/12 queue reuse, two pads/cards, VBlank and mcfs", []{ runTransfers(true); }},
        {"dirty subsystem shutdown publishes both images and releases ownership", []{ runTransfers(false); }},
    };
    return iop_test::run(tests);
}
