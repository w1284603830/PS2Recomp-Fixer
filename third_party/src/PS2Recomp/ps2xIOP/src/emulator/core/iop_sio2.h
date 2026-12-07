#pragma once

// IOP SIO2, DualShock 2 controllers and opt-in PS2 memory cards.
// Pad/register behavior follows PCSX2 (GPL-3.0+); card commands follow ps2tek.
#include "ps2x/iop/ps2_mc_card.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>

namespace ps2x::iop
{
    // Host pad state in libpad layout: data[2..3] buttons (active low: select,L3,R3,start,up,right,down,left /
    // L2,R2,L1,R1,triangle,circle,cross,square), data[4..7] rx, ry, lx, ly. Returns false when no pad is present.
    extern bool (*g_dodPadStateProvider)(int port, uint8_t *data32);
    extern bool (*g_dodPadPollStateProvider)(int port, uint8_t *data32);
    extern void (*g_dodPadRumbleOutput)(int port, uint8_t large, uint8_t small);
}

namespace ps2x::iop::detail
{
    class IopSio2
    {
    public:
        ~IopSio2();
        void reset();
        bool configureMemoryCard(int slot, const std::filesystem::path &path);
        bool clearMemoryCard(int slot);
        void loadConfiguredMemoryCards();
        void flushMemoryCards(bool hurry = false);
        void tickMemoryCardFlush();
        void saveMemoryCardsAfterCrash();
        bool handles(uint32_t phys) const { return phys >= 0x1F808200u && phys < 0x1F808288u; }
        uint32_t read32(uint32_t phys);
        void write32(uint32_t phys, uint32_t value);

        // IOP DMA 11 (SIO2in) / 12 (SIO2out)
        void dmaIn(const uint8_t *data, size_t bytes, uint32_t blockBytes);
        void dmaOut(uint8_t *data, size_t bytes, uint32_t blockBytes = 0);

        bool takeInterrupt();

    private:
        struct Pad
        {
            uint8_t mode = 0x41; // digital
            bool inConfig = false;
            bool analogLight = false;
            bool analogLocked = false;
            bool commandStage = false;
            uint32_t responseBytes = 0;
            uint8_t motorMap[6] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
            uint8_t largeMotor = 0, smallMotor = 0;
            uint8_t command = 0;
            uint32_t received = 0;
            uint8_t state[32] = {};
        };

        struct CardSlot
        {
            std::mutex mutex;
            mc_card::RawMemoryCard card;
            bool configured = false;
            size_t address = 0;
            uint8_t term = 0x55;
        };
        std::array<CardSlot, 2> m_cards;
        void cardCommand(CardSlot &slot, size_t length);
        uint8_t popOut();
        void softReset();
        void pushIn(uint8_t value);
        void runCommand();
        uint8_t padByte(Pad &pad, uint8_t commandByte);

        uint32_t m_cmdQueue[16] = {};
        uint32_t m_portCtrl[8] = {};
        uint32_t m_ctrl = 0x3BC;
        uint32_t m_cmdStat = 0x1D100;
        uint32_t m_portStat = 0xF;
        uint32_t m_fifoStat = 0;
        uint32_t m_iStat = 0;
        bool m_irqPending = false;

        bool m_queueRead = false;
        size_t m_queuePosition = 0;
        uint32_t m_commandLength = 0;
        uint32_t m_dmaBlockSize = 0;
        bool m_queueComplete = false;
        int m_port = 0;
        std::deque<uint8_t> m_fifoIn;
        std::deque<uint8_t> m_fifoOut;
        std::deque<size_t> m_replyLengths;
        Pad m_pads[2];
        unsigned m_logged[4]{};
        unsigned m_traceCount[2]{};
        int m_lastButtons[2]{-1, -1}, m_lastMode[2]{-1, -1};
        uint64_t m_pollSequence[2]{};
    };
}
