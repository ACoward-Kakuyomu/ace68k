#include "machine/x68000.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <string_view>
#include <utility>

namespace {

using namespace ace68k;
constexpr auto word = AccessWidth::word;
constexpr auto byte = AccessWidth::byte;
constexpr auto supervisor = FunctionCode::supervisorData;

void expect(bool result, std::string_view message)
{
    if (!result) {
        std::cerr << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

void gvramBus()
{
    X68000Bus bus({std::vector<std::uint8_t>(X68000Roms::iplSize), {}});
    const auto set = [&bus](unsigned address, unsigned value) {
        expect(bus.write(address, word, supervisor, static_cast<std::uint16_t>(value)), "GVRAM or mode write acknowledged");
    };
    const auto get = [&bus](unsigned address, AccessWidth width = word) {
        return bus.peek(address, width, supervisor);
    };
    set(0xc00000, 0xfee1);
    set(0xc80000, 0xfee2);
    set(0xd00000, 0xfee3);
    set(0xd80000, 0xfee4);
    expect(bus.write(0xc00000, byte, supervisor, 0xff) && get(0xc00000) == 1
        && get(0xc00000, byte) == 0 && get(0xc00001, byte) == 1, "16-color pages expose only the low nibble");
    expect(!bus.read(0xc00001, word, supervisor) && !bus.read(0xc00000, word, FunctionCode::userData),
        "GVRAM applies word alignment and supervisor access");
    set(0xe80028, 0x0100);
    expect(get(0xc00000) == 0x21 && get(0xc80000) == 0x43
        && !get(0xd00000) && !bus.write(0xdfffff, byte, supervisor, 0xff),
        "256 colors map two consecutive apertures to four physical pages");
    set(0xc80000, 0x00ba);
    set(0xe80028, 0x0300);
    expect(get(0xc00000) == 0xba21 && !get(0xc80000), "65,536 colors combine all nibbles through one aperture");
    expect(bus.write(0xc00000, byte, supervisor, 0xdc) && bus.write(0xc00001, byte, supervisor, 0x65)
        && get(0xc00000) == 0xdc65 && get(0xc00000, byte) == 0xdc && get(0xc00001, byte) == 0x65,
        "65,536-color byte writes preserve the opposite byte lane");
    set(0xe80028, 0x0400);
    expect(get(0xc00000) == 5 && get(0xc00400) == 6 && get(0xd00000) == 12 && get(0xd00400) == 13,
        "1024-dot linear access preserves the four physical quadrants");
    set(0xdffffe, 0xfffe);
    expect(get(0xdfffff, byte) == 14, "The final byte belongs to the bottom-right quadrant");
    bus.beginReset();
    expect(get(0xc80000) == 6 && get(0xdffffe) == 14, "Reset selects 16-color pages and retains GVRAM");
}

void vramWait()
{
    X68000Roms roms;
    roms.ipl.resize(X68000Roms::iplSize);
    constexpr std::array<std::uint16_t, 26> ipl{
        0x0001, 0x0000, 0x00ff, 0x0008,
        0x207c, 0x00c0, 0x0000, // MOVEA.L #$C00000,A0
        0x227c, 0x00e0, 0x0000, // MOVEA.L #$E00000,A1
        0x247c, 0x00e8, 0x0000, // MOVEA.L #$E80000,A2
        0x7001,                 // MOVEQ #1,D0
        0x1080,                 // MOVE.B D0,(A0)
        0x3010,                 // MOVE.W (A0),D0
        0x2290,                 // MOVE.L (A0),(A1)
        0x2651,                 // MOVEA.L (A1),A3
        0x3412,                 // MOVE.W (A2),D2
        0x1080,                 // MOVE.B D0,(A0), after switching to 16 MHz
        0x2290,                 // MOVE.L (A0),(A1)
        0x1080,                 // MOVE.B D0,(A0), waits disabled
        0x1080,                 // MOVE.B D0,(A0), waits enabled again
        0x4e71, 0x4e71, 0x4e71,
    };
    for (std::size_t i = 0; i < ipl.size(); ++i) {
        roms.ipl[0x10000 + 2 * i] = static_cast<std::uint8_t>(ipl[i] >> 8);
        roms.ipl[0x10001 + 2 * i] = static_cast<std::uint8_t>(ipl[i]);
    }
    X68000 machine(std::move(roms));
    machine.reset();
    const auto step = [&machine](unsigned cycles, unsigned elapsed, std::string_view message) {
        const auto start = machine.nanoseconds();
        const auto startCycles = machine.cycles();
        const auto result = machine.step();
        expect(result.cycles == cycles && machine.cycles() - startCycles == cycles
            && machine.nanoseconds() - start == elapsed, message);
    };
    step(12, 1200, "ROM instruction fetches have no VRAM wait");
    step(12, 1200, "No delay for loading TVRAM address");
    step(12, 1200, "No delay for loading CRTC address");
    step(4, 400, "Register-only instruction has no VRAM wait");
    expect(machine.bus().write(0xe00000, word, supervisor, 0x1234)
        && machine.bus().read(0xe00000, word, supervisor) == 0x1234
        && machine.bus().peek(0xe00000, word, supervisor) == 0x1234,
        "Host inspection and initialization can access TVRAM");
    step(8, 897, "One byte write to GVRAM adds 97 ns");
    step(8, 897, "One word read from GVRAM adds 97 ns");
    step(20, 2616, "Long VRAM-to-VRAM move adds two waits on each side");
    step(12, 1622, "Long TVRAM read adds two 211 ns waits");
    step(8, 800, "The CRTC port is outside TVRAM");
    machine.setCpuMode(X68000CpuMode::mhz16);
    step(8, 538, "One 16 MHz GVRAM bus access adds 58 ns");
    step(20, 1570, "A 16 MHz VRAM-to-VRAM move adds two 58 ns and two 127 ns waits");
    machine.bus().setDeviceWaits(false);
    step(8, 480, "Disabling waits leaves only the 16 MHz CPU time");
    machine.bus().setDeviceWaits(true);
    step(8, 538, "Enabling waits restores VRAM timing on the next instruction");
}

struct Scanout {
    X68000Video video;
    const unsigned divider;
    std::uint32_t time{};

    explicit Scanout(unsigned mode, unsigned scanMode = 0x16)
        : divider(scanMode == 0x10 ? 6 : (scanMode == 0x11 || scanMode == 0x15) ? 3 : 2)
    {
        // Ten columns per line, eight visible dots, four visible lines.
        constexpr std::array<unsigned, 8> timing{9, 0, 0, 1, 6, 0, 0, 4};
        for (unsigned i = 0; i < timing.size(); ++i) {
            put(0xe80000 + 2 * i, timing[i]);
        }
        put(0xe80028, (mode << 8) | scanMode);
        put(0xe82400, mode);
        put(0xe82500, 0xe4);
    }

    void put(unsigned address, unsigned value)
    {
        expect(video.write(address, word, static_cast<std::uint16_t>(value)), "Graphics fixture write acknowledged");
    }

    void advanceTo(unsigned column)
    {
        // One column spans eight divided dot clocks.
        const auto next = static_cast<std::uint32_t>((column * divider * 8'000'000'000ull + 69'551'999) / 69'552'000);
        video.advance(next - time);
        time = next;
    }

    void spriteSetup(unsigned control = 0x200)
    {
        put(0xeb0808, control);
        put(0xeb080c, 4); // Match the CRTC horizontal display start.
        put(0xe82600, 0x40);
        put(0xe82202, 0x07c0);
        put(0xe82204, 0xf800);
        put(0xe82206, 0x003e);
        put(0xe82208, 0xffc0);
    }

    void sprite(unsigned number, unsigned x, unsigned y, unsigned attribute, unsigned priority)
    {
        const unsigned address = 0xeb0000 + 8 * number;
        put(address, x);
        put(address + 2, y);
        put(address + 4, attribute);
        put(address + 6, priority);
    }

    void check(const std::array<std::uint32_t, 32>& expected, std::string_view message = "Graphics frame matches every expected pixel")
    {
        advanceTo(50);
        const auto& frame = video.frame();
        expect(frame.number == 1 && frame.width == 8 && frame.height == 4
            && std::ranges::equal(frame.rgb, expected), message);
    }
};

constexpr unsigned red = 0xfb0000, green = 0x00fb00, blue = 0x0000fb, yellow = 0xfbfb00;

void graphicsModes()
{
    {
        Scanout screen(0);
        screen.put(0xe825fe, 0xe1); // Physical page 1 is in front of page 0.
        screen.put(0xe82600, 3);
        screen.put(0xe8001c, 511);
        screen.put(0xe8001e, 511);
        screen.put(0xcffffe, 2);
        screen.put(0xcffc02, 4); // Nonzero index whose palette color is black.
        screen.put(0xc803fe, 5);
        screen.put(0xc00002, 3);
        screen.put(0xc00004, 3);
        screen.put(0xe82000, 0x003e);
        screen.put(0xe82004, 0x07c0);
        screen.put(0xe82006, 0xf800);
        screen.put(0xe8200a, 0xffc0);
        screen.check({
            red, green, 0, blue, blue, blue, blue, blue,
            yellow, blue, blue, blue, blue, blue, blue, blue,
            blue, blue, blue, blue, blue, blue, blue, blue,
            blue, blue, blue, blue, blue, blue, blue, blue,
        });
    }
    {
        Scanout screen(1);
        screen.put(0xe82600, 0x0a); // Either bit of each pair enables the logical plane.
        screen.put(0xe8001c, 1); // Move only the upper nibble of the front plane.
        screen.put(0xc00000, 0xa3);
        screen.put(0xc00002, 0xa1);
        screen.put(0xc00004, 0x40);
        screen.put(0xc80004, 0x5b);
        screen.put(0xc00402, 0x03);
        screen.put(0xc00404, 0xa0);
        screen.put(0xe82146, 0x07c0);
        screen.put(0xe82082, 0xf800);
        screen.put(0xe820b6, 0x003e);
        screen.advanceTo(15);
        screen.put(0xe80018, 1);
        screen.put(0xe8001c, 2);
        screen.put(0xe82146, 0xffc0);
        screen.check({
            red, green, blue, 0, 0, 0, 0, 0,
            yellow, 0, 0, 0, 0, 0, 0, 0,
        });
    }
    {
        Scanout screen(1);
        screen.put(0xe82600, 1);
        screen.put(0xe80018, 511);
        screen.put(0xe8001c, 511);
        screen.put(0xc003fe, 0x21);
        screen.put(0xc00000, 0x12);
        screen.put(0xe82000, 0x003e);
        screen.put(0xe82042, 0x07c0);
        screen.put(0xe82024, 0xf800);
        screen.advanceTo(15);
        expect(screen.video.write(0xe82042, byte, 0xf8) && screen.video.write(0xe82043, byte, 0),
            "Palette byte writes replace the first line's red entry with green");
        screen.put(0xc007fe, 0x21);
        screen.put(0xc00400, 0x21);
        screen.check({
            red, green, blue, blue, blue, blue, blue, blue,
            green, green, blue, blue, blue, blue, blue, blue,
            blue, blue, blue, blue, blue, blue, blue, blue,
            blue, blue, blue, blue, blue, blue, blue, blue,
        }, "Shared-scroll 256-color pages wrap at 512 dots and sample the live palette per line");
    }
    {
        Scanout screen(3);
        screen.put(0xe82600, 8);
        screen.put(0xc00000, 0x1235);
        screen.put(0xc00002, 0x1334);
        screen.put(0xc00004, 0x1234);
        screen.put(0xc00402, 0x1235);
        screen.put(0xe82026, 0x07f8); // Upper color bytes for palette indices $12/$13.
        screen.put(0xe82068, 0x00c1); // Lower color bytes for palette indices $34/$35.
        screen.advanceTo(15);
        for (unsigned scroll = 0xe80018; scroll <= 0xe80024; scroll += 4) {
            screen.put(scroll, 1);
        }
        expect(screen.video.write(0xe82026, byte, 0) && screen.video.write(0xe82069, byte, 0x3f),
            "The two halves of the 65,536-color palette can change independently");
        screen.check({
            0xff0404, green, 0xe30000, 0, 0, 0, 0, 0,
            0x0404ff, 0, 0, 0, 0, 0, 0, 0,
        });
    }
    {
        Scanout screen(4);
        screen.put(0xe82500, 0x1b); // Reverse the four page assignments.
        screen.put(0xe82600, 16);
        screen.put(0xe80018, 1023);
        screen.put(0xe8001a, 1023);
        screen.put(0xcffbfe, 1);
        screen.put(0xcffc00, 2);
        screen.put(0xd003fe, 3);
        screen.put(0xd00400, 4);
        screen.put(0xe82002, 0x07c0);
        screen.put(0xe82004, 0xf800);
        screen.put(0xe82006, 0x003e);
        screen.put(0xe82008, 0xffc0);
        screen.advanceTo(15);
        screen.put(0xe80018, 1022);
        screen.put(0xe82008, 0x003e);
        screen.check({
            red, green, 0, 0, 0, 0, 0, 0,
            0, blue, blue, 0, 0, 0, 0, 0,
        });
    }
}

void graphicsRaster()
{
    Scanout screen(0);
    screen.put(0xe82600, 0x21);
    screen.put(0xc00000, 1);
    screen.put(0xc00802, 1);
    screen.put(0xe82002, 0x07c0);
    screen.put(0xe82202, 0x003e);
    expect(screen.video.write(0xe00000, byte, 0x40), "Place one text pixel above the graphics backdrop");
    screen.advanceTo(15); // The first output scanline is already sampled.
    expect(screen.video.write(0xe82002, byte, 0xf8), "Update the high byte of the graphics palette");
    expect(screen.video.write(0xe82003, byte, 0), "Update the low byte of the graphics palette");
    screen.put(0xe80018, 1);
    screen.put(0xe8001a, 1);
    screen.advanceTo(25);
    screen.put(0xe80028, 0x0816); // Disable graphics output without disturbing scan timing.
    screen.check({
        red, blue, 0, 0, 0, 0, 0, 0,
        green, 0, 0, 0, 0, 0, 0, 0,
    });
}

void graphicsHalfTransparency()
{
    Scanout screen(1);
    screen.put(0xe82002, 0x003e);
    screen.put(0xe82004, 0x07c0);
    screen.put(0xe82006, 0xf800);
    screen.put(0xe82008, 0xf800);
    screen.put(0xe8200a, 0x003f);
    constexpr std::array<unsigned, 6> front{3, 2, 0, 1, 3, 0};
    constexpr std::array<unsigned, 6> back{4, 4, 4, 4, 0, 1};
    for (unsigned y = 0; y < 3; ++y) {
        for (unsigned x = 0; x < front.size(); ++x) {
            screen.put(0xc00000 + 1024 * y + 2 * x, front[x]);
            screen.put(0xc80000 + 1024 * y + 2 * x, back[x]);
        }
    }
    screen.put(0xe82600, 0x000f);
    screen.advanceTo(15);
    screen.put(0xe82600, 0x1e0f);
    screen.advanceTo(25);
    screen.put(0xe82600, 0x1e03);
    screen.check({
        green, red, green, blue, green, blue, 0, 0,
        0x7d047d, red, green, 0, 0x790079, 0, 0, 0,
        0x7d047d, red, 0,     0, 0x790079, 0, 0, 0,
    }, "256-color graphics half transparency follows the scanline, palette pairs and page visibility");
}

void verticalBlanking()
{
    Scanout screen(0);
    screen.put(0xe82000, 0x07c0);
    screen.put(0xe82600, 1);
    screen.advanceTo(50);
    const auto& frame = screen.video.frame();
    expect(frame.width == 8 && frame.height == 4 && frame.rgb.size() == 32
        && std::ranges::all_of(frame.rgb, [](auto pixel) { return pixel == red; }),
        "The initial image fills its entire visible area");

    screen.put(0xe8000e, 2); // R7 ends active display after two lines, with the same sync timing.
    screen.advanceTo(79);
    expect(screen.video.signals().verticalDisplay && frame.number == 1, "V-DISP stays active through the last visible line");
    screen.advanceTo(81);
    expect(!screen.video.signals().verticalDisplay && frame.number == 2,
        "Shortening R7 moves the V-DISP edge and frame completion to the new line");
    expect(frame.width == 8 && frame.height == 4 && frame.rgb.size() == 32
        && std::ranges::all_of(std::span(frame.rgb).first(16), [](auto pixel) { return pixel == red; })
        && std::ranges::all_of(std::span(frame.rgb).last(16), [](auto pixel) { return pixel == 0; }),
        "Shortened display keeps the previous image height and blanks its lower rows");
    screen.advanceTo(151);
    expect(frame.number == 3 && frame.height == 4
        && std::ranges::all_of(std::span(frame.rgb).last(16), [](auto pixel) { return pixel == 0; }),
        "The reused buffer cannot show stale pixels during a shortened display interval");

    screen.put(0xe8000e, 4);
    screen.advanceTo(202);
    expect(frame.number == 4 && frame.height == 4
        && std::ranges::all_of(frame.rgb, [](auto pixel) { return pixel == red; }),
        "Restoring R7 makes the bottom visible again without shifting the picture");

    screen.put(0xe8000e, 2);
    screen.put(0xe80008, 7);
    screen.advanceTo(233);
    expect(frame.number == 5 && frame.height == 2 && frame.rgb.size() == 16,
        "A change in total scan lines establishes a new output height");
}

void rasterAperture()
{
    Scanout screen(0, 0x15);
    screen.put(0xe80000, 19);
    screen.put(0xe80002, 3);
    screen.put(0xe80004, 5);
    screen.put(0xe80006, 13);
    screen.put(0xe82000, 0x07c0);
    screen.put(0xe82600, 1);
    screen.advanceTo(101);
    const auto& frame = screen.video.frame();
    expect(frame.width == 64 && frame.height == 4, "The first frame establishes the display area");

    screen.put(0xe80004, 7);
    screen.put(0xe80006, 11);
    screen.put(0xe8000c, 1);
    screen.put(0xe8000e, 3);
    screen.advanceTo(182);
    const auto checkWindow = [&frame](unsigned width) {
        expect(frame.width == width && frame.height == 4 && frame.rgb.size() == width * 4,
            "Clipping keeps the output area at the same physical size");
        for (unsigned y = 0; y < 4; ++y) {
            for (unsigned x = 0; x < width; ++x) {
                const auto expected = y >= 1 && y < 3 && x >= width / 4 && x < 3 * width / 4 ? red : 0;
                expect(frame.rgb[y * width + x] == expected, "Clipping blacks out all four margins in place");
            }
        }
    };
    checkWindow(64);

    // Double the divider and halve the horizontal counts, preserving the beam timing.
    screen.put(0xe80000, 9);
    screen.put(0xe80002, 1);
    screen.put(0xe80004, 1);
    screen.put(0xe80006, 3);
    screen.put(0xe80028, 0x10);
    screen.advanceTo(263);
    checkWindow(32);
    expect(frame.pixelAspectWidth == 24 && frame.pixelAspectHeight == 9,
        "The framebuffer samples reflect the new dot clock without changing physical width");
}

void graphicsClear()
{
    Scanout screen(3);
    screen.put(0xc00000, 0x4321);
    screen.put(0xc00010, 0xbbbb);
    screen.put(0xc00400, 0x8765);
    screen.put(0xe8002a, 5);
    screen.put(0xe80480, 2);
    screen.advanceTo(9);
    expect(screen.video.read(0xc00000, word) == 0x4321 && screen.video.read(0xe80480, word) == 0,
        "Fast clear waits for the vertical display boundary");
    screen.advanceTo(15);
    expect(screen.video.read(0xc00000, word) == 0x4020 && screen.video.read(0xc00400, word) == 0x8765
        && screen.video.read(0xe80480, word) == 2, "Fast clear updates only the first scanline and selected planes");
    screen.advanceTo(80);
    expect(screen.video.read(0xc00400, word) == 0x8060 && screen.video.read(0xc00010, word) == 0xbbbb
        && screen.video.read(0xe80480, word) == 0, "Fast clear preserves pixels outside the visible interval");
    Scanout wide(4);
    wide.put(0xe80018, 511);
    wide.put(0xe8001a, 512);
    wide.put(0xd00000, 0xf);
    wide.put(0xd00400, 0xf);
    wide.put(0xd003fc, 0xf);
    wide.put(0xd007fc, 0xf);
    wide.put(0xd003fa, 0xf);
    wide.put(0xc00000, 0xf);
    wide.put(0xe80480, 2);
    wide.advanceTo(15);
    expect(wide.video.read(0xd00000, word) == 0 && wide.video.read(0xd00400, word) == 0
        && wide.video.read(0xd003fc, word) == 0 && wide.video.read(0xd007fc, word) == 0
        && wide.video.read(0xd003fa, word) == 0xf && wide.video.read(0xc00000, word) == 0xf,
        "Wide-mode clear uses rounded X, wraps both halves, and leaves other rows intact");
}

void sprites()
{
    {
        Scanout screen(0, 0x15);
        screen.spriteSetup();
        screen.put(0xe82220, 0xffc0); // Color zero in sprite block 1 is transparent.
        screen.put(0xe82222, 0x07c0);
        screen.put(0xeb8080 + 126, 0x1000); // Pattern 1, bottom right, last row.
        screen.put(0xeb8100, 0x2222);
        screen.put(0xeb8102, 0x2222);
        screen.put(0xeb8104, 0x3333);
        screen.sprite(0, 15, 16, 0xc101, 3);
        screen.sprite(1, 16, 16, 2, 3);
        screen.sprite(2, 18, 16, 2, 2);
        screen.sprite(3, 16, 16, 2, 0);
        screen.sprite(4, 22, 4, 1, 3);
        screen.put(0xeb8080 + 52, 0x4000); // Pattern 1, bottom left, row 5.
        screen.check({
            green, green, red, green, green, green, green, green,
            blue, blue, blue, blue, blue, blue, yellow, 0,
        }, "Sprites use both flips, edge clipping, palette blocks, transparent dots and descriptor order");
    }
    {
        Scanout screen(0, 0x15);
        screen.spriteSetup();
        screen.put(0xeb8080, 0x1000);
        for (unsigned n = 0; n < 32; ++n) {
            screen.sprite(n, 100, 16, 1, 1);
        }
        screen.sprite(32, 16, 16, 1, 3);
        screen.sprite(127, 16, 17, 1, 3);
        screen.advanceTo(15);
        screen.put(0xeb0006, 0);
        screen.put(0xeb000e, 0);
        screen.check({
            0, 0, 0, 0, 0, 0, 0, 0,
            red, 0, 0, 0, 0, 0, 0, 0,
        }, "The first 32 eligible sprites consume the scanline slots even off screen");
    }
    {
        Scanout screen(0, 0x15);
        screen.spriteSetup();
        screen.put(0xe82600, 0);
        screen.put(0xeb8080, 0x1111);
        screen.put(0xeb8084, 0x1111);
        screen.sprite(0, 16, 17, 1, 3);
        screen.advanceTo(25);
        screen.put(0xe82600, 0x40);
        screen.put(0xeb080c, 5);
        screen.put(0xeb080e, 1); // Sample the pattern one line lower.
        screen.sprite(0, 12, 17, 1, 3);
        screen.put(0xeb8088, 0x0001);
        screen.put(0xeb808a, 0x1000);
        screen.put(0xeb808c, 0x0001);
        screen.advanceTo(35);
        screen.put(0xeb0808, 0);
        screen.check({
            0, 0, 0, 0, 0, 0, 0, 0,
            0, 0, 0, 0, 0, 0, 0, 0,
            0, 0, 0, 0, 0, 0, 0, red,
        }, "REG3 and sprite DISP gate output; back porches move the horizontal and vertical origins");
    }
    {
        Scanout screen(0, 0x16);
        screen.spriteSetup();
        screen.sprite(0, 16, 16, 1, 3);
        screen.put(0xeb8080, 0x1111);
        screen.check({}, "The 768-dot CRTC mode suppresses sprite and BG output");
    }
    {
        X68000Bus bus({std::vector<std::uint8_t>(X68000Roms::iplSize), {}});
        expect(bus.write(0xeb8001, byte, supervisor, 0x12) && bus.peek(0xeb8000, word, supervisor) == 0x1212,
            "PCG byte writes drive both word lanes");
        expect(bus.write(0xeb0000, word, supervisor, 0xfd55) && bus.peek(0xeb0000, word, supervisor) == 0x155
            && !bus.read(0xeb0001, word, supervisor) && !bus.read(0xeb8000, word, FunctionCode::userData),
            "Sprite coordinates are 10-bit and share the machine-bus access rules");
        bus.beginReset();
        expect(bus.peek(0xeb8000, word, supervisor) == 0x1212 && bus.peek(0xeb0000, word, supervisor) == 0,
            "Reset preserves the pattern RAM and clears the descriptors");
    }
}

void background()
{
    {
        Scanout screen(0, 0x15);
        screen.spriteSetup(0x219);
        screen.put(0xeb0800, 511);
        screen.put(0xeb0802, 511);
        screen.put(0xeb0804, 1);
        screen.put(0xebdffe, 1);
        screen.put(0xebdf80, 2);
        screen.put(0xebc000, 0xc004);
        screen.put(0xebe000, 3);
        screen.put(0xeb803e, 0x0001);
        screen.put(0xeb805c, 0x2040);
        for (unsigned y = 0; y < 4; ++y) {
            screen.put(0xeb8060 + 4 * y, 0x3333);
            screen.put(0xeb8062 + 4 * y, 0x3333);
        }
        screen.put(0xeb809e, 0x0012);
        screen.advanceTo(15);
        screen.put(0xeb0800, 0);
        screen.put(0xeb0802, 511); // Scanline 1 now wraps to the first tile row.
        screen.check({
            red, green, blue, yellow, blue, blue, blue, 0,
            green, red, blue, blue, blue, blue, blue, 0,
            blue, blue, blue, blue, blue, blue, blue, 0,
            blue, blue, blue, blue, blue, blue, blue, 0,
        }, "8-dot BG tiles use both maps, wrap X and Y independently and sample scroll once per line");
    }
    {
        Scanout screen(0, 0x15);
        screen.spriteSetup(0x20b);
        screen.put(0xeb0810, 0x15);
        screen.put(0xeb0800, 1023);
        screen.put(0xeb0802, 1023);
        screen.put(0xebfffe, 128);
        screen.put(0xebff80, 4);
        screen.put(0xebc07e, 0x0001); // PCG 128 occupies map 0 storage.
        screen.put(0xeb823c, 0x2000);
        screen.put(0xebc000, 5);
        screen.put(0xeb8280, 0x4444);
        screen.check({
            red, green, 0, 0, 0, 0, 0, 0,
        }, "16-dot BG tiles wrap a 1024-dot map, share PCG storage and suppress BG1");
    }
}

void videoPriority()
{
    {
        Scanout screen(0, 0x15);
        screen.spriteSetup(0x219);
        screen.put(0xebc000, 8);
        screen.put(0xebe000, 9);
        screen.put(0xeb8100, 0x1100); // BG0 covers dots 0 and 1.
        screen.put(0xeb8120, 0x0222);
        screen.put(0xeb8122, 0x2000); // BG1 also covers dot 4.
        screen.put(0xeb8080, 0x3333);
        screen.put(0xeb8082, 0x3333);
        screen.sprite(0, 16, 16, 1, 1);
        screen.put(0xeb8180, 0x3030);
        screen.put(0xeb8182, 0x0300);
        screen.put(0xeb8200, 0x4000);
        screen.sprite(1, 16, 16, 3, 2);
        screen.sprite(2, 19, 16, 4, 3);
        screen.check({
            red, red, blue, yellow, green, blue, blue, blue,
        }, "Component priority interleaves BG0 and BG1 with the three sprite priorities");
    }
    {
        Scanout screen(0, 0x15);
        screen.spriteSetup(0x201);
        screen.put(0xe82600, 0x61);
        screen.put(0xe82002, 0xffc0);
        screen.put(0xebc000, 0x0108); // BG block 1, color 0 is the backdrop.
        screen.put(0xe82220, 0x003e);
        screen.put(0xe82224, 0xf800);
        for (unsigned y = 0; y < 4; ++y) {
            screen.put(0xeb8100 + 4 * y, 0x2005); // Color 5 maps to GRBI zero.
            screen.put(0xe00000 + 128 * y, 0xa000); // Text at dots 0 and 2.
            for (unsigned x = 0; x < 3; ++x) {
                screen.put(0xc00000 + 1024 * y + 2 * x, 1);
            }
        }
        screen.put(0xc00806, 1); // The zero GRBI BG pixel exposes graphics even when BG is in front.
        screen.advanceTo(15); // G > T > S.
        screen.put(0xe82500, 0x01e4); // T > G > S.
        screen.advanceTo(25);
        screen.put(0xe82500, 0x06e4); // S > T > G.
        screen.advanceTo(35);
        screen.put(0xe82500, 0x03e4); // G only.
        screen.check({
            yellow, yellow, yellow, 0, blue, blue, blue, blue,
            red, yellow, red, 0, blue, blue, blue, blue,
            green, blue, red, yellow, blue, blue, blue, blue,
            yellow, yellow, yellow, 0, 0, 0, 0, 0,
        }, "REG2 sets group order per scanline, with text ties and BG backdrop transparency");
    }
}

void doubleScan()
{
    for (const unsigned mode : {0x10u, 0x11u}) {
        Scanout screen(0, mode);
        screen.put(0xe82600, 1);
        screen.put(0xe82002, 0x07c0);
        screen.put(0xe82004, 0xf800);
        screen.put(0xc00000, 1);
        screen.put(0xc00400, 2);
        screen.put(0xe80012, 2);
        screen.advanceTo(20);
        const auto signal = screen.video.signals();
        expect(signal.raster == 2 && signal.hsync && signal.verticalDisplay && signal.rasterCompare,
            "$10 and $11 advance physical rasters at their respective dot clocks");
        screen.advanceTo(21);
        expect(!screen.video.signals().hsync, "HSync falls after one column in both double-scan modes");
        screen.check({
            red, 0, 0, 0, 0, 0, 0, 0,
            red, 0, 0, 0, 0, 0, 0, 0,
            green, 0, 0, 0, 0, 0, 0, 0,
            green, 0, 0, 0, 0, 0, 0, 0,
        }, "Each source row is shown on two successive physical rasters");
    }
}

void pixelAspect()
{
    constexpr std::array modes{
        std::array{0x10u, 256u, 8u, 3u},
        std::array{0x11u, 512u, 4u, 3u},
        std::array{0x15u, 512u, 4u, 3u},
        std::array{0x16u, 768u, 8u, 9u},
    };
    for (const auto& [mode, width, aspectWidth, aspectHeight] : modes) {
        Scanout screen(0, mode);
        screen.advanceTo(50);
        const auto& frame = screen.video.frame();
        expect(frame.width == 8 && frame.height == 4,
            "The CRTC still controls the active sample grid in each scan mode");
        expect(frame.pixelAspectWidth * aspectHeight == frame.pixelAspectHeight * aspectWidth,
            "Each scan mode supplies its own pixel aspect even for the same active sample grid");
        expect(width * frame.pixelAspectWidth * 3 == 512 * frame.pixelAspectHeight * 4,
            "The nominal active region is displayed at the 4:3 CRT reference aspect");
    }
}

}

int main(int argc, char** argv)
{
    const std::string_view test = argc == 2 ? argv[1] : "";
    if (test == "bus") {
        gvramBus();
    } else if (test == "vram_wait") {
        vramWait();
    } else if (test == "modes") {
        graphicsModes();
    } else if (test == "raster") {
        graphicsRaster();
        graphicsHalfTransparency();
        verticalBlanking();
        rasterAperture();
    } else if (test == "clear") {
        graphicsClear();
    } else if (test == "sprites") {
        sprites();
    } else if (test == "background") {
        background();
    } else if (test == "priority") {
        videoPriority();
    } else if (test == "double_scan") {
        doubleScan();
    } else if (test == "pixel_aspect") {
        pixelAspect();
    } else {
        return EXIT_FAILURE;
    }
}
