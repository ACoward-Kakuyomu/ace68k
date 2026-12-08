#include "machine/x68000.h"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {

using namespace ace68k;

struct KeyEvent {
    std::uint64_t time;
    std::uint8_t code;
};

std::vector<KeyEvent> readKeys(const char* path)
{
    std::ifstream input(path);
    if (!input) {
        throw std::runtime_error("Cannot open key script");
    }
    std::vector<KeyEvent> events;
    std::uint64_t milliseconds;
    std::string hex;
    while (input >> milliseconds) {
        if (!(input >> hex)) {
            throw std::runtime_error("Missing scan code in key script");
        }
        unsigned code{};
        const auto parsed = std::from_chars(hex.data(), hex.data() + hex.size(), code, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != hex.data() + hex.size() || code > 255
            || milliseconds > UINT64_MAX / 1'000'000
            || (!events.empty() && milliseconds * 1'000'000 < events.back().time)) {
            throw std::runtime_error("Invalid time or scan code in key script");
        }
        events.push_back({milliseconds * 1'000'000, static_cast<std::uint8_t>(code)});
    }
    if (!input.eof()) {
        throw std::runtime_error("Invalid key script");
    }
    return events;
}

std::ofstream newOutput(const char* path)
{
    if (std::filesystem::exists(path)) {
        throw std::runtime_error(std::string("Output already exists: ") + path);
    }
    std::ofstream output(path, std::ios::binary);
    if (!output) {
        throw std::runtime_error(std::string("Cannot create output: ") + path);
    }
    output.exceptions(std::ios::failbit | std::ios::badbit);
    return output;
}

void saveFrame(const char* path, const X68000VideoFrame& frame)
{
    if (!frame.number) {
        throw std::runtime_error("No completed video frame");
    }
    auto output = newOutput(path);
    output << "P6\n" << frame.width << ' ' << frame.height << "\n255\n";
    for (auto pixel : frame.rgb) {
        const char color[]{static_cast<char>(pixel >> 16), static_cast<char>(pixel >> 8), static_cast<char>(pixel)};
        output.write(color, sizeof(color));
    }
    output.close();
}

class WaveOutput {
public:
    explicit WaveOutput(const char* path) : output_(newOutput(path))
    {
        header();
    }

    void append(std::span<const X68000AudioSample> samples)
    {
        constexpr unsigned bytesPerFrame = 4;
        if (samples.size() > (UINT32_MAX - 36 - dataBytes_) / bytesPerFrame) {
            throw std::runtime_error("PCM exceeds the RIFF/WAVE size limit");
        }
        const auto pcm16 = [](float value) {
            return static_cast<std::int16_t>(std::clamp(value,
                -X68000AudioSample::fullScale, X68000AudioSample::fullScale - 1));
        };
        for (const auto& sample : samples) {
            write16(static_cast<std::uint16_t>(pcm16(sample.left)));
            write16(static_cast<std::uint16_t>(pcm16(sample.right)));
        }
        dataBytes_ += static_cast<std::uint32_t>(samples.size() * bytesPerFrame);
    }

    void finish()
    {
        output_.seekp(0);
        header();
        output_.close();
    }

private:
    void write16(std::uint16_t value)
    {
        const char bytes[]{static_cast<char>(value), static_cast<char>(value >> 8)};
        output_.write(bytes, sizeof(bytes));
    }

    void write32(std::uint32_t value)
    {
        write16(static_cast<std::uint16_t>(value));
        write16(static_cast<std::uint16_t>(value >> 16));
    }

    void header()
    {
        output_.write("RIFF", 4);
        write32(36 + dataBytes_);
        output_.write("WAVEfmt ", 8);
        write32(16);
        write16(1); // PCM
        write16(2); // stereo
        write32(X68000Audio::sampleRate);
        write32(4 * X68000Audio::sampleRate);
        write16(4);
        write16(16);
        output_.write("data", 4);
        write32(dataBytes_);
    }

    std::ofstream output_;
    std::uint32_t dataBytes_{};
};

std::vector<std::uint8_t> readRom(const char* path, std::size_t size)
{
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::runtime_error(std::string("Cannot open ROM: ") + path);
    }
    std::vector<std::uint8_t> bytes(size);
    if (!input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size))
        || input.peek() != std::char_traits<char>::eof() || input.bad()) {
        throw std::runtime_error(std::string("ROM size or read error: ") + path);
    }
    return bytes;
}

std::string_view statusName(StepStatus status)
{
    switch (status) {
    case StepStatus::executed: return "executed";
    case StepStatus::exception: return "exception";
    case StepStatus::stopped: return "stopped";
    case StepStatus::halted: return "halted";
    case StepStatus::unimplemented: return "unimplemented";
    }
    return "unknown";
}

