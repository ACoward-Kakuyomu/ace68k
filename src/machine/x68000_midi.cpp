#include "machine/x68000_midi.h"

#include <algorithm>
#include <bit>
#include <utility>

namespace ace68k {
namespace {

constexpr unsigned timerTickNs = 8'000;
constexpr unsigned byteNs = 320'000;
constexpr unsigned transmitCapacity = 16;
constexpr unsigned immediateCapacity = 4;
constexpr std::uint8_t timerIrq = 0x80, emptyIrq = 0x40, clockIrq = 2;

}

void X68000Midi::Timer::high(std::uint8_t value)
{
    reload = (reload & 0xff) | ((value & 0x3f) << 8);
    if (value & 0x80) remaining = reload > 1 ? reload * timerTickNs : 0;
}

bool X68000Midi::Timer::advance(std::uint32_t ns)
{
    if (!remaining) return false;
    remaining -= ns;
    if (remaining) return false;
    if (reload > 1) remaining = reload * timerTickNs;
    return true;
}

void X68000Midi::reset()
{
    *this = X68000Midi{};
}

std::uint8_t X68000Midi::vector() const
{
    const auto requests = static_cast<unsigned>(pending_ & enabled_);
    return static_cast<std::uint8_t>(0x80 | (requests ? (std::bit_width(requests) - 1) * 2 : 0x10));
}

std::uint8_t X68000Midi::read(unsigned port) const
{
    switch (port) {
    case 0: return (offset_ & 0xe0) | (vector() & 0x1f);
    case 1: return static_cast<std::uint8_t>(group_);
    case 2: return pending_;
    case 4:
        if (group_ == 5) {
            return (transmit_.empty() ? 0x80 : 0) | (transmit_.size() < transmitCapacity ? 0x40 : 0)
                | (txRemaining_ ? 1 : 0);
        }
        if (group_ == 3 || group_ == 6 || group_ == 7) return 0;
        break;
    case 6:
        if (group_ == 1 || group_ == 3) return 0;
        if (group_ == 9) return 0xff;
        break;
    }
    return lastWrite_;
}

void X68000Midi::write(unsigned port, std::uint8_t value)
{
    lastWrite_ = value;
    if (port == 1) {
        if (value & 0x80) {
            auto sent = takeOutput();
            reset();
            output_ = std::move(sent);
            lastWrite_ = value;
        }
        group_ = value & 15;
    } else if (port == 3) {
        pending_ &= ~value;
    } else if (port >= 4) {
        switch (group_ * 16 + port) {
        case 0x04: offset_ = value; break;
        case 0x05: mode_ = value; break;
        case 0x06: enabled_ = value; break;
        case 0x14: clockControl_ = value; break;
        case 0x15:
            if ((value & 7) == 0) {
                if (clockControl_ & 4) midiClock();
            } else if ((value & 7) < 6 && (value & 0x80)) {
                realtime(0xf8 + (value & 7));
            }
            break;
        case 0x55:
            txControl_ = value;
            if (value & 0x80) {
                transmit_.clear();
                immediate_.clear();
            }
            startByte();
            break;
        case 0x56:
            if (transmit_.size() < transmitCapacity) {
                pending_ &= ~emptyIrq;
                transmit_.push_back(value);
                startByte();
            }
            break;
        case 0x84: general_.reload = (general_.reload & 0x3f00) | value; break;
        case 0x85: general_.high(value); break;
        case 0x86: clock_.reload = (clock_.reload & 0x3f00) | value; break;
        case 0x87: clock_.high(value); break;
        }
    }
}

void X68000Midi::startByte()
{
    if (txRemaining_ || !(txControl_ & 1)) return;
    if (!immediate_.empty()) {
        sending_ = immediate_.front();
        immediate_.pop_front();
    } else if (!transmit_.empty()) {
        sending_ = transmit_.front();
        transmit_.pop_front();
        if (transmit_.empty()) pending_ |= emptyIrq;
    } else {
        return;
    }
    txRemaining_ = byteNs;
}

void X68000Midi::realtime(std::uint8_t value)
{
    if (immediate_.size() < immediateCapacity) {
        immediate_.push_back(value);
        startByte();
    }
}

void X68000Midi::midiClock()
{
    if (mode_ & 8) pending_ |= clockIrq;
    if (clockControl_ & 0x10) realtime(0xf8);
}

std::optional<std::uint32_t> X68000Midi::nextEvent() const
{
    auto next = UINT32_MAX;
    if (txRemaining_) next = txRemaining_;
    if (general_.remaining) next = std::min(next, general_.remaining);
    if (clock_.remaining) next = std::min(next, clock_.remaining);
    return next == UINT32_MAX ? std::nullopt : std::optional{next};
}

void X68000Midi::advance(std::uint32_t ns)
{
    while (ns) {
        const auto ticks = std::min(ns, nextEvent().value_or(ns));
        if (txRemaining_ && !(txRemaining_ -= ticks)) {
            output_.push_back(sending_);
            startByte();
        }
        if (general_.advance(ticks)) pending_ |= timerIrq;
        if (clock_.advance(ticks) && (clockControl_ & 7) == 3) midiClock();
        ns -= ticks;
    }
}

std::vector<std::uint8_t> X68000Midi::takeOutput()
{
    return std::exchange(output_, {});
}

}
