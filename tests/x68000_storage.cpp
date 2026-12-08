#include "machine/x68000.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {

using namespace ace68k;
constexpr auto byte = AccessWidth::byte;
constexpr auto word = AccessWidth::word;
constexpr auto supervisor = FunctionCode::supervisorData;
constexpr auto user = FunctionCode::userData;

void expect(bool condition, std::string_view message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

X68000Roms images()
{
    X68000Roms roms{std::vector<std::uint8_t>(X68000Roms::iplSize), {}};
    constexpr std::array<std::uint8_t, 10> boot{0, 0x08, 0, 0, 0, 0xff, 0, 8, 0x60, 0xfe};
    std::ranges::copy(boot, roms.ipl.begin() + 0x10000);
    return roms;
}

void put(X68000Bus& bus, unsigned address, unsigned value, AccessWidth width = byte)
{
    expect(bus.write(address, width, supervisor, static_cast<std::uint16_t>(value)), "Fixture write acknowledged");
}

std::optional<std::uint16_t> get(const X68000Bus& bus, unsigned address, AccessWidth width = byte)
{
    return bus.peek(address, width, supervisor);
}

void ram()
{
    for (const unsigned capacity : {1u, 2u, 5u, 12u}) {
        X68000Bus bus(images(), {}, {.ramMiB = capacity});
        const unsigned end = capacity * 1024 * 1024;
        expect(bus.write(end - 2, word, user, 0xface) && get(bus, end - 1) == 0xce,
            "Last RAM word has both byte lanes at the configured capacity");
        if (capacity < 12) {
            expect(!bus.read(end, byte, supervisor) && !bus.write(end, word, supervisor, 0),
                "First address outside installed RAM is unmapped");
        } else {
            expect(!bus.write(end, word, user, 0) && get(bus, end, word) == 0,
                "12 MiB ends at the GVRAM aperture");
        }
        bus.beginReset();
        expect(get(bus, 6, word) == 8 && get(bus, end - 2, word) == 0xface,
            "Reset overlays IPL and preserves installed RAM");
    }
    for (const unsigned capacity : {0u, 13u}) {
        try {
            X68000Bus rejected(images(), {}, {.ramMiB = capacity});
            expect(false, "Out-of-range RAM size must be rejected");
        } catch (const std::invalid_argument&) {
        }
    }
}

void configurePeripheralClocks(X68000Bus& bus)
{
    constexpr std::array<unsigned, 8> timing{9, 0, 0, 1, 6, 0, 0, 4};
    for (unsigned r = 0; r < timing.size(); ++r) {
        put(bus, 0xe80000 + 2 * r, timing[r], word);
    }
    put(bus, 0xe80028, 0x16, word);
    const auto opm = [&bus](unsigned reg, unsigned value) {
        put(bus, 0xe90001, reg);
        put(bus, 0xe90003, value);
    };
    opm(0x10, 0xff);
    opm(0x11, 3);
    opm(0x14, 5);
    put(bus, 0xe88009, 8);
    put(bus, 0xe88015, 8);
    put(bus, 0xe88017, 0x40);
    bus.captureAudio(true);
}

void clockSpeed()
{
    X68000 slow(images());
    X68000 fast(images(), {}, {.cpuMode = X68000CpuMode::mhz16});
    slow.reset();
    fast.reset();
    expect(get(slow.bus(), 0xe8e00a, word) == 0xffff
        && get(fast.bus(), 0xe8e00a, word) == 0xfffe && get(fast.bus(), 0xe8e00a) == 0xff,
        "CPU mode port reflects the physical speed selection on its low lane");
    put(fast.bus(), 0xe8e00b, 0xff);
    expect(get(fast.bus(), 0xe8e00b) == 0xfe, "Guest writes cannot switch the CPU speed");
    configurePeripheralClocks(slow.bus());
    configurePeripheralClocks(fast.bus());
    for (unsigned i = 0; i < 15; ++i) slow.step();
    for (unsigned i = 0; i < 25; ++i) fast.step();
    expect(slow.nanoseconds() == 15'000 && fast.nanoseconds() == 15'000
        && slow.cycles() == 150 && fast.cycles() == 250, "Instruction cycles use 100 ns or 60 ns");
    expect((get(fast.bus(), 0xe90003).value() & 1) == 0, "Fast CPU cannot expire OPM timer early");
    slow.setCpuMode(X68000CpuMode::mhz16);
    fast.setCpuMode(X68000CpuMode::mhz10);
    for (unsigned i = 0; i < 25; ++i) slow.step();
    for (unsigned i = 0; i < 15; ++i) fast.step();
    expect(slow.nanoseconds() == 30'000 && fast.nanoseconds() == 30'000 && slow.cycles() == fast.cycles()
        && get(slow.bus(), 0xe8e00b) == 0xfe && get(fast.bus(), 0xe8e00b) == 0xff,
        "Changing CPU speed preserves the common virtual time and changes subsequent cycles");
    const auto& v1 = slow.bus().video();
    const auto& v2 = fast.bus().video();
    expect(v1.frame().number > 0 && v1.frame().number == v2.frame().number
        && v1.signals().raster == v2.signals().raster, "Video follows virtual time through the speed switch");
    const auto samples = slow.bus().takeAudio();
    expect(samples.size() == 1 && samples == fast.bus().takeAudio()
        && slow.bus().acknowledgeInterrupt(6) == 0x43 && fast.bus().acknowledgeInterrupt(6) == 0x43,
        "Sound sample time and OPM-to-MFP IRQ do not depend on CPU speed");
}

void sasi()
{
    X68000Bus bus(images());
    constexpr unsigned data = 0xe96001, status = 0xe96003, reset = 0xe96005, select = 0xe96007;
    expect(!bus.mountHardDisk(X68000DiskInterface::sasi, {0}, false), "Partial raw sectors cannot be mounted");
    expect(bus.mountHardDisk(X68000DiskInterface::sasi, std::vector<std::uint8_t>(512), false), "Mount two SASI sectors");
    put(bus, 0xe9c001, 8);
    put(bus, 0xe9c003, 0x60);
    const auto start = [&](unsigned opcode, unsigned lba) {
        put(bus, select, 1);
        expect(get(bus, status) == 2, "SASI target selection asserts BSY");
        put(bus, status, 0);
        expect(get(bus, status) == 0x0b, "SASI selection enters command phase");
        for (const auto value : {opcode, 0u, 0u, lba, 1u, 0u}) put(bus, data, value);
    };
    const auto finish = [&](unsigned result) {
        expect(get(bus, status) == 0x0f && bus.read(data, byte, supervisor) == result
            && get(bus, status) == 0x1f && bus.read(data, byte, supervisor) == 0
            && get(bus, status) == 0 && bus.acknowledgeInterrupt(1) == 0x62,
            "SASI status, message and completion vector follow data");
    };
    start(0xc2, 0);
    expect(get(bus, status) == 3, "ASSIGN DRIVE accepts the ten-byte initiator geometry");
    for (unsigned i = 0; i < 10; ++i) put(bus, data, 0);
    finish(0);
    expect(bus.takeDiskActivity() == 0, "SASI geometry setup does not access the medium");
    start(0x0a, 1);
    expect(get(bus, status) == 3, "SASI WRITE(6) requests data out");
    for (unsigned i = 0; i < 256; ++i) put(bus, data, i ^ 0x5a);
    finish(0);
    expect(bus.takeDiskActivity() == X68000Bus::hardDiskActivityBit && bus.takeDiskActivity() == 0,
        "Even a write completed between observations reports HDD activity once");
    start(8, 1);
    expect(bus.takeDiskActivity() == X68000Bus::hardDiskActivityBit
        && bus.takeDiskActivity() == X68000Bus::hardDiskActivityBit, "An ongoing read keeps the HDD lamp active");
    expect(get(bus, status) == 7 && get(bus, data) == 0x5a, "SASI peek does not consume data");
    for (unsigned i = 0; i < 256; ++i) {
        expect(bus.read(data, byte, supervisor) == (i ^ 0x5a), "SASI reads back the written sector");
    }
    finish(0);
    start(8, 2);
    finish(2);
    start(3, 0);
    expect(bus.read(data, byte, supervisor) == 0x21, "SASI sense code reports a bad sector address");
    for (unsigned i = 0; i < 3; ++i) bus.read(data, byte, supervisor);
    finish(0);
    start(0x0a, 1);
    put(bus, data, 0xff);
    put(bus, reset, 0);
    expect(get(bus, status) == 0 && bus.hardDiskImage()[256] == 0x5a,
        "Controller reset discards an incomplete sector");
    expect(bus.mountHardDisk(X68000DiskInterface::sasi, std::vector<std::uint8_t>(34 * 256, 0x5a), false),
        "Mount a SASI track followed by a sentinel sector");
    start(6, 0);
    finish(0);
    const auto formatted = bus.hardDiskImage();
    expect(std::ranges::all_of(formatted.first(33 * 256), [](auto value) { return value == 0; })
        && formatted[33 * 256] == 0x5a, "SASI FORMAT BLOCK clears only its 33-sector track");
    start(6, 1);
    finish(2);
    expect(bus.mountHardDisk(X68000DiskInterface::sasi, std::vector<std::uint8_t>(512), true),
        "Mount write-protected SASI sectors");
    start(0x0a, 1);
    finish(2);
    start(4, 0);
    finish(2);
    expect(bus.hardDiskImage()[256] == 0, "Write protection rejects the command without changing the sector");
}

void scsi(const std::filesystem::path& file = {}, bool maximum = false, bool multiple = false)
{
    auto roms = images();
    roms.scsiInternal.resize(8192);
    roms.scsiInternal.back() = 0x74;
    X68000Bus bus(std::move(roms));
    expect(get(bus, 0xfc1fff) == 0x74 && !bus.write(0xfc0000, word, supervisor, 0)
        && !bus.peek(0xfc1fff, byte, user), "SCSI ROM uses its supervisor read-only window");
    if (multiple) {
        expect(bus.mountHardDisk(X68000DiskInterface::scsiInternal, std::vector<std::uint8_t>(1024, 0x31), false, 2),
            "Mount writable SCSI ID 2");
        expect(bus.mountHardDisk(X68000DiskInterface::scsiInternal, std::vector<std::uint8_t>(512, 0x52), true, 5),
            "Mount protected SCSI ID 5 alongside ID 2");
        expect(!bus.mountHardDisk(X68000DiskInterface::scsiInternal, std::vector<std::uint8_t>(512), false, 7)
            && !bus.mountHardDisk(X68000DiskInterface::scsiInternal, std::vector<std::uint8_t>(512), false, 8),
            "Initiator ID and out-of-range ID cannot be mounted");
    } else if (file.empty()) {
        expect(bus.mountHardDisk(X68000DiskInterface::scsiInternal, std::vector<std::uint8_t>(1024), false),
            "Mount two SCSI sectors");
    } else {
        expect(bus.mountHardDiskFile(X68000DiskInterface::scsiInternal, file, false), "Mount a writable HDS file");
    }
    expect(get(bus, 0xe96003) == 0 && get(bus, 0xe96002, word) == 0xff00
        && !get(bus, 0xe96002), "SASI probe sees an idle bus with only SCSI attached");
    put(bus, 0xe96007, 1);
    expect(get(bus, 0xe96003) == 0, "A selection cannot reach a SASI target when only SCSI is attached");
    constexpr unsigned base = 0xe96021;
    const auto r = [=](unsigned n) { return base + 2 * n; };
    put(bus, r(0), 7);
    put(bus, r(1), 1);
    put(bus, r(11), multiple ? 0x81 : 0x82);
    put(bus, r(2), 0x20);
    expect((get(bus, r(4)).value() & 4) != 0, "Unattached ID gives a selection timeout");
    expect(get(bus, r(5)) == 0x10 && (get(bus, r(6)).value() & 0xa0) == 0xa0,
        "SCSI selection signals remain asserted on the first timeout");
    put(bus, r(13), 2);
    put(bus, r(14), 0x58);
    put(bus, r(4), 4);
    expect(get(bus, r(4)) == 4 && get(bus, r(13)) == 0 && get(bus, r(14)) == 0,
        "The reloaded timeout counter expires before selection ends");
    put(bus, r(4), 0xff);
    expect(get(bus, r(4)) == 0 && get(bus, r(5)) == 0, "Clearing the second timeout releases selection");
    const auto start = [&](const auto& cdb, unsigned id = 0) {
        put(bus, r(11), 0x80 | (1u << id));
        put(bus, r(2), 0x20);
        expect(get(bus, r(5)) == 0x8a && bus.acknowledgeInterrupt(1) == 0x6c,
            "Target selection raises the internal SCSI interrupt");
        put(bus, r(4), 0xff);
        put(bus, r(8), 2);
        for (const auto value : cdb) {
            put(bus, r(11), value);
            put(bus, r(2), 0xe0);
            expect((get(bus, r(5)).value() & 0xc0) == 0x40, "Manual ACK holds off REQ");
            put(bus, r(2), 0xc0);
        }
    };
    const auto beginTransfer = [&](unsigned phase, unsigned bytes) {
        expect((get(bus, r(5)).value() & 7) == phase, "SCSI phase reached");
        put(bus, r(8), phase);
        put(bus, r(13), bytes >> 8);
        put(bus, r(14), bytes & 255);
        put(bus, r(2), 0x84);
    };
    const auto finish = [&](unsigned result) {
        beginTransfer(3, 1);
        expect(bus.read(r(10), byte, supervisor) == result, "SCSI returns command status");
        beginTransfer(7, 1);
        expect(bus.read(r(10), byte, supervisor) == 0 && get(bus, r(5)) == 0, "SCSI completion message releases the bus");
    };
    if (multiple) {
        constexpr std::array read{8, 0, 0, 0, 1, 0};
        constexpr std::array write{10, 0, 0, 0, 1, 0};
        constexpr std::array sense{3, 0, 0, 0, 4, 0};
        const auto readBlock = [&](unsigned id, unsigned byteValue) {
            start(read, id);
            beginTransfer(1, 512);
            for (unsigned i = 0; i < 512; ++i) {
                expect(bus.read(r(10), byte, supervisor) == byteValue, "READ returns the selected target's data");
            }
            finish(0);
        };
        start(write, 5);
        finish(2);
        start(sense, 2);
        beginTransfer(1, 4);
        for (unsigned i = 0; i < 4; ++i) expect(bus.read(r(10), byte, supervisor) == 0, "ID 2 has independent sense");
        finish(0);
        start(sense, 5);
        beginTransfer(1, 4);
        expect(bus.read(r(10), byte, supervisor) == 0x27, "ID 5 retained its write protection sense");
        for (unsigned i = 1; i < 4; ++i) bus.read(r(10), byte, supervisor);
        finish(0);
        start(write, 2);
        beginTransfer(0, 512);
        for (unsigned i = 0; i < 512; ++i) put(bus, r(10), 0xa2);
        finish(0);
        expect(bus.takeDiskActivity() == X68000Bus::hardDiskActivityBit && bus.takeDiskActivity() == 0,
            "SCSI write reports the shared HDD lamp after completion");
        bus.beginReset();
        put(bus, r(0), 7);
        put(bus, r(1), 1);
        readBlock(2, 0xa2);
        readBlock(5, 0x52);
        expect(bus.takeDiskActivity() == X68000Bus::hardDiskActivityBit,
            "Reads from multiple SCSI targets report the same HDD lamp");
        put(bus, r(0), 2);
        put(bus, r(4), 0xff);
        put(bus, r(11), 1u << 2);
        put(bus, r(2), 0x20);
        expect(get(bus, r(4)) == 4, "The programmed initiator cannot select its own ID");
        return;
    }
    start(std::array{0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    beginTransfer(1, 8);
    const auto last = maximum ? 255u : 0u;
    for (unsigned value : {last, last, last, maximum ? 255u : 1u, 0u, 0u, 2u, 0u}) {
        expect(bus.read(r(10), byte, supervisor) == value, "READ CAPACITY returns the final LBA and block length");
    }
    finish(0);
    const auto lastBlock = [&](unsigned opcode, unsigned count) {
        return std::array{opcode, 0u, last, last, last, maximum ? 255u : 1u, 0u, 0u, count, 0u};
    };
    start(lastBlock(0x2a, 1));
    beginTransfer(0, 512);
    for (unsigned i = 0; i < 512; ++i) put(bus, r(10), i & 255);
    finish(0);
    if (!file.empty()) {
        bus.beginReset();
        expect(bus.mountHardDiskFile(X68000DiskInterface::scsiInternal, file, true), "Reopen the same HDS read-only");
        put(bus, r(0), 7);
        put(bus, r(1), 1);
        start(lastBlock(0x2a, 1));
        finish(2);
        start(std::array{4, 0, 0, 0, 0, 0});
        finish(2);
    }
    start(lastBlock(0x28, 1));
    beginTransfer(1, 512);
    for (unsigned i = 0; i < 512; ++i) {
        expect(bus.read(r(10), byte, supervisor) == (i & 255), "SCSI reads back the written block");
    }
    finish(0);
    start(lastBlock(0x28, 2));
    finish(2);
    if (!file.empty()) return;
    start(std::array{4, 0, 0, 0, 0, 0});
    finish(0);
    expect(std::ranges::all_of(bus.hardDiskImage(), [](auto value) { return value == 0; }),
        "SCSI FORMAT UNIT clears the disk");
}

}

int main(int argc, char** argv)
{
    const std::string_view test = argc > 1 ? argv[1] : "";
    if (test == "ram") {
        ram();
    } else if (test == "clock") {
        clockSpeed();
    } else if (test == "sasi") {
        sasi();
    } else if (test == "scsi") {
        scsi();
    } else if (test == "scsi-targets") {
        scsi({}, false, true);
    } else if (test == "scsi-file" && argc == 3) {
        const std::filesystem::path file = argv[2];
        {
            std::ofstream stream(file, std::ios::binary);
            const std::array<char, 1024> zeros{};
            expect(static_cast<bool>(stream.write(zeros.data(), zeros.size())), "Create the HDS fixture");
        }
        scsi(file);
        std::filesystem::remove(file);
    } else if (test == "scsi-file-max" && argc == 3) {
        scsi(argv[2], true);
    } else {
        return EXIT_FAILURE;
    }
}
