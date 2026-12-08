#pragma once

#include "machine/x68000.h"

#include <filesystem>
#include <optional>
#include <string_view>

namespace ace68k {

enum class DisplayFilter { pixelart, nearest, bilinear };
constexpr std::array<std::string_view, 3> displayFilterNames{"pixelart", "nearest", "bilinear"};
enum class WindowStretch { normal, half, oneAndHalf, doubleSize, triple, quadruple };
constexpr std::array windowStretchFactors{1.0, 0.5, 1.5, 2.0, 3.0, 4.0};

struct WindowPosition {
    int x{}, y{};
    bool operator==(const WindowPosition&) const = default;
};

struct HardDiskConnection {
    X68000DiskInterface bus{X68000DiskInterface::sasi};
    std::filesystem::path path;
    bool writable{};
    unsigned id{};
};

struct WindowsSettings {
    X68000Config machine{.cpuMode = X68000CpuMode::mhz16, .audioFiltering = true};
    DisplayFilter displayFilter{DisplayFilter::pixelart};
    bool diskActivity{true};
    WindowStretch windowStretch{WindowStretch::normal};
    std::optional<WindowPosition> windowPosition;
    bool fullscreen{};
    std::vector<HardDiskConnection> hardDisks;
};

struct StartupOverrides {
    std::optional<unsigned> ramMiB, floppyDrives;
    std::optional<X68000CpuMode> clock;
    std::optional<bool> audioFiltering;
    std::optional<DisplayFilter> displayFilter;

    WindowsSettings applyTo(WindowsSettings settings) const;
};

WindowsSettings loadSettings(const std::filesystem::path& system);
std::vector<std::filesystem::path> removeMissingHardDisks(const std::filesystem::path& system, WindowsSettings& settings);
void validateHardDiskConnections(std::span<const HardDiskConnection> disks);
void saveSettings(const std::filesystem::path& system, const WindowsSettings& settings);
X68000Sram loadSram(const std::filesystem::path& system);
void saveSram(const std::filesystem::path& system, const X68000Sram& sram);

}
