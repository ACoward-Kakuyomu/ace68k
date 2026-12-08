#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <vector>

namespace ace68k {

enum class X68000DiskInterface { sasi, scsiInternal, scsiExternal };

constexpr unsigned hardDiskTargetCount(X68000DiskInterface interface)
{
    return interface == X68000DiskInterface::sasi ? 1 : 7;
}

constexpr unsigned hardDiskSectorSize(X68000DiskInterface interface)
{
    return interface == X68000DiskInterface::sasi ? 256 : 512;
}

constexpr std::uint64_t maxHardDiskBytes(X68000DiskInterface interface)
{
    return std::uint64_t{hardDiskSectorSize(interface)}
        << (interface == X68000DiskInterface::sasi ? 21 : 32);
}

class X68000HardDisk {
public:
    explicit X68000HardDisk(X68000DiskInterface interface) : interface_(interface) {}

    bool mount(X68000DiskInterface interface, std::vector<std::uint8_t> bytes, bool writeProtected, unsigned id = 0);
    bool mountFile(X68000DiskInterface interface, const std::filesystem::path& path, bool writeProtected, unsigned id = 0);
    std::span<const std::uint8_t> image() const { return targets_[0].image; }
    X68000DiskInterface interface() const { return interface_; }
    void reset();
    std::uint8_t peek(unsigned reg) const;
    void consume(unsigned reg);
    void write(unsigned reg, std::uint8_t data);
    bool dmaRequest() const;
    bool takeActivity();
    unsigned irqLevel() const { return irq_ ? (interface_ == X68000DiskInterface::scsiExternal ? 2 : 1) : 0; }
    std::uint8_t acknowledge();

private:
    enum class Phase { free, selected, command, dataOut, dataIn, status, messageIn, messageOut };
    struct Target {
        std::vector<std::uint8_t> image;
        std::fstream file;
        std::uint64_t bytes{};
        bool writeProtected{};
        std::uint8_t sense{};
    };

    bool sasi() const { return interface_ == X68000DiskInterface::sasi; }
    unsigned sectorSize() const { return hardDiskSectorSize(interface_); }
    bool canMount(X68000DiskInterface interface, unsigned id) const;
    Target& target() { return targets_[selectedId_]; }
    bool readSector();
    bool writeDisk(std::uint64_t offset, std::span<const std::uint8_t> bytes);
    void format(std::uint64_t offset, std::uint64_t length);
    void clearBus();
    void select(std::uint8_t ids);
    void execute();
    void finish(std::uint8_t sense = 0);
    void response(unsigned bytes);
    void interrupt(std::uint8_t flags);
    std::uint8_t phaseCode() const;
    std::uint8_t inputData() const;
    void nextInput();
    void outputData(std::uint8_t data);
    void countTransfer(Phase previous);
    void scsiCommand(std::uint8_t data);

    X68000DiskInterface interface_;
    std::array<Target, hardDiskTargetCount(X68000DiskInterface::scsiInternal)> targets_;
    unsigned selectedId_{};
    Phase phase_{Phase::free};
    std::array<std::uint8_t, 16> command_{};
    std::array<std::uint8_t, 36> response_{};
    std::array<std::uint8_t, 512> sector_{};
    std::uint8_t status_{};
    unsigned commandBytes_{};
    std::size_t position_{};
    std::size_t length_{};
    std::uint64_t diskOffset_{};
    bool diskData_{};
    bool activity_{};
    bool irq_{};

    std::array<std::uint8_t, 16> spc_{};
    unsigned counter_{};
    bool attention_{};
    bool ack_{};
    bool transferring_{};
    bool selectionTimedOut_{};
};

}
