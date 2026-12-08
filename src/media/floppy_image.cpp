#include "media/floppy_image.h"

#include <algorithm>
#include <string_view>
#include <utility>

namespace ace68k {
namespace {

constexpr unsigned trackBytes = FloppyImage::sectorsPerTrack * FloppyImage::sectorBytes;
constexpr unsigned dimHeaderBytes = 256;
constexpr unsigned dimTrackMapBytes = 170;
constexpr std::uint32_t omittedTrack = UINT32_MAX;
constexpr std::uint8_t dimFiller = 0xe5;
constexpr std::string_view dimSignature = "DIFC HEADER  ";
constexpr auto emptySector = [] {
    std::array<std::uint8_t, FloppyImage::sectorBytes> bytes{};
    bytes.fill(dimFiller);
    return bytes;
}();

}

FloppyImage::FloppyImage(Storage storage, bool writeProtected)
    : storage_(std::move(storage)), writeProtected_(writeProtected)
{}

std::vector<std::uint8_t> FloppyImage::blankXdf()
{
    constexpr unsigned bpb = 11;
    constexpr unsigned reservedSectors = 1;
    constexpr unsigned fatCopies = 2;
    constexpr unsigned sectorsPerFat = 2;
    constexpr unsigned rootEntries = 192;
    constexpr std::uint8_t media = 0xfe;
    std::vector<std::uint8_t> bytes(xdfBytes);
    const auto putWord = [&bytes](unsigned offset, unsigned value) {
        bytes[offset] = static_cast<std::uint8_t>(value);
        bytes[offset + 1] = static_cast<std::uint8_t>(value >> 8);
    };
    putWord(bpb, sectorBytes);
    bytes[bpb + 2] = 1; // Sectors per cluster.
    putWord(bpb + 3, reservedSectors);
    bytes[bpb + 5] = fatCopies;
    putWord(bpb + 6, rootEntries);
    putWord(bpb + 8, cylinders * heads * sectorsPerTrack);
    bytes[bpb + 10] = media;
    putWord(bpb + 11, sectorsPerFat);
    putWord(bpb + 13, sectorsPerTrack);
    putWord(bpb + 15, heads);
    constexpr std::array<std::uint8_t, 3> fatHeader{media, 0xff, 0xff};
    for (unsigned copy = 0; copy < fatCopies; ++copy) {
        const auto firstSector = reservedSectors + copy * sectorsPerFat;
        std::ranges::copy(fatHeader, bytes.begin() + firstSector * sectorBytes);
    }
    return bytes;
}

std::optional<FloppyImage> FloppyImage::xdf(std::vector<std::uint8_t> bytes, bool writeProtected)
{
    if (bytes.size() != xdfBytes) {
        return std::nullopt;
    }
    RawDisk disk{std::move(bytes)};
    for (unsigned i = 0; i < disk.offsets.size(); ++i) {
        disk.offsets[i] = i * trackBytes;
    }
    return FloppyImage(std::move(disk), writeProtected);
}

std::optional<FloppyImage> FloppyImage::d88(std::span<const std::uint8_t> bytes, unsigned member, bool writeProtected)
{
    auto image = ace88::D88Image::parse(bytes, member);
    if (!image || !image->highDensity()) {
        return std::nullopt;
    }
    const bool protect = writeProtected || image->writeProtected();
    return FloppyImage(std::move(*image), protect);
}

std::optional<FloppyImage> FloppyImage::dim(std::vector<std::uint8_t> bytes, bool writeProtected)
{
    if (bytes.size() < dimHeaderBytes || bytes[0] != 0
        || !std::equal(dimSignature.begin(), dimSignature.end(), bytes.begin() + 0xab)) {
        return std::nullopt;
    }
    RawDisk disk{std::move(bytes)};
    unsigned offset = dimHeaderBytes;
    for (unsigned i = 0; i < disk.offsets.size(); ++i) {
        const auto tag = disk.bytes[1 + i];
        if (tag > 1) {
            return std::nullopt;
        }
        disk.offsets[i] = tag ? offset : omittedTrack;
        offset += tag * trackBytes;
    }
    const auto unused = std::span(disk.bytes).subspan(1 + disk.offsets.size(), dimTrackMapBytes - disk.offsets.size());
    if (offset != disk.bytes.size() || std::ranges::any_of(unused, [](auto tag) { return tag != 0; })) {
        return std::nullopt;
    }
    return FloppyImage(std::move(disk), writeProtected);
}

std::optional<ace88::SectorId> FloppyImage::id(unsigned cylinder, unsigned head, unsigned index) const
{
    if (head >= heads) {
        return std::nullopt;
    }
    if (const auto* d88 = std::get_if<ace88::D88Image>(&storage_)) {
        const auto track = d88->track(cylinder, head);
        if (index < track.size()) {
            return track[index].id;
        }
    } else if (cylinder < cylinders && index < sectorsPerTrack) {
        return ace88::SectorId{static_cast<std::uint8_t>(cylinder), static_cast<std::uint8_t>(head),
            static_cast<std::uint8_t>(index + 1), 3};
    }
    return std::nullopt;
}

std::span<const std::uint8_t> FloppyImage::read(unsigned cylinder, unsigned head, unsigned index) const
{
    if (const auto* d88 = std::get_if<ace88::D88Image>(&storage_)) {
        return d88->payload(d88->track(cylinder, head)[index]);
    }
    const auto& disk = std::get<RawDisk>(storage_);
    const auto offset = disk.offsets[cylinder * heads + head];
    if (offset == omittedTrack) {
        return emptySector;
    }
    return std::span(disk.bytes).subspan(offset + index * sectorBytes, sectorBytes);
}

void FloppyImage::write(unsigned cylinder, unsigned head, unsigned index, std::span<const std::uint8_t> data)
{
    if (auto* d88 = std::get_if<ace88::D88Image>(&storage_)) {
        d88->writeSector(cylinder, head, index, data, false);
    } else {
        auto& disk = std::get<RawDisk>(storage_);
        const unsigned track = cylinder * heads + head;
        auto& offset = disk.offsets[track];
        if (offset == omittedTrack) {
            auto next = std::find_if(disk.offsets.begin() + track + 1, disk.offsets.end(),
                [](auto start) { return start != omittedTrack; });
            const auto insertion = next == disk.offsets.end() ? static_cast<unsigned>(disk.bytes.size()) : *next;
            disk.bytes.insert(disk.bytes.begin() + insertion, trackBytes, dimFiller);
            for (; next != disk.offsets.end(); ++next) {
                if (*next != omittedTrack) {
                    *next += trackBytes;
                }
            }
            offset = insertion;
            disk.bytes[1 + track] = 1;
        }
        std::ranges::copy(data, disk.bytes.begin() + offset + index * sectorBytes);
    }
}

bool FloppyImage::raw2Hd() const
{
    const auto* disk = std::get_if<RawDisk>(&storage_);
    // DIM always has a 256-byte header followed by whole tracks.
    return disk && disk->bytes.size() == xdfBytes;
}

void FloppyImage::fillRawTrack(unsigned cylinder, unsigned head, std::uint8_t fill)
{
    auto& disk = std::get<RawDisk>(storage_);
    std::fill_n(disk.bytes.begin() + disk.offsets[cylinder * heads + head], trackBytes, fill);
}

std::span<const std::uint8_t> FloppyImage::bytes() const
{
    if (const auto* d88 = std::get_if<ace88::D88Image>(&storage_)) {
        return d88->bytes();
    }
    return std::get<RawDisk>(storage_).bytes;
}

}
