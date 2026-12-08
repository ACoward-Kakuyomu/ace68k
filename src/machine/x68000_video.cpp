#include "machine/x68000_video.h"

#include <algorithm>
#include <utility>

namespace ace68k {
namespace {

constexpr unsigned dotsPerColumn = 8;
constexpr unsigned textSize = 1024;
constexpr unsigned rowBytes = textSize / 8;
constexpr unsigned planeBytes = rowBytes * textSize;
constexpr unsigned textRasterBlockBytes = 4 * rowBytes;
constexpr unsigned planeCount = 4;
constexpr unsigned graphicsPageSize = 512;
constexpr unsigned graphicsPagePixels = graphicsPageSize * graphicsPageSize;
constexpr unsigned operationPort = 0xe80480;
constexpr unsigned paletteBase = 0xe82000;
constexpr unsigned textPaletteIndex = (0xe82200 - paletteBase) / 2;
constexpr unsigned displayControlBase = 0xe82400;
constexpr unsigned spriteBase = 0xeb0000;
constexpr unsigned spriteBytes = 0x10000;
constexpr unsigned spriteCount = 128;
constexpr unsigned spritesPerLine = 32;
constexpr unsigned spriteDescriptorBytes = 8;
constexpr unsigned bgScroll = 0x800;
constexpr unsigned bgControl = 0x808;
constexpr unsigned spriteHorizontalBackEnd = 0x80c;
constexpr unsigned spriteVerticalBackEnd = 0x80e;
constexpr unsigned spriteResolution = 0x810;
constexpr unsigned patternRam = 0x8000;
constexpr unsigned bgMap = 0xc000;
constexpr unsigned bgMapSide = 64;
constexpr unsigned bgMapBytes = 2 * bgMapSide * bgMapSide;
constexpr unsigned spriteDisplay = 0x0200;
constexpr unsigned horizontalFlip = 0x4000;
constexpr unsigned verticalFlip = 0x8000;
constexpr unsigned modeRegister = 20;
constexpr unsigned accessRegister = 21;
constexpr unsigned rasterCopyRegister = 22;
constexpr unsigned maskRegister = 23;
constexpr unsigned scanModeMask = 0x001f;
constexpr unsigned verticalScanModeMask = 0x001c;
constexpr unsigned doubleScanVerticalMode = 0x10;
constexpr unsigned spriteInhibitedModeMask = 0x12;
constexpr unsigned textBufferMode = 0x1000;
constexpr unsigned graphicsBufferMode = 0x0800;
constexpr unsigned graphicsClear = 0x0002;
constexpr unsigned textRasterCopy = 0x0008;
constexpr unsigned simultaneousWrite = 0x0100;
constexpr unsigned maskedWrite = 0x0200;
constexpr unsigned textDisplayEnable = 0x0020;
constexpr unsigned spriteDisplayEnable = 0x0040;
constexpr std::uint64_t highResolutionOscillatorHz = 69'552'000;
constexpr std::uint64_t lowResolutionOscillatorHz = 38'864'000;
constexpr std::uint64_t nanosecondsPerSecond = 1'000'000'000;

constexpr unsigned spriteWordMask(unsigned offset)
{
    constexpr std::array<unsigned, 4> descriptorMasks{0x3ff, 0x3ff, 0xcfff, 3};
    constexpr std::array<unsigned, 9> controlMasks{
        0x3ff, 0x3ff, 0x3ff, 0x3ff, 0x063f, 0xff, 0x3f, 0xff, 0x1f,
    };
    if (offset < spriteCount * spriteDescriptorBytes) {
        return descriptorMasks[(offset % spriteDescriptorBytes) / 2];
    }
    if (offset >= bgScroll && offset <= spriteResolution) {
        return controlMasks[(offset - bgScroll) / 2];
    }
    return 0xffff;
}

enum class GraphicsMode { indexed16, indexed256, unsupported, indexed65536, wide16 };

GraphicsMode graphicsMode(unsigned modeBits)
{
    // The four upper memory-mode values select 1024-dot 16-color mode on the XVI.
    return modeBits >= 4 ? GraphicsMode::wide16 : static_cast<GraphicsMode>(modeBits);
}

unsigned graphicsPagePixel(unsigned x, unsigned y)
{
    return (y % graphicsPageSize) * graphicsPageSize + (x % graphicsPageSize);
}

unsigned graphicsQuadrant(unsigned x, unsigned y)
{
    return ((x / graphicsPageSize) & 1) | (((y / graphicsPageSize) & 1) << 1);
}

struct GraphicsAccess {
    unsigned pixel;
    unsigned shift;
    unsigned mask;
};

std::optional<GraphicsAccess> graphicsAccess(unsigned address, GraphicsMode mode)
{
    const auto wordOffset = (address - X68000Video::gvramBase) / 2;
    const auto aperture = wordOffset / graphicsPagePixels;
    const auto pixel = wordOffset % graphicsPagePixels;
    switch (mode) {
    case GraphicsMode::indexed16:
        return GraphicsAccess{pixel, aperture * 4, 0xf};
    case GraphicsMode::indexed256:
        if (aperture < 2) {
            return GraphicsAccess{pixel, aperture * 8, 0xff};
        }
        break;
    case GraphicsMode::indexed65536:
        if (aperture == 0) {
            return GraphicsAccess{pixel, 0, 0xffff};
        }
        break;
    case GraphicsMode::wide16: {
        const auto x = wordOffset % (2 * graphicsPageSize);
        const auto y = wordOffset / (2 * graphicsPageSize);
        return GraphicsAccess{graphicsPagePixel(x, y), graphicsQuadrant(x, y) * 4, 0xf};
    }
    case GraphicsMode::unsupported:
        break;
    }
    return std::nullopt;
}

std::uint16_t readLanes(std::uint16_t value, unsigned address, AccessWidth width)
{
    if (width == AccessWidth::word) {
        return value;
    }
    return (address & 1) ? value & 0xff : value >> 8;
}

void writeLanes(std::uint16_t& previous, std::uint16_t data, unsigned address, AccessWidth width,
    unsigned preserve = 0)
{
    if (width == AccessWidth::byte) {
        if (address & 1) {
            preserve |= 0xff00;
        } else {
            data = static_cast<std::uint16_t>(data << 8);
            preserve |= 0x00ff;
        }
    }
    previous = static_cast<std::uint16_t>((previous & preserve) | (data & ~preserve));
}

std::uint32_t rgb(std::uint16_t grbi)
{
    const auto channel = [grbi](unsigned shift) {
        const unsigned sixBits = (((grbi >> shift) & 0x1f) << 1) | (grbi & 1);
        return (sixBits << 2) | (sixBits >> 4);
    };
    return (channel(6) << 16) | (channel(11) << 8) | channel(1);
}

constexpr auto textDots = [] {
    std::array<std::uint32_t, 256> dots{};
    // A plane byte has its leftmost pixel in bit 7. Put that dot in the low nibble.
    for (unsigned value = 0; value < dots.size(); ++value) {
        for (unsigned x = 0; x < 8; ++x) {
            dots[value] |= ((value >> (7 - x)) & 1u) << (4 * x);
        }
    }
    return dots;
}();

}

X68000Video::X68000Video()
    : tvram_(planeCount * planeBytes), gvram_(graphicsPagePixels), spriteStorage_(spriteBytes)
{}

void X68000Video::reset()
{
    registers_.fill(0);
    palette_.fill(0);
    rgbPalette_.fill(0);
    displayControl_.fill(0);
    std::fill_n(spriteStorage_.begin(), spriteCount * spriteDescriptorBytes, 0);
    std::fill_n(spriteStorage_.begin() + bgScroll, spriteResolution - bgScroll + 2, 0);
    spriteDisplayActive_ = false;
    graphicsClearPending_ = false;
    graphicsClearActive_ = false;
    textRasterCopyEnabled_ = false;
    highResolutionClock_ = false;
    workingPixels_.clear();
    frame_ = {};
    completedTiming_ = {};
    restartTiming();
}

void X68000Video::setHighResolutionClock(bool enabled)
{
    if (highResolutionClock_ != enabled) {
        highResolutionClock_ = enabled;
        restartTiming();
    }
}

std::optional<std::uint16_t> X68000Video::read(std::uint32_t address, AccessWidth width) const
{
    if (address >= gvramBase && address < tvramBase) {
        const auto access = graphicsAccess(address, graphicsMode((registers_[modeRegister] >> 8) & 7));
        if (!access) {
            return std::nullopt;
        }
        const auto value = (gvram_[access->pixel] >> access->shift) & access->mask;
        return readLanes(static_cast<std::uint16_t>(value), address, width);
    }
    if (address >= spriteBase && address < spriteBase + spriteBytes) {
        return readLanes(spriteWord((address - spriteBase) & ~1u), address, width);
    }
    if (address >= tvramBase && address < crtcBase) {
        const auto offset = address - tvramBase;
        if (width == AccessWidth::byte) {
            return tvram_[offset];
        }
        return static_cast<std::uint16_t>((tvram_[offset] << 8) | tvram_[offset + 1]);
    }
    if (address >= crtcBase && address < crtcBase + 2 * registers_.size()) {
        const auto reg = (address - crtcBase) / 2;
        if (reg == modeRegister || reg == accessRegister) {
            return readLanes(registers_[reg], address, width);
        }
        if (registerMasks[reg] != 0) {
            return 0;
        }
    }
    if (address >= crtcBase + 0x30 && address < crtcBase + 0x34) {
        return 0;
    }
    if ((address & ~1u) == operationPort) {
        const auto status = (graphicsClearActive_ ? graphicsClear : 0)
            | (textRasterCopyEnabled_ ? textRasterCopy : 0);
        return readLanes(static_cast<std::uint16_t>(status), address, width);
    }
    if (address >= paletteBase && address < paletteBase + 2 * palette_.size()) {
        return readLanes(palette_[(address - paletteBase) / 2], address, width);
    }
    if (address >= displayControlBase && address < displayControlBase + 0x300) {
        return readLanes(displayControl_[(address - displayControlBase) >> 8], address, width);
    }
    return std::nullopt;
}

bool X68000Video::write(std::uint32_t address, AccessWidth width, std::uint16_t value)
{
    if (address >= gvramBase && address < tvramBase) {
        const auto access = graphicsAccess(address, graphicsMode((registers_[modeRegister] >> 8) & 7));
        if (!access) {
            return false;
        }
        auto& pixel = gvram_[access->pixel];
        auto fragment = static_cast<std::uint16_t>((pixel >> access->shift) & access->mask);
        writeLanes(fragment, value, address, width);
        pixel = static_cast<std::uint16_t>((pixel & ~(access->mask << access->shift))
            | ((fragment & access->mask) << access->shift));
        return true;
    }
    if (address >= spriteBase && address < spriteBase + spriteBytes) {
        const auto offset = (address - spriteBase) & ~1u;
        auto data = spriteWord(offset);
        if (width == AccessWidth::byte && (offset < spriteCount * spriteDescriptorBytes || offset >= patternRam)) {
            data = static_cast<std::uint16_t>((value & 0xff) * 0x0101);
        } else {
            writeLanes(data, value, address, width);
        }
        data &= spriteWordMask(offset);
        spriteStorage_[offset] = static_cast<std::uint8_t>(data >> 8);
        spriteStorage_[offset + 1] = static_cast<std::uint8_t>(data);
        return true;
    }
    if (address >= tvramBase && address < crtcBase) {
        const auto offset = (address - tvramBase) & ~1u;
        const auto control = registers_[accessRegister];
        const unsigned planes = (control & simultaneousWrite) ? ((control >> 4) & 0xf) : (1u << (offset / planeBytes));
        const unsigned preserve = (control & maskedWrite) ? registers_[maskRegister] : 0;
        for (unsigned plane = 0; plane < planeCount; ++plane) {
            if ((planes & (1u << plane)) != 0) {
                const auto index = plane * planeBytes + offset % planeBytes;
                auto data = static_cast<std::uint16_t>((tvram_[index] << 8) | tvram_[index + 1]);
                writeLanes(data, value, address, width, preserve);
                tvram_[index] = static_cast<std::uint8_t>(data >> 8);
                tvram_[index + 1] = static_cast<std::uint8_t>(data);
            }
        }
        return true;
    }
    if (address >= crtcBase && address < crtcBase + 2 * registers_.size()) {
        const auto reg = (address - crtcBase) / 2;
        if (registerMasks[reg] == 0) {
            return false;
        }
        auto& current = registers_[reg];
        const auto previous = current;
        writeLanes(current, value, address, width);
        current &= registerMasks[reg];
        if ((reg < 8 && previous != current)
            || (reg == modeRegister && ((previous ^ current) & scanModeMask))) {
            restartTiming();
        }
        return true;
    }
    if (address >= crtcBase + 0x30 && address < crtcBase + 0x34) {
        return true;
    }
    if ((address & ~1u) == operationPort) {
        if (width == AccessWidth::word || (address & 1)) {
            textRasterCopyEnabled_ = (value & textRasterCopy) != 0;
            if (value & graphicsClear) {
                graphicsClearPending_ = true;
            }
        }
        return true;
    }
    if (address >= paletteBase && address < paletteBase + 2 * palette_.size()) {
        const auto index = (address - paletteBase) / 2;
        writeLanes(palette_[index], value, address, width);
        rgbPalette_[index] = rgb(palette_[index]);
        return true;
    }
    if (address >= displayControlBase && address < displayControlBase + 0x300) {
        writeLanes(displayControl_[(address - displayControlBase) >> 8], value, address, width);
        return true;
    }
    return false;
}

void X68000Video::restartTiming()
{
    clockRemainder_ = 0;
    column_ = 0;
    raster_ = 0;
    hTotal_ = registers_[0] + 1;
    hSyncEnd_ = registers_[1] + 1;
    hStart_ = registers_[2] + 5;
    hEnd_ = registers_[3] + 5;
    vTotal_ = registers_[4] + 1;
    vSyncEnd_ = registers_[5] + 1;
    vStart_ = registers_[6] + 1;
    vEnd_ = registers_[7] + 1;

    const auto mode = registers_[modeRegister] & scanModeMask;
    divider_ = 0;
    oscillatorHz_ = highResolutionOscillatorHz;
    if (hSyncEnd_ <= hStart_ && hStart_ < hEnd_ && hEnd_ <= hTotal_
        && vSyncEnd_ <= vStart_ && vStart_ < vEnd_ && vEnd_ <= vTotal_) {
        if (mode == 0x00 || mode == 0x01) {
            oscillatorHz_ = lowResolutionOscillatorHz;
            divider_ = mode == 0x00 ? 8 : 4;
        } else if (mode == 0x10) {
            divider_ = highResolutionClock_ ? 8 : 6;
        } else if (mode == 0x11 || mode == 0x15) {
            divider_ = highResolutionClock_ ? 4 : 3;
        } else if (mode == 0x16) {
            divider_ = 2;
        }
    }
}

X68000Video::ScanTiming X68000Video::scanTiming() const
{
    return {oscillatorHz_, hTotal_ * divider_, hSyncEnd_ * divider_, vTotal_, vSyncEnd_};
}

void X68000Video::beginFrame()
{
    // Use undivided clocks for horizontal bounds so equivalent rasters can change dot clocks.
    workingArea_ = {hStart_ * divider_, hEnd_ * divider_, vStart_, vEnd_};
    if (scanTiming() == completedTiming_) {
        workingArea_.left = std::min(workingArea_.left, completedArea_.left);
        workingArea_.right = std::max(workingArea_.right, completedArea_.right);
        workingArea_.top = std::min(workingArea_.top, completedArea_.top);
        workingArea_.bottom = std::max(workingArea_.bottom, completedArea_.bottom);
    }
    const unsigned left = workingArea_.left / divider_;
    const unsigned right = (workingArea_.right + divider_ - 1) / divider_;
    workingWidth_ = (right - left) * dotsPerColumn;
    workingLeftPadding_ = (hStart_ - left) * dotsPerColumn;
    const unsigned size = workingWidth_ * (workingArea_.bottom - workingArea_.top);
    if (left == hStart_ && right == hEnd_ && workingArea_.top == vStart_ && workingArea_.bottom == vEnd_) {
        workingPixels_.resize(size);
    } else {
        workingPixels_.assign(size, 0);
    }
}

X68000VideoSignals X68000Video::signals() const
{
    if (!divider_) {
        return {};
    }
    return {raster_, column_ < hSyncEnd_, raster_ < vSyncEnd_,
        column_ >= hStart_ && column_ < hEnd_, raster_ >= vStart_ && raster_ < vEnd_,
        raster_ == registers_[9]};
}

std::uint64_t X68000Video::clocksPerColumn() const
{
    return nanosecondsPerSecond * divider_ * dotsPerColumn;
}

std::optional<std::uint32_t> X68000Video::nextSyncEdge(std::uint32_t within) const
{
    if (!divider_) {
        return std::nullopt;
    }
    const auto end = column_ < hSyncEnd_ ? hSyncEnd_ : hTotal_;
    const auto clocks = (end - column_) * clocksPerColumn() - clockRemainder_;
    // Reject edges beyond the current interval before rounding to nanoseconds.
    if (clocks > within * oscillatorHz_) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>((clocks + oscillatorHz_ - 1) / oscillatorHz_);
}

void X68000Video::advance(std::uint32_t nanoseconds)
{
    if (!divider_) {
        return;
    }
    const auto columnClocks = clocksPerColumn();
    const auto clocks = clockRemainder_ + nanoseconds * oscillatorHz_;
    if (clocks < columnClocks) {
        clockRemainder_ = clocks;
        return;
    }
    clockRemainder_ = clocks % columnClocks;
    for (auto columns = clocks / columnClocks; columns != 0; --columns) {
        ++column_;
        if (column_ == hEnd_ && textRasterCopyEnabled_) {
            copyTextRasterBlock();
        }
        if (column_ == hTotal_) {
            column_ = 0;
            ++raster_;
            if (raster_ == vStart_) {
                graphicsClearActive_ = std::exchange(graphicsClearPending_, false);
                spriteDisplayActive_ = (spriteWord(bgControl) & spriteDisplay) != 0;
            }
            if (raster_ == vEnd_) {
                completedTiming_ = scanTiming();
                completedArea_ = workingArea_;
                frame_.rgb.swap(workingPixels_);
                frame_.width = workingWidth_;
                frame_.height = workingArea_.bottom - workingArea_.top;
                if (oscillatorHz_ == lowResolutionOscillatorHz) {
                    // The nominal 256- or 512-dot image occupies the same 4:3 CRT area.
                    frame_.pixelAspectWidth = divider_ / 2;
                    frame_.pixelAspectHeight = 3;
                } else {
                    // A slower dot clock widens samples relative to the 768-by-512 CRT reference.
                    frame_.pixelAspectWidth = 4 * divider_;
                    frame_.pixelAspectHeight = 9;
                }
                ++frame_.number;
            }
            if (raster_ == vTotal_) {
                raster_ = 0;
            }
        }
        if (column_ == hStart_ && raster_ >= vStart_ && raster_ < vEnd_) {
            renderLine();
        }
    }
}

void X68000Video::copyTextRasterBlock()
{
    const unsigned source = (registers_[rasterCopyRegister] >> 8) * textRasterBlockBytes;
    const unsigned destination = (registers_[rasterCopyRegister] & 0xff) * textRasterBlockBytes;
    if (source == destination) {
        return;
    }
    for (unsigned plane = 0; plane < planeCount; ++plane) {
        if (registers_[accessRegister] & (1u << plane)) {
            auto* data = tvram_.data() + plane * planeBytes;
            std::copy_n(data + source, textRasterBlockBytes, data + destination);
        }
    }
}

void X68000Video::renderLine()
{
    const unsigned width = (hEnd_ - hStart_) * dotsPerColumn;
    const unsigned scanline = raster_ - vStart_;
    const bool doubleScan = (registers_[modeRegister] & verticalScanModeMask) == doubleScanVerticalMode;
    const unsigned line = doubleScan ? scanline / 2 : scanline;
    if (scanline == 0) {
        beginFrame();
    }
    const auto output = std::span(workingPixels_).subspan(
        (raster_ - workingArea_.top) * workingWidth_ + workingLeftPadding_, width);
    if (graphicsClearActive_ && (!doubleScan || scanline % 2 == 0)) {
        clearGraphicsLine(line);
    }
    renderGraphicsLine(line, output);
    const unsigned priority = displayControl_[1] >> 8;
    const unsigned graphicsPosition = priority & 3;
    const bool textVisible = (displayControl_[2] & textDisplayEnable) && !(registers_[modeRegister] & textBufferMode);
    const bool spritesVisible = spriteDisplayActive_ && (displayControl_[2] & spriteDisplayEnable)
        && (registers_[modeRegister] & spriteInhibitedModeMask) != spriteInhibitedModeMask;
    if (graphicsPosition == 3 || (!textVisible && !spritesVisible)) {
        return;
    }
    if (spritesVisible) {
        const bool spritesUse512Lines = (spriteWord(spriteResolution) & 0x0c) == 4;
        renderSpriteLine(spritesUse512Lines ? scanline : line, width);
    }
    const bool spriteInFront = ((priority >> 4) & 3) < ((priority >> 2) & 3);
    const auto row = ((line + registers_[11]) % textSize) * rowBytes;
    const auto scroll = registers_[10];
    std::uint32_t packedText = 0;
    for (unsigned x = 0; x < width; ++x) {
        unsigned textIndex = 0;
        if (textVisible) {
            const auto dot = x + scroll;
            if (x == 0 || dot % 8 == 0) {
                const auto offset = row + (dot % textSize) / 8;
                packedText = 0;
                for (unsigned plane = 0; plane < planeCount; ++plane) {
                    packedText |= textDots[tvram_[plane * planeBytes + offset]] << plane;
                }
                packedText >>= 4 * (dot % 8);
            }
            textIndex = packedText & 15;
            packedText >>= 4;
        }
        const unsigned spriteIndex = spritesVisible ? spriteLine_[x].index : 0;
        const bool selectSprite = spriteIndex && (!textIndex || ((spriteIndex & 15) && spriteInFront));
        const unsigned index = selectSprite ? spriteIndex : textIndex;
        const bool inFrontOfGraphics = graphicsPosition == 2 || (graphicsPosition == 1 && selectSprite == spriteInFront);
        if (index && (inFrontOfGraphics || output[x] == 0)) {
            if (const auto color = rgbPalette_[textPaletteIndex + index]) {
                output[x] = color;
            }
        }
    }
}

std::uint16_t X68000Video::spriteWord(unsigned offset) const
{
    return static_cast<std::uint16_t>((spriteStorage_[offset] << 8) | spriteStorage_[offset + 1]);
}

unsigned X68000Video::patternDot(unsigned attribute, unsigned size, unsigned x, unsigned y) const
{
    if (attribute & horizontalFlip) {
        x = size - 1 - x;
    }
    if (attribute & verticalFlip) {
        y = size - 1 - y;
    }
    // A 16-dot pattern packs the left column of 8x8 blocks before the right one.
    const unsigned offset = (attribute & 0xff) * (size * size / 2) + (x / 8) * size * 4 + y * 4 + (x % 8) / 2;
    return (spriteStorage_[patternRam + offset] >> ((x & 1) ? 0 : 4)) & 15;
}

void X68000Video::renderSpriteLine(unsigned line, unsigned width)
{
    spriteLine_.assign(width, {});
    const auto control = spriteWord(bgControl);
    if (!(control & spriteDisplay)) {
        return;
    }
    const auto horizontalShift = (static_cast<int>(spriteWord(spriteHorizontalBackEnd)) - registers_[2] - 4)
        * static_cast<int>(dotsPerColumn);
    const auto sourceLine = static_cast<int>(line + spriteWord(spriteVerticalBackEnd)) - registers_[6];
    if (sourceLine < 0 || sourceLine >= 1024) {
        return;
    }
    const unsigned tileShift = (spriteWord(spriteResolution) & 3) ? 4 : 3;
    const unsigned size = 1u << tileShift;
    const unsigned tileMask = size - 1;
    const unsigned mapMask = bgMapSide * size - 1;
    for (unsigned bg = 0; bg < (size == 8 ? 2u : 1u); ++bg) {
        const auto settings = control >> (3 * bg);
        if (!(settings & 1)) {
            continue;
        }
        const auto scrollOffset = bgScroll + 4 * bg;
        const auto y = (sourceLine + spriteWord(scrollOffset + 2)) & mapMask;
        const auto mapRow = bgMap + ((settings >> 1) & 1) * bgMapBytes + 2 * (y >> tileShift) * bgMapSide;
        const auto startX = static_cast<unsigned>(spriteWord(scrollOffset) - horizontalShift);
        for (unsigned x = 0; x < width; ++x) {
            const auto sourceX = (startX + x) & mapMask;
            const auto attribute = spriteWord(mapRow + 2 * (sourceX >> tileShift));
            const auto dot = patternDot(attribute, size, sourceX & tileMask, y & tileMask);
            const auto index = ((attribute >> 4) & 0xf0u) | dot;
            // BG0 is in front of BG1, but BG1 supplies the first backdrop candidate.
            const auto rank = dot ? 6 - 2 * bg : 1 + bg;
            if (index && rank > spriteLine_[x].rank) {
                spriteLine_[x] = {rank, index};
            }
        }
    }
    unsigned remaining = spritesPerLine;
    for (unsigned n = 0; n < spriteCount && remaining; ++n) {
        const auto descriptor = n * spriteDescriptorBytes;
        const auto priority = spriteWord(descriptor + 6);
        const auto y = sourceLine + 16 - spriteWord(descriptor + 2);
        if (!priority || y < 0 || y >= 16) {
            continue;
        }
        --remaining;
        const auto start = horizontalShift + spriteWord(descriptor) - 16;
        const auto attribute = spriteWord(descriptor + 4);
        const unsigned rank = 2 * priority + 1;
        for (int x = std::max(0, start); x < std::min(static_cast<int>(width), start + 16); ++x) {
            auto& pixel = spriteLine_[x];
            if (rank > pixel.rank) {
                if (const auto dot = patternDot(attribute, 16, x - start, y)) {
                    pixel = {rank, ((attribute >> 4) & 0xf0u) | dot};
                }
            }
        }
    }
}

void X68000Video::renderGraphicsLine(unsigned line, std::span<std::uint32_t> output) const
{
    const auto mode = graphicsMode(displayControl_[0] & 7);
    const unsigned visible = displayControl_[2] & (mode == GraphicsMode::wide16 ? 0x10 : 0xf);
    if (!visible || (registers_[modeRegister] & graphicsBufferMode) || mode == GraphicsMode::unsupported) {
        std::ranges::fill(output, 0u);
        return;
    }
    const unsigned pageSelection = displayControl_[1];
    if (mode == GraphicsMode::wide16) {
        const auto y = line + registers_[13];
        for (unsigned x = 0; x < output.size(); ++x) {
            const auto sourceX = x + registers_[12];
            const auto quadrant = graphicsQuadrant(sourceX, y);
            const auto page = (pageSelection >> (2 * quadrant)) & 3;
            const auto index = (gvram_[graphicsPagePixel(sourceX, y)] >> (4 * page)) & 0xf;
            output[x] = rgbPalette_[index];
        }
        return;
    }

    struct SourceLine {
        const std::uint16_t* row;
        unsigned scrollX;
        unsigned shift;
    };
    std::array<SourceLine, 4> sources{};
    for (unsigned slot = 0; slot < sources.size(); ++slot) {
        const auto page = (pageSelection >> (2 * slot)) & 3;
        sources[slot] = {gvram_.data() + graphicsPagePixel(0, line + registers_[13 + 2 * page]),
            registers_[12 + 2 * page], 4 * page};
    }
    const auto draw = [&]<unsigned nibbles>() {
        constexpr unsigned layerMask = (1u << nibbles) - 1;
        std::array<std::array<SourceLine, nibbles>, 4 / nibbles> layers{};
        unsigned count = 0;
        for (unsigned slot = 0; slot < sources.size(); slot += nibbles) {
            if (visible & (layerMask << slot)) {
                std::copy_n(sources.begin() + slot, nibbles, layers[count++].begin());
            }
        }
        const auto& front = layers[0];
        const auto sample = [](const auto& layer, unsigned x) {
            unsigned index = 0;
            for (unsigned k = 0; k < nibbles; ++k) {
                const auto& source = layer[k];
                const auto word = source.row[(x + source.scrollX) % graphicsPageSize];
                index |= ((word >> source.shift) & 0xfu) << (4 * k);
            }
            return index;
        };
        if constexpr (nibbles == 2) {
            constexpr unsigned extendedModeMask = 0x7f00;
            constexpr unsigned graphicsHalfWithPaletteBit = 0x1e00;
            if ((displayControl_[2] & extendedModeMask) == graphicsHalfWithPaletteBit && (visible & layerMask)) {
                const std::array back{sources[2], sources[3]};
                const bool backVisible = (visible & (layerMask << 2)) != 0;
                for (unsigned x = 0; x < output.size(); ++x) {
                    const auto index = sample(front, x);
                    if (index > 1 && (index & 1)) {
                        const auto foreground = palette_[index & ~1u];
                        const auto background = palette_[sample(back, x) | 1u];
                        const auto average = [foreground, background](unsigned shift) {
                            const auto sum = ((foreground >> shift) & 31) + ((background >> shift) & 31);
                            return (sum / 2) << shift;
                        };
                        output[x] = rgb(static_cast<std::uint16_t>(
                            average(11) | average(6) | average(1) | (background & 1)));
                    } else {
                        const auto selected = index == 0 && backVisible ? sample(back, x) : index;
                        output[x] = rgbPalette_[selected & ~1u];
                    }
                }
                return;
            }
            if (count == 1 && front[0].row == front[1].row && front[0].scrollX == front[1].scrollX) {
                for (unsigned x = 0; x < output.size(); ++x) {
                    const auto word = front[0].row[(x + front[0].scrollX) % graphicsPageSize];
                    const auto index = ((word >> front[0].shift) & 15) | (((word >> front[1].shift) & 15) << 4);
                    output[x] = rgbPalette_[index];
                }
                return;
            }
        }
        for (unsigned x = 0; x < output.size(); ++x) {
            auto index = sample(front, x);
            for (unsigned layer = 1; index == 0 && layer < count; ++layer) {
                index = sample(layers[layer], x);
            }
            if constexpr (nibbles == 4) {
                // Even palette words translate the low byte; odd words translate the high byte.
                const auto high = index >> 8;
                const auto low = index & 0xff;
                const auto h = readLanes(palette_[high | 1], high, AccessWidth::byte);
                const auto l = readLanes(palette_[low & ~1u], low, AccessWidth::byte);
                output[x] = rgb(static_cast<std::uint16_t>((h << 8) | l));
            } else {
                output[x] = rgbPalette_[index];
            }
        }
    };
    if (mode == GraphicsMode::indexed16) draw.operator()<1>();
    else if (mode == GraphicsMode::indexed256) draw.operator()<2>();
    else draw.operator()<4>();
}

void X68000Video::clearGraphicsLine(unsigned line)
{
    const auto y = line + registers_[13];
    const auto mode = graphicsMode((registers_[modeRegister] >> 8) & 7);
    unsigned clearMask = 0;
    if (mode == GraphicsMode::wide16) {
        clearMask = 0xffu << (graphicsQuadrant(0, y) * 4);
    } else {
        for (unsigned page = 0; page < 4; ++page) {
            if (registers_[accessRegister] & (1u << page)) {
                clearMask |= 0xfu << (4 * page);
            }
        }
    }
    const auto x = registers_[12] & ~1u;
    const auto width = std::min((hEnd_ - hStart_) * dotsPerColumn, graphicsPageSize);
    for (unsigned dx = 0; dx < width; ++dx) {
        gvram_[graphicsPagePixel(x + dx, y)] &= static_cast<std::uint16_t>(~clearMask);
    }
}

}