void printFault(const std::optional<X68000BusFault>& fault)
{
    if (fault) {
        std::cout << " bus=" << (fault->write ? "write" : "read")
            << '/' << (fault->width == AccessWidth::word ? "word" : "byte")
            << " address=" << std::hex << std::setw(6) << fault->address << std::dec
            << " fc=" << static_cast<unsigned>(fault->function);
    }
}

}

int main(int argc, char** argv)
{
    if (argc < 3) {
        std::cerr << "Usage: ace68k_trace <IPL ROM> <max instructions> [CGROM] [--xdf image]"
                     " [--keys script] [--frame output.ppm] [--wav output.wav] [--save-xdf output.xdf]"
                     " [--cpu 10|16] [--ram 1..12] [--sram image]"
                     " [--sasi image | --scsi image | --scsi-ex image]"
                     " [--scsi-rom image | --scsi-ex-rom image] [--save-hd output]"
                     " [--until-ms time] [--continue-exceptions] [--continue-bus-errors] [--quiet]\n";
        return 2;
    }
    const std::string_view count(argv[2]);
    std::uint64_t limit{};
    const auto parsed = std::from_chars(count.data(), count.data() + count.size(), limit);
    if (parsed.ec != std::errc{} || parsed.ptr != count.data() + count.size() || limit == 0) {
        std::cerr << "Maximum instruction count must be a positive integer.\n";
        return 2;
    }

    try {
        X68000Roms roms;
        X68000Config config;
        X68000PowerState power;
        roms.ipl = readRom(argv[1], X68000Roms::iplSize);
        const char* disk = nullptr;
        const char* script = nullptr;
        const char* framePath = nullptr;
        const char* wavePath = nullptr;
        const char* diskOutput = nullptr;
        const char* hardDisk = nullptr;
        const char* hardOutput = nullptr;
        std::optional<std::uint64_t> untilNs;
        auto diskInterface = X68000DiskInterface::sasi;
        bool continueExceptions = false;
        bool continueBusErrors = false;
        bool quiet = false;
        for (int i = 3; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            if (arg == "--continue-exceptions") {
                continueExceptions = true;
            } else if (arg == "--continue-bus-errors") {
                continueBusErrors = true;
            } else if (arg == "--quiet") {
                quiet = true;
            } else if (arg == "--until-ms" && i + 1 < argc && !untilNs) {
                const std::string_view value(argv[++i]);
                std::uint64_t ms{};
                const auto result = std::from_chars(value.data(), value.data() + value.size(), ms);
                if (result.ec != std::errc{} || result.ptr != value.data() + value.size()
                    || ms == 0 || ms > UINT64_MAX / 1'000'000) {
                    throw std::invalid_argument("--until-ms requires a positive time in milliseconds");
                }
                untilNs = ms * 1'000'000;
            } else if (arg == "--xdf" && i + 1 < argc && !disk) {
                disk = argv[++i];
            } else if (arg == "--keys" && i + 1 < argc && !script) {
                script = argv[++i];
            } else if (arg == "--frame" && i + 1 < argc && !framePath) {
                framePath = argv[++i];
            } else if (arg == "--wav" && i + 1 < argc && !wavePath) {
                wavePath = argv[++i];
            } else if (arg == "--save-xdf" && i + 1 < argc && !diskOutput) {
                diskOutput = argv[++i];
            } else if (arg == "--cpu" && i + 1 < argc) {
                const std::string_view mode(argv[++i]);
                if (mode == "10") config.cpuMode = X68000CpuMode::mhz10;
                else if (mode == "16") config.cpuMode = X68000CpuMode::mhz16;
                else throw std::invalid_argument("--cpu requires 10 or 16");
            } else if (arg == "--ram" && i + 1 < argc) {
                const std::string_view ram(argv[++i]);
                const auto result = std::from_chars(ram.data(), ram.data() + ram.size(), config.ramMiB);
                if (result.ec != std::errc{} || result.ptr != ram.data() + ram.size()) {
                    throw std::invalid_argument("--ram requires a capacity in MiB");
                }
            } else if (arg == "--sram" && i + 1 < argc) {
                const auto sram = readRom(argv[++i], power.sram.size());
                std::ranges::copy(sram, power.sram.begin());
            } else if ((arg == "--sasi" || arg == "--scsi" || arg == "--scsi-ex") && i + 1 < argc && !hardDisk) {
                hardDisk = argv[++i];
                diskInterface = arg == "--sasi" ? X68000DiskInterface::sasi
                    : arg == "--scsi" ? X68000DiskInterface::scsiInternal : X68000DiskInterface::scsiExternal;
            } else if (arg == "--scsi-rom" && i + 1 < argc && roms.scsiInternal.empty()) {
                roms.scsiInternal = readRom(argv[++i], X68000Roms::scsiRomSize);
            } else if (arg == "--scsi-ex-rom" && i + 1 < argc && roms.scsiExternal.empty()) {
                roms.scsiExternal = readRom(argv[++i], X68000Roms::scsiRomSize);
            } else if (arg == "--save-hd" && i + 1 < argc && !hardOutput) {
                hardOutput = argv[++i];
            } else if (!arg.starts_with("--") && roms.cgrom.empty()) {
                roms.cgrom = readRom(argv[i], X68000Roms::cgromSize);
            } else {
                throw std::invalid_argument("Invalid trace argument");
            }
        }
        if (diskOutput && !disk) {
            throw std::invalid_argument("--save-xdf requires --xdf");
        }
        if (hardOutput && !hardDisk) {
            throw std::invalid_argument("--save-hd requires a hard disk");
        }
        const auto keys = script ? readKeys(script) : std::vector<KeyEvent>{};
        std::size_t key = 0;
        X68000 machine(std::move(roms), power, config);
        if (disk) {
            auto image = FloppyImage::xdf(readRom(disk, FloppyImage::xdfBytes), !diskOutput);
            machine.bus().mountFloppy(0, std::move(*image));
        }
        if (hardDisk) {
            const auto size = std::filesystem::file_size(hardDisk);
            // The trace tool holds the raw image in memory.
            if (size > UINT32_MAX
                || !machine.bus().mountHardDisk(diskInterface, readRom(hardDisk, static_cast<std::size_t>(size)), !hardOutput)) {
                throw std::invalid_argument("Invalid hard disk image or incompatible SCSI ROM");
            }
        }
        machine.reset();
        std::cout << std::setfill('0') << std::hex << "reset pc=" << std::setw(8) << machine.cpuState().pc
            << " ssp=" << std::setw(8) << machine.cpuState().ssp
            << " sr=" << std::setw(4) << machine.cpuState().sr << std::dec;
        printFault(machine.bus().fault());
        std::cout << '\n';
        if (machine.cpuState().halted) {
            return 1;
        }
        std::optional<WaveOutput> wave;
        if (wavePath) {
            wave.emplace(wavePath);
            machine.bus().captureAudio(true);
        }
        int exitCode = 0;
        for (std::uint64_t index = 0; index < limit; ++index) {
            const auto pc = machine.cpuState().pc;
            const auto start = machine.nanoseconds();
            while (key < keys.size() && keys[key].time <= start) {
                const auto code = keys[key++].code;
                machine.key(code & 127, !(code & 128));
            }
            const auto result = machine.step();
            const bool reachedTime = untilNs && machine.nanoseconds() >= *untilNs;
            if (wave && (index & 4095) == 4095) {
                wave->append(machine.bus().takeAudio());
            }
            if (!quiet || result.status == StepStatus::unimplemented || machine.bus().fault()
                || result.status == StepStatus::halted || index + 1 == limit || reachedTime) {
                std::cout << "n=" << index + 1 << " ns=" << start << '-' << machine.nanoseconds()
                << std::hex << " pc=" << std::setw(8) << pc << " op=" << std::setw(4) << result.opcode
                << " next=" << std::setw(8) << machine.cpuState().pc
                << std::dec << " cycles=" << result.cycles << ' ' << statusName(result.status);
                printFault(machine.bus().fault());
                std::cout << '\n';
            }
            if ((result.status == StepStatus::exception
                    && (machine.bus().fault() ? continueBusErrors : continueExceptions))
                || (continueExceptions && result.status == StepStatus::stopped && machine.nanoseconds() != start)) {
                if (reachedTime) break;
                continue;
            }
            if (result.status != StepStatus::executed) {
                exitCode = result.status == StepStatus::stopped ? 0 : 1;
                break;
            }
            if (reachedTime) break;
        }
        if (untilNs && machine.nanoseconds() < *untilNs) {
            throw std::runtime_error("Run ended before the requested virtual time");
        }
        if (framePath) {
            saveFrame(framePath, machine.bus().video().frame());
        }
        if (wave) {
            wave->append(machine.bus().takeAudio());
            wave->finish();
        }
        if (key != keys.size()) {
            throw std::runtime_error("Run ended before all scheduled keys were supplied");
        }
        if (diskOutput && exitCode == 0) {
            const auto bytes = machine.bus().floppyImage(0);
            if (bytes.empty()) {
                throw std::runtime_error("No floppy is mounted for output");
            }
            auto output = newOutput(diskOutput);
            output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            output.close();
        }
        if (hardOutput && exitCode == 0) {
            const auto bytes = machine.bus().hardDiskImage();
            auto output = newOutput(hardOutput);
            output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            output.close();
        }
        return exitCode;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 2;
    }
}
