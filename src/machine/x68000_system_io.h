#pragma once

#include <array>
#include <chrono>
#include <cstdint>

namespace ace68k {

using X68000Sram = std::array<std::uint8_t, 16 * 1024>;

struct X68000PowerState {
    X68000Sram sram{};
    std::chrono::sys_seconds clock = std::chrono::sys_days{std::chrono::year{1980}/1/1};
};

class X68000SystemIo {
public:
    explicit X68000SystemIo(const X68000PowerState& power);
    void reset();
    void advance(std::uint32_t ns);
    std::uint8_t readRtc(unsigned reg) const;
    void writeRtc(unsigned reg, std::uint8_t value);
    std::uint8_t readPpi(unsigned reg) const;
    void writePpi(unsigned reg, std::uint8_t value);
    std::uint8_t readSystemPort(unsigned reg) const;
    void writeSystemPort(unsigned reg, std::uint8_t value);
    void joystick(unsigned port, std::uint8_t pressed);
    bool keyboardEnabled() const { return keyboardEnabled_; }
    const X68000Sram& sram() const { return sram_; }
    void writeSram(unsigned offset, std::uint8_t value);

private:
    void tickSecond();
    void setTimeOfDay(unsigned seconds);
    void setBcd(unsigned reg, unsigned value);
    unsigned cOutputMask() const;

    X68000Sram sram_;
    bool sramWritable_{};
    bool keyboardEnabled_{};
    std::uint8_t contrast_{};
    std::uint8_t videoControl_{};
    std::array<std::uint8_t, 2> joystick_{};
    std::array<std::uint8_t, 3> ppiLatch_{};
    std::uint8_t ppiMode_{0x9b};
    std::array<std::uint8_t, 13> clock_{};
    std::array<std::uint8_t, 13> alarm_{};
    std::uint8_t rtcMode_{8};
    std::uint32_t secondFraction_{};
};

}
