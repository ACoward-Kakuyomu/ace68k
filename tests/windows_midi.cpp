#include "frontend/windows_midi.h"

#include <array>
#include <cstdlib>
#include <iostream>

int main()
{
    ace68k::MidiMessages parser;
    using Messages = std::vector<std::vector<std::uint8_t>>;
    const auto check = [&](auto input, Messages expected) {
        if (parser.append(input) != expected) {
            std::cerr << "Unexpected MIDI message framing\n";
            std::exit(1);
        }
    };
    check(std::array<std::uint8_t, 2>{0x90, 60}, {});
    check(std::array<std::uint8_t, 5>{100, 0xf8, 61, 90, 62},
        {{0x90, 60, 100}, {0xf8}, {0x90, 61, 90}});
    check(std::array<std::uint8_t, 5>{0, 0xc1, 9, 10, 0xf0},
        {{0x90, 62, 0}, {0xc1, 9}, {0xc1, 10}});
    check(std::array<std::uint8_t, 4>{0x41, 0x10, 0xfa, 0x42}, {{0xfa}});
    check(std::array<std::uint8_t, 3>{0x12, 0xf7, 0x60}, {{0xf0, 0x41, 0x10, 0x42, 0x12, 0xf7}});
    check(std::array<std::uint8_t, 6>{0xf2, 1, 2, 3, 4, 0xf6}, {{0xf2, 1, 2}, {0xf6}});
}
