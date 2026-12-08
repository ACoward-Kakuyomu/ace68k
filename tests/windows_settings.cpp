#include "frontend/windows_settings.h"

#include <windows.h>

#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {
using namespace ace68k;
namespace fs = std::filesystem;

void expect(bool ok, const char* message)
{
    if (!ok) throw std::runtime_error(message);
}

template<class Operation> void rejects(Operation operation, const char* message)
{
    try {
        operation();
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error(message);
}
}

int main(int argc, char** argv)
{
    if (argc != 2) return 1;
    const auto directory = fs::path(argv[1]) / ("settings-test-" + std::to_string(GetCurrentProcessId()));
    try {
        fs::create_directory(directory);
        auto settings = loadSettings(directory);
        expect(settings.machine.ramMiB == 2 && settings.machine.floppyDrives == 2
            && settings.machine.cpuMode == X68000CpuMode::mhz16 && settings.machine.audioFiltering && settings.machine.deviceWaits
            && settings.displayFilter == DisplayFilter::pixelart && settings.diskActivity
            && settings.windowStretch == WindowStretch::normal && !settings.windowPosition && !settings.fullscreen
            && settings.hardDisks.empty(), "Missing file uses defaults");
        expect(loadSram(directory) == X68000Sram{}, "Missing SRAM starts cleared");
        settings.hardDisks.push_back({X68000DiskInterface::scsiExternal, fs::path(u8"disks/\u74b0\u5883.hds"), true});
        settings.displayFilter = DisplayFilter::bilinear;
        settings.diskActivity = false;
        settings.windowStretch = WindowStretch::oneAndHalf;
        settings.windowPosition = WindowPosition{-1800, 95};
        settings.fullscreen = true;
        saveSettings(directory, settings);
        auto updated = loadSettings(directory);
        expect(updated.hardDisks.size() == 1 && updated.hardDisks.front().path == settings.hardDisks.front().path
            && updated.hardDisks.front().bus == X68000DiskInterface::scsiExternal
            && updated.hardDisks.front().writable && updated.displayFilter == DisplayFilter::bilinear
            && !updated.diskActivity && updated.windowStretch == WindowStretch::oneAndHalf
            && updated.windowPosition == settings.windowPosition && updated.fullscreen, "JSON round trip");
        StartupOverrides overrides{.ramMiB = 8};
        expect(overrides.applyTo(updated).machine.ramMiB == 8, "Explicit CLI option takes precedence");
        updated.machine.audioFiltering = false;
        updated.machine.deviceWaits = false;
        saveSettings(directory, updated);
        const auto changed = loadSettings(directory).machine;
        expect(changed.ramMiB == 2 && !changed.audioFiltering && !changed.deviceWaits,
            "Saving a GUI change leaves other persisted settings intact");
        X68000Sram sram{};
        for (std::size_t i = 0; i < sram.size(); ++i) sram[i] = static_cast<std::uint8_t>(i ^ (i >> 8));
        saveSram(directory, sram);
        expect(loadSram(directory) == sram, "All SRAM bytes round trip");
        const auto sramFile = directory / "sram.bin";
        expect(SetFileAttributesW(sramFile.c_str(), FILE_ATTRIBUTE_READONLY), "Set up replacement failure");
        rejects([&] { saveSram(directory, {}); }, "Read-only destination must reject replacement");
        expect(loadSram(directory) == sram, "Replacement failure preserves original SRAM");
        expect(SetFileAttributesW(sramFile.c_str(), FILE_ATTRIBUTE_NORMAL), "Restore fixture attributes");
        std::ofstream(sramFile, std::ios::binary).put('x');
        rejects([&] { loadSram(directory); }, "Short SRAM is invalid");
        expect(fs::file_size(sramFile) == 1, "Invalid SRAM file is preserved");
        const auto settingsFile = directory / "settings.json";
        {
            std::ofstream(settingsFile, std::ios::binary) << R"({"version":1,"hardDisks":[{"bus":"scsi-internal","id":2,"path":"one.hds","access":"writable"},{"bus":"scsi-internal","id":5,"path":"two.hds","access":"read-only"}]})";
            updated = loadSettings(directory);
            saveSettings(directory, updated);
            const auto restored = loadSettings(directory);
            expect(restored.hardDisks.size() == 2 && restored.hardDisks[0].id == 2 && restored.hardDisks[1].id == 5,
                "Both nonzero SCSI IDs survive a settings round trip");
        }
        {
            std::ofstream(directory / "present.hds").put('x');
            fs::create_directory(directory / "folder.hds");
            const auto missingAbsolute = fs::absolute(directory / "missing-absolute.hds");
            updated.hardDisks = {
                {X68000DiskInterface::scsiInternal, "missing-relative.hds", true, 0},
                {X68000DiskInterface::scsiInternal, "present.hds", true, 2},
                {X68000DiskInterface::scsiInternal, missingAbsolute, false, 3},
                {X68000DiskInterface::scsiInternal, "folder.hds", false, 6},
            };
            const auto removed = removeMissingHardDisks(directory, updated);
            expect(removed == std::vector<fs::path>{directory / "missing-relative.hds", missingAbsolute},
                "Missing relative and absolute image paths are reported");
            expect(updated.hardDisks.size() == 2 && updated.hardDisks[0].id == 2 && updated.hardDisks[0].writable
                && updated.hardDisks[0].path == "present.hds" && updated.hardDisks[1].id == 6,
                "Present entries, even invalid image types, retain their original settings");
            saveSettings(directory, updated);
            auto restored = loadSettings(directory);
            expect(restored.hardDisks.size() == 2 && removeMissingHardDisks(directory, restored).empty(),
                "Missing connections are absent from the next launch");
        }
        const auto checkJson = [&](std::string_view value) {
            std::ofstream(settingsFile, std::ios::binary) << value;
            rejects([&] { loadSettings(directory); }, "Invalid JSON or setting was accepted");
            expect(fs::file_size(settingsFile) == value.size(), "Invalid settings were overwritten");
        };
        checkJson("{");
        checkJson(R"({"version":2})");
        checkJson(R"({"version":1,"machine":{"ramMiB":2.0}})");
        checkJson(R"({"version":1,"machine":{"deviceWaits":"off"}})");
        checkJson(R"({"version":1,"machine":{"ramMiB":4294967298}})");
        checkJson(R"({"version":1,"video":{"scalingFilter":"unknown"}})");
        checkJson(R"({"version":1,"video":{"diskActivity":"off"}})");
        checkJson(R"({"version":1,"video":{"windowStretch":2.5}})");
        checkJson(R"({"version":1,"video":{"windowStretch":"1.0"}})");
        checkJson(R"({"version":1,"video":{"fullscreen":"true"}})");
        checkJson(R"({"version":1,"video":{"windowPosition":{"x":0}}})");
        checkJson(R"({"version":1,"video":{"windowPosition":{"x":4294967296,"y":0}}})");
        checkJson(R"({"version":1,"video":{"windowPosition":{"x":0,"y":-2147483649}}})");
        checkJson(R"({"version":1,"video":{"windowPosition":{"x":0.0,"y":0}}})");
        checkJson(R"({"version":1,"hardDisks":[{"bus":"sasi","id":1,"path":"one.hdf","access":"read-only"}]})");
        checkJson(R"({"version":1,"hardDisks":[{"bus":"scsi-external","id":7,"path":"one.hds","access":"read-only"}]})");
        checkJson(R"({"version":1,"hardDisks":[{"bus":"scsi-internal","id":2,"path":"one.hds","access":"read-only"},{"bus":"scsi-internal","id":2,"path":"two.hds","access":"read-only"}]})");
        checkJson(R"({"version":1,"hardDisks":[{"bus":"scsi-internal","id":2,"path":"one.hds","access":"read-only"},{"bus":"scsi-external","id":5,"path":"two.hds","access":"read-only"}]})");
        checkJson(R"({"version":1,"hardDisks":[{"bus":"scsi-internal","id":0,"path":"one.hds","access":"read-only"},{"bus":"sasi","id":0,"path":"two.hdf","access":"read-only"}]})");
        std::ofstream(settingsFile, std::ios::binary) << R"({"version":1,"machine":{"clockMHz":10}})";
        const auto legacy = loadSettings(directory);
        expect(legacy.machine.cpuMode == X68000CpuMode::mhz10
            && legacy.machine.ramMiB == 2 && legacy.machine.deviceWaits && legacy.diskActivity
            && legacy.windowStretch == WindowStretch::normal && !legacy.windowPosition && !legacy.fullscreen,
            "Omitted values use defaults");
        for (const auto& file : fs::directory_iterator(directory)) fs::remove(file.path());
        fs::remove(directory);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
