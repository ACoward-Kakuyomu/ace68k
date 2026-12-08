#pragma once

#include "cpu/m68000.h"

#include <span>
#include <vector>

namespace ace68k {

struct X68000VideoSignals {
    unsigned raster{};
    bool hsync{};
    bool vsync{};
    bool horizontalDisplay{};
    bool verticalDisplay{};
    bool rasterCompare{};
};

struct X68000VideoFrame {
    unsigned width{};
    unsigned height{};
    std::uint64_t number{};
    std::vector<std::uint32_t> rgb; // Row-major 0x00RRGGBB
    unsigned pixelAspectWidth{1};
    unsigned pixelAspectHeight{1};
};

class X68000Video {
public:
    static constexpr unsigned gvramBase = 0xc00000;
    static constexpr unsigned tvramBase = 0xe00000;
    static constexpr unsigned crtcBase = 0xe80000;

    X68000Video();
    void reset();
    bool highResolutionClock() const { return highResolutionClock_; }
    void setHighResolutionClock(bool enabled);
    // The machine bus supplies an aligned, supervisor-authorized physical address.
    std::optional<std::uint16_t> read(std::uint32_t address, AccessWidth width) const;
    bool write(std::uint32_t address, AccessWidth width, std::uint16_t value);
    void advance(std::uint32_t nanoseconds);
    std::optional<std::uint32_t> nextSyncEdge(std::uint32_t within = UINT32_MAX) const;
    X68000VideoSignals signals() const;
    const X68000VideoFrame& frame() const { return frame_; }

private:
    static constexpr std::array<std::uint16_t, 24> registerMasks{
        0xff, 0xff, 0xff, 0xff, 0x3ff, 0x3ff, 0x3ff, 0x3ff,
        0xff, 0x3ff, 0x3ff, 0x3ff, 0x3ff, 0x3ff, 0x1ff, 0x1ff, 0x1ff, 0x1ff, 0x1ff, 0x1ff,
        0x1f1f, 0x3ff, 0xffff, 0xffff,
    };

    struct ScanTiming {
        std::uint64_t oscillator{};
        unsigned horizontalTotal{};
        unsigned horizontalSync{};
        unsigned verticalTotal{};
        unsigned verticalSync{};
        bool operator==(const ScanTiming&) const = default;
    };
    struct DisplayArea {
        unsigned left{};
        unsigned right{};
        unsigned top{};
        unsigned bottom{};
    };

    void restartTiming();
    ScanTiming scanTiming() const;
    void beginFrame();
    void copyTextRasterBlock();
    void renderLine();
    void renderGraphicsLine(unsigned line, std::span<std::uint32_t> output) const;
    void renderSpriteLine(unsigned line, unsigned width);
    std::uint16_t spriteWord(unsigned offset) const;
    unsigned patternDot(unsigned attribute, unsigned size, unsigned x, unsigned y) const;
    void clearGraphicsLine(unsigned line);
    std::uint64_t clocksPerColumn() const;

    std::vector<std::uint8_t> tvram_;
    std::vector<std::uint16_t> gvram_; // One nibble per physical page in each packed word.
    std::vector<std::uint8_t> spriteStorage_;
    struct SpritePixel {
        unsigned rank{};
        unsigned index{};
    };
    std::vector<SpritePixel> spriteLine_;
    bool spriteDisplayActive_{};
    std::array<std::uint16_t, registerMasks.size()> registers_{};
    std::array<std::uint16_t, 512> palette_{};
    std::array<std::uint32_t, std::tuple_size_v<decltype(palette_)>> rgbPalette_{};
    std::array<std::uint16_t, 3> displayControl_{};
    bool graphicsClearPending_{};
    bool graphicsClearActive_{};
    bool textRasterCopyEnabled_{};
    bool highResolutionClock_{};
    unsigned divider_{};
    std::uint64_t oscillatorHz_{};
    std::uint64_t clockRemainder_{};
    unsigned column_{};
    unsigned raster_{};
    unsigned hTotal_{};
    unsigned hSyncEnd_{};
    unsigned hStart_{};
    unsigned hEnd_{};
    unsigned vTotal_{};
    unsigned vSyncEnd_{};
    unsigned vStart_{};
    unsigned vEnd_{};
    ScanTiming completedTiming_;
    DisplayArea completedArea_;
    DisplayArea workingArea_;
    unsigned workingWidth_{};
    unsigned workingLeftPadding_{};
    std::vector<std::uint32_t> workingPixels_;
    X68000VideoFrame frame_;
};

}
