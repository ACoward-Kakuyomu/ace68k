#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "windows_settings.h"
#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

namespace ace68k {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;

constexpr std::array<std::string_view, 3> buses{"sasi", "scsi-internal", "scsi-external"};

std::runtime_error fileError(const fs::path& file, std::string_view reason)
{
    const auto name = file.u8string();
    return std::runtime_error(std::string(name.begin(), name.end()) + "\n" + std::string(reason));
}

unsigned integer(const Json& value, unsigned min, unsigned max, const char* label)
{
    if (!value.is_number_integer() || value.get<std::uint64_t>() < min || value.get<std::uint64_t>() > max) {
        throw std::runtime_error(std::string("Invalid integer for ") + label);
    }
    return value.get<unsigned>();
}

int windowCoordinate(const Json& value)
{
    constexpr auto min = std::numeric_limits<int>::min();
    constexpr auto max = std::numeric_limits<int>::max();
    if (!value.is_number_integer() || (value.is_number_unsigned() && value.get<std::uint64_t>() > max)) {
        throw std::runtime_error("Invalid video.windowPosition coordinate.");
    }
    const auto coordinate = value.get<std::int64_t>();
    if (coordinate < min || coordinate > max) throw std::runtime_error("Invalid video.windowPosition coordinate.");
    return static_cast<int>(coordinate);
}

void replaceFile(const fs::path& file, std::span<const std::uint8_t> bytes)
{
    wchar_t name[MAX_PATH]{};
    if (!GetTempFileNameW(file.parent_path().c_str(), L"ace", 0, name)) {
        throw fileError(file, "Cannot create a temporary file for saving.");
    }
    const HANDLE stream = CreateFileW(name, GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD written{};
    bool saved = stream != INVALID_HANDLE_VALUE;
    if (saved) {
        saved = WriteFile(stream, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr)
            && written == bytes.size() && FlushFileBuffers(stream);
        CloseHandle(stream);
    }
    if (!saved || !MoveFileExW(name, file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(name);
        throw fileError(file, "Cannot save or replace the file.");
    }
}
}

WindowsSettings StartupOverrides::applyTo(WindowsSettings settings) const
{
    auto& machine = settings.machine;
    machine.ramMiB = ramMiB.value_or(machine.ramMiB);
    machine.cpuMode = clock.value_or(machine.cpuMode);
    machine.floppyDrives = floppyDrives.value_or(machine.floppyDrives);
    machine.audioFiltering = audioFiltering.value_or(machine.audioFiltering);
    settings.displayFilter = displayFilter.value_or(settings.displayFilter);
    return settings;
}

void validateHardDiskConnections(std::span<const HardDiskConnection> disks)
{
    if (disks.empty()) return;
    unsigned ids = 0;
    const auto bus = disks.front().bus;
    for (const auto& disk : disks) {
        if (disk.bus != bus) throw std::runtime_error("Select one hard disk bus for this environment.");
        if (disk.id >= hardDiskTargetCount(disk.bus)) throw std::runtime_error("Invalid target ID for the selected bus.");
        if (ids & (1u << disk.id)) throw std::runtime_error("A disk is already assigned to this target ID.");
        ids |= 1u << disk.id;
    }
}

WindowsSettings loadSettings(const fs::path& system)
{
    const auto file = system / "settings.json";
    WindowsSettings settings;
    try {
        if (!fs::exists(file)) return settings;
        std::ifstream input(file, std::ios::binary);
        if (!input) throw std::runtime_error("Cannot open settings.");
        const auto root = Json::parse(input);
        integer(root.at("version"), 1, 1, "version");
        const auto machine = root.value("machine", Json::object());
        auto& config = settings.machine;
        config.ramMiB = integer(machine.value("ramMiB", Json(config.ramMiB)), 1, 12, "machine.ramMiB");
        const auto clock = integer(machine.value("clockMHz", Json(16)), 10, 16, "machine.clockMHz");
        if (clock != 10 && clock != 16) throw std::runtime_error("machine.clockMHz must be 10 or 16.");
        config.cpuMode = clock == 10 ? X68000CpuMode::mhz10 : X68000CpuMode::mhz16;
        config.floppyDrives = integer(machine.value("floppyDrives", Json(config.floppyDrives)),
            X68000Fdc::minDrives, X68000Fdc::maxDrives, "machine.floppyDrives");
        config.deviceWaits = machine.value("deviceWaits", config.deviceWaits);
        config.audioFiltering = root.value("audio", Json::object()).value("filtering", config.audioFiltering);
        const auto video = root.value("video", Json::object());
        const auto display = video.value("scalingFilter", std::string(displayFilterNames[0]));
        const auto filter = std::ranges::find(displayFilterNames, display);
        if (filter == displayFilterNames.end()) throw std::runtime_error("Invalid video.scalingFilter.");
        settings.displayFilter = static_cast<DisplayFilter>(filter - displayFilterNames.begin());
        settings.diskActivity = video.value("diskActivity", settings.diskActivity);
        const auto stretch = std::ranges::find(windowStretchFactors, video.value("windowStretch", windowStretchFactors[0]));
        if (stretch == windowStretchFactors.end()) throw std::runtime_error("Invalid video.windowStretch.");
        settings.windowStretch = static_cast<WindowStretch>(stretch - windowStretchFactors.begin());
        settings.fullscreen = video.value("fullscreen", settings.fullscreen);
        if (const auto position = video.find("windowPosition"); position != video.end()) {
            settings.windowPosition = WindowPosition{windowCoordinate(position->at("x")), windowCoordinate(position->at("y"))};
        }
        const auto disks = root.value("hardDisks", Json::array());
        if (!disks.is_array() || disks.size() > hardDiskTargetCount(X68000DiskInterface::scsiInternal)) {
            throw std::runtime_error("hardDisks must be an array with at most seven entries.");
        }
        for (const auto& disk : disks) {
            const auto bus = std::ranges::find(buses, disk.at("bus").get<std::string>());
            if (bus == buses.end()) throw std::runtime_error("Invalid hard disk bus.");
            const auto interface = static_cast<X68000DiskInterface>(bus - buses.begin());
            const auto id = integer(disk.at("id"), 0, hardDiskTargetCount(interface) - 1, "hard disk ID");
            const auto path = disk.at("path").get<std::string>();
            if (path.empty() || path.find('\0') != std::string::npos) throw std::runtime_error("Invalid hard disk path.");
            const auto access = disk.at("access").get<std::string>();
            if (access != "read-only" && access != "writable") throw std::runtime_error("Invalid hard disk access mode.");
            settings.hardDisks.push_back({interface, fs::u8path(path), access == "writable", id});
        }
        validateHardDiskConnections(settings.hardDisks);
    } catch (const std::exception& error) {
        throw fileError(file, error.what());
    }
    return settings;
}

std::vector<fs::path> removeMissingHardDisks(const fs::path& system, WindowsSettings& settings)
{
    std::vector<fs::path> missing;
    std::erase_if(settings.hardDisks, [&](const HardDiskConnection& disk) {
        auto path = system / disk.path;
        std::error_code error;
        if (fs::status(path, error).type() != fs::file_type::not_found) return false;
        missing.push_back(std::move(path));
        return true;
    });
    return missing;
}

void saveSettings(const fs::path& system, const WindowsSettings& settings)
{
    validateHardDiskConnections(settings.hardDisks);
    const auto& machine = settings.machine;
    auto disks = Json::array();
    for (const auto& disk : settings.hardDisks) {
        const auto path = disk.path.generic_u8string();
        disks.push_back({{"bus", buses[static_cast<unsigned>(disk.bus)]}, {"id", disk.id},
            {"path", std::string(path.begin(), path.end())}, {"access", disk.writable ? "writable" : "read-only"}});
    }
    Json video{{"scalingFilter", displayFilterNames[static_cast<unsigned>(settings.displayFilter)]},
        {"diskActivity", settings.diskActivity},
        {"windowStretch", windowStretchFactors[static_cast<unsigned>(settings.windowStretch)]},
        {"fullscreen", settings.fullscreen}};
    if (settings.windowPosition) {
        video["windowPosition"] = {{"x", settings.windowPosition->x}, {"y", settings.windowPosition->y}};
    }
    const auto output = Json{{"version", 1},
        {"machine", {{"ramMiB", machine.ramMiB}, {"clockMHz", machine.cpuMode == X68000CpuMode::mhz10 ? 10 : 16},
            {"floppyDrives", machine.floppyDrives}, {"deviceWaits", machine.deviceWaits}}},
        {"audio", {{"filtering", machine.audioFiltering}}},
        {"video", std::move(video)},
        {"hardDisks", std::move(disks)}}.dump(2) + '\n';
    replaceFile(system / "settings.json", {reinterpret_cast<const std::uint8_t*>(output.data()), output.size()});
}

X68000Sram loadSram(const fs::path& system)
{
    const auto file = system / "sram.bin";
    std::error_code error;
    const auto status = fs::status(file, error);
    X68000Sram sram{};
    if (status.type() == fs::file_type::not_found) return sram;
    std::ifstream input(file, std::ios::binary);
    if (!input.read(reinterpret_cast<char*>(sram.data()), sram.size())
        || input.peek() != std::char_traits<char>::eof() || input.bad()) {
        throw fileError(file, "Cannot read an exact 16 KiB SRAM image.");
    }
    return sram;
}

void saveSram(const fs::path& system, const X68000Sram& sram)
{
    replaceFile(system / "sram.bin", sram);
}
}
