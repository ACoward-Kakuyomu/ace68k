#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace ace88 {

struct SectorId {
    std::uint8_t cylinder = 0;
    std::uint8_t head = 0;
    std::uint8_t record = 0;
    std::uint8_t sizeCode = 0;

    bool operator==(const SectorId&) const = default;
};

class D88Image {
public:
    static constexpr unsigned cylinders = 42;
    static constexpr unsigned highDensityCylinders = 80;
    static constexpr unsigned heads = 2;
    static constexpr std::size_t minimumHeaderSize = 0x2A0;
    static constexpr std::size_t nameSize = 17;
    static constexpr std::size_t protectOffset = 0x1A;

    struct Member {
        std::size_t offset;
        std::size_t size;
    };

    struct Sector {
        SectorId id;
        std::uint8_t density;
        std::uint8_t deleted;
        std::uint8_t status;
        std::size_t offset;
        std::size_t size;
    };

    static std::optional<std::vector<Member>> members(std::span<const std::uint8_t> container);
    static std::optional<D88Image> parse(std::span<const std::uint8_t> container, unsigned imageNumber);
    static std::vector<std::uint8_t> blank(bool highDensity = false);
    // The FDC supplies a valid physical track and 1 to 255 checked sector IDs.
    bool formatTrack(unsigned cylinder, unsigned head, std::span<const SectorId> ids, std::uint8_t filler,
                     bool fm = false);
    bool writeProtected() const { return bytes_[protectOffset] != 0; }
    bool highDensity() const { return bytes_[0x1B] == 0x20; }
    std::span<const std::uint8_t> bytes() const { return bytes_; }
    std::span<const Sector> track(unsigned cylinder, unsigned head) const;
    std::span<const std::uint8_t> payload(const Sector& sector) const
    {
        return std::span(bytes_).subspan(sector.offset, sector.size);
    }
    // The FDC supplies a checked sector index and exactly one sector of data.
    void writeSector(unsigned cylinder, unsigned head, std::size_t index,
                     std::span<const std::uint8_t> data, bool deleted);

private:
    D88Image() = default;

    std::vector<std::uint8_t> bytes_;
    std::vector<std::vector<Sector>> tracks_;
};

} // namespace ace88
