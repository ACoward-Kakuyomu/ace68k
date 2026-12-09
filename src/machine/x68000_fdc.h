#pragma once

#include "media/floppy_image.h"

namespace ace68k {

class X68000Fdc {
public:
    static constexpr unsigned minDrives = 2;
    static constexpr unsigned maxDrives = 4;
    explicit X68000Fdc(unsigned connectedDrives);
    void reset();
    void setForcedReady(bool ready) { forcedReady_ = ready; }
    void setTimingWaits(bool enabled) { timingWaits_ = enabled; }
    bool mount(unsigned drive, FloppyImage image, bool deferGuestEject = false);
    bool takeGuestEjectRequest(unsigned drive);
    bool eject(unsigned drive);
    std::span<const std::uint8_t> image(unsigned drive) const;
    unsigned takeActivity();
    std::uint8_t read(unsigned reg) const;
    void consumeRead(unsigned reg);
    void write(unsigned reg, std::uint8_t value);
    bool drq() const { return transferring() && !nonDma_ && byteReady_; }
    bool irq() const;
    bool mediaIrq() const { return mediaIrq_; }
    void clearMediaIrq() { mediaIrq_ = false; }
    void terminalCount();
    void advance(std::uint32_t ns);
    void advance(std::uint32_t ns, std::optional<std::uint32_t> deadline);
    std::optional<std::uint32_t> nextEvent() const;

private:
    enum class Phase { idle, command, readId, read, write, format, result };
    struct Drive {
        std::optional<FloppyImage> image;
        std::optional<std::uint8_t> seekStatus;
        std::uint64_t rotationStart{};
        std::uint32_t seekTime{};
        std::uint8_t seekTarget{};
        std::uint8_t seekResult{};
        std::uint8_t cylinder{};
        unsigned nextId{};
        bool motor{};
        bool ejectLocked{};
        bool deferGuestEject{};
        bool guestEjectRequested{};
    };

    bool transferring() const { return phase_ == Phase::read || phase_ == Phase::write || phase_ == Phase::format; }
    bool connected(unsigned drive) const { return drive < connectedDrives_; }
    bool canChangeMedia(unsigned drive) const;
    bool ready(unsigned drive) const;
    void execute();
    void result(std::span<const std::uint8_t> data, bool irq);
    void finish(std::uint8_t st0, std::uint8_t st1 = 0, std::uint8_t st2 = 0);
    void beginSector(bool continuing = false);
    void beginFormat();
    void completeFormat();
    void endByte();
    bool nextSector();

    const unsigned connectedDrives_;
    std::array<Drive, maxDrives> drives_{};
    Phase phase_{Phase::idle};
    std::array<std::uint8_t, 9> command_{};
    std::array<std::uint8_t, 7> result_{};
    unsigned commandCount_{};
    unsigned commandLength_{};
    unsigned resultCount_{};
    unsigned resultIndex_{};
    unsigned driveControl_{};
    unsigned unit_{};
    unsigned activity_{};
    unsigned head_{};
    unsigned sectorIndex_{};
    std::size_t dataIndex_{};
    ace88::SectorId id_{};
    std::array<std::uint8_t, FloppyImage::sectorBytes> writeBuffer_{};
    std::span<const std::uint8_t> sector_{};
    std::uint64_t timeNs_{};
    std::uint32_t stepNs_{};
    std::uint32_t byteTime_{};
    bool byteReady_{};
    bool boundary_{};
    bool resultIrq_{};
    bool mediaIrq_{};
    bool nonDma_{};
    bool forcedReady_{};
    bool timingWaits_{true};
};

}
