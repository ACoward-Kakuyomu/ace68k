#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <optional>

namespace ace68k {

class X68000Mfp {
public:
    std::uint8_t read(unsigned reg) const;
    void write(unsigned reg, std::uint8_t value);
    void consumeRead(unsigned reg);
    void setVideoPins(bool hsync, bool rasterCompare, bool verticalDisplay);
    void setOpmIrq(bool asserted);
    void setKeyboardEnabled(bool enabled);
    void key(std::uint8_t scanCode);
    void advance(std::uint32_t ns);
    std::optional<std::uint32_t> nextEvent() const;
    bool requesting() const { return eligible() != 0; }
    std::optional<std::uint8_t> acknowledge();

private:
    struct Timer {
        unsigned mode{};
        unsigned count{256};
        unsigned reload{256};
        std::uint32_t fraction{};
    };

    std::uint16_t eligible() const;
    void request(unsigned channel);
    void setTimerMode(unsigned timer, unsigned mode);
    void countTimer(unsigned timer, unsigned ticks);

    std::array<Timer, 4> timers_{};
    std::uint16_t enabled_{};
    std::uint16_t pending_{};
    std::uint16_t service_{};
    std::uint16_t mask_{};
    std::uint8_t vector_{};
    std::uint8_t pins_{0x4b}; // Raster compare inactive, power on, expansion/alarm/OPM idle.
    std::uint8_t gpio_{};
    std::uint8_t edge_{};
    std::uint8_t direction_{};
    std::uint8_t syncChar_{};
    std::uint8_t uartControl_{};
    std::uint8_t receiveStatus_{};
    std::uint8_t transmitControl_{};
    std::uint8_t receiveData_{};
    bool keyboardEnabled_{};
    std::deque<std::uint8_t> keys_;
    std::uint32_t keyboardElapsed_{};
};

}
