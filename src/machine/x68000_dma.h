#pragma once

#include "cpu/m68000.h"

namespace ace68k {

class X68000Dma {
public:
    static constexpr unsigned floppyChannel = 0;
    static constexpr unsigned hardDiskChannel = 1;
    static constexpr unsigned adpcmChannel = 3;

    std::uint8_t read(unsigned offset) const;
    void write(unsigned offset, std::uint8_t value);
    bool service(CpuBus& bus, unsigned index, bool drq);
    bool acceptsRequest(unsigned index) const;
    bool requesting() const;
    std::optional<std::uint8_t> acknowledge();

private:
    struct Channel {
        std::array<std::uint8_t, 64> regs{};
        bool active{};
        bool pending{};
        bool loadDescriptor{};

        std::uint16_t word(unsigned reg) const;
        std::uint32_t address(unsigned reg) const;
        void setWord(unsigned reg, std::uint16_t value);
        void setAddress(unsigned reg, std::uint32_t value);
        void complete(std::uint8_t error);
        void load(CpuBus& bus);
    };

    std::array<Channel, 4> channels_{};
};

}
