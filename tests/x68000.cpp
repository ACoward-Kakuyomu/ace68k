#include "machine/x68000.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace {

using namespace ace68k;
constexpr auto byte = AccessWidth::byte;
constexpr auto word = AccessWidth::word;
constexpr auto supervisor = FunctionCode::supervisorData;
constexpr auto program = FunctionCode::supervisorProgram;
constexpr auto user = FunctionCode::userData;

void expect(bool condition, std::string_view message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

X68000Roms images(const std::vector<std::uint16_t>& code = {})
{
    X68000Roms roms;
    roms.ipl.resize(128 * 1024);
    const auto put = [&roms](unsigned offset, std::uint16_t value) {
        roms.ipl[offset] = static_cast<std::uint8_t>(value >> 8);
        roms.ipl[offset + 1] = static_cast<std::uint8_t>(value);
    };
    put(0, 0x1357);
    put(0x10002, 0x2000); // SSP $00002000
    put(0x10004, 0x00ff);
    put(0x10006, 0x0010); // PC $00ff0010
    unsigned offset = 0x10010;
    for (const auto opcode : code) {
        put(offset, opcode);
        offset += 2;
    }
    put(0x1fffe, 0xabcd);
    return roms;
}

void memoryBoundaries()
{
    auto roms = images();
    roms.cgrom.resize(768 * 1024);
    roms.cgrom[0] = 0x42;
    roms.cgrom.back() = 0x9e;
    X68000Bus bus(std::move(roms));
    expect(bus.write(0x1004000, word, user, 0x1234), "A 24-bit bus address wraps to RAM");
    expect(bus.read(0x4000, byte, user) == 0x12 && bus.read(0x4001, byte, user) == 0x34,
        "RAM words use big-endian byte lanes");
    expect(bus.write(0x1fffff, byte, supervisor, 0x87) && bus.read(0x1ffffe, word, supervisor) == 0x87,
        "Last byte is on the low lane of the last installed word");
    expect(!bus.read(0x200000, word, supervisor) && !bus.write(0x200000, byte, supervisor, 0x99),
        "Missing expansion RAM signals a bus error");
    expect(bus.read(0xf00000, byte, supervisor) == 0x42 && bus.read(0xfbffff, byte, supervisor) == 0x9e,
        "CGROM maps across the full 768 KiB window");
    expect(!bus.read(0xf00000, byte, user) && !bus.read(0xfe0000, word, user),
        "User mode cannot access the ROM windows");
    expect(!bus.write(0xfe0000, word, supervisor, 0) && bus.read(0xfe0000, word, supervisor) == 0x1357,
        "IPL is read-only and retains its contents");
    expect(!bus.read(0xfc0000, word, supervisor) && !bus.read(0xe80482, word, supervisor),
        "Unimplemented ROM and MMIO windows report a bus error");
}

void overlay()
{
    X68000Bus bus(images());
    expect(bus.write(2, word, supervisor, 0x4567), "Low RAM can be written before reset");
    bus.beginReset();
    expect(bus.read(2, word, program) == 0x2000, "Reset overlays the second half of IPL at zero");
    expect(bus.read(0xfffe, word, program) == 0xabcd && bus.read(0x10000, word, program) == 0,
        "Only the first 64 KiB of RAM is overlaid");
    expect(bus.peek(0xff0002, word, program) == 0x2000
        && bus.read(0xfe0000, word, program) == 0x1357
        && bus.read(2, word, program) == 0x2000,
        "Peeking at ROM1 and accessing the lower IPL half keep the mirror active");
    expect(!bus.write(2, word, supervisor, 0x7777), "The overlay is read-only");
    expect(bus.read(0xff0002, word, program) == 0x2000 && bus.read(2, word, program) == 0x4567,
        "Reading ROM1 removes the overlay and exposes the preserved RAM");
    bus.beginReset();
    expect(bus.read(2, word, program) == 0x2000, "A second system reset reinstates the overlay");
}

void mmioLanesAndAccess()
{
    X68000Bus bus(images());
    bus.beginReset();
    bus.read(0xff0010, word, program);
    expect(!bus.read(0x1ffe, word, user) && bus.write(0x2000, byte, user, 0xaa),
        "First 8 KiB is supervisor-only at reset");
    expect(!bus.write(0xe86000, byte, supervisor, 1) && !bus.write(0xe86001, byte, user, 1)
        && bus.read(0x2000, byte, user) == 0xaa, "Wrong lane and user accesses do not change area protection");
    expect(bus.write(0xe86000, word, supervisor, 0xff01) && !bus.read(0x2000, byte, user)
        && bus.read(0x2000, byte, supervisor) == 0xaa && bus.read(0x4000, word, user) == 0,
        "Area Set uses only the word's low lane and protects two 8 KiB blocks");
    expect(bus.write(0xe87fff, byte, supervisor, 0) && bus.read(0x2000, byte, user) == 0xaa,
        "Odd bytes in the Area Set mirror select the same register");
    bus.clearFault();
    expect(!bus.peek(0xe86001, byte, supervisor) && !bus.fault(), "Peek on a write-only port records no bus failure");
    expect(!bus.read(0xe86001, byte, supervisor) && bus.fault() && !bus.fault()->write,
        "Reading Area Set reports a read fault");
    expect(bus.read(0xe8e00b, byte, supervisor) == 0xff
        && bus.read(0xe8e00a, word, supervisor) == 0xffff
        && bus.read(0xe8e00a, byte, supervisor) == 0xff && bus.write(0xe8e01b, byte, supervisor, 0)
        && bus.read(0xe8e01b, byte, supervisor) == 0xff && !bus.read(0xe8e00b, byte, user),
        "10 MHz mode port reads through the mirror, ignores writes and requires supervisor mode");
}

void cpuResetAndTime()
{
    // RESET; MOVE.L $fffffe.L,D0; STOP #$2700
    X68000 machine(images({0x4e70, 0x2039, 0x00ff, 0xfffe, 0x4e72, 0x2700}));
    expect(machine.bus().write(0, word, supervisor, 0x5678), "Install known RAM through the machine bus");
    machine.reset();
    expect(machine.cpuState().pc == 0xff0010 && machine.cpuState().ssp == 0x2000
        && machine.bus().peek(0, word, program) == 0x5678 && machine.nanoseconds() == 0,
        "Machine reset uses the mirror for vectors, then fetches the first instruction from high ROM");
    expect(machine.step().cycles == 132 && machine.bus().peek(0, word, program) == 0x5678,
        "Guest RESET advances CPU time without reinstalling the overlay");
    expect(machine.step().cycles == 20 && machine.cpuState().d[0] == 0xabcd5678,
        "A long read wraps from the last IPL word to low RAM");
    expect(machine.step().cycles == 4 && machine.cycles() == 156 && machine.nanoseconds() == 15600,
        "Time sums instruction cycles at 10 MHz");
    expect(machine.step().status == StepStatus::stopped && machine.cycles() == 156,
        "Stepping a stopped CPU adds no CPU cycles");
    machine.reset();
    expect(machine.cpuState().pc == 0xff0010 && machine.nanoseconds() == 15600,
        "Manual reset fetches IPL again without moving machine time backwards");
    expect(machine.step().cycles == 132 && machine.cycles() == 288, "Identical reset instruction has the same cost");
}

void exceptionsUseTheMachineBus()
{
    // MOVE.W $200000.L,D0
    X68000 absent(images({0x3039, 0x0020, 0x0000}));
    absent.bus().write(10, word, supervisor, 0x400); // bus error vector in RAM
    absent.reset();
    expect(absent.step().status == StepStatus::exception && absent.cpuState().pc == 0x400
        && absent.bus().fault() && absent.bus().fault()->address == 0x200000,
        "An aligned access to absent RAM takes the bus-error vector from low RAM");
    expect(absent.cycles() == 50, "Guest exception cycles contribute to machine time");

    // MOVE.L #$12340000,$E826FE.L
    X68000 mmio(images({0x23fc, 0x1234, 0x0000, 0x00e8, 0x26fe}));
    mmio.bus().write(10, word, supervisor, 0x400);
    mmio.reset();
    expect(mmio.step().status == StepStatus::exception && mmio.bus().fault()
        && mmio.bus().fault()->write && mmio.bus().fault()->address == 0xe82700
        && mmio.bus().peek(0xe826fe, word, supervisor) == 0x1234,
        "The first word can update video control before the second word faults in the next region");

    // MOVE.L $4001.L,D0
    X68000 odd(images({0x2039, 0x0000, 0x4001}));
    odd.bus().write(14, word, supervisor, 0x600); // address error vector in RAM
    odd.reset();
    expect(odd.step().status == StepStatus::exception && odd.cpuState().pc == 0x600 && !odd.bus().fault(),
        "An odd long address takes the address-error vector without issuing either word transfer");
}

void romSizes()
{
    auto shortIpl = images();
    shortIpl.ipl.pop_back();
    bool rejected = false;
    try {
        X68000 machine(std::move(shortIpl));
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    expect(rejected, "Reject a truncated IPL before reset");
    auto shortCgrom = images();
    shortCgrom.cgrom.resize(1);
    rejected = false;
    try {
        X68000 machine(std::move(shortCgrom));
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    expect(rejected, "Reject an invalid CGROM size");
}

void videoBus()
{
    X68000Bus bus(images());
    expect(bus.write(0xe00000, word, supervisor, 0xa55a)
        && bus.read(0xe00000, byte, supervisor) == 0xa5
        && bus.read(0xe00001, byte, supervisor) == 0x5a
        && bus.read(0xe20000, word, supervisor) == 0,
        "TVRAM uses big-endian lanes and independent planes");
    expect(bus.write(0xe7ffff, byte, supervisor, 0x9a)
        && bus.read(0xe7fffe, word, supervisor) == 0x009a
        && !bus.write(0xe7ffff, word, supervisor, 0x1234)
        && !bus.read(0xe00000, word, user), "TVRAM bounds, alignment and supervisor access");
    expect(bus.write(0xe8002a, word, supervisor, 0x0150)
        && bus.write(0xe40000, word, supervisor, 0x963c)
        && bus.read(0xe00000, word, supervisor) == 0x963c
        && bus.read(0xe40000, word, supervisor) == 0x963c
        && bus.read(0xe20000, word, supervisor) == 0, "Simultaneous writes select planes 0 and 2");
    expect(bus.write(0xe8002e, word, supervisor, 0xf00f)
        && bus.write(0xe8002a, byte, supervisor, 3)
        && bus.peek(0xe8002a, word, supervisor) == 0x0350
        && bus.write(0xe60000, byte, supervisor, 0x00)
        && bus.write(0xe60001, byte, supervisor, 0xff)
        && bus.read(0xe00000, word, supervisor) == 0x90fc
        && bus.read(0xe40000, word, supervisor) == 0x90fc
        && bus.read(0xe60000, word, supervisor) == 0, "Mask protects the selected byte lanes on every selected plane");
    expect(bus.write(0xe8002b, byte, supervisor, 0)
        && bus.write(0xe00000, word, supervisor, 0xffff)
        && bus.read(0xe00000, word, supervisor) == 0x90fc, "Empty simultaneous mask selects no planes");
    expect(bus.write(0xe8002a, word, supervisor, 0x0200)
        && bus.write(0xe20000, word, supervisor, 0xffff)
        && bus.read(0xe20000, word, supervisor) == 0x0ff0, "Write protection applies to single-plane words");
    expect(bus.write(0xe82200, word, supervisor, 0x1234)
        && bus.write(0xe82201, byte, supervisor, 0x56)
        && bus.read(0xe82200, word, supervisor) == 0x1256
        && bus.write(0xe826ff, byte, supervisor, 0x20)
        && bus.read(0xe82600, word, supervisor) == 0x20, "Palette lanes and REG3 mirror");
    bus.clearFault();
    expect(bus.write(0xe80000, word, supervisor, 137)
        && bus.peek(0xe80000, word, supervisor) == 0
        && bus.read(0xe80001, byte, supervisor) == 0 && !bus.fault(),
        "Reads of write-only CRTC registers acknowledge with zero");
    expect(!bus.write(0xe8002a, word, user, 0) && !bus.read(0xe82700, word, supervisor),
        "User MMIO and unmapped video registers fail");
    bus.beginReset();
    expect(bus.peek(0xe8002a, word, supervisor) == 0
        && bus.peek(0xe82600, word, supervisor) == 0
        && bus.peek(0xe82200, word, supervisor) == 0
        && bus.peek(0xe00000, word, supervisor) == 0x90fc, "Reset clears controls and preserves TVRAM");
}

constexpr std::array<std::uint16_t, 8> timing768{137, 14, 28, 124, 567, 5, 40, 552};
constexpr std::array<std::uint16_t, 8> timing512{91, 9, 17, 81, 567, 5, 40, 552};

void syncEvents()
{
    X68000Video video;
    expect(!video.signals().hsync && !video.signals().vsync && video.frame().number == 0,
        "Sync and output remain idle until a valid mode is programmed");
    const auto write = [&video](unsigned reg, std::uint16_t value) {
        expect(video.write(0xe80000 + reg * 2, word, value), "CRTC timing register write");
    };
    for (unsigned i = 0; i < timing768.size(); ++i) {
        write(i, timing768[i]);
    }
    write(9, 42);
    expect(video.write(0xe80029, byte, 0x16), "Mode can be set through the lower byte lane");
    expect(video.signals().hsync && video.signals().vsync, "Both sync pulses start at zero");

    std::uint32_t time = 0;
    const auto advanceTo = [&video, &time](unsigned columns, int adjustment = 0,
                               unsigned dotClock = 34'776'000) {
        const auto boundary = (columns * 8'000'000'000ull + dotClock - 1) / dotClock;
        const auto next = static_cast<std::uint32_t>(static_cast<std::int64_t>(boundary) + adjustment);
        video.advance(next - time);
        time = next;
    };
    advanceTo(15, -1);
    expect(video.signals().hsync, "HSync remains active just before the rational boundary");
    advanceTo(15);
    expect(!video.signals().hsync && !video.signals().horizontalDisplay, "HSync falls before the back porch");
    advanceTo(33);
    expect(video.signals().horizontalDisplay, "R2+5 marks horizontal display start");
    advanceTo(129);
    expect(!video.signals().horizontalDisplay, "R3+5 marks horizontal display end");
    advanceTo(6 * 138 - 1);
    expect(video.signals().raster == 5 && video.signals().vsync, "VSync lasts six lines");
    advanceTo(6 * 138);
    expect(video.signals().raster == 6 && video.signals().hsync && !video.signals().vsync,
        "Line wrap restarts HSync and ends VSync");
    advanceTo(41 * 138);
    expect(video.signals().verticalDisplay && !video.signals().rasterCompare, "V-DISP starts at line 41");
    advanceTo(42 * 138);
    expect(video.signals().raster == 42 && video.signals().rasterCompare, "R9 selects line 42");
    advanceTo(43 * 138);
    expect(!video.signals().rasterCompare, "Raster compare releases on the next line");
    advanceTo(553 * 138, -1);
    expect(video.frame().number == 0 && video.signals().verticalDisplay, "Incomplete frame is private");
    advanceTo(553 * 138);
    expect(video.frame().number == 1 && video.frame().width == 768 && video.frame().height == 512
        && !video.signals().verticalDisplay, "V-DISP falling publishes a 768-by-512 frame");
    advanceTo(568 * 138);
    expect(video.signals().raster == 0 && video.signals().vsync, "Frame wraps after 568 lines");
    advanceTo((568 + 553) * 138);
    expect(video.frame().number == 2, "Clock fractions carry across frames and large advances");

    write(20, 0x05);
    video.advance(20'000'000);
    expect(!video.signals().hsync && video.frame().number == 2, "Unsupported mode stops scanout");
    for (unsigned i = 0; i < timing512.size(); ++i) {
        write(i, timing512[i]);
    }
    write(20, 0x15);
    time = 0;
    advanceTo(553 * 92, 0, 23'184'000);
    expect(video.frame().number == 3 && video.frame().width == 512 && video.frame().height == 512,
        "Mode change restarts scanout at the selected dot clock and geometry");

    constexpr std::array<std::uint16_t, 8> timing15k{75, 3, 5, 69, 259, 1, 16, 256};
    for (unsigned i = 0; i < timing15k.size(); ++i) {
        write(i, timing15k[i]);
    }
    write(9, 18);
    write(20, 0x01);
    time = 0;
    constexpr unsigned lowDotClock = 9'716'000;
    expect(video.signals().hsync && video.signals().vsync && video.nextSyncEdge() == 3294,
        "15 kHz scanout starts with four columns of HSync at the low-resolution dot clock");
    video.setHighResolutionClock(true);
    expect(video.nextSyncEdge() == 3294, "HRL leaves the 15 kHz dot clock unchanged");
    advanceTo(4, -1, lowDotClock);
    expect(video.signals().hsync, "Low-resolution HSync holds until the dot-clock boundary");
    advanceTo(4, 0, lowDotClock);
    expect(!video.signals().hsync, "Low-resolution HSync falls at the dot-clock boundary");
    advanceTo(18 * 76, 0, lowDotClock);
    expect(video.signals().raster == 18 && video.signals().rasterCompare && video.signals().verticalDisplay,
        "Low-resolution scanout supplies raster compare and vertical display");
    advanceTo(257 * 76, 0, lowDotClock);
    const auto& lowFrame = video.frame();
    expect(!video.signals().verticalDisplay && lowFrame.number == 4 && lowFrame.width == 512 &&
        lowFrame.height == 240 && lowFrame.pixelAspectWidth * 3 == lowFrame.pixelAspectHeight * 2,
        "15 kHz scanout publishes one sample row per physical raster with the low-resolution aspect");

    constexpr std::array<std::uint16_t, 8> timing15k256{37, 1, 0, 32, 259, 1, 16, 256};
    for (unsigned i = 0; i < timing15k256.size(); ++i) {
        write(i, timing15k256[i]);
    }
    write(20, 0x0b00);
    time = 0;
    expect(video.signals().hsync && video.nextSyncEdge() == 3294,
        "256-dot 15 kHz mode uses the divide-by-eight dot clock");
    advanceTo(2, 0, lowDotClock / 2);
    expect(!video.signals().hsync, "The 256-dot HSync falls at the second column");
    advanceTo(18 * 38, 0, lowDotClock / 2);
    expect(video.signals().verticalDisplay && video.signals().rasterCompare,
        "256-dot 15 kHz scanout supplies V-DISP and raster compare");
    advanceTo(257 * 38, 0, lowDotClock / 2);
    expect(lowFrame.number == 5 && lowFrame.width == 256 && lowFrame.height == 240 &&
        lowFrame.pixelAspectWidth * 3 == lowFrame.pixelAspectHeight * 4,
        "The 256-dot 15 kHz frame has one sample row per raster and 4:3 pixels");
}

void highResolutionClock()
{
    X68000 machine(images(std::vector<std::uint16_t>(1000, 0x4e71)), {}, {2, X68000CpuMode::mhz16});
    machine.reset();
    auto& bus = machine.bus();
    constexpr unsigned systemPort = 0xe8e007;
    constexpr unsigned gpip = 0xe88001;
    constexpr unsigned nopNs = 240;
    const auto put = [&bus](unsigned address, unsigned value) {
        expect(bus.write(address, byte, supervisor, static_cast<std::uint16_t>(value)), "Write HRL test port");
    };
    const auto hsync = [&bus] {
        return (bus.peek(gpip, byte, supervisor).value() & 0x80) != 0;
    };
    const std::array<std::uint16_t, 8> timing{9, 2, 0, 1, 6, 0, 0, 4};
    for (unsigned i = 0; i < timing.size(); ++i) {
        expect(bus.write(0xe80000 + i * 2, word, supervisor, timing[i]), "Program HRL test timing");
    }
    put(0xe80029, 0x11);
    expect(bus.peek(systemPort, byte, supervisor) == 8, "HRL starts clear");
    expect(bus.write(systemPort - 1, byte, supervisor, 2)
        && bus.peek(systemPort, byte, supervisor) == 8, "The system port ignores upper-byte writes");
    expect(bus.write(systemPort - 1, word, supervisor, 0x000a)
        && bus.peek(systemPort - 1, word, supervisor) == 0xff0a, "HRL latches on the lower lane");

    constexpr std::array clocks{
        std::array{0x11u, 4u}, std::array{0x10u, 8u}, std::array{0x15u, 4u}, std::array{0x16u, 2u},
    };
    for (const auto& [mode, divider] : clocks) {
        put(0xe80029, mode);
        const auto columnTime = 8'000'000'000ull * divider;
        const auto when = [columnTime](unsigned columns) {
            return static_cast<std::uint32_t>((columns * columnTime + 69'551'999) / 69'552'000);
        };
        const auto frameNumber = bus.video().frame().number;
        const auto start = machine.nanoseconds();
        while (machine.nanoseconds() + nopNs < start + when(3)) {
            machine.step();
        }
        expect(hsync(), "MFP sees HSync before the selected divider's column boundary");
        machine.step();
        expect(!hsync(), "MFP sees the HSync falling edge at the selected dot clock");
        while (machine.nanoseconds() < start + when(50)) {
            machine.step();
        }
        const auto& frame = bus.video().frame();
        expect(frame.number == frameNumber + 1 && frame.width == 8 && frame.height == 4
            && frame.pixelAspectWidth * 9 == frame.pixelAspectHeight * 4 * divider,
            "The completed frame uses the HRL dot clock for its pixel aspect");
    }
    put(0xe80029, 0x11);
    put(systemPort, 0x08);
    // 1,200 ns is between the three- and four-divider HSync pulse widths.
    for (unsigned i = 0; i < 5; ++i) {
        machine.step();
    }
    expect(!hsync() && bus.peek(systemPort, byte, supervisor) == 8, "Clearing HRL restores the three-divided clock");
    put(systemPort, 2);
    bus.beginReset();
    expect(bus.peek(systemPort, byte, supervisor) == 8, "Reset clears the HRL latch");
}

void textRasterCopy()
{
    X68000Video video;
    const auto put = [&video](unsigned address, std::uint16_t value, AccessWidth width = word) {
        expect(video.write(address, width, value), "Write to raster copy fixture");
    };
    constexpr unsigned operation = 0xe80480;
    constexpr unsigned source = 0xe1fe00; // final 512-byte block in plane 0
    constexpr unsigned destination = 0xe00200;
    constexpr unsigned planeSize = 0x20000;

    const std::array<std::uint16_t, 8> timing{7, 0, 0, 1, 4, 0, 1, 3};
    for (unsigned i = 0; i < timing.size(); ++i) {
        put(0xe80000 + i * 2, timing[i]);
    }
    put(0xe80028, 0x0016);
    put(source, 0x1234);
    put(source + 510, 0xabcd);
    put(source + planeSize, 0x5678);
    put(source + 3 * planeSize, 0xfedc);
    put(destination + planeSize, 0xbeef);
    put(destination + 512, 0xcafe);
    put(0xe8002e, 0xffff);
    put(0xe8002a, 0x0309); // mask and simultaneous writes apply only to CPU writes
    put(0xe8002c, 0xff01);
    put(operation + 1, 8, byte);

    video.advance(1380); // immediately before column 6, start of the front porch
    expect(video.read(destination, word) == 0, "Enabling raster copy leaves TVRAM intact before the front porch");
    video.advance(1);
    expect(video.read(destination, word) == 0x1234
        && video.read(destination + 510, word) == 0xabcd
        && video.read(destination + 3 * planeSize, word) == 0xfedc
        && video.read(destination + planeSize, word) == 0xbeef
        && video.read(destination + 512, word) == 0xcafe,
        "Front porch copies exactly one block in each selected plane, including during vertical blank");
    expect(video.read(operation, word) == 8, "Raster copy stays enabled after the transfer");

    put(0xe8002d, 2, byte);
    put(operation, 0, byte); // the high byte has no raster-copy control
    video.advance(1840); // front porch of the next scanline
    expect(video.read(destination + 512, word) == 0x1234,
        "A new destination is sampled each scanline without re-enabling raster copy");

    put(operation, 0);
    put(0xe8002d, 3, byte);
    video.advance(1840);
    expect(video.read(operation + 1, byte) == 0 && video.read(destination + 1024, word) == 0,
        "Clearing the control bit stops subsequent transfers");
}

void textScanline()
{
    X68000Video video;
    const auto put = [&video](unsigned address, std::uint16_t value) {
        expect(video.write(address, word, value), "Write to text scanline fixture");
    };
    // 8 columns per line, 2 visible lines, one column of visible pixels.
    const std::array<std::uint16_t, 8> timing{7, 0, 0, 1, 4, 0, 0, 2};
    for (unsigned i = 0; i < timing.size(); ++i) {
        put(0xe80000 + i * 2, timing[i]);
    }
    put(0xe80014, 0xffff);
    put(0xe80016, 0x03ff);
    put(0xe1fffe, 0x0001); // plane 0 at (1023,1023)
    put(0xe20000, 0x8000); // plane 1 at (0,0)
    put(0xe00000, 0x4000); // plane 0 at (1,0)
    put(0xe82200, 0xffff);
    put(0xe82202, 0x07c1); // R=63, G=B=1
    put(0xe82204, 0xf800);
    put(0xe82600, 0x0020);
    put(0xe80028, 0x0016);
    video.advance(2991); // 13th column, first visible line sampled
    put(0xe82202, 0x003e);
    video.advance(2531); // 24th column, V-DISP falls
    const std::array<std::uint32_t, 16> expected{
        0xff0404, 0, 0, 0, 0, 0, 0, 0,
        0, 0x00fb00, 0x0000fb, 0, 0, 0, 0, 0,
    };
    expect(video.frame().width == 8 && video.frame().height == 2
        && std::ranges::equal(video.frame().rgb, expected), "X/Y wrap and line sampling preserve the completed RGB image");
    put(0xe80028, 0x1016);
    video.advance(9202); // one more frame, with text routed to the buffer
    expect(video.frame().number == 2 && std::ranges::all_of(video.frame().rgb, [](auto rgb) { return rgb == 0; }),
        "Text VRAM buffer mode suppresses pixels while synchronization continues");
}

void guestDisplay(const char* output)
{
    std::vector<std::uint16_t> code;
    const auto emit = [&code](unsigned address, std::uint16_t data) {
        // MOVE.W #data,(address).L
        code.insert(code.end(), {0x33fc, data, static_cast<std::uint16_t>(address >> 16),
            static_cast<std::uint16_t>(address)});
    };
    for (unsigned i = 0; i < timing768.size(); ++i) {
        emit(0xe80000 + 2 * i, timing768[i]);
    }
    const std::array<std::uint16_t, 4> colors{0x07c0, 0xf800, 0x003e, 0xffc1};
    for (unsigned plane = 0; plane < colors.size(); ++plane) {
        emit(0xe82200 + 2 * (1u << plane), colors[plane]);
        for (unsigned y = 224; y < 288; ++y) {
            for (unsigned x = 112 + 144 * plane; x < 224 + 144 * plane; x += 16) {
                emit(0xe00000 + 0x20000 * plane + 128 * y + x / 8, 0xffff);
            }
        }
    }
    emit(0xe8221e, 0xffff);
    emit(0xe8002a, 0x01f0);
    for (unsigned y = 304; y < 320; ++y) {
        for (unsigned x = 112; x < 656; x += 16) {
            emit(0xe00000 + 128 * y + x / 8, 0xffff);
        }
    }
    emit(0xe82600, 0x0020);
    emit(0xe80028, 0x0016);
    code.push_back(0x60fe); // BRA.S to itself; CPU cycles continue advancing video.
    X68000 machine(images(code));
    machine.reset();
    const auto& video = machine.bus().video();
    for (unsigned step = 0; step < 50'000 && video.frame().number < 2; ++step) {
        expect(machine.step().status == StepStatus::executed && !machine.bus().fault(),
            "Guest display setup and loop run without exceptions");
    }
    const auto& frame = video.frame();
    expect(frame.number == 2 && frame.width == 768 && frame.height == 512
        && frame.rgb.size() == 768 * 512, "Guest program produces a complete 768-by-512 display");
    const std::array<std::uint32_t, 4> rgb{0xfb0000, 0x00fb00, 0x0000fb, 0xffff04};
    for (unsigned y = 0; y < frame.height; ++y) {
        for (unsigned x = 0; x < frame.width; ++x) {
            std::uint32_t expected = 0;
            if (y >= 224 && y < 288 && x >= 112 && x < 656 && (x - 112) % 144 < 112) {
                expected = rgb[(x - 112) / 144];
            }
            if (y >= 304 && y < 320 && x >= 112 && x < 656) {
                expected = 0xffffff;
            }
            expect(frame.rgb[y * frame.width + x] == expected, "Guest frame pixel matches the reference pattern");
        }
    }
    if (output) {
        std::ofstream ppm(output, std::ios::binary);
        ppm << "P6\n" << frame.width << ' ' << frame.height << "\n255\n";
        for (auto pixel : frame.rgb) {
            const char channels[]{static_cast<char>(pixel >> 16), static_cast<char>(pixel >> 8),
                static_cast<char>(pixel)};
            ppm.write(channels, sizeof(channels));
        }
        ppm.close();
        expect(static_cast<bool>(ppm), "Write the guest frame as a PPM image");
    }
}

void putByte(X68000Bus& bus, unsigned address, std::uint8_t value)
{
    expect(bus.write(address, byte, supervisor, value), "Peripheral byte write must be accepted");
}

void mfpTimers()
{
    X68000 machine(images({0x60fe})); // BRA.S to itself, 1 microsecond per step.
    machine.reset();
    auto& bus = machine.bus();
    putByte(bus, 0xe88017, 0x48);
    putByte(bus, 0xe88009, 0x30); // Enable C and D.
    putByte(bus, 0xe88023, 3);
    putByte(bus, 0xe88025, 2);
    putByte(bus, 0xe8801d, 0x11); // 4 MHz / 4 for both.
    machine.step();
    expect(bus.peek(0xe88023, byte, supervisor) == 2 && bus.peek(0xe88025, byte, supervisor) == 1,
        "Timer C and D count down after one microsecond");
    putByte(bus, 0xe88025, 5);
    machine.step();
    expect(bus.peek(0xe8800d, byte, supervisor) == 0x10 && bus.peek(0xe88025, byte, supervisor) == 5,
        "Running data write reloads at expiration and D pends under a mask");
    machine.step();
    expect(bus.peek(0xe8800d, byte, supervisor) == 0x30, "C and D pending bits are independent");
    putByte(bus, 0xe88015, 0x30);
    expect(bus.acknowledgeInterrupt(6) == 0x45 && bus.peek(0xe88011, byte, supervisor) == 0x20
        && !bus.acknowledgeInterrupt(6), "C takes priority and software EOI blocks D");
    putByte(bus, 0xe88011, 0xdf);
    expect(bus.acknowledgeInterrupt(6) == 0x44 && bus.peek(0xe88011, byte, supervisor) == 0x10,
        "Clearing C service releases D");
    putByte(bus, 0xe88017, 0x40);
    expect(bus.peek(0xe88011, byte, supervisor) == 0, "Automatic EOI clears the service register");
    putByte(bus, 0xe8801d, 0x00);
    const auto stoppedCount = bus.peek(0xe88025, byte, supervisor);
    machine.step();
    expect(stoppedCount && bus.peek(0xe88025, byte, supervisor) == stoppedCount, "Stopped count is stable");
    putByte(bus, 0xe88025, 0);
    putByte(bus, 0xe8801d, 1);
    machine.step();
    expect(bus.peek(0xe88025, byte, supervisor) == 255, "Timer data zero encodes 256 counts");
    putByte(bus, 0xe8800d, 0);
    putByte(bus, 0xe88007, 0x20); // Timer A event count on falling V-DISP.
    putByte(bus, 0xe88013, 0x20);
    putByte(bus, 0xe8801f, 1);
    putByte(bus, 0xe88019, 8);
    const std::array<std::uint16_t, 8> timing{7, 0, 0, 1, 4, 0, 0, 2};
    for (unsigned i = 0; i < timing.size(); ++i) {
        expect(bus.write(0xe80000 + i * 2, word, supervisor, timing[i]), "Program test video timing");
    }
    putByte(bus, 0xe80029, 0x16);
    for (int i = 0; i < 5; ++i) {
        machine.step();
    }
    expect(!bus.acknowledgeInterrupt(6), "V-DISP rise leaves falling-edge Timer A idle");
    machine.step();
    expect(bus.acknowledgeInterrupt(6) == 0x4d, "V-DISP fall clocks Timer A");
}

void systemIo()
{
    X68000Bus bus(images());
    expect(bus.peek(0xed0000, word, supervisor) == 0 && !bus.peek(0xed4000, byte, supervisor)
        && !bus.peek(0xed0000, byte, user), "SRAM size, initial contents and function code");
    expect(bus.write(0xed0000, word, supervisor, 0xffff) && bus.peek(0xed0000, word, supervisor) == 0,
        "Protected SRAM ignores writes");
    expect(bus.write(0xe8e00c, word, supervisor, 0xff31), "SRAM unlock uses the lower lane");
    expect(bus.write(0xed3ffe, word, supervisor, 0x1234) && bus.peek(0xed3fff, byte, supervisor) == 0x34,
        "SRAM supports both lanes through its last word");
    bus.beginReset();
    expect(bus.write(0xed3fff, byte, supervisor, 0x56) && bus.peek(0xed3ffe, word, supervisor) == 0x1234,
        "Reset relocks SRAM and preserves its contents");
    expect(bus.peek(0xe8a00e, word, supervisor) == 0xff01 && bus.peek(0xe8a013, byte, supervisor) == 1,
        "Power-on RTC has BCD date 1980-01-01");
    putByte(bus, 0xe8a01b, 9);
    putByte(bus, 0xe8a005, 7);
    putByte(bus, 0xe8a01b, 8);
    expect(bus.peek(0xe8a005, byte, supervisor) == 0, "RTC bank changes leave time registers independent");
    putByte(bus, 0xe8a01b, 9);
    expect(bus.peek(0xe8a005, byte, supervisor) == 7, "RTC retains bank 1 settings");
    putByte(bus, 0xe8a01f, 1);
    expect(bus.peek(0xe8a005, byte, supervisor) == 0, "RTC alarm reset clears bank 1 alarm values");
    putByte(bus, 0xe9a007, 0x92); // A/B input, C output, mode 0.
    putByte(bus, 0xe9a005, 0x12);
    putByte(bus, 0xe9a007, 0x05); // Set PC2.
    expect(bus.peek(0xe9a005, byte, supervisor) == 0x16 && bus.peek(0xe9a001, byte, supervisor) == 0xff,
        "PPI mode 0 input and C bit set");
    putByte(bus, 0xe9a007, 0x04);
    expect(bus.peek(0xe9a005, byte, supervisor) == 0x12, "PPI C bit reset preserves adjacent bits");

    using namespace std::chrono;
    X68000PowerState power;
    power.sram = bus.sram();
    power.clock = sys_days{year{1984}/2/28} + hours{23} + minutes{59} + seconds{59};
    X68000Bus restored(images(), power);
    expect(restored.peek(0xed3ffe, word, supervisor) == 0x1234
        && restored.peek(0xe8a001, byte, supervisor) == 9, "A second machine can restore a saved SRAM image and explicit RTC time");
    X68000SystemIo clock(power);
    clock.advance(999'999'999);
    expect(clock.readRtc(0) == 9 && clock.readRtc(7) == 8, "RTC retains subsecond fractions");
    clock.advance(1);
    expect(clock.readRtc(0) == 0 && clock.readRtc(2) == 0 && clock.readRtc(4) == 0
        && clock.readRtc(7) == 9 && clock.readRtc(8) == 2 && clock.readRtc(9) == 2 && clock.readRtc(6) == 3,
        "RTC rolls from February 28 to leap day at midnight");
    clock.writeRtc(13, 0);
    clock.advance(1'000'000'000);
    clock.reset();
    expect(clock.readRtc(0) == 0 && clock.readRtc(7) == 9, "RTC stop and machine reset preserve battery state");
    clock.writeRtc(13, 8);
    clock.advance(1'000'000'000);
    expect(clock.readRtc(0) == 1, "RTC resumes from frozen time");

    X68000SystemIo nonLeap(power);
    nonLeap.writeRtc(13, 9);
    nonLeap.writeRtc(11, 1);
    nonLeap.writeRtc(13, 8);
    nonLeap.advance(1'000'000'000);
    expect(nonLeap.readRtc(7) == 1 && nonLeap.readRtc(8) == 0 && nonLeap.readRtc(9) == 3,
        "A programmed RP5C15 leap counter controls February independently of the year digits");
}

void inputPorts()
{
    X68000 machine(images({0x60fe}));
    machine.reset();
    auto& bus = machine.bus();
    expect(bus.peek(0xe8e007, byte, supervisor) == 8 && bus.peek(0xe8802b, byte, supervisor) == 0,
        "Keyboard jack presence and initial MFP receive status");
    expect(!bus.read(0xe88000, byte, supervisor) && !bus.write(0xe98000, byte, supervisor, 2)
        && !bus.read(0xe8a000, byte, supervisor) && !bus.write(0xe9a000, byte, supervisor, 0),
        "The four odd-byte peripherals reject even-byte transfers");
    expect(bus.peek(0xe98008, word, supervisor) == 0xff04 && bus.peek(0xe8e006, byte, supervisor) == 0xff,
        "Word transfers and the system port still acknowledge the upper lane");
    putByte(bus, 0xe98001, 2);
    putByte(bus, 0xe98001, 0x60);
    putByte(bus, 0xe98005, 2);
    expect(bus.peek(0xe98005, byte, supervisor) == 0x60 && bus.read(0xe98005, byte, supervisor) == 0x60
        && bus.read(0xe98005, byte, supervisor) == 4, "SCC shares WR2 and consumes register selection on read");
    const auto sccB = [&bus](std::uint8_t reg, std::uint8_t value) {
        putByte(bus, 0xe98001, reg);
        putByte(bus, 0xe98001, value);
    };
    const auto runMicroseconds = [&machine](unsigned count) {
        for (unsigned i = 0; i < count; ++i) {
            expect(machine.step().status == StepStatus::executed, "Masked inputs leave the guest loop running");
        }
    };
    machine.joystick(0, 0x21);
    machine.joystick(1, 0x48);
    expect(bus.peek(0xe9a000, word, supervisor) == 0xffde && bus.peek(0xe9a003, byte, supervisor) == 0xb7,
        "Both PPI joystick ports expose active-low directions and buttons");

    machine.key(0x1d, true); // Ignored while KEY READY is low.
    putByte(bus, 0xe8802b, 1);
    runMicroseconds(4167);
    expect(bus.peek(0xe8802b, byte, supervisor) == 1, "Keyboard send gate prevents reception");
    putByte(bus, 0xe8e007, 8);
    putByte(bus, 0xe88017, 0x40);
    putByte(bus, 0xe88007, 0x10);
    putByte(bus, 0xe88013, 0x10);
    machine.key(0x1d, true);
    machine.key(0x1d, false);
    machine.mouse(150, -200, true, false);
    sccB(1, 0x10);
    sccB(3, 0xc1);
    sccB(9, 0x09);
    sccB(5, 2);
    runMicroseconds(2291);
    expect(bus.peek(0xe98001, byte, supervisor) == 4 && bus.interruptLevel() == 0,
        "SCC waits until the first character is complete");
    runMicroseconds(1);
    expect(bus.peek(0xe98001, byte, supervisor) == 5 && bus.interruptLevel() == 5,
        "A received mouse byte asserts level 5");
    runMicroseconds(1875);
    expect(bus.interruptLevel() == 6 && bus.acknowledgeInterrupt(6) == 0x4c && bus.interruptLevel() == 5,
        "Keyboard level 6 wins over the pending SCC receive");
    expect(bus.peek(0xe8802e, word, supervisor) == 0xff1d
        && bus.peek(0xe8802b, byte, supervisor) == 0x81
        && bus.read(0xe8802f, byte, supervisor) == 0x1d
        && bus.peek(0xe8802b, byte, supervisor) == 1, "MFP peek preserves a make code and UDR read consumes it");
    expect(bus.acknowledgeInterrupt(5) == 0x64 && bus.interruptLevel() == 0
        && bus.peek(0xe98003, byte, supervisor) == 0x91 && bus.read(0xe98003, byte, supervisor) == 0x91,
        "SCC IACK gives the B receive vector and packet flags");
    runMicroseconds(417);
    expect(bus.interruptLevel() == 0 && bus.peek(0xe98001, byte, supervisor) == 5,
        "SCC still receives while its interrupt is in service");
    putByte(bus, 0xe98001, 0x38);
    expect(bus.acknowledgeInterrupt(5) == 0x64 && bus.read(0xe98003, byte, supervisor) == 127,
        "Reset Highest IUS permits the second byte's interrupt");
    putByte(bus, 0xe98001, 0x38);
    runMicroseconds(3750);
    expect(bus.acknowledgeInterrupt(6) == 0x4c && bus.read(0xe8802f, byte, supervisor) == 0x9d,
        "Key release reaches the USART with bit 7 set");
    expect(bus.acknowledgeInterrupt(5) == 0x64 && bus.read(0xe98003, byte, supervisor) == 0x80
        && bus.peek(0xe98001, byte, supervisor) == 4, "Mouse Y saturates as signed -128 and FIFO drains");
}

void videoIrqPhases()
{
    // R0=5 and R7=1 at the 69.552 MHz /2 dot clock put V-DISP fall at 2761 ns.
    // With seven NOPs the fall is after the last NOP's IPL sample, before BTST starts.
    for (const unsigned nops : {5u, 7u}) {
        std::vector<std::uint16_t> code{0x46fc, 0x2000}; // MOVE #$2000,SR
        code.insert(code.end(), nops, 0x4e71);
        code.insert(code.end(), {0x0839, 4, 0x00e8, 0x8001, 0x4e71, 0x60fe});
        X68000 machine(images(code));
        machine.reset();
        machine.step();
        auto& bus = machine.bus();
        const std::array<std::uint16_t, 8> timing{5, 0, 0, 1, 5, 0, 0, 1};
        for (unsigned i = 0; i < timing.size(); ++i) {
            expect(bus.write(0xe80000 + i * 2, word, supervisor, timing[i]), "Set CRTC timing");
        }
        expect(bus.write(0xe80012, word, supervisor, 4), "Set the raster comparison to line 4");
        putByte(bus, 0xe80029, 0x16);
        putByte(bus, 0xe88017, 0x48); // Software EOI
        putByte(bus, 0xe88003, 0);
        putByte(bus, 0xe88007, 0x20);
        putByte(bus, 0xe88013, 0x20);
        putByte(bus, 0xe8801f, 1);
        putByte(bus, 0xe88019, 8);
        expect(bus.write(0x4d * 4 + 2, word, supervisor, 0x400), "Install Timer A vector");
        expect(bus.write(0x4e * 4 + 2, word, supervisor, 0x420), "Install raster IRQ vector");
        expect(bus.write(0x400, word, supervisor, 0x4e73)
            && bus.write(0x420, word, supervisor, 0x4e73), "Install RTE handlers");
        for (unsigned i = 0; i < nops; ++i) {
            expect(machine.step().cycles == 4, "Execute NOP before GPIP read");
        }
        expect(bus.video().signals().verticalDisplay == (nops == 5), "Set edge on either side of BTST entry");
        const auto readStart = machine.nanoseconds();
        const auto btst = machine.step();
        expect(btst.status == StepStatus::executed && btst.cycles == 20,
            "An edge after IPL sampling leaves the following BTST eligible to execute");
        expect((machine.cpuState().sr & 4) && machine.nanoseconds() - readStart == 2430,
            "GPIP data is sampled after the falling edge within BTST's existing cycle budget");
        expect(bus.peek(0xe8800b, byte, supervisor) == 0x20 && bus.peek(0xe8800f, byte, supervisor) == 0,
            "Timer A remains pending until the following IACK");
        const bool rasterBeforeIack = nops == 7;
        if (rasterBeforeIack) {
            // The raster-4 edge arrives at 5522 ns, after BTST's
            // 5230 ns endpoint and before IACK reads the vector.
            putByte(bus, 0xe88007, 0x60);
            putByte(bus, 0xe88013, 0x60);
        }
        const auto ackStart = machine.nanoseconds();
        const auto resumePc = machine.cpuState().pc;
        const auto ack = machine.step();
        expect(ack.cycles == 44 && machine.nanoseconds() - ackStart == 4400
            && machine.cpuState().pc == (rasterBeforeIack ? 0x420 : 0x400)
            && bus.peek(0xe8800f, byte, supervisor) == (rasterBeforeIack ? 0x40 : 0x20)
            && bus.peek(0xe8800b, byte, supervisor) == (rasterBeforeIack ? 0x20 : 0),
            "IACK selects the highest pending MFP source at its bus phase within 44 cycles");
        expect(bus.peek(0x1ffa, word, supervisor) == 0x2004, "IACK saves the condition from the GPIP read");
        expect(machine.step().cycles == 20 && machine.cpuState().pc == resumePc && (machine.cpuState().sr & 4),
            "RTE restores the GPIP result and resumes after BTST");
    }
}

void guestIrq()
{
    // MOVE.B #$40,$E88017; enable and unmask Timer D; load and start it; STOP #$2000.
    X68000 machine(images({0x13fc, 0x0040, 0x00e8, 0x8017, 0x13fc, 0x0010, 0x00e8, 0x8009,
        0x13fc, 0x0010, 0x00e8, 0x8015, 0x13fc, 0x0001, 0x00e8, 0x8025,
        0x13fc, 0x0007, 0x00e8, 0x801d, 0x4e72, 0x2000, 0x60fe}));
    machine.reset();
    auto& bus = machine.bus();
    expect(bus.write(0x44 * 4 + 2, word, supervisor, 0x0400), "Install Timer D vector");
    // MOVE.B #0,$E8801D; MOVE.B #$5A,$420; RTE.
    const std::array<std::uint16_t, 9> handler{0x13fc, 0, 0x00e8, 0x801d,
        0x13fc, 0x005a, 0, 0x0420, 0x4e73};
    for (unsigned i = 0; i < handler.size(); ++i) {
        expect(bus.write(0x400 + i * 2, word, supervisor, handler[i]), "Install Timer D handler");
    }
    for (int i = 0; i < 6; ++i) {
        expect(machine.step().status == StepStatus::executed && !bus.fault(), "Guest programs MFP and enters STOP");
    }
    expect(machine.cpuState().stopped, "Guest is waiting for an interrupt");
    const auto before = machine.nanoseconds();
    const auto cpuCycles = machine.cycles();
    expect(machine.step().status == StepStatus::exception && machine.cpuState().pc == 0x400
        && (machine.cpuState().sr & 0x0700) == 0x0600 && machine.cycles() == cpuCycles + 44
        && machine.nanoseconds() > before + 4400, "Virtual time advances in STOP and Timer D vectors at level 6");
    for (int i = 0; i < 3; ++i) {
        expect(machine.step().status == StepStatus::executed, "Guest handler executes and returns");
    }
    expect(bus.peek(0x420, byte, supervisor) == 0x5a && machine.cpuState().pc == 0xff003c,
        "The MFP handler writes a result and RTE resumes after STOP");

    std::vector<std::uint16_t> nops{0x46fc, 0x2000}; // MOVE #$2000,SR
    nops.insert(nops.end(), 11, 0x4e71);
    X68000 lateTimer(images(nops));
    lateTimer.reset();
    lateTimer.step();
    auto& lateBus = lateTimer.bus();
    putByte(lateBus, 0xe88017, 0x40);
    putByte(lateBus, 0xe88009, 0x10);
    putByte(lateBus, 0xe88015, 0x10);
    putByte(lateBus, 0xe88025, 1);
    putByte(lateBus, 0xe8801d, 3); // Timer D expires at 4000 ns, after NOP 10 samples IPL.
    expect(lateBus.write(0x44 * 4 + 2, word, supervisor, 0x400), "Install the late Timer D vector");
    for (int i = 0; i < 10; ++i) {
        expect(lateTimer.step().cycles == 4, "NOPs reach Timer D expiry");
    }
    expect(lateBus.interruptLevel() == 6 && lateTimer.step().cycles == 4,
        "A timer expiry at the instruction endpoint is visible after the IPL sample");
    expect(lateTimer.step().cycles == 44 && lateTimer.cpuState().pc == 0x400,
        "The next IPL sample takes the pending MFP timer interrupt");

    X68000 serial(images({0x4e72, 0x2000, 0x60fe}));
    serial.reset();
    auto& serialBus = serial.bus();
    expect(serialBus.write(0x64 * 4 + 2, word, supervisor, 0x0400), "Install SCC B receive vector");
    // MOVE.B $E98003.L,D0; RTE.
    const std::array<std::uint16_t, 4> receive{0x1039, 0x00e9, 0x8003, 0x4e73};
    for (unsigned i = 0; i < receive.size(); ++i) {
        expect(serialBus.write(0x400 + i * 2, word, supervisor, receive[i]), "Install SCC receive handler");
    }
    const std::array<std::uint8_t, 10> sccSetup{1, 0x08, 2, 0x60, 3, 0xc1, 9, 0x09, 5, 2};
    serial.mouse(0, 0, false, true);
    for (const auto value : sccSetup) {
        putByte(serialBus, 0xe98001, value);
    }
    expect(serial.step().status == StepStatus::executed && serial.cpuState().stopped,
        "A guest can also wait in STOP for SCC receive");
    expect(serial.step().status == StepStatus::exception && serial.cpuState().pc == 0x400
        && (serial.cpuState().sr & 0x0700) == 0x0500, "The first SCC mouse byte wakes the CPU at level 5");
    expect(serial.step().status == StepStatus::executed && (serial.cpuState().d[0] & 0xff) == 2
        && serial.step().status == StepStatus::executed && serial.cpuState().pc == 0xff0014,
        "Guest input handler reads the right button and RTE resumes after STOP");
}

void mediaFormats()
{
    const auto blank = FloppyImage::blankXdf();
    expect(blank.size() == 1'261'568, "A blank 2HD disk has 1232 sectors of 1024 bytes");
    expect(blank.front() == 0, "An empty data disk has no IPL entry point");
    constexpr std::array<std::uint8_t, 15> bpb{
        0x00, 0x04, 1, 1, 0, 2, 192, 0, 0xd0, 4, 0xfe, 2, 0, 8, 0,
    };
    expect(std::ranges::equal(std::span(blank).subspan(11, bpb.size()), bpb)
        && blank[26] == 2 && blank[27] == 0, "BPB describes a standard Human68k 2HD disk");
    const auto fat = std::span(blank).subspan(1024, 2048);
    constexpr std::array<std::uint8_t, 3> reserved{0xfe, 0xff, 0xff};
    expect(std::ranges::equal(fat.first(3), reserved)
        && std::ranges::all_of(fat.subspan(3), [](auto value) { return value == 0; })
        && std::ranges::equal(fat, std::span(blank).subspan(3072, 2048)),
        "Both FAT12 copies reserve the first two entries and leave all data clusters free");
    expect(std::ranges::all_of(std::span(blank).subspan(5120, 6144),
        [](auto value) { return value == 0; }), "All 192 root entries are empty");

    expect(!FloppyImage::xdf({1, 2, 3}, false), "Reject a truncated XDF");
    auto d88 = ace88::D88Image::parse(ace88::D88Image::blank(true), 1);
    const std::array<ace88::SectorId, 1> id{{{0, 0, 1, 3}}};
    expect(d88 && d88->formatTrack(0, 0, id, 0x7b), "Construct an independent D88 track fixture");
    auto protectedDisk = FloppyImage::d88(d88->bytes(), 1, true);
    expect(protectedDisk && protectedDisk->writeProtected() && protectedDisk->read(0, 0, 0)[0] == 0x7b,
        "D88 adaptation preserves sector and protection");
    auto writable = FloppyImage::d88(d88->bytes(), 1, false);
    std::array<std::uint8_t, 1024> data{};
    data.fill(0x12);
    expect(writable.has_value(), "Mount writable D88");
    writable->write(0, 0, 0, data);
    const auto restored = FloppyImage::d88(writable->bytes(), 1, false);
    expect(restored && restored->read(0, 0, 0)[1023] == 0x12, "D88 write persists through serialization");

    std::vector<std::uint8_t> dim(256 + 8192, 0);
    constexpr std::string_view magic = "DIFC HEADER  ";
    std::ranges::copy(magic, dim.begin() + 0xab);
    dim[2] = 1; // Only head 1 of cylinder 0 is stored.
    std::fill(dim.begin() + 256, dim.end(), 0x5a);
    auto image = FloppyImage::dim(dim, false);
    expect(image && image->read(0, 0, 0)[0] == 0xe5 && image->read(0, 1, 0)[0] == 0x5a,
        "DIFC track map decodes omitted tracks as E5");
    image->write(0, 0, 3, data);
    const auto saved = image->bytes();
    expect(saved.size() == 256 + 2 * 8192 && saved[1] == 1 && saved[2] == 1,
        "Writing to an omitted DIM track inserts it into the image");
    auto reread = FloppyImage::dim({saved.begin(), saved.end()}, false);
    expect(reread && reread->read(0, 0, 3)[1023] == 0x12 && reread->read(0, 0, 4)[0] == 0xe5
        && reread->read(0, 1, 0)[0] == 0x5a, "DIM write preserves adjacent sectors and stored tracks");
    dim.pop_back();
    expect(!FloppyImage::dim(std::move(dim), false), "Reject DIM whose encoded track overruns the image");
}

void floppyDriveDetection()
{
    constexpr auto data = 0xe94003;
    for (const unsigned count : {2, 3, 4}) {
        X68000 machine(images({0x60fe}), {}, {.floppyDrives = count});
        machine.reset();
        auto& bus = machine.bus();
        // IOCS _B_RECALI probes each unit with forced READY, then reads ST0.
        putByte(bus, 0xe90001, 0x1b);
        putByte(bus, 0xe90003, 0x40);
        unsigned detected = 0;
        for (unsigned unit = 0; unit < 4; ++unit) {
            putByte(bus, data, 0x07);
            putByte(bus, data, unit);
            putByte(bus, data, 0x08);
            expect(bus.read(data, byte, supervisor) == ((unit < count ? 0x20u : 0x70u) | unit),
                "Recalibrate reports equipment check only for an unconnected FDD under forced ready");
            expect(bus.read(data, byte, supervisor) == 0, "Sense Interrupt also returns the cylinder byte");
            putByte(bus, data, 0x04);
            putByte(bus, data, unit);
            const auto status = bus.read(data, byte, supervisor).value();
            detected += (status & 0x10) != 0;
        }
        expect(detected == count, "Only connected FDDs at cylinder zero report Track 0");
        for (unsigned unit = 0; unit < 4; ++unit) {
            auto image = FloppyImage::xdf(std::vector<std::uint8_t>(FloppyImage::xdfBytes), true);
            expect(bus.mountFloppy(unit, std::move(*image)) == (unit < count),
                "Media can only be mounted in connected FDDs");
        }
    }
}

void formatTrack()
{
    X68000Fdc fdc(2);
    const std::vector<std::uint8_t> original(FloppyImage::xdfBytes, 0x31);
    const auto mount = [&](bool readOnly) {
        expect(fdc.mount(0, *FloppyImage::xdf(original, readOnly)), "Mount standard 2HD media");
        fdc.write(3, 0x80);
    };
    const auto issue = [&](std::initializer_list<std::uint8_t> command) {
        for (const auto value : command) fdc.write(1, value);
    };
    const auto seek = [&](std::uint8_t cylinder) {
        issue({0x0f, 0, cylinder});
        issue({0x08});
        expect(fdc.read(1) == 0x20, "Seek completes on a ready drive");
        fdc.consumeRead(1);
        expect(fdc.read(1) == cylinder, "Sense Interrupt returns the selected cylinder");
        fdc.consumeRead(1);
    };
    const auto format = [&](std::uint8_t head) {
        issue({0x4d, static_cast<std::uint8_t>(head << 2), 3, 8, 0x54, 0xe5});
    };
    const auto ids = [](std::uint8_t cylinder, std::uint8_t head) {
        std::array<std::uint8_t, 32> bytes{};
        for (unsigned i = 0; i < 8; ++i) {
            bytes[i * 4] = cylinder;
            bytes[i * 4 + 1] = head;
            bytes[i * 4 + 2] = static_cast<std::uint8_t>(8 - i);
            bytes[i * 4 + 3] = 3;
        }
        return bytes;
    };
    const auto send = [&](std::span<const std::uint8_t> bytes) {
        for (const auto value : bytes) {
            fdc.advance(16'000);
            expect(fdc.drq(), "Format requests each CHRN byte on the DMA channel");
            fdc.write(1, value);
        }
    };
    const auto result = [&] {
        expect(!fdc.drq() && fdc.irq() && (fdc.read(0) & 0xc0) == 0xc0,
            "Format terminates with a result and an interrupt");
        std::array<std::uint8_t, 7> bytes{};
        for (auto& value : bytes) {
            value = fdc.read(1);
            fdc.consumeRead(1);
        }
        expect(fdc.read(0) == 0x80, "Format returns seven result bytes");
        return bytes;
    };
    const auto track0 = ids(0, 0);
    mount(false);
    format(0);
    send(std::span(track0).first(31));
    expect(std::ranges::equal(fdc.image(0), original), "No sector changes before the full ID table arrives");
    send(std::span(track0).last(1));
    fdc.terminalCount();
    expect(result()[0] == 0, "A complete standard track format succeeds");
    auto expected = original;
    constexpr auto trackBytes = 8 * 1024;
    std::fill_n(expected.begin(), trackBytes, 0xe5);
    expect(std::ranges::equal(fdc.image(0), expected), "Format fills just the selected track");

    mount(true);
    format(0);
    const auto protectedResult = result();
    expect(protectedResult[0] == 0x40 && protectedResult[1] == 2 &&
        std::ranges::equal(fdc.image(0), original), "Write protection rejects format before DMA");

    mount(false);
    format(0);
    send(std::span(track0).first(12));
    fdc.terminalCount();
    const auto shortResult = result();
    expect(shortResult[0] == 0x40 && shortResult[1] == 0x10
        && std::ranges::equal(fdc.image(0), original), "Early terminal count leaves the whole track intact");
    format(0);
    send(std::span(track0).first(12));
    fdc.advance(16'000);
    fdc.advance(16'000);
    expect(result()[1] == 0x10 && std::ranges::equal(fdc.image(0), original),
        "Missed DRQ leaves the whole track intact");
    format(0);
    send(std::span(track0).first(12));
    fdc.reset();
    expect(fdc.read(0) == 0x80 && !fdc.drq() && !fdc.irq()
        && std::ranges::equal(fdc.image(0), original), "Reset cancels the transfer without a write");

    fdc.write(3, 0x80);
    format(0);
    auto duplicate = track0;
    duplicate[30] = 2;
    send(duplicate);
    expect(result()[0] == 0x50 && std::ranges::equal(fdc.image(0), original),
        "An invalid final CHRN leaves every sector unchanged");
    seek(76);
    format(1);
    send(ids(76, 1));
    expect(result()[0] == 4, "The last real track can be formatted");
    expected = original;
    std::fill(expected.end() - trackBytes, expected.end(), 0xe5);
    seek(77);
    format(0);
    send(ids(77, 0));
    expect(result()[0] == 0 && std::ranges::equal(fdc.image(0), expected),
        "The 155th track succeeds without resizing or altering the disk");
    format(1);
    expect(result()[0] == 0x54 && std::ranges::equal(fdc.image(0), expected),
        "The 156th track is outside the compatibility boundary");
}

void floppyTiming()
{
    X68000Fdc fdc(2);
    std::vector<std::uint8_t> disk(FloppyImage::xdfBytes, 0x35);
    expect(fdc.mount(0, *FloppyImage::xdf(disk, false))
        && fdc.mount(1, *FloppyImage::xdf(disk, true)), "Mount two standard 2HD disks");
    const auto issue = [&fdc](std::initializer_list<std::uint8_t> command) {
        for (auto value : command) fdc.write(1, value);
    };
    const auto read = [&fdc]() {
        auto value = fdc.read(1);
        fdc.consumeRead(1);
        return value;
    };
    fdc.write(3, 0x80);
    fdc.write(3, 0x81);
    expect(fdc.takeActivity() == 0, "Spinning motors do not report media activity");
    issue({3, 0xd0, 0x10});
    issue({0x0f, 0, 10});
    issue({0x0f, 1, 2});
    expect(fdc.read(0) == 0x83 && !fdc.irq() && fdc.nextEvent() == 6'000'000,
        "Two seek operations set independent MSR bits and defer their interrupts");
    expect(fdc.takeActivity() == 3 && fdc.takeActivity() == 3, "Both drives report their ongoing seek");
    issue({8});
    expect(read() == 0x80, "Sense Interrupt cannot consume a seek in progress");
    fdc.advance(5'999'999);
    expect(!fdc.irq(), "No IRQ before the last step");
    fdc.advance(1);
    expect(fdc.irq() && fdc.read(0) == 0x81, "Short seek finishes while the other drive is still busy");
    expect(fdc.takeActivity() == 1, "Completed drive no longer reports ongoing seek");
    issue({8});
    expect(read() == 0x21 && read() == 2, "Seek reports the completed unit and cylinder");
    fdc.advance(24'000'000);
    issue({8});
    expect(read() == 0x20 && read() == 10, "Ten cylinders at SRT D take 30 ms");
    issue({3, 0xe0, 0x10});
    issue({7, 0});
    expect(fdc.nextEvent() == 20'000'000 && !fdc.irq(), "Recalibrate uses the new SRT");
    fdc.advance(20'000'000);
    issue({8});
    expect(read() == 0x20 && read() == 0, "Recalibrate reaches track zero");

    fdc.reset();
    fdc.write(3, 0x80);
    issue({0x4a, 0});
    expect(fdc.nextEvent() == 2'688'000 && !fdc.irq() && !fdc.drq(),
        "Read ID waits for the first physical ID without requesting DMA");
    fdc.advance(2'688'000);
    const auto readResult = [&]() {
        std::array<std::uint8_t, 7> bytes{};
        for (auto& value : bytes) value = read();
        return bytes;
    };
    expect(fdc.irq() && readResult()[5] == 1, "Read ID reports the first record");
    expect(fdc.takeActivity() == 1 && fdc.takeActivity() == 0,
        "A completed Read ID is latched until the host observes it");
    fdc.write(3, 0x80);
    issue({0x46, 0, 0, 0, 2, 3, 3, 0x35, 0xff});
    expect(fdc.takeActivity() == 1 && fdc.takeActivity() == 1, "Read is active during rotational wait");
    expect(fdc.nextEvent() == 19'856'000 && !fdc.drq(), "Repeated motor on preserves the phase");
    fdc.advance(19'855'999);
    expect(!fdc.drq(), "No DMA request before the data field");
    fdc.advance(1);
    for (unsigned i = 0; i < 1024; ++i) {
        expect(fdc.drq() && read() == 0x35, "All sector bytes arrive at the wire rate");
        fdc.advance(16'000);
    }
    expect(!fdc.drq() && fdc.nextEvent() == 2'848'000, "Multisector DMA waits through the gap");
    fdc.advance(2'848'000);
    expect(fdc.drq(), "The next data field restarts DMA");
    fdc.terminalCount();
    readResult();
    issue({0x45, 4, 0, 1, 1, 3, 1, 0x35, 0xff});
    expect(fdc.takeActivity() == 1, "Write is active during rotational wait");
    expect(fdc.nextEvent() == 128'202'667 && !fdc.drq(), "Changing heads keeps spindle phase");
    fdc.reset();
    expect(!fdc.nextEvent() && !fdc.drq() && !fdc.irq(), "Reset cancels pending rotational work");

    fdc.write(3, 0x80);
    issue({3, 0xd0, 0x10});
    issue({0x0f, 0, 2});
    fdc.setTimingWaits(false);
    expect(fdc.nextEvent() == 6'000'000 && !fdc.irq(), "A scheduled seek keeps its deadline");
    fdc.advance(6'000'000);
    issue({8});
    expect(read() == 0x20 && read() == 2, "The pending seek still reaches its target");
    issue({7, 0});
    expect(!fdc.nextEvent() && fdc.irq(), "Recalibrate completes immediately with waits off");
    issue({8});
    expect(read() == 0x20 && read() == 0, "Immediate recalibrate reaches track zero");
    issue({0x4a, 0});
    expect(!fdc.nextEvent() && fdc.irq() && readResult()[5] == 1, "Read ID skips rotational wait");
    issue({0x46, 0, 0, 0, 2, 3, 2, 0x35, 0xff});
    expect(fdc.nextEvent() == 16'000 && !fdc.drq(), "Read skips the sector gap but retains the byte interval");
    fdc.advance(16'000);
    expect(fdc.drq() && read() == 0x35 && fdc.nextEvent() == 16'000, "DMA data and byte cadence are preserved");
    fdc.terminalCount();
    readResult();
    fdc.setTimingWaits(true);
    issue({0x45, 0, 0, 0, 2, 3, 2, 0x35, 0xff});
    expect(!fdc.drq() && fdc.nextEvent().value_or(0) > 16'000, "Enabling waits restores rotational timing");

    X68000 machine(images({0x60fe}), {}, {.deviceWaits = false});
    machine.reset();
    auto& bus = machine.bus();
    expect(bus.mountFloppy(0, *FloppyImage::xdf(disk, true)), "Mount a disk through the machine bus");
    expect(bus.write(0xe94007, byte, supervisor, 0x80), "Turn on drive 0 motor");
    const auto busCommand = [&bus](std::initializer_list<std::uint8_t> command) {
        for (auto value : command) {
            expect(bus.write(0xe94003, byte, supervisor, value), "The FDC command port is accessible");
        }
    };
    busCommand({3, 0xd0, 0x10});
    busCommand({0x0f, 0, 2});
    expect(bus.peek(0xe94001, byte, supervisor) == 0x80, "Startup waits setting reaches the FDC");
    bus.setDeviceWaits(true);
    busCommand({0x0f, 0, 3});
    expect(bus.peek(0xe94001, byte, supervisor) == 0x81, "The machine enables waits for the next seek");
}

void mfpReadWait()
{
    X68000 machine(images({
        0x207c, 0x00e8, 0x8000, // MOVEA.L #$E88000,A0
        0x1028, 0x0001,         // MOVE.B 1(A0),D0
        0x3010,                 // MOVE.W (A0),D0
        0x2010,                 // MOVE.L (A0),D0
        0x1140, 0x0003,         // MOVE.B D0,3(A0)
        0x3010,                 // Read at 16 MHz, waits enabled
        0x3010,                 // Read at 16 MHz, waits disabled
        0x3010,                 // Read at 16 MHz, waits enabled again
    }));
    machine.reset();
    const auto step = [&machine](unsigned cycles, unsigned elapsed, std::string_view message) {
        const auto start = machine.nanoseconds();
        const auto startCycles = machine.cycles();
        const auto result = machine.step();
        expect(result.status == StepStatus::executed && result.cycles == cycles
            && machine.cycles() - startCycles == cycles && machine.nanoseconds() - start == elapsed, message);
    };
    step(12, 1200, "Loading the MFP address adds no wait");
    step(12, 1630, "An MFP byte read adds 430 ns at 10 MHz");
    step(8, 1230, "An MFP word read adds one wait");
    step(12, 2060, "An MFP long read adds two waits");
    step(12, 1200, "An MFP write has no read wait");
    machine.setCpuMode(X68000CpuMode::mhz16);
    step(8, 738, "An MFP read adds 258 ns at 16 MHz");
    machine.bus().setDeviceWaits(false);
    step(8, 480, "Disabling device waits removes the MFP read wait");
    machine.bus().setDeviceWaits(true);
    step(8, 738, "Enabling device waits restores MFP read timing");
}

void windrv()
{
    constexpr auto port = 0xe9f000u;
    X68000 machine(images({0x1039, 0x00e9, 0xf000})); // MOVE.B port,D0
    machine.reset();
    expect(machine.step().status == StepStatus::executed && machine.cpuState().d[0] == 'X',
        "Disabled WINDRV must allow the original driver's unprotected identification read");
    expect(!machine.bus().write(port, byte, supervisor, 0x40), "Disabled port rejects execution");

    constexpr unsigned header = 0x4000;
    X68000 enabled(images({
        0x1039, 0x00e9, 0xf000, // MOVE.B port,D0
        0x2a7c, 0, header,      // MOVEA.L #header,A5
        0x7040,                 // MOVEQ #$40,D0
        0x13c0, 0x00e9, 0xf000, // MOVE.B D0,port
        0x7040, 0x13c0, 0x00e9, 0xf000,
#ifdef _WIN32
        0x7057, 0x13c0, 0x00e9, 0xf000,
        0x704d, 0x13c0, 0x00e9, 0xf000,
#endif
        0x705f, 0x13c0, 0x00e9, 0xf000,
        0x2a7c, 0x001f, 0xffea, // Header fits but the drive base falls outside RAM
        0x7040, 0x13c0, 0x00e9, 0xf000,
        0x7040, 0x13c0, 0x00e9, 0xf000
    }), {}, {.sharedFolder = "local"});
    enabled.reset();
    auto& bus = enabled.bus();
    expect(enabled.step().status == StepStatus::executed && enabled.cpuState().d[0] == 'W',
        "Both drivers recognize the synchronous WINDRV identifier");
    expect(bus.peek(port, byte, supervisor) == 'W' && !bus.read(port, byte, user)
        && !bus.read(port, byte, program) && !bus.read(port, word, supervisor)
        && !bus.read(port + 1, byte, supervisor) && !bus.write(port, word, supervisor, 0x40),
        "Only the supervisor data byte at port zero identifies WINDRV");
    putByte(bus, header, 22); // Human68k 3.02 supplies the drive base after the declared length.
    putByte(bus, header + 2, 0x40);
    putByte(bus, header + 13, 0xff);
    putByte(bus, header + 14, 0xab);
    putByte(bus, header + 22, 2);
    enabled.step();
    enabled.step();
    X68000Dma dma;
    dma.write(5, 0x02);
    dma.write(0x0b, 1);
    dma.write(0x0e, 0x40);
    dma.write(0x0f, 2);
    dma.write(0x15, 0xe9);
    dma.write(0x16, 0xf0);
    dma.write(0x31, 5);
    dma.write(7, 0x80);
    expect(!dma.service(bus, 0, true) && dma.read(1) == 10
        && bus.peek(header + 13, byte, supervisor) == 0xff && enabled.cpuState().d[0] == 0x40,
        "A DMA write cannot submit a CPU request");
    expect(enabled.step().cycles == 16 && enabled.cpuState().d[0] == 0 && enabled.cpuState().a[5] == header
        && bus.peek(header + 13, byte, supervisor) == 1 && bus.peek(header + 14, byte, supervisor) == 0xab
        && bus.peek(header + 22, byte, supervisor) == 2,
        "Initialization returns one unit without changing drive base or resident address");
    putByte(bus, header, 26);
    putByte(bus, header + 13, 0xff);
    enabled.step();
    enabled.step();
    expect(enabled.cpuState().d[0] == 0 && bus.peek(header + 13, byte, supervisor) == 1,
        "A longer request containing the drive base is also valid");
#ifdef _WIN32
    expect(!bus.takeWindrvActivity(), "Identification and initialization do not perform host requests");
    putByte(bus, header + 2, 0x57);
    putByte(bus, header + 18, 0xff);
    enabled.step();
    enabled.step();
    expect(enabled.cpuState().d[0] == 0 && bus.peek(header + 18, word, supervisor) == 0,
        "Human68k can check the mounted remote medium");
    expect(bus.takeWindrvActivity() && !bus.takeWindrvActivity(), "Report each synchronous request once");
    putByte(bus, header + 2, 0x4d);
    enabled.step();
    enabled.step();
    expect(enabled.cpuState().d[0] == 0x700d && bus.peek(header + 3, byte, supervisor) == 0x0d
        && bus.peek(header + 4, byte, supervisor) == 0x70, "Read-only share rejects writes");
    expect(bus.takeWindrvActivity(), "Completed failed requests also yield to the frontend");
#endif
    putByte(bus, header + 2, 0x5f);
    enabled.step();
    enabled.step();
    expect(enabled.cpuState().d[0] == 0x5003 && bus.peek(header + 3, byte, supervisor) == 3
        && bus.peek(header + 4, byte, supervisor) == 0x50, "Unsupported command returns low byte first");
    putByte(bus, 0x1fffea, 22);
    putByte(bus, 0x1fffec, 0x40);
    enabled.step();
    enabled.step();
    expect(enabled.step().status == StepStatus::executed && enabled.cpuState().d[0] == 0x5003
        && !bus.fault(), "Out-of-range request fails without accessing the bus");
    putByte(bus, 0x1fffea, 26);
    putByte(bus, 0x1fffed, 0xaa);
    enabled.step();
    enabled.step();
    expect(enabled.cpuState().d[0] == 0x5003 && bus.peek(0x1fffed, byte, supervisor) == 0xaa,
        "Truncated header is rejected before any write");
}

void diskIo()
{
    X68000 machine(images({0x60fe}));
    machine.reset();
    auto& bus = machine.bus();
    expect(bus.peek(0xe84000, word, supervisor) == 0, "DMA channel is idle at reset");
    expect(bus.peek(0xe94000, word, supervisor) == 0xff80
        && !bus.read(0xe94000, byte, supervisor), "FDC is ready for commands on its low byte lane");
    putByte(bus, 0xe94003, 8);
    expect(bus.read(0xe94003, byte, supervisor) == 0x80, "Sense Interrupt with no completion returns invalid status");
    putByte(bus, 0xe94003, 4);
    putByte(bus, 0xe94003, 0);
    expect(bus.read(0xe94003, byte, supervisor) == 0x18, "An empty drive at track zero is not ready");
    putByte(bus, 0xe84027, 0x62);
    putByte(bus, 0xe84005, 0x82);
    putByte(bus, 0xe84007, 0x88);
    expect(bus.peek(0xe84001, byte, supervisor) == 0x0d && bus.acknowledgeInterrupt(3) == 0x62,
        "Starting with zero MTC raises the DMA error vector");

    std::vector<std::uint8_t> source(FloppyImage::xdfBytes);
    for (unsigned i = 0; i < 1024; ++i) {
        source[i] = static_cast<std::uint8_t>(i ^ (i >> 5));
    }
    expect(bus.mountFloppy(0, *FloppyImage::xdf(source, false)), "Mount writable XDF");
    putByte(bus, 0xe94007, 0x80);
    putByte(bus, 0xe9c003, 0x70);
    putByte(bus, 0xe9c001, 4);
    putByte(bus, 0xe84025, 0x60);
    putByte(bus, 0xe84029, 5);
    putByte(bus, 0xe84031, 5);
    putByte(bus, 0xe84039, 5);
    const auto putWord = [&bus](unsigned address, unsigned value) {
        expect(bus.write(address, word, supervisor, static_cast<std::uint16_t>(value)), "DMA word register write");
    };
    putWord(0xe84014, 0x00e9);
    putWord(0xe84016, 0x4003);
    const auto issue = [&bus](std::uint8_t command, std::uint8_t sector) {
        const std::array<std::uint8_t, 9> bytes{command, 0, 0, 0, sector, 3, 8, 0x1b, 0xff};
        for (const auto value : bytes) {
            putByte(bus, 0xe94003, value);
        }
    };
    const auto result = [&bus]() {
        std::array<std::uint8_t, 7> result{};
        for (auto& value : result) {
            const auto read = bus.read(0xe94003, byte, supervisor);
            expect(read.has_value(), "FDC result register is readable");
            value = static_cast<std::uint8_t>(*read);
        }
        return result;
    };
    const auto waitDma = [&machine, &bus]() {
        const auto deadline = machine.nanoseconds() + 200'000'000;
        while (machine.nanoseconds() < deadline && bus.interruptLevel() < 3) {
            machine.step();
        }
    };
    putWord(0x4000, 0);
    putWord(0x4002, 0x4400);
    putWord(0x4004, 256);
    putWord(0x4006, 0);
    putWord(0x4008, 0x4a00);
    putWord(0x400a, 768);
    putWord(0xe8401a, 2);
    putWord(0xe8401e, 0x4000);
    putByte(bus, 0xe84005, 0x8a);
    putByte(bus, 0xe84006, 4);
    putByte(bus, 0xe84007, 0x88);
    expect(bus.peek(0xe84000, byte, supervisor) == 8 && bus.peek(0x4400, word, supervisor) == 0,
        "Starting an external request waits for FDC DRQ");
    issue(0x46, 1);
    waitDma();
    expect(bus.interruptLevel() == 3 && bus.acknowledgeInterrupt(3) == 0x60
        && bus.interruptLevel() == 1 && bus.acknowledgeInterrupt(1) == 0x70,
        "DMA completion has priority over the FDC result interrupt");
    expect(result() == std::array<std::uint8_t, 7>{0, 0, 0, 0, 0, 1, 3},
        "Terminal count returns a successful result for the requested CHRN");
    for (unsigned i = 0; i < 1024; ++i) {
        const unsigned address = i < 256 ? 0x4400 + i : 0x4a00 + (i - 256);
        expect(bus.peek(address, byte, supervisor) == source[i], "DMA array chain preserves the complete sector");
    }
    putByte(bus, 0xe84000, 0xff);
    putWord(0x4000, 0);
    putWord(0x4002, 0x4800);
    putWord(0x4004, 1);
    putWord(0x4006, 0);
    putWord(0x4008, 0x4020);
    putWord(0x4020, 0);
    putWord(0x4022, 0x4900);
    putWord(0x4024, 1);
    putWord(0x4026, 0);
    putWord(0x4028, 0);
    putWord(0xe8401e, 0x4000);
    putByte(bus, 0xe84005, 0x8e);
    putByte(bus, 0xe84007, 0x88);
    issue(0x46, 1);
    waitDma();
    expect(bus.acknowledgeInterrupt(3) == 0x60 && bus.acknowledgeInterrupt(1) == 0x70 && result()[0] == 0
        && bus.peek(0x4800, byte, supervisor) == source[0] && bus.peek(0x4900, byte, supervisor) == source[1],
        "A linked chain follows BAR and ends on a null link");
    putByte(bus, 0xe84000, 0xff);
    putByte(bus, 0xe84005, 0x32);
    putWord(0xe8400a, 1024);
    putWord(0xe8400e, 0x5000);
    for (unsigned i = 0; i < 1024; ++i) {
        putByte(bus, 0x5000 + i, static_cast<std::uint8_t>(0xc3 ^ i));
    }
    putByte(bus, 0xe84007, 0x88);
    issue(0x45, 2);
    waitDma();
    expect(bus.acknowledgeInterrupt(3) == 0x60 && bus.acknowledgeInterrupt(1) == 0x70
        && result()[0] == 0, "DMA writes a sector and terminates the FDC command");
    for (unsigned i = 0; i < 1024; ++i) {
        expect(bus.floppyImage(0)[1024 + i] == static_cast<std::uint8_t>(0xc3 ^ i),
            "The serialized XDF contains the guest-written sector");
    }
    expect(bus.mountFloppy(0, *FloppyImage::xdf(source, true)), "Mount protected XDF");
    issue(0x45, 2);
    const auto protectedResult = result();
    expect(protectedResult[0] == 0x40 && protectedResult[1] == 2 && bus.floppyImage(0)[1024] == 0,
        "An attempted write to protected media leaves the bytes unchanged");

    putByte(bus, 0xe84000, 0xff);
    putWord(0xe8400a, 1);
    putByte(bus, 0xe84005, 0xb2);
    putByte(bus, 0xe84007, 0x88);
    putByte(bus, 0xe84006, 0xff);
    expect(bus.peek(0xe84001, byte, supervisor) == 2 && bus.acknowledgeInterrupt(3) == 0x62,
        "An active DMA channel rejects an SCR change with a timing error");
    issue(0x46, 1);
    const auto overrunDeadline = machine.nanoseconds() + 200'000'000;
    while (machine.nanoseconds() < overrunDeadline && bus.interruptLevel() == 0) {
        machine.step();
    }
    expect(bus.acknowledgeInterrupt(1) == 0x70 && result()[1] == 0x10,
        "An unserviced FDC request ends with overrun");

    putByte(bus, 0xe84000, 0xff);
    putWord(0xe8400a, 1);
    putWord(0xe8400c, 0x0020);
    putWord(0xe8400e, 0);
    putByte(bus, 0xe84006, 4);
    putByte(bus, 0xe84007, 0x88);
    issue(0x46, 1);
    waitDma();
    expect(!bus.fault() && bus.peek(0xe84001, byte, supervisor) == 9 && bus.acknowledgeInterrupt(3) == 0x62,
        "A failed DMA memory cycle produces its error IRQ without a CPU bus exception");

    bus.beginReset();
    expect(bus.mountFloppy(0, *FloppyImage::xdf(source, false), true), "Host manages writable media eject");
    putByte(bus, 0xe94005, 0x21);
    putByte(bus, 0xe94005, 0);
    expect(bus.takeFloppyEjectRequest(0) && !bus.takeFloppyEjectRequest(0)
        && std::ranges::equal(bus.floppyImage(0), source),
        "Guest eject preserves the writable image while the host asks whether to save");
    expect(bus.ejectFloppy(0) && bus.floppyImage(0).empty(), "Host can complete the deferred eject");
    expect(bus.mountFloppy(0, *FloppyImage::xdf(source, true)), "Mount a read-only floppy without deferral");
    putByte(bus, 0xe94005, 0x21);
    putByte(bus, 0xe94005, 0);
    expect(bus.floppyImage(0).empty() && !bus.takeFloppyEjectRequest(0), "Read-only media still ejects immediately");
}

}

int main(int argc, char** argv)
{
    if (argc >= 2) {
        const std::string_view test = argv[1];
        if (test == "tvram") {
            videoBus();
        } else if (test == "sync") {
            syncEvents();
            highResolutionClock();
        } else if (test == "text_raster_copy") {
            textRasterCopy();
        } else if (test == "text_scanline") {
            textScanline();
        } else if (test == "guest_display") {
            guestDisplay(argc == 3 ? argv[2] : nullptr);
        } else if (test == "mfp") {
            mfpTimers();
            mfpReadWait();
        } else if (test == "input") {
            inputPorts();
        } else if (test == "system_io") {
            systemIo();
        } else if (test == "windrv") {
            windrv();
        } else if (test == "guest_irq") {
            videoIrqPhases();
            guestIrq();
        } else if (test == "disk") {
            diskIo();
        } else if (test == "floppy_drives") {
            floppyDriveDetection();
        } else if (test == "floppy_timing") {
            floppyTiming();
        } else if (test == "format_track") {
            formatTrack();
        } else if (test == "media") {
            mediaFormats();
        } else {
            return EXIT_FAILURE;
        }
        return EXIT_SUCCESS;
    }
    memoryBoundaries();
    overlay();
    mmioLanesAndAccess();
    cpuResetAndTime();
    exceptionsUseTheMachineBus();
    romSizes();
}
