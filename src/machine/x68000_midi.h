#pragma once

#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

namespace ace68k {

class X68000Midi {
public:
    void reset();
    std::uint8_t read(unsigned port) const;
    void write(unsigned port, std::uint8_t value);
    void advance(std::uint32_t ns);
    std::optional<std::uint32_t> nextEvent() const;
    bool requesting() const { return (pending_ & enabled_) != 0; }
    std::uint8_t vector() const;
    std::vector<std::uint8_t> takeOutput();

private:
    struct Timer {
        unsigned reload{};
        std::uint32_t remaining{};
        void high(std::uint8_t value);
        bool advance(std::uint32_t ns);
    };

    void startByte();
    void realtime(std::uint8_t value);
    void midiClock();

    unsigned group_{};
    std::uint8_t lastWrite_{};
    std::uint8_t offset_{};
    std::uint8_t mode_{};
    std::uint8_t pending_{};
    std::uint8_t enabled_{};
    std::uint8_t txControl_{};
    std::uint8_t clockControl_{};
    Timer general_;
    Timer clock_;
    std::deque<std::uint8_t> transmit_;
    std::deque<std::uint8_t> immediate_;
    std::uint8_t sending_{};
    std::uint32_t txRemaining_{};
    std::vector<std::uint8_t> output_;
};

}
