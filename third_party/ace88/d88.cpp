#include "d88.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace ace88 {
namespace {

constexpr std::size_t headerSize = 0x2B0;
constexpr std::size_t trackTable = 0x20;
constexpr std::size_t sectorHeader = 16;
constexpr std::size_t deletedOffset = 7;
constexpr std::size_t statusOffset = 8;
constexpr std::uint8_t deletedData = 0x10;

std::uint16_t le16(std::span<const std::uint8_t> bytes, std::size_t at)
{
    return static_cast<std::uint16_t>(bytes[at] | (bytes[at + 1] << 8));
}

std::uint32_t le32(std::span<const std::uint8_t> bytes, std::size_t at)
{
    return le16(bytes, at) | (static_cast<std::uint32_t>(le16(bytes, at + 2)) << 16);
}

void put32(std::span<std::uint8_t> bytes, std::size_t at, std::uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) {
        bytes[at + i] = static_cast<std::uint8_t>(value >> (i * 8));
    }
}

} // namespace

std::optional<std::vector<D88Image::Member>> D88Image::members(std::span<const std::uint8_t> container)
{
    std::vector<Member> entries;
    std::size_t offset = 0;
    while (!container.empty()) {
        if (container.size() < minimumHeaderSize) {
            return std::nullopt;
        }
        const auto length = le32(container, 0x1C);
        if (length < minimumHeaderSize || length > container.size()) {
            return std::nullopt;
        }
        entries.push_back({offset, length});
        container = container.subspan(length);
        offset += length;
    }
    return entries;
}

std::optional<D88Image> D88Image::parse(std::span<const std::uint8_t> container, unsigned imageNumber)
{
    const auto entries = members(container);
    if (!entries || imageNumber == 0 || imageNumber > entries->size()) {
        return std::nullopt;
    }
    const auto [offset, length] = (*entries)[imageNumber - 1];
    const auto bytes = container.subspan(offset, length);
    const auto type = bytes[0x1B];
    if (type != 0 && type != 0x20) {
        return std::nullopt;
    }

    D88Image image;
    image.tracks_.resize((type == 0x20 ? highDensityCylinders : cylinders) * heads);
    // In a legacy image the first sector begins where the standard header's
    // last four table entries would be.
    auto dataStart = bytes.size() == minimumHeaderSize ? minimumHeaderSize : headerSize;
    for (std::size_t index = 0; index < image.tracks_.size(); ++index) {
        if (le32(bytes, trackTable + index * 4) == minimumHeaderSize) {
            dataStart = minimumHeaderSize;
            break;
        }
    }
    if (bytes.size() < dataStart) {
        return std::nullopt;
    }

    // Order by file position to bound each track even if the table is out of order.
    std::vector<std::pair<std::size_t, std::size_t>> starts;
    bool legacyUnusedTail = false;
    for (std::size_t index = 0; index < (dataStart - trackTable) / 4; ++index) {
        const auto offset = le32(bytes, trackTable + index * 4);
        if (offset == 0) {
            continue;
        }
        // Some legacy writers fill the unused suffix with offsets at or beyond the image end.
        if (dataStart == minimumHeaderSize && offset >= bytes.size()) {
            legacyUnusedTail = true;
            continue;
        }
        if (legacyUnusedTail || index >= image.tracks_.size() ||
            offset < dataStart || offset >= bytes.size()) {
            return std::nullopt;
        }
        starts.emplace_back(offset, index);
    }
    std::ranges::sort(starts);

    for (std::size_t index = 0; index < starts.size(); ++index) {
        auto [offset, trackIndex] = starts[index];
        const auto end = index + 1 < starts.size() ? starts[index + 1].first : bytes.size();
        if (end - offset < sectorHeader) {
            return std::nullopt;
        }
        const auto count = le16(bytes, offset + 4);
        if (count == 0 || count > (end - offset) / sectorHeader) {
            return std::nullopt;
        }
        auto& track = image.tracks_[trackIndex];
        for (unsigned i = 0; i < count; ++i) {
            if (end - offset < sectorHeader || le16(bytes, offset + 4) != count) {
                return std::nullopt;
            }
            const std::size_t size = le16(bytes, offset + 14);
            const auto data = offset + sectorHeader;
            const auto density = bytes[offset + 6];
            if (size > end - data || (type == 0x20 && density != 0 && density != 0x40)) {
                return std::nullopt;
            }
            auto deleted = bytes[offset + deletedOffset];
            auto status = bytes[offset + statusOffset];
            if (status == deletedData) {
                deleted = deletedData;
                status = 0;
            }
            track.push_back({{bytes[offset], bytes[offset + 1], bytes[offset + 2], bytes[offset + 3]},
                             density, deleted, status, data, size});
            offset = data + size;
        }
    }
    image.bytes_.assign(bytes.begin(), bytes.end());
    return image;
}

std::span<const D88Image::Sector> D88Image::track(unsigned cylinder, unsigned head) const
{
    if (cylinder >= tracks_.size() / heads) {
        return {};
    }
    return tracks_[cylinder * heads + head];
}

void D88Image::writeSector(unsigned cylinder, unsigned head, std::size_t index,
                           std::span<const std::uint8_t> data, bool deleted)
{
    auto& sector = tracks_[cylinder * heads + head][index];
    std::ranges::copy(data, bytes_.begin() + sector.offset);
    sector.deleted = deleted ? deletedData : 0;
    sector.status = 0; // The data field and its CRC are newly written.
    bytes_[sector.offset - sectorHeader + deletedOffset] = sector.deleted;
    bytes_[sector.offset - sectorHeader + statusOffset] = sector.status;
}

std::vector<std::uint8_t> D88Image::blank(bool highDensity)
{
    std::vector<std::uint8_t> bytes(headerSize);
    bytes[0x1B] = highDensity ? 0x20 : 0;
    put32(bytes, 0x1C, headerSize);
    return bytes;
}

bool D88Image::formatTrack(unsigned cylinder, unsigned head, std::span<const SectorId> ids, std::uint8_t filler,
                          bool fm)
{
    const auto target = cylinder * heads + head;
    if (target >= tracks_.size()) {
        return false;
    }
    auto updated = blank();
    std::copy_n(bytes_.begin(), trackTable, updated.begin());
    for (std::size_t i = 0; i < tracks_.size(); ++i) {
        const auto& old = tracks_[i];
        if (i != target && old.empty()) {
            continue;
        }
        const auto offset = updated.size();
        if (i == target) {
            for (const auto& id : ids) {
                const auto size = 128u << id.sizeCode;
                updated.insert(updated.end(), {id.cylinder, id.head, id.record, id.sizeCode,
                    static_cast<std::uint8_t>(ids.size()), 0, static_cast<std::uint8_t>(fm ? 0x40 : 0),
                    0, 0, 0, 0, 0, 0, 0,
                    static_cast<std::uint8_t>(size), static_cast<std::uint8_t>(size >> 8)});
                updated.resize(updated.size() + size, filler);
            }
        } else {
            const auto start = old.front().offset - sectorHeader;
            const auto end = old.back().offset + old.back().size;
            updated.insert(updated.end(), bytes_.begin() + start, bytes_.begin() + end);
        }
        if (updated.size() > std::numeric_limits<std::uint32_t>::max()) {
            return false;
        }
        put32(updated, trackTable + i * 4, static_cast<std::uint32_t>(offset));
    }
    put32(updated, 0x1C, static_cast<std::uint32_t>(updated.size()));
    auto parsed = parse(updated, 1);
    if (!parsed) {
        return false;
    }
    *this = std::move(*parsed);
    return true;
}

} // namespace ace88
