#include "machine/x68000_mfp.h"

#include <algorithm>
#include <bit>

namespace ace68k {
namespace {

constexpr std::array<unsigned, 8> prescale{0, 4, 10, 16, 50, 64, 100, 200};
constexpr std::array<unsigned, 4> timerChannels{13, 8, 5, 4};
constexpr unsigned clockPeriodNs = 250;
constexpr unsigned eventCount = 8;
constexpr unsigned softwareEoi = 8;
constexpr unsigned uartData = 23;
constexpr unsigned receiveEnable = 1;
constexpr unsigned receiveOverrun = 0x40;
constexpr unsigned receiveFull = 0x80;
constexpr unsigned keyByteNs = (10u * 1'000'000'000ull + 2399) / 2400;
constexpr unsigned keyQueueLimit = 16;

}

std::uint8_t X68000Mfp::read(unsigned reg) const
{
    switch (reg) {
    case 0: return (pins_ & ~direction_) | (gpio_ & direction_);
    case 1: return edge_;
    case 2: return direction_;
    case 3: return static_cast<std::uint8_t>(enabled_ >> 8);
    case 4: return static_cast<std::uint8_t>(enabled_);
    case 5: return static_cast<std::uint8_t>(pending_ >> 8);
    case 6: return static_cast<std::uint8_t>(pending_);
    case 7: return static_cast<std::uint8_t>(service_ >> 8);
    case 8: return static_cast<std::uint8_t>(service_);
    case 9: return static_cast<std::uint8_t>(mask_ >> 8);
    case 10: return static_cast<std::uint8_t>(mask_);
    case 11: return vector_;
    case 12: return static_cast<std::uint8_t>(timers_[0].mode);
    case 13: return static_cast<std::uint8_t>(timers_[1].mode);
    case 14: return static_cast<std::uint8_t>((timers_[2].mode << 4) | timers_[3].mode);
    case 15: case 16: case 17: case 18: return static_cast<std::uint8_t>(timers_[reg - 15].count);
    case 19: return syncChar_;
    case 20: return uartControl_;
    case 21: return receiveStatus_;
    case 22: return transmitControl_ | 0x80;
    case uartData: return receiveData_;
    default: return 0;
    }
}

void X68000Mfp::write(unsigned reg, std::uint8_t value)
{
    const auto upper = static_cast<std::uint16_t>(value << 8);
    switch (reg) {
    case 0: gpio_ = value; break;
    case 1: edge_ = value; break;
    case 2: direction_ = value; break;
    case 3: enabled_ = (enabled_ & 0xff) | upper; pending_ &= enabled_; break;
    case 4: enabled_ = (enabled_ & 0xff00) | value; pending_ &= enabled_; break;
    case 5: pending_ &= upper | 0x00ff; break;
    case 6: pending_ &= 0xff00 | value; break;
    case 7: service_ &= upper | 0x00ff; break;
    case 8: service_ &= 0xff00 | value; break;
    case 9: mask_ = (mask_ & 0xff) | upper; break;
    case 10: mask_ = (mask_ & 0xff00) | value; break;
    case 11:
        vector_ = value & 0xf8;
        if (!(vector_ & softwareEoi)) {
            service_ = 0;
        }
        break;
    case 12: setTimerMode(0, value & 15); break;
    case 13: setTimerMode(1, value & 15); break;
    case 14: setTimerMode(2, (value >> 4) & 7); setTimerMode(3, value & 7); break;
    case 15: case 16: case 17: case 18: {
        auto& timer = timers_[reg - 15];
        timer.reload = value ? value : 256;
        if (timer.mode == 0) {
            timer.count = timer.reload;
        }
        break;
    }
    case 19: syncChar_ = value; break;
    case 20: uartControl_ = value & 0xfe; break;
    case 21:
        receiveStatus_ = (value & receiveEnable) | (receiveStatus_ & (receiveFull | receiveOverrun));
        if (!(value & receiveEnable)) {
            receiveStatus_ = 0;
        }
        break;
    case 22: transmitControl_ = value & 0x0f; break;
    }
}

void X68000Mfp::consumeRead(unsigned reg)
{
    if (reg == uartData) {
        receiveStatus_ &= receiveEnable;
    }
}

void X68000Mfp::setVideoPins(bool hsync, bool rasterCompare, bool verticalDisplay)
{
    constexpr unsigned videoPins = 0xd0;
    const unsigned previous = pins_;
    pins_ = (pins_ & ~videoPins) | (hsync ? 0x80 : 0)
        | (rasterCompare ? 0 : 0x40) | (verticalDisplay ? 0x10 : 0);
    const auto edges = (previous ^ pins_) & ~(pins_ ^ edge_) & videoPins;
    const auto inputEdges = edges & ~direction_;
    if (inputEdges & 0x80) {
        request(15);
    }
    if (inputEdges & 0x40) {
        request(14);
    }
    if (inputEdges & 0x10) {
        request(6);
    }
    if ((edges & 0x10) && timers_[0].mode == eventCount) {
        countTimer(0, 1);
    }
}

void X68000Mfp::setKeyboardEnabled(bool enabled)
{
    keyboardEnabled_ = enabled;
    if (!keyboardEnabled_) {
        keyboardElapsed_ = 0;
        keys_.clear();
    }
}

void X68000Mfp::setOpmIrq(bool asserted)
{
    constexpr unsigned pin = 8;
    const unsigned previous = pins_;
    pins_ = (pins_ & ~pin) | (asserted ? 0 : pin);
    if ((previous ^ pins_) & ~(pins_ ^ edge_) & ~direction_ & pin) {
        request(3);
    }
}

void X68000Mfp::key(std::uint8_t scanCode)
{
    if (keyboardEnabled_ && keys_.size() < keyQueueLimit) {
        keys_.push_back(scanCode);
    }
}

void X68000Mfp::setTimerMode(unsigned index, unsigned mode)
{
    auto& timer = timers_[index];
    if (timer.mode != mode) {
        timer.mode = mode;
        timer.fraction = 0;
    }
}

void X68000Mfp::countTimer(unsigned index, unsigned ticks)
{
    auto& timer = timers_[index];
    if (ticks >= timer.count) {
        request(timerChannels[index]);
        timer.count = timer.reload - (ticks - timer.count) % timer.reload;
    } else {
        timer.count -= ticks;
    }
}

void X68000Mfp::advance(std::uint32_t ns)
{
    for (unsigned i = 0; i < timers_.size(); ++i) {
        auto& timer = timers_[i];
        if (timer.mode != 0 && timer.mode < eventCount) {
            const auto period = clockPeriodNs * prescale[timer.mode];
            const auto elapsed = std::uint64_t{timer.fraction} + ns;
            if (elapsed < period) {
                timer.fraction = static_cast<std::uint32_t>(elapsed);
            } else {
                timer.fraction = static_cast<std::uint32_t>(elapsed % period);
                countTimer(i, static_cast<unsigned>(elapsed / period));
            }
        }
    }
    auto elapsed = std::uint64_t{keyboardElapsed_} + ns;
    while (!keys_.empty() && elapsed >= keyByteNs) {
        if (receiveStatus_ & receiveEnable) {
            if (receiveStatus_ & receiveFull) {
                receiveStatus_ |= receiveOverrun;
                request(11);
            } else {
                receiveData_ = keys_.front();
                receiveStatus_ |= receiveFull;
                request(12);
            }
        }
        keys_.pop_front();
        elapsed -= keyByteNs;
    }
    keyboardElapsed_ = keys_.empty() ? 0 : static_cast<std::uint32_t>(elapsed);
}

std::optional<std::uint32_t> X68000Mfp::nextEvent() const
{
    auto next = keys_.empty() ? UINT32_MAX : keyByteNs - keyboardElapsed_;
    for (const auto& timer : timers_) {
        if (timer.mode != 0 && timer.mode < eventCount) {
            next = std::min(next, timer.count * clockPeriodNs * prescale[timer.mode] - timer.fraction);
        }
    }
    return next == UINT32_MAX ? std::nullopt : std::optional{next};
}

void X68000Mfp::request(unsigned channel)
{
    pending_ |= enabled_ & (1u << channel);
}

std::uint16_t X68000Mfp::eligible() const
{
    auto requests = static_cast<std::uint16_t>(pending_ & mask_);
    if (service_) {
        requests &= ~((1u << std::bit_width(service_)) - 1);
    }
    return requests;
}

std::optional<std::uint8_t> X68000Mfp::acknowledge()
{
    const auto requests = eligible();
    if (!requests) {
        return std::nullopt;
    }
    const auto channel = std::bit_width(requests) - 1;
    pending_ &= ~(1u << channel);
    if (vector_ & softwareEoi) {
        service_ |= 1u << channel;
    }
    return static_cast<std::uint8_t>((vector_ & 0xf0) | channel);
}

}
