#pragma once

#include "d88.h"

#include <variant>

namespace ace68k {

class FloppyImage {
public:
    static constexpr unsigned cylinders = 77;
    static constexpr unsigned heads = 2;
    static constexpr unsigned sectorsPerTrack = 8;
    static constexpr unsigned sectorBytes = 1024;
    static constexpr std::size_t xdfBytes = cylinders * heads * sectorsPerTrack * sectorBytes;

    static std::vector<std::uint8_t> blankXdf();
    static std::optional<FloppyImage> xdf(std::vector<std::uint8_t> bytes, bool writeProtected);
    static std::optional<FloppyImage> dim(std::vector<std::uint8_t> bytes, bool writeProtected);
    static std::optional<FloppyImage> d88(std::span<const std::uint8_t> bytes, unsigned member, bool writeProtected);
    std::optional<ace88::SectorId> id(unsigned cylinder, unsigned head, unsigned index) const;
    // The FDC supplies a validated sector and a full sector of data on a writable disk.
    std::span<const std::uint8_t> read(unsigned cylinder, unsigned head, unsigned index) const;
    void write(unsigned cylinder, unsigned head, unsigned index, std::span<const std::uint8_t> data);
    bool raw2Hd() const;
    // The FDC has validated the writable raw image, track position and complete ID list.
    void fillRawTrack(unsigned cylinder, unsigned head, std::uint8_t fill);
    std::span<const std::uint8_t> bytes() const;
    bool writeProtected() const { return writeProtected_; }

private:
    struct RawDisk {
        std::vector<std::uint8_t> bytes;
        std::array<std::uint32_t, cylinders * heads> offsets{};
    };
    using Storage = std::variant<RawDisk, ace88::D88Image>;
    FloppyImage(Storage storage, bool writeProtected);
    Storage storage_;
    bool writeProtected_;
};

}
