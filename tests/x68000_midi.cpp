#include "machine/x68000.h"

#include <cstdlib>
#include <iostream>

using namespace ace68k;

void expect(bool passed, const char* message)
{
    if (!passed) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

int main()
{
    constexpr auto supervisor = FunctionCode::supervisorData;
    constexpr auto byte = AccessWidth::byte;
    constexpr auto word = AccessWidth::word;
    X68000Roms roms{std::vector<std::uint8_t>(X68000Roms::iplSize)};
    roms.ipl[0x10001] = 2;
    roms.ipl[0x10005] = 0xff;
    roms.ipl[0x10007] = 0x10;
    // STOP #$2000 releases IRQ4 and waits for the next device event.
    roms.ipl[0x10010] = 0x4e;
    roms.ipl[0x10011] = 0x72;
    roms.ipl[0x10012] = 0x20;
    X68000 machine(std::move(roms));
    auto& bus = machine.bus();
    expect(!bus.read(0xeafa03, byte, supervisor), "Uninstalled MIDI board does not respond");
    bus.setMidiEnabled(true);
    machine.reset();
    expect(bus.read(0xeafa02, word, supervisor) == 0xff00
        && !bus.read(0xeafa02, byte, supervisor)
        && !bus.read(0xeafa03, byte, FunctionCode::userData), "MIDI uses supervisor low byte lane");
    const auto write = [&](unsigned port, std::uint8_t value) {
        expect(bus.write(0xeafa01 + port * 2, byte, supervisor, value), "Write MIDI register");
    };
    write(6, 0x80);
    write(1, 8);
    write(4, 10);
    write(5, 0x80);
    machine.step();
    machine.step();
    expect(bus.interruptLevel() == 4 && bus.acknowledgeInterrupt(4) == 0x8e, "MIDI timer wakes STOP and responds to IACK");
    write(3, 0x80);
    expect(bus.interruptLevel() == 0, "Guest ICR write clears IRQ4");

    X68000Midi device;
    device.write(6, 0x80);
    device.write(1, 8);
    device.write(4, 10);
    device.write(5, 0x80);
    expect(device.nextEvent() == 80'000, "General timer uses 8 microsecond ticks");
    device.advance(79'999);
    expect(!device.requesting(), "IRQ stays inactive before the deadline");
    device.advance(1);
    expect(device.requesting() && device.read(2) == 0x80 && device.vector() == 0x8e, "Timer IRQ and board vector");
    device.write(3, 0x80);
    expect(!device.requesting() && device.nextEvent() == 80'000, "IRQ clear leaves periodic timer armed");
    device.write(1, 0x80);
    expect(!device.nextEvent(), "Initial clear stops the timer");
    device.write(1, 0);
    device.write(6, 0x40);
    device.write(1, 5);
    for (unsigned i = 0; i < 16; ++i) device.write(6, static_cast<std::uint8_t>(i));
    device.write(6, 0xff);
    expect((device.read(4) & 0xc0) == 0, "FIFO reports full and rejects a seventeenth queued byte");
    device.write(5, 1);
    device.advance(319'999);
    expect(device.takeOutput().empty(), "Byte is not delivered before the stop bit");
    device.advance(1);
    expect(device.takeOutput() == std::vector<std::uint8_t>{0}, "First byte is sent at the serial deadline");
    device.advance(15 * 320'000);
    auto out = device.takeOutput();
    expect(out.size() == 15 && out.front() == 1 && out.back() == 15 && device.requesting()
        && device.vector() == 0x8c && (device.read(4) & 0xc0) == 0xc0, "FIFO order and empty interrupt");

    device.reset();
    device.write(5, 8);
    device.write(6, 2);
    device.write(1, 5);
    device.write(5, 1);
    device.write(1, 1);
    device.write(4, 0x14);
    device.write(5, 0);
    expect(device.vector() == 0x82, "Host MIDI clock interrupts with the selected mode");
    device.advance(320'000);
    expect(device.takeOutput() == std::vector<std::uint8_t>{0xf8}, "MCE sends the host MIDI clock");
}
