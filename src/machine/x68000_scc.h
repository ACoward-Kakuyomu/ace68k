#pragma once

#include <array>
#include <cstdint>
#include <optional>

namespace ace68k {

class X68000Scc {
public:
    std::uint8_t read(unsigned port) const;
    void write(unsigned port, std::uint8_t value);
    void consumeRead(unsigned port);
    void mouse(int dx, int dy, bool left, bool right);
    void advance(std::uint32_t ns);
    std::optional<std::uint32_t> nextEvent() const;
    bool requesting() const;
    std::optional<std::uint8_t> acknowledge();

private:
    struct Channel {
        unsigned selected{};
        std::array<std::uint8_t, 16> control{};
    };
    bool receivePending() const;
    std::uint8_t receiveVector(unsigned status) const;
    void resetMouseChannel();

    std::array<Channel, 2> channels_{}; // B, A
    std::array<std::uint8_t, 3> packet_{};
    unsigned arrived_{3};
    unsigned consumed_{3};
    std::uint32_t untilByte_{};
    int dx_{};
    int dy_{};
    std::uint8_t buttons_{};
    std::uint8_t vector_{};
    std::uint8_t master_{};
    bool inService_{};
    bool firstArmed_{true};
    bool firstPending_{};
};

}
