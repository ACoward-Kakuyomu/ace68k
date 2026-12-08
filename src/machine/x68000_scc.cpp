#include "machine/x68000_scc.h"

#include <algorithm>

namespace ace68k {
namespace {

constexpr std::uint32_t mouseByteNs = (11u * 1'000'000'000ull + 4799) / 4800;
constexpr unsigned receiveMode = 0x18;
constexpr unsigned firstCharacter = 0x08;
constexpr unsigned allCharacters = 0x10;
constexpr unsigned bReceiveStatus = 2;

}

std::uint8_t X68000Scc::read(unsigned port) const
{
    const auto& channel = channels_[port / 2];
    const bool mousePort = port < 2;
    const bool ready = mousePort && consumed_ < arrived_;
    switch ((port & 1) ? 8 : channel.selected) {
    case 0: return 0x04 | (ready ? 1 : 0);
    case 1: return 1;
    case 2: return mousePort ? receiveVector(receivePending() ? bReceiveStatus : 3) : vector_;
    case 3: return !mousePort && receivePending() ? 0x04 : 0;
    case 8: return ready ? packet_[consumed_] : 0;
    case 12: return channel.control[12];
    case 13: return channel.control[13];
    case 15: return channel.control[15];
    default: return 0;
    }
}

void X68000Scc::consumeRead(unsigned port)
{
    auto& channel = channels_[port / 2];
    const auto reg = (port & 1) ? 8 : channel.selected;
    if (!(port & 1)) {
        channel.selected = 0;
    }
    if (port < 2 && reg == 8 && consumed_ < arrived_) {
        ++consumed_;
        firstPending_ = false;
    }
}

void X68000Scc::write(unsigned port, std::uint8_t value)
{
    if (port & 1) {
        return; // No external receiver on the transmit path.
    }
    auto& channel = channels_[port / 2];
    const auto reg = channel.selected;
    channel.selected = 0;
    if (reg == 0) {
        if (value <= 15) {
            channel.selected = value;
        } else if ((value & 0x38) == 0x38) {
            inService_ = false;
        } else if (port == 0 && (value & 0x38) == 0x20) {
            firstArmed_ = true;
        }
        return;
    }
    const auto before = channel.control[reg];
    channel.control[reg] = value;
    if (reg == 2) {
        vector_ = value;
    } else if (reg == 9) {
        master_ = value & 0x1b;
        const auto reset = value >> 6;
        if (reset & 1) {
            resetMouseChannel();
        }
        if (reset & 2) {
            channels_[1] = {};
        }
        if (reset == 3) {
            master_ = 0;
            vector_ = 0;
        }
    } else if (port == 0 && reg == 1 && ((value ^ before) & receiveMode)) {
        firstArmed_ = true;
        firstPending_ = false;
    } else if (port == 0 && reg == 5 && ((value & ~before) & 2) && consumed_ == packet_.size()) {
        const auto overflow = (dx_ > 127 ? 0x10 : 0) | (dx_ < -128 ? 0x20 : 0)
            | (dy_ > 127 ? 0x40 : 0) | (dy_ < -128 ? 0x80 : 0);
        packet_ = {static_cast<std::uint8_t>(buttons_ | overflow),
            static_cast<std::uint8_t>(std::clamp(dx_, -128, 127)),
            static_cast<std::uint8_t>(std::clamp(dy_, -128, 127))};
        dx_ = dy_ = 0;
        arrived_ = consumed_ = 0;
        untilByte_ = mouseByteNs;
    }
}

void X68000Scc::resetMouseChannel()
{
    channels_[0] = {};
    arrived_ = consumed_ = static_cast<unsigned>(packet_.size());
    untilByte_ = 0;
    inService_ = false;
    firstArmed_ = true;
    firstPending_ = false;
}

void X68000Scc::mouse(int dx, int dy, bool left, bool right)
{
    dx_ = static_cast<int>(std::clamp<std::int64_t>(std::int64_t{dx_} + dx, INT32_MIN, INT32_MAX));
    dy_ = static_cast<int>(std::clamp<std::int64_t>(std::int64_t{dy_} + dy, INT32_MIN, INT32_MAX));
    buttons_ = (left ? 1 : 0) | (right ? 2 : 0);
}

void X68000Scc::advance(std::uint32_t ns)
{
    while (untilByte_ && ns >= untilByte_) {
        ns -= untilByte_;
        if (!(channels_[0].control[3] & 1)) {
            // The receiver was disabled at completion. Discard the packet.
            arrived_ = consumed_ = static_cast<unsigned>(packet_.size());
        } else {
            ++arrived_;
            if ((channels_[0].control[1] & receiveMode) == firstCharacter && firstArmed_) {
                firstArmed_ = false;
                firstPending_ = true;
            }
        }
        untilByte_ = arrived_ == packet_.size() ? 0 : mouseByteNs;
    }
    if (untilByte_) {
        untilByte_ -= ns;
    }
}

std::optional<std::uint32_t> X68000Scc::nextEvent() const
{
    return untilByte_ ? std::optional{untilByte_} : std::nullopt;
}

bool X68000Scc::receivePending() const
{
    const auto mode = channels_[0].control[1] & receiveMode;
    return (channels_[0].control[3] & 1) && consumed_ < arrived_
        && (mode == allCharacters || (mode == firstCharacter && firstPending_));
}

bool X68000Scc::requesting() const
{
    return (master_ & 8) && !inService_ && receivePending();
}

std::uint8_t X68000Scc::receiveVector(unsigned status) const
{
    return static_cast<std::uint8_t>(master_ & 0x10
        ? (vector_ & 0x8f) | (status << 4)
        : (vector_ & 0xf1) | (status << 1));
}

std::optional<std::uint8_t> X68000Scc::acknowledge()
{
    if (!requesting()) {
        return std::nullopt;
    }
    inService_ = true;
    firstPending_ = false;
    if (master_ & 2) {
        return std::nullopt;
    }
    return master_ & 1 ? receiveVector(bReceiveStatus) : vector_;
}

}
