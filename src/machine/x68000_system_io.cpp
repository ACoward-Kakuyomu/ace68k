#include "machine/x68000_system_io.h"

#include <algorithm>
#include <stdexcept>

namespace ace68k {
namespace {

using namespace std::chrono;
constexpr auto epoch = sys_days{year{1980}/1/1};
constexpr auto centuryEnd = sys_days{year{2080}/1/1};
constexpr unsigned secondNs = 1'000'000'000;
constexpr unsigned rtcRun = 8;
constexpr std::array<std::uint8_t, 13> clockMask{15, 7, 15, 7, 15, 3, 7, 15, 3, 15, 1, 15, 15};
constexpr std::array<std::uint8_t, 13> alarmMask{7, 0, 15, 7, 15, 3, 7, 15, 3, 0, 1, 3, 0};

}

X68000SystemIo::X68000SystemIo(const X68000PowerState& power) : sram_(power.sram)
{
    if (power.clock < epoch || power.clock >= centuryEnd) {
        throw std::invalid_argument("RTC initial year must be between 1980 and 2079");
    }
    alarm_[10] = 1; // 24-hour format.
    const auto dayPoint = floor<days>(power.clock);
    const year_month_day date{dayPoint};
    setTimeOfDay(static_cast<unsigned>((power.clock - dayPoint).count()));
    clock_[6] = static_cast<std::uint8_t>(weekday{dayPoint}.c_encoding());
    setBcd(7, unsigned(date.day()));
    setBcd(9, unsigned(date.month()));
    const auto yearOffset = static_cast<unsigned>(int(date.year()) - 1980);
    setBcd(11, yearOffset);
    alarm_[11] = yearOffset & 3;
}

void X68000SystemIo::reset()
{
    sramWritable_ = false;
    keyboardEnabled_ = false;
    contrast_ = videoControl_ = 0;
    ppiLatch_ = {};
    ppiMode_ = 0x9b;
}

std::uint8_t X68000SystemIo::readRtc(unsigned reg) const
{
    if (reg == 13) {
        return rtcMode_;
    }
    if (reg >= 14) {
        return 0;
    }
    return (rtcMode_ & 1) ? alarm_[reg] : clock_[reg];
}

void X68000SystemIo::writeRtc(unsigned reg, std::uint8_t value)
{
    if (reg == 13) {
        rtcMode_ = value & 0x0d;
    } else if (reg == 15) {
        if (value & 1) {
            std::fill(alarm_.begin() + 2, alarm_.begin() + 9, 0);
        }
        if (value & 2) {
            secondFraction_ = 0;
        }
    } else if (reg < 13) {
        if (rtcMode_ & 1) {
            alarm_[reg] = value & alarmMask[reg];
        } else {
            clock_[reg] = value & clockMask[reg];
        }
    }
}

void X68000SystemIo::advance(std::uint32_t ns)
{
    if (!(rtcMode_ & rtcRun)) {
        return;
    }
    auto total = std::uint64_t{secondFraction_} + ns;
    while (total >= secondNs) {
        total -= secondNs;
        tickSecond();
    }
    secondFraction_ = static_cast<std::uint32_t>(total);
}

void X68000SystemIo::setBcd(unsigned reg, unsigned value)
{
    clock_[reg] = static_cast<std::uint8_t>(value % 10);
    clock_[reg + 1] = static_cast<std::uint8_t>(value / 10);
}

void X68000SystemIo::setTimeOfDay(unsigned seconds)
{
    setBcd(0, seconds % 60);
    setBcd(2, (seconds / 60) % 60);
    const auto hour = seconds / 3600;
    if (alarm_[10]) {
        setBcd(4, hour);
    } else {
        setBcd(4, hour % 12);
        clock_[5] |= hour >= 12 ? 2 : 0;
    }
}

void X68000SystemIo::tickSecond()
{
    const auto number = [this](unsigned reg) { return clock_[reg] + 10 * clock_[reg + 1]; };
    const unsigned hour = alarm_[10] ? number(4)
        : clock_[4] + 10 * (clock_[5] & 1) + ((clock_[5] & 2) ? 12 : 0);
    const auto minute = number(2);
    const auto second = number(0);
    if (hour >= 24 || minute >= 60 || second >= 60) {
        return; // The guest can write the BCD fields one at a time.
    }
    const auto next = (hour * 60 + minute) * 60 + second + 1;
    if (next < 24 * 3600) {
        setTimeOfDay(next);
        return;
    }
    setTimeOfDay(0);
    clock_[6] = (clock_[6] + 1) % 7;
    const unsigned currentMonth = number(9);
    const unsigned currentDay = number(7);
    if (currentMonth == 0 || currentMonth > 12 || currentDay == 0) {
        return;
    }
    // Use a representative Gregorian year for the independent four-year cycle.
    const auto lastDay = unsigned((year{2000 + alarm_[11]}/month{currentMonth}/last).day());
    if (currentDay < lastDay) {
        setBcd(7, currentDay + 1);
    } else {
        setBcd(7, 1);
        setBcd(9, currentMonth % 12 + 1);
        if (currentMonth == 12) {
            setBcd(11, (number(11) + 1) % 100);
            alarm_[11] = (alarm_[11] + 1) & 3;
        }
    }
}

unsigned X68000SystemIo::cOutputMask() const
{
    return ((ppiMode_ & 1) ? 0 : 0x0f) | ((ppiMode_ & 8) ? 0 : 0xf0);
}

std::uint8_t X68000SystemIo::readPpi(unsigned reg) const
{
    if (reg < 2) {
        const auto inputBit = reg == 0 ? 0x10 : 0x02;
        return (ppiMode_ & inputBit) ? static_cast<std::uint8_t>(~joystick_[reg]) : ppiLatch_[reg];
    }
    if (reg == 2) {
        const auto outputs = cOutputMask();
        return static_cast<std::uint8_t>(ppiLatch_[2] | ~outputs);
    }
    return 0xff;
}

void X68000SystemIo::writePpi(unsigned reg, std::uint8_t value)
{
    if (reg < 2) {
        ppiLatch_[reg] = value;
    } else if (reg == 2) {
        ppiLatch_[2] = static_cast<std::uint8_t>(value & cOutputMask());
    } else if (value & 0x80) {
        ppiMode_ = value;
        ppiLatch_ = {};
    } else {
        const auto bit = cOutputMask() & (1u << ((value >> 1) & 7));
        ppiLatch_[2] = static_cast<std::uint8_t>((ppiLatch_[2] & ~bit) | ((value & 1) ? bit : 0));
    }
}

std::uint8_t X68000SystemIo::readSystemPort(unsigned reg) const
{
    switch (reg) {
    case 0: return contrast_;
    case 1: return videoControl_;
    case 3: return 8;
    default: return 0xff;
    }
}

void X68000SystemIo::writeSystemPort(unsigned reg, std::uint8_t value)
{
    switch (reg) {
    case 0: contrast_ = value & 15; break;
    case 1: videoControl_ = value & 3; break;
    case 3: keyboardEnabled_ = (value & 8) != 0; break;
    case 6: sramWritable_ = value == 0x31; break;
    }
}

void X68000SystemIo::joystick(unsigned port, std::uint8_t pressed)
{
    if (port < joystick_.size()) {
        joystick_[port] = pressed & 0x6f;
    }
}

void X68000SystemIo::writeSram(unsigned offset, std::uint8_t value)
{
    if (sramWritable_) {
        sram_[offset] = value;
    }
}

}
