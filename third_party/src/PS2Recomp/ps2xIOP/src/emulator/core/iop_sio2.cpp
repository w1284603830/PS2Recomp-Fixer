// [DoD] IOP SIO2 + DualShock 2, following PCSX2's pcsx2/SIO/Sio2.cpp and SIO/Pad/PadDualshock2.cpp (GPL-3.0+).

#include "iop_sio2.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <cstdlib>
#include <string>

namespace ps2x::iop
{
    void (*g_dodPadRumbleOutput)(int port, uint8_t large, uint8_t small) = nullptr;
    bool (*g_dodPadStateProvider)(int port, uint8_t *data32) = nullptr;
    // Private runner bridge: only normal input polls consume retained presses.
    bool (*g_dodPadPollStateProvider)(int port, uint8_t *data32) = nullptr;
}

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kCmdStatDisconnected = 0x1D100u;
        constexpr uint32_t kCmdStatNoDevicesMissing = 0x1000u;
        constexpr uint32_t kCmdStatPort1Missing = 0x1D000u;
        constexpr uint32_t kCmdStatPort2Missing = 0x2D000u;
        constexpr uint32_t kCmdStatOnePortOpen = 0x100u;
        constexpr uint32_t kCmdStatTwoPortsOpen = 0x200u;

        constexpr uint8_t kModeDigital = 0x41u;
        constexpr uint8_t kModeAnalog = 0x73u;
        constexpr uint8_t kModeDualShock2 = 0x79u;
        constexpr uint8_t kModeConfig = 0xF3u;

        inline bool pressed(uint32_t buttons, unsigned bit)
        {
            return (buttons & (1u << bit)) == 0u;
        }
    }

    IopSio2::~IopSio2() { flushMemoryCards(); }

    bool IopSio2::configureMemoryCard(int slot, const std::filesystem::path &path)
    {
        if (slot < 0 || slot >= 2) return false;
        auto &s = m_cards[slot];
        std::lock_guard lock(s.mutex);
        s.configured = true;
        s.address = 0;
        s.term = 0x55;
        return path.empty() ? s.card.close() : s.card.open(path);
    }

    bool IopSio2::clearMemoryCard(int slot) { return configureMemoryCard(slot, {}); }

    void IopSio2::loadConfiguredMemoryCards()
    {
        for (size_t i = 0; i < m_cards.size(); ++i)
        {
            auto &s = m_cards[i];
            std::lock_guard lock(s.mutex);
            if (s.configured) continue;
#ifdef _WIN32
            const auto *path = _wgetenv(i ? L"PS2_SIO2_MC1" : L"PS2_SIO2_MC0");
#else
            const auto *path = std::getenv(i ? "PS2_SIO2_MC1" : "PS2_SIO2_MC0");
#endif
            if (path && *path)
            {
                s.configured = true; // Keep the mount (or a busy-slot result) across boot resets.
                s.card.open(path);
            }
        }
    }

    void IopSio2::flushMemoryCards(bool hurry)
    {
        for (auto &s : m_cards) s.card.flush(hurry);
    }

    void IopSio2::tickMemoryCardFlush()
    {
        for (auto &s : m_cards) s.card.tick();
    }

    void IopSio2::saveMemoryCardsAfterCrash()
    {
        for (auto &s : m_cards) s.card.saveAfterCrash();
    }

    void IopSio2::reset()
    {
        flushMemoryCards();
        loadConfiguredMemoryCards();
        for (int i = 0; i < 2; ++i)
        {
            if (g_dodPadRumbleOutput) g_dodPadRumbleOutput(i, 0, 0);
            m_pads[i] = Pad{};
            std::lock_guard lock(m_cards[i].mutex);
            m_cards[i].term = 0x55;
            m_cards[i].address = 0;
        }
        std::fill(std::begin(m_cmdQueue), std::end(m_cmdQueue), 0u);
        std::fill(std::begin(m_portCtrl), std::end(m_portCtrl), 0u);
        softReset();
        m_fifoOut.clear();
        m_replyLengths.clear();
        m_port = 0;
        m_ctrl = 0x3BC;
        m_cmdStat = kCmdStatDisconnected;
        m_portStat = 0xF;
        m_fifoStat = m_iStat = 0;
        m_irqPending = false;
    }

    void IopSio2::softReset()
    {
        m_queueRead = false;
        m_queuePosition = 0;
        m_commandLength = 0;
        m_dmaBlockSize = 0;
        m_queueComplete = false;
        m_fifoIn.clear();
        m_cmdStat = 0;
    }

    uint32_t IopSio2::read32(uint32_t phys)
    {
        const uint32_t off = phys - 0x1F808200u;
        if (off < 0x40u)
            return m_cmdQueue[off / 4u];
        if (off < 0x60u)
            return m_portCtrl[(off - 0x40u) / 4u];
        switch (off)
        {
        case 0x64u:
            return popOut();
        case 0x68u:
            return m_ctrl;
        case 0x6Cu:
            return m_cmdStat;
        case 0x70u:
            return m_portStat;
        case 0x74u:
            return m_fifoStat;
        case 0x80u:
            return m_iStat;
        default:
            return 0u;
        }
    }

    void IopSio2::write32(uint32_t phys, uint32_t value)
    {
        const uint32_t off = phys - 0x1F808200u;
        if (off < 0x40u)
        {
            m_cmdQueue[off / 4u] = value;
            if (off == 0u)
                softReset();
            return;
        }
        if (off < 0x60u)
        {
            m_portCtrl[(off - 0x40u) / 4u] = value;
            return;
        }
        switch (off)
        {
        case 0x60u:
            m_dmaBlockSize = 0; // FIFO writes use the descriptor length, even after channel 11.
            pushIn(static_cast<uint8_t>(value));
            break;
        case 0x68u:
            m_ctrl = value;
            if ((value & 0x0Cu) == 0x0Cu)
            {
                softReset();
                m_fifoOut.clear();
                m_replyLengths.clear();
            }
            if (value & 1u)
            {
                if (!m_iStat)
                    m_irqPending = true;
                m_iStat |= 1u;
            }
            break;
        case 0x80u:
            m_iStat &= ~value;
            break;
        default:
            break;
        }
    }

    void IopSio2::dmaIn(const uint8_t *data, size_t bytes, uint32_t blockBytes)
    {
        // New channel 11 transfers reuse SEND3[0] even without a CTRL reset.
        // Within one DMA, successive blocks advance to successive descriptors.
        if (m_queuePosition >= 16 || m_queueComplete ||
            (!m_queueRead && m_queuePosition && (m_dmaBlockSize || !(m_cmdQueue[m_queuePosition] & 0x3FF00u))))
            softReset();
        m_dmaBlockSize = blockBytes;
        for (size_t i = 0; i < bytes; ++i)
            pushIn(data[i]);
    }

    uint8_t IopSio2::popOut()
    {
        if (m_fifoOut.empty()) return 0xFF;
        const auto value = m_fifoOut.front();
        m_fifoOut.pop_front();
        if (--m_replyLengths.front() == 0) m_replyLengths.pop_front();
        return value;
    }

    void IopSio2::dmaOut(uint8_t *data, size_t bytes, uint32_t blockBytes)
    {
        // Channels 11 and 12 can have different BCRs. Each reply occupies one
        // channel 12 block; input padding is never part of a card reply.
        // The two-argument API drains wire bytes contiguously, as FIFO reads do.
        const size_t stride = blockBytes;
        for (size_t offset = 0; offset < bytes; )
        {
            if (!stride || m_replyLengths.empty())
            {
                data[offset++] = popOut();
                continue;
            }
            const size_t block = std::min(stride, bytes - offset);
            const auto length = m_replyLengths.front();
            const auto copied = std::min(block, length);
            for (size_t i = 0; i < copied; ++i) data[offset + i] = popOut();
            if (block == stride)
                for (size_t i = copied; i < length; ++i) popOut();
            std::fill_n(data + offset + copied, block - copied, uint8_t{0});
            offset += block;
        }
    }

    bool IopSio2::takeInterrupt()
    {
        const bool pending = m_irqPending;
        m_irqPending = false;
        return pending;
    }

    void IopSio2::pushIn(uint8_t value)
    {
        if (!m_queueRead)
        {
            if (m_queuePosition >= 16u)
                return;
            const uint32_t cmd = m_cmdQueue[m_queuePosition];
            const uint32_t rawPort = cmd & 3u;
            m_port = static_cast<int>(rawPort);
            m_commandLength = (cmd >> 8) & 0x3FFu;
            m_queueRead = true;
            if (m_commandLength == 0u)
                m_queueComplete = true;
            m_fifoIn.clear();
        }
        if (m_queueComplete)
            return;

        m_fifoIn.push_back(value);
        if ((m_fifoIn.size() == m_commandLength && m_dmaBlockSize == 0u) ||
            (m_dmaBlockSize != 0u && m_fifoIn.size() == m_dmaBlockSize))
        {
            m_queueRead = false;
            ++m_queuePosition;
            const auto before = m_fifoOut.size();
            runCommand();
            const auto length = m_fifoOut.size() - before;
            if (length) m_replyLengths.push_back(length);
        }
    }

    void IopSio2::runCommand()
    {
        static const bool logPad = [] {
            const char *p = std::getenv("PS2_PAD_LOG");
            return p && *p && std::strcmp(p, "0") != 0;
        }();
        const bool trace = m_logged[m_port] < 40u || (logPad && m_fifoIn.front() == 1 &&
                           m_fifoIn.size() > 1 && m_fifoIn[1] != 0x42);
        const size_t outBefore = m_fifoOut.size();
        std::string inText;
        if (trace)
        {
            for (uint8_t b : m_fifoIn)
            {
                char hex[4];
                std::snprintf(hex, sizeof(hex), "%02X ", b);
                inText += hex;
            }
        }
        struct LogOnExit
        {
            IopSio2 &self;
            size_t outBefore;
            const std::string &inText;
            bool trace;
            ~LogOnExit()
            {
                if (!trace)
                    return;
                ++self.m_logged[self.m_port];
                std::string outText;
                for (size_t i = outBefore; i < self.m_fifoOut.size() && i < outBefore + 24u; ++i)
                {
                    char hex[4];
                    std::snprintf(hex, sizeof(hex), "%02X ", self.m_fifoOut[i]);
                    outText += hex;
                }
                std::fprintf(stderr, "[sio2] port %d in: %s-> out: %s stat=%05X\n", self.m_port, inText.c_str(), outText.c_str(),
                             self.m_cmdStat);
            }
        } logOnExit{*this, outBefore, inText, trace};

        const uint8_t mode = m_fifoIn.front();
        m_fifoIn.pop_front();

        auto markPortOpened = [this]()
        {
            if (m_cmdStat & kCmdStatOnePortOpen)
            {
                m_cmdStat &= ~kCmdStatOnePortOpen;
                m_cmdStat |= kCmdStatTwoPortsOpen;
            }
            else
            {
                m_cmdStat |= kCmdStatOnePortOpen;
            }
            m_cmdStat |= kCmdStatNoDevicesMissing;
        };
        auto answerNothing = [this]()
        {
            m_fifoOut.push_back(0xFFu);
            while (!m_fifoIn.empty())
            {
                m_fifoIn.pop_front();
                m_fifoOut.push_back(0xFFu);
            }
        };

        switch (mode)
        {
        case 0x01: // pad
        {
            if (m_port >= 2)
            {
                m_cmdStat = kCmdStatDisconnected;
                answerNothing();
                break;
            }
            Pad &pad = m_pads[m_port];
            const bool normalPoll = !pad.inConfig &&
                                    (pad.mode == kModeDigital || pad.mode == kModeAnalog || pad.mode == kModeDualShock2) &&
                                    m_commandLength >= 5u && m_fifoIn.size() >= 4u && m_fifoIn.front() == 0x42u;
            const auto provider = normalPoll && g_dodPadPollStateProvider ? g_dodPadPollStateProvider : g_dodPadStateProvider;
            const bool present = provider && provider(m_port, pad.state);
            if (!present)
            {
                pad = Pad{};
                if (g_dodPadRumbleOutput) g_dodPadRumbleOutput(m_port, 0, 0);
                if (m_port == 0) markPortOpened();
                m_cmdStat |= (m_port == 0) ? kCmdStatPort1Missing : kCmdStatPort2Missing;
                answerNothing();
                break;
            }
            markPortOpened();
            const size_t replyStart = m_fifoOut.size();
            m_fifoOut.push_back(0xFFu);
            pad.received = 1u;
            pad.command = 0u;
            pad.largeMotor = pad.smallMotor = 0;
            while (!m_fifoIn.empty())
            {
                const uint8_t commandByte = m_fifoIn.front();
                m_fifoIn.pop_front();
                m_fifoOut.push_back(padByte(pad, commandByte));
            }
            if (g_dodPadRumbleOutput && (normalPoll || pad.command == 0x4D || pad.command == 0x44))
                g_dodPadRumbleOutput(m_port, normalPoll ? pad.largeMotor : 0, normalPoll ? pad.smallMotor : 0);
            if (normalPoll)
            {
                // Trace the actual wire reply, after the pending press has
                // been sampled, rather than merely tracing a provider read.
                static const bool tracePad = std::getenv("DOD_PAD_TRACE") != nullptr;
                auto &pollSequence = m_pollSequence[m_port];
                auto &traceCount = m_traceCount[m_port];
                auto &lastButtons = m_lastButtons[m_port];
                auto &lastMode = m_lastMode[m_port];
                ++pollSequence;
                const uint16_t buttons = static_cast<uint16_t>(m_fifoOut[replyStart + 3u] |
                                                               (m_fifoOut[replyStart + 4u] << 8));
                const int replyMode = m_fifoOut[replyStart + 1u];
                if ((tracePad || logPad) && traceCount < 1024u && (lastButtons != buttons || lastMode != replyMode))
                {
                    const bool hasPressure = replyMode == kModeDualShock2 && m_commandLength >= 21u &&
                                             m_fifoOut.size() - replyStart >= 21u;
                    std::fprintf(stderr, "[pad] sio2 poll=%llu port=%d mode=%02X buttons=%04X length=%u pressure_circle=%d pressure_cross=%d\n",
                                 static_cast<unsigned long long>(pollSequence), m_port, static_cast<unsigned>(replyMode),
                                 static_cast<unsigned>(buttons), m_commandLength,
                                 hasPressure ? m_fifoOut[replyStart + 14u] : -1,
                                 hasPressure ? m_fifoOut[replyStart + 15u] : -1);
                    lastButtons = buttons;
                    lastMode = replyMode;
                    ++traceCount;
                }
            }
            break;
        }
        case 0x21: // multitap: none
            markPortOpened();
            m_cmdStat |= kCmdStatPort1Missing;
            answerNothing();
            break;
        case 0x81:
        {
            loadConfiguredMemoryCards();
            auto &slot = m_cards[m_port & 1];
            std::lock_guard lock(slot.mutex);
            if (!slot.card.present())
            {
                m_cmdStat = kCmdStatDisconnected;
                answerNothing();
                break;
            }
            markPortOpened();
            const uint32_t cmd = m_cmdQueue[m_queuePosition - 1];
            const uint32_t outLength = (cmd >> 18) & 0x1FFu;
            cardCommand(slot, outLength ? outLength : m_commandLength);
            break;
        }
        default: // infrared or unknown device
            m_cmdStat = kCmdStatDisconnected;
            answerNothing();
            break;
        }
    }

    void IopSio2::cardCommand(CardSlot &slot, size_t length)
    {
        using namespace mc_card;
        const size_t start = m_fifoOut.size();
        m_fifoOut.insert(m_fifoOut.end(), length, 0xFF);
        auto put = [&](size_t i, uint8_t v) { if (i < length) m_fifoOut[start + i] = v; };
        // The device byte has already been consumed. Ignore unused DMA block padding.
        const size_t input = std::min<size_t>(m_commandLength - 1u, m_fifoIn.size());
        auto ack = [&] {
            for (size_t i = 2; i + 2 < length; ++i) put(i, 0);
            if (length >= 2) put(length - 2, 0x2B);
            if (length) put(length - 1, slot.term);
        };
        if (!input) return;
        switch (m_fifoIn[0])
        {
        case 0x21: case 0x22: case 0x23:
            if (input >= 5)
            {
                uint32_t page = 0;
                for (unsigned i = 0; i < 4; ++i) page |= uint32_t{m_fifoIn[1 + i]} << (8 * i);
                slot.address = size_t{std::min(page, kPages - 1)} * kPageBytes;
            }
            ack();
            break;
        case 0x26:
        {
            constexpr uint8_t spec[] = {0, 2, kBlockPages, 0, 0, 0x40, 0, 0};
            uint8_t sum = 0;
            put(2, 0x2B);
            for (size_t i = 0; i < sizeof(spec); ++i) { put(3 + i, spec[i]); sum ^= spec[i]; }
            put(11, sum);
            put(12, slot.term);
            break;
        }
        case 0x27:
            ack(); // echo the old terminator
            if (input >= 2) slot.term = m_fifoIn[1];
            break;
        case 0x28:
            put(2, 0x2B); put(3, slot.term); put(4, 0x55);
            break;
        case 0x42:
        {
            if (input >= 2)
            {
                const size_t count = std::min<size_t>(m_fifoIn[1], input - 2);
                std::array<uint8_t, 255> payload;
                std::copy_n(m_fifoIn.begin() + 2, count, payload.begin());
                slot.address += slot.card.writeBytes(slot.address, payload.data(), count);
            }
            ack();
            if (length >= 2) put(length - 2, 0);
            put(2, 0x2B); put(3, slot.term);
            break;
        }
        case 0x43:
        {
            const size_t count = input >= 2 ? m_fifoIn[1] : 0;
            std::array<uint8_t, 255> payload;
            std::fill_n(payload.begin(), count, uint8_t{0xFF});
            slot.address += slot.card.readBytes(slot.address, payload.data(), count);
            put(2, 0x2B); put(3, slot.term);
            uint8_t sum = 0;
            for (size_t i = 0; i < count; ++i) { put(4 + i, payload[i]); sum ^= payload[i]; }
            put(4 + count, sum); put(5 + count, slot.term);
            break;
        }
        case 0x82:
            slot.card.eraseBlock(static_cast<uint32_t>(slot.address / kPageBytes));
            ack();
            break;
        case 0x81:
        default:
            ack();
            break;
        }
    }

    uint8_t IopSio2::padByte(Pad &pad, uint8_t commandByte)
    {
        const uint32_t n = pad.received++;
        if (n == 0u)
            return 0x00u;
        if (n == 1u)
        {
            pad.command = commandByte;
            return pad.inConfig ? kModeConfig : pad.mode;
        }
        if (n == 2u)
            return 0x5Au;

        const uint32_t buttons = (static_cast<uint32_t>(pad.state[2]) << 8) | pad.state[3];
        switch (pad.command)
        {
        case 0x40: // mystery
            return n == 5u ? 0x02u : (n == 8u ? 0x5Au : 0x00u);
        case 0x41: // button query
            if (pad.mode == kModeDualShock2 || pad.mode == kModeAnalog)
            {
                if (n == 3u || n == 4u)
                    return 0xFFu;
                if (n == 5u)
                    return 0x03u;
                if (n == 8u)
                    return 0x5Au;
            }
            return 0x00u;
        case 0x42: // poll
            if (!pad.inConfig && n >= 3u && n <= 8u && n < m_commandLength)
            {
                if (pad.motorMap[n - 3u] == 0u) pad.smallMotor = commandByte & 1u;
                if (pad.motorMap[n - 3u] == 1u) pad.largeMotor = commandByte;
            }
            switch (n)
            {
            case 3: return static_cast<uint8_t>(buttons >> 8);
            case 4: return static_cast<uint8_t>(buttons);
            case 5: return pad.state[4]; // right stick X
            case 6: return pad.state[5]; // right stick Y
            case 7: return pad.state[6]; // left stick X
            case 8: return pad.state[7]; // left stick Y
            case 9: case 10: case 11: case 12: case 13: case 14:
            case 15: case 16: case 17: case 18: case 19: case 20:
            {
                constexpr unsigned bits[] = {13,15,12,14,4,5,6,7,2,3,0,1};
                const auto pressure = pad.state[n - 1];
                return pressed(buttons, bits[n - 9]) ? (pressure ? pressure : 0xFFu) : 0u;
            }
            default: return 0x00u;
            }
        case 0x43: // enter / leave config mode
            if (n == 3u)
                pad.inConfig = commandByte != 0u;
            return 0x00u;
        case 0x44: // mode switch
            if (n == 3u)
            {
                pad.analogLight = commandByte != 0u;
                pad.mode = pad.analogLight ? kModeAnalog : kModeDigital;
            }
            else if (n == 4u)
            {
                pad.analogLocked = commandByte == 0x03u;
            }
            return 0x00u;
        case 0x45: // status info
            switch (n)
            {
            case 3: return 0x03u; // standard controller
            case 4: return 0x02u;
            case 5: return pad.analogLight ? 1u : 0u;
            case 6: return 0x02u;
            case 7: return 0x01u;
            default: return 0x00u;
            }
        case 0x46: // constant 1
            switch (n)
            {
            case 3:
                pad.commandStage = commandByte != 0u;
                return 0x00u;
            case 5: return 0x01u;
            case 6: return pad.commandStage ? 0x01u : 0x02u;
            case 7: return pad.commandStage ? 0x01u : 0x00u;
            case 8: return pad.commandStage ? 0x14u : 0x0Au;
            default: return 0x00u;
            }
        case 0x47: // constant 2
            return n == 5u ? 0x02u : (n == 7u ? 0x01u : 0x00u);
        case 0x4C: // constant 3
            if (n == 3u)
            {
                pad.commandStage = commandByte != 0u;
                return 0x00u;
            }
            return n == 6u ? (pad.commandStage ? 0x07u : 0x04u) : 0x00u;
        case 0x4D: // Six poll-payload actuator slots: 0=small, 1=large, FF=unused.
            if (n >= 3u && n <= 8u && n < m_commandLength)
            {
                const uint8_t old = pad.motorMap[n - 3u];
                pad.motorMap[n - 3u] = commandByte;
                return old;
            }
            return 0xFFu;
        case 0x4F: // response bytes (analog / pressure)
            if (n == 3u)
                pad.responseBytes = commandByte;
            else if (n == 4u)
                pad.responseBytes |= static_cast<uint32_t>(commandByte) << 8;
            else if (n == 5u)
            {
                pad.responseBytes |= static_cast<uint32_t>(commandByte) << 16;
                if (pad.responseBytes == 0x3Fu)
                {
                    pad.analogLight = true;
                    pad.mode = kModeAnalog;
                }
                else if (pad.responseBytes == 0x3FFFFu)
                {
                    pad.analogLight = true;
                    pad.mode = kModeDualShock2;
                }
                else
                {
                    pad.analogLight = false;
                    pad.mode = kModeDigital;
                }
            }
            else if (n == 8u)
                return 0x5Au;
            return 0x00u;
        default:
            return 0x00u;
        }
    }
}
