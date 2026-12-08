#include "machine/x68000.h"
#include "frontend/audio_resampler.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <numbers>
#include <ranges>
#include <string_view>

namespace {

using namespace ace68k;
constexpr auto byte = AccessWidth::byte;
constexpr auto word = AccessWidth::word;
constexpr auto supervisor = FunctionCode::supervisorData;
constexpr unsigned opmAddress = 0xe90001, opmData = 0xe90003;
constexpr unsigned adpcmControl = 0xe92001, adpcmData = 0xe92003;
constexpr unsigned dma3 = 0xe840c0;

void expect(bool condition, std::string_view message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

X68000Roms images(std::span<const std::uint16_t> program)
{
    X68000Roms result{std::vector<std::uint8_t>(X68000Roms::iplSize), {}};
    constexpr std::array<std::uint8_t, 8> vectors{0x00, 0x1f, 0xf0, 0x00, 0x00, 0xff, 0x00, 0x08};
    std::copy(vectors.begin(), vectors.end(), result.ipl.begin() + 0x10000);
    unsigned offset = 0x10008;
    for (const auto instruction : program) {
        result.ipl[offset++] = static_cast<std::uint8_t>(instruction >> 8);
        result.ipl[offset++] = static_cast<std::uint8_t>(instruction);
    }
    return result;
}

void put(X68000Bus& bus, unsigned address, unsigned value, AccessWidth width = byte)
{
    expect(bus.write(address, width, supervisor, static_cast<std::uint16_t>(value)), "Audio fixture write acknowledged");
}

std::optional<std::uint16_t> get(const X68000Bus& bus, unsigned address, AccessWidth width = byte)
{
    return bus.peek(address, width, supervisor);
}

void opm(X68000Bus& bus, unsigned reg, unsigned value)
{
    put(bus, opmAddress, reg);
    put(bus, opmData, value);
}

void run(X68000& machine, unsigned steps)
{
    for (unsigned i = 0; i < steps; ++i) {
        expect(machine.step().status == StepStatus::executed && !machine.bus().fault(),
            "Guest loop runs without CPU errors");
    }
}

void opmTimers()
{
    X68000 machine(images(std::array<std::uint16_t, 1>{0x60fe})); // BRA.S * at 1 us per step.
    machine.reset();
    auto& bus = machine.bus();
    expect(get(bus, 0xe90000, word) == 0xffff && get(bus, 0xe90002, word) == 0xff00
        && !get(bus, 0xe90000) && !bus.peek(opmData, byte, FunctionCode::userData), "OPM bus lanes and reset status");
    put(bus, 0xe88009, 8); // IERB bit 3.
    put(bus, 0xe88015, 8); // IMRB bit 3.
    put(bus, 0xe88017, 0x40);
    opm(bus, 0x10, 0xff);
    opm(bus, 0x11, 3);
    opm(bus, 0x14, 5); // Start A, enable its status/IRQ.
    expect(get(bus, opmData) == 0x80, "OPM data write starts BUSY");
    run(machine, 15);
    expect(get(bus, opmData) == 0x80 && bus.interruptLevel() == 0, "Timer A has not expired before 16 us");
    run(machine, 1);
    expect(get(bus, opmData) == 1 && !(get(bus, 0xe88001).value() & 8)
        && bus.interruptLevel() == 6 && bus.acknowledgeInterrupt(6) == 0x43,
        "Timer A clears BUSY, sets status and pulls MFP GPIP3 low at 16 us");
    opm(bus, 0x14, 0x15); // Reset A flag and keep running.
    expect(get(bus, opmData) == 0x80 && (get(bus, 0xe88001).value() & 8),
        "Clearing timer status releases the active-low IRQ pin");
    run(machine, 16);
    expect(get(bus, opmData) == 1 && bus.acknowledgeInterrupt(6) == 0x43, "Timer A reloads and can request again");
    opm(bus, 0x14, 0x10); // Clear and stop.
    run(machine, 32);
    expect(get(bus, opmData) == 0 && bus.interruptLevel() == 0, "Stopped A has no IRQ");

    machine.reset();
    opm(bus, 0x12, 0xff);
    opm(bus, 0x14, 0x0a);
    run(machine, 255);
    expect(get(bus, opmData) == 0, "Timer B period exceeds 255 us");
    run(machine, 1);
    expect(get(bus, opmData) == 2, "Timer B sets its own status bit after 256 us");

    put(bus, 0xe94003, 4);
    put(bus, 0xe94003, 0);
    expect((bus.read(0xe94003, byte, supervisor).value() & 0x20) == 0, "No ready signal on an empty drive");
    opm(bus, 0x1b, 0x40);
    put(bus, 0xe94003, 4);
    put(bus, 0xe94003, 0);
    expect((bus.read(0xe94003, byte, supervisor).value() & 0x20) != 0, "OPM CT2 drives FDC forced ready");

    X68000 waiting(images(std::array<std::uint16_t, 4>{0x4e72, 0x2000, 0x60fe, 0x4e73}));
    waiting.reset();
    auto& waitingBus = waiting.bus();
    expect(waitingBus.read(0xff0008, word, supervisor) == 0x4e72, "Release the reset overlay");
    put(waitingBus, 0x10c, 0x00ff, word);
    put(waitingBus, 0x10e, 0x000e, word); // Vector 43 to RTE.
    put(waitingBus, 0xe88009, 8);
    put(waitingBus, 0xe88015, 8);
    put(waitingBus, 0xe88017, 0x40);
    opm(waitingBus, 0x10, 0xff);
    opm(waitingBus, 0x11, 3);
    opm(waitingBus, 0x14, 5);
    expect(waiting.step().status == StepStatus::executed && waiting.cpuState().stopped, "Guest enters STOP");
    expect(waiting.step().status == StepStatus::exception && waiting.cpuState().pc == 0xff000e
        && !waiting.cpuState().stopped && !waitingBus.fault(),
        "An uncaptured OPM timer wakes STOP through the CPU's vectored MFP interrupt");
}

void setupDma(X68000Bus& bus, unsigned source, unsigned bytes, unsigned operation = 0x32)
{
    put(bus, dma3 + 4, 0x80);
    put(bus, dma3 + 5, operation);
    put(bus, dma3 + 6, 4);
    put(bus, dma3 + 0x0a, bytes, word);
    put(bus, dma3 + 0x0c, source >> 16, word);
    put(bus, dma3 + 0x0e, source, word);
    put(bus, dma3 + 0x14, adpcmData >> 16, word);
    put(bus, dma3 + 0x16, adpcmData, word);
    put(bus, dma3 + 0x25, 0x6a);
    put(bus, dma3 + 0x27, 0x6b);
    put(bus, dma3 + 0x29, 5);
    put(bus, dma3 + 0x31, 5);
    put(bus, dma3 + 0x39, 5);
}

void audioDma()
{
    X68000 machine(images(std::array<std::uint16_t, 1>{0x60fe}));
    machine.reset();
    run(machine, 1);
    auto& bus = machine.bus();
    expect(get(bus, adpcmControl) == 0x40 && get(bus, adpcmData) == 0xff, "ADPCM registers respond at reset");
    put(bus, 0xe9a007, 0x92);
    put(bus, 0xe9a005, 0x0b); // 8 MHz / 512 with both output channels muted.
    put(bus, 0x2000, 0x91);
    put(bus, 0x2001, 0x19);
    setupDma(bus, 0x2000, 2);
    put(bus, dma3 + 7, 0x88);
    run(machine, 129);
    expect(get(bus, dma3 + 0x0a, word) == 2 && get(bus, dma3) == 8,
        "An armed ADPCM DMA waits for a playback request");
    put(bus, adpcmControl, 2);
    run(machine, 1);
    expect(get(bus, dma3 + 0x0a, word) == 1 && get(bus, adpcmControl) == 0xc0, "Playback requests the first DMA byte");
    run(machine, 126);
    expect(get(bus, dma3 + 0x0a, word) == 1 && bus.interruptLevel() == 0, "No next request before both nibbles");
    run(machine, 1);
    expect(get(bus, dma3) == 0x80 && get(bus, dma3 + 0x0e, word) == 0x2002
        && bus.interruptLevel() == 3 && bus.acknowledgeInterrupt(3) == 0x6a && !bus.fault(),
        "The second byte completes CH3 and supplies its normal vector");
    put(bus, adpcmControl, 3);
    expect(get(bus, adpcmControl) == 0x40, "Stop has precedence over playback");

    setupDma(bus, 0x300000, 1);
    put(bus, dma3 + 7, 0x88);
    put(bus, adpcmControl, 2);
    run(machine, 1);
    expect(get(bus, dma3) == 0x10 && get(bus, dma3 + 1) == 9 && bus.acknowledgeInterrupt(3) == 0x6b
        && !bus.fault(), "DMA bus failure reports CER and EIV without a CPU bus fault");

    put(bus, adpcmControl, 1);
    for (unsigned i = 0; i < 2; ++i) {
        put(bus, 0x2100 + 6 * i, 0, word);
        put(bus, 0x2102 + 6 * i, 0x2000 + i, word);
        put(bus, 0x2104 + 6 * i, 1, word);
    }
    setupDma(bus, 0, 0, 0x3a);
    put(bus, dma3 + 0x1a, 2, word);
    put(bus, dma3 + 0x1c, 0, word);
    put(bus, dma3 + 0x1e, 0x2100, word);
    put(bus, dma3 + 7, 0x88);
    put(bus, adpcmControl, 2);
    run(machine, 128);
    expect(get(bus, dma3 + 0x1a, word) == 0 && get(bus, dma3 + 0x1e, word) == 0x210c
        && bus.acknowledgeInterrupt(3) == 0x6a && !bus.fault(), "CH3 array chaining transfers both descriptors");

    put(bus, adpcmControl, 1);
    put(bus, dma3, 0xff);
    setupDma(bus, 0x2000, 1);
    put(bus, dma3 + 0x1a, 1, word);
    put(bus, dma3 + 0x1c, 0, word);
    put(bus, dma3 + 0x1e, 0x2001, word);
    put(bus, dma3 + 0x39, 1);
    put(bus, dma3 + 7, 0xc8);
    put(bus, dma3 + 7, 8);
    expect(get(bus, dma3) == 8 && get(bus, dma3 + 7) == 0x48,
        "Start and continue can be set together, and CNT stays set until a block boundary");
    put(bus, adpcmControl, 2);
    run(machine, 1);
    expect(get(bus, dma3) == 0x48 && get(bus, dma3 + 7) == 8
        && get(bus, dma3 + 0x0a, word) == 1 && get(bus, dma3 + 0x0e, word) == 0x2001
        && get(bus, dma3 + 0x29) == 1 && bus.acknowledgeInterrupt(3) == 0x6a,
        "CH3 reports an intermediate block, reloads its base registers and stays active");
    put(bus, dma3, 0x40);
    put(bus, dma3 + 0x1e, 0x2000, word);
    put(bus, dma3 + 7, 0x48);
    run(machine, 128);
    expect(get(bus, dma3) == 0x48 && get(bus, dma3 + 0x0e, word) == 0x2000
        && bus.acknowledgeInterrupt(3) == 0x6a, "Active CH3 can queue a third block after clearing BTC");
    put(bus, dma3, 0x40);
    run(machine, 128);
    expect(get(bus, dma3) == 0x80 && get(bus, dma3 + 0x0a, word) == 0
        && get(bus, dma3 + 0x0e, word) == 0x2001 && bus.acknowledgeInterrupt(3) == 0x6a,
        "CH3 completes the final block when no further continuation is pending");
}

void adpcmOutputTail()
{
    for (const bool stop : {false, true}) {
        X68000Audio chip;
        chip.capture(true);
        chip.setPpi(8);
        chip.writeAdpcm(0, 2);
        for (unsigned i = 0; i < 3; ++i) {
            chip.writeAdpcm(1, 0x77);
            chip.advance(128'000);
        }
        const auto previous = chip.takeSamples().back().left;
        if (stop) {
            chip.writeAdpcm(1, 0xff); // STOP must discard an unplayed byte.
            chip.writeAdpcm(0, 1);
            expect(!chip.dmaRequest() && chip.readAdpcm(0) == 0x40,
                "ADPCM STOP immediately stops playback and deasserts the DMA request");
        } else {
            expect(chip.dmaRequest(), "ADPCM requests the next byte after the final nibble");
        }
        chip.advance(8'192'000);
        const auto tail = chip.takeSamples();
        // With the DAC held, one high-pass time constant leaves about 37% of the level.
        expect(previous > 1000 && tail.size() == 512
            && tail.front().left > previous * 99 / 100
            && tail.back().left > previous / 3 && tail.back().left < previous * 2 / 5,
            "The DAC stays held after STOP or a data gap, with only the high-pass decay");
        chip.advance(100'000'000);
        expect(std::abs(chip.takeSamples().back().left) < 2, "The high-pass output settles to silence");
    }

    X68000Audio chip;
    chip.capture(true);
    chip.setPpi(8);
    chip.writeAdpcm(0, 2);
    for (unsigned i = 0; i < 3; ++i) {
        chip.writeAdpcm(1, 0x77);
        chip.advance(128'000);
    }
    for (unsigned i = 0; i < 800; ++i) {
        chip.writeAdpcm(1, 0x80);
        chip.advance(128'000);
    }
    const auto quiet = chip.takeSamples();
    int average = 0;
    for (const auto frame : std::span(quiet).last(500)) {
        average += frame.left;
    }
    expect(std::abs(average) < 500 && chip.readAdpcm(0) == 0xc0,
        "Continuous ADPCM silence removes accumulated DC while playback stays enabled");
}

void adpcmResumption()
{
    for (const bool decodedEarlier : {false, true}) {
        X68000Audio chip;
        chip.capture(true);
        chip.setPpi(8);
        chip.writeAdpcm(0, 2);
        if (decodedEarlier) {
            for (unsigned i = 0; i < 5; ++i) {
                chip.writeAdpcm(1, 0x77);
                chip.advance(128'000);
            }
            expect(chip.takeSamples().back().left > 30'000, "Fixture reaches positive saturation");
        }
        chip.advance(100'000'000);
        expect(chip.dmaRequest() && chip.readAdpcm(0) == 0xc0 && std::abs(chip.takeSamples().back().left) < 2,
            "The high-pass filter removes the held DAC level while playback stays enabled");
        chip.writeAdpcm(1, decodedEarlier ? 0xf7 : 0x91);
        chip.advance(64'000);
        const auto onset = chip.takeSamples();
        expect(onset.size() == 4 && (decodedEarlier ? std::abs(onset.back().left) < 2 : onset.back().left == 64),
            "Resuming at saturation preserves the predictor, while the first byte uses the reset predictor");
        if (decodedEarlier) {
            chip.advance(64'000);
            expect(chip.takeSamples().back().left < -20'000,
                "The second nibble still uses the large step that preceded the gap");
        }
    }
}

void adpcmPadding()
{
    for (const bool negative : {false, true}) {
        X68000Audio chip;
        chip.capture(true);
        chip.setPpi(8);
        chip.writeAdpcm(0, 2);
        const auto padding = negative ? 0x88 : 0x00;
        for (unsigned i = 0; i < 2; ++i) {
            chip.writeAdpcm(1, padding);
            chip.advance(128'000);
        }
        const auto pcm = chip.takeSamples();
        expect(pcm.size() == 16, "Two consecutive ADPCM bytes produce four nibble updates");
        const int expectedDelta = negative ? -32 : 32;
        for (const unsigned sample : {7, 11, 15}) {
            const int delta = pcm[sample].left - pcm[sample - 1].left;
            expect(std::abs(delta - expectedDelta) <= 1,
                "Repeated 00 and 88 bytes preserve the sign of every nibble");
        }
    }
}

void analogAudio()
{
    const auto levels = [](double frequency, std::uint8_t mute, bool fm) {
        X68000AudioFilter filter;
        constexpr auto count = X68000Audio::sampleRate;
        std::array<double, 2> energy{};
        for (unsigned i = 0; i < 2 * count; ++i) {
            const double signal = std::sin(2 * std::numbers::pi * frequency * i / count);
            const auto sample = filter.process({fm ? signal : 0.0, 0.0}, fm ? 0.0 : signal, mute);
            if (i >= count) {
                energy[0] += sample[0] * sample[0];
                energy[1] += sample[1] * sample[1];
            }
        }
        return std::array{std::sqrt(2 * energy[0] / count), std::sqrt(2 * energy[1] / count)};
    };
    const auto near = [](double actual, double expected) { return std::abs(actual - expected) < 0.008; };
    const auto stereo = levels(100, 0, false);
    const auto left = levels(100, 1, false);
    const auto right = levels(100, 2, false);
    expect(near(stereo[0], 0.335) && stereo[0] == stereo[1],
        "XVI ADPCM stereo follows the loaded two-pole high-pass response");
    expect(near(left[0], 0.230) && left[1] == 0.0 && right[0] == 0.0 && left[0] == right[1],
        "Muting one ADPCM branch changes the load on the other branch");
    expect(near(levels(50, 1, false)[0], 0.088) && near(levels(282, 0, false)[0], 0.708)
        && near(levels(369, 1, false)[0], 0.708), "ADPCM low-frequency response matches both mute states");
    expect(near(levels(1000, 0, false)[0], 0.964) && near(levels(3756, 0, false)[0], 0.681)
        && near(levels(7800, 0, false)[0], 0.131), "ADPCM includes the three-pole low-pass and mixer pole");
    const auto fm = levels(6500, 3, true);
    expect(near(fm[0], 0.707) && fm[1] == 0.0 && near(levels(9, 0, true)[0], 0.720)
        && near(levels(12000, 0, true)[0], 0.437), "FM has its own coupling and DAC response in both mute states");

    X68000AudioFilter filter;
    for (unsigned i = 0; i < 2 * X68000Audio::sampleRate; ++i) {
        filter.process({}, 1000, 0);
    }
    const auto muted = filter.process({}, 1000, 1);
    const auto reopened = filter.process({}, 1000, 0);
    expect(std::abs(muted[0]) < 0.001 && std::abs(reopened[1]) < 0.001,
        "Changing mute does not reset the charge on a settled ADPCM input");

    X68000Audio reference, selected;
    reference.setAudioFiltering(false);
    for (auto* chip : {&reference, &selected}) {
        chip->capture(true);
        chip->setPpi(8);
        chip->writeAdpcm(0, 2);
        chip->writeAdpcm(1, 0x77);
        chip->advance(128'000);
    }
    expect(reference.takeSamples() == selected.takeSamples(), "Wideband audio is the default");
    selected.setAudioFiltering(true);
    reference.advance(512'000);
    selected.advance(512'000);
    expect(reference.takeSamples() != selected.takeSamples(), "Enabling the XVI filter changes captured audio");
    selected.setAudioFiltering(false);
    reference.advance(512'000);
    selected.advance(512'000);
    expect(reference.takeSamples() == selected.takeSamples(),
        "Disabling the filter restores the wideband path with its continuous DC history");
}

void adpcmPcm()
{
    adpcmOutputTail();
    for (const bool filtering : {false, true}) {
        X68000Audio audio;
        audio.setAudioFiltering(filtering);
        audio.capture(true);
        audio.setPpi(8);
        audio.writeAdpcm(0, 2);
        for (unsigned i = 0; i < 8; ++i) {
            audio.writeAdpcm(1, 0xff);
            audio.advance(128'000);
        }
        audio.advance(80'000'000);
        audio.takeSamples();
        for (unsigned i = 0; i < 8; ++i) {
            audio.writeAdpcm(1, 0x77);
            audio.advance(128'000);
        }
        expect(std::ranges::any_of(audio.takeSamples(), [](auto frame) { return frame.left > 32768; }),
            filtering ? "XVI mix retains peaks above full scale" : "Wideband mix retains peaks above full scale");
    }
    X68000 machine(images(std::array<std::uint16_t, 1>{0x60fe}));
    machine.reset();
    auto& bus = machine.bus();
    bus.captureAudio(true);
    put(bus, 0xe9a007, 0x92);
    put(bus, 0xe9a005, 9); // Left only, first nibble at 64 us.
    put(bus, adpcmControl, 2);
    put(bus, adpcmData, 0x91);
    run(machine, 128);
    constexpr std::array<X68000AudioSample, 8> expected{{
        {}, {}, {}, {64, 0}, {64, 0}, {64, 0}, {64, 0}, {-32, 0},
    }};
    expect(std::ranges::equal(bus.takeAudio(), expected), "Independent PCM reference checks low nibble first and left pan");

    opm(bus, 0x1b, 0x80); // 4 MHz halves the nibble rate.
    put(bus, 0xe9a005, 10); // Right only.
    put(bus, adpcmData, 0x91);
    run(machine, 127);
    const auto before = bus.takeAudio();
    expect(before.size() == 7 && std::ranges::all_of(before, [](auto frame) { return frame == X68000AudioSample{0, -32}; }),
        "CT1 changes the next nibble deadline while the new pan takes effect immediately");
    run(machine, 1);
    expect(bus.takeAudio() == std::vector<X68000AudioSample>{{0, 64}}, "4 MHz nibble appears after 128 us");

    const auto decode = [&machine, &bus](unsigned data) {
        bus.resetDevices();
        put(bus, 0xe9a007, 0x92);
        put(bus, 0xe9a005, 4); // 8 MHz / 768.
        put(bus, adpcmControl, 2);
        for (unsigned i = 0; i < 5; ++i) {
            put(bus, adpcmData, data);
            run(machine, 192);
        }
        return bus.takeAudio();
    };
    const auto rawLastSample = [](std::span<const X68000AudioSample> pcm) {
        // Integrating the high-pass output restores the removed DC for these unclipped waveforms.
        int dcSum = 0;
        for (const auto frame : pcm.first(pcm.size() - 1)) {
            dcSum += frame.left;
        }
        return pcm.back().left + dcSum / 512;
    };
    const auto positive = decode(0x77);
    expect(positive.size() == 60 && positive[5] == X68000AudioSample{448, 448}
        && std::abs(rawLastSample(positive) - 32752) <= 1
        && positive.back().left == positive.back().right, "Divider 768, predictor growth and positive saturation");
    const auto negative = decode(0xff);
    expect(negative.size() == 60 && negative[5] == X68000AudioSample{-512, -512}
        && std::abs(rawLastSample(negative) + 32768) <= 1
        && negative.back().left == negative.back().right, "Divider 768, predictor growth and negative saturation");
    bus.resetDevices();
    run(machine, 16);
    expect(get(bus, adpcmControl) == 0x40 && bus.takeAudio() == std::vector<X68000AudioSample>{{}},
        "Reset stops playback and clears the PCM held by the converter");
}

X68000Roms guestAudioRom()
{
    std::vector<std::uint16_t> code;
    const auto write = [&code](unsigned address, unsigned value, AccessWidth width = byte) {
        code.insert(code.end(), {static_cast<std::uint16_t>(width == word ? 0x33fc : 0x13fc),
            static_cast<std::uint16_t>(value), static_cast<std::uint16_t>(address >> 16), static_cast<std::uint16_t>(address)});
    };
    const auto fm = [&code, &write](unsigned reg, unsigned value) {
        write(opmAddress, reg);
        write(opmData, value);
        // MOVE.B (E90003).L,D0 / BMI.S back to the read. Wait for BUSY before each next write.
        code.insert(code.end(), {0x1039, 0x00e9, 0x0003, 0x6bf8});
    };
    fm(0x20, 0x47); // Left only, algorithm 7 with one audible carrier.
    fm(0x28, 0x4a);
    fm(0x40, 1);
    fm(0x60, 16);
    fm(0x80, 31);
    fm(0x08, 8);
    code.insert(code.end(), {0x303c, 1999, 0x51c8, 0xfffe}); // Delay the right channel using DBRA D0.
    write(0xe9a007, 0x92);
    write(0xe9a005, 0x0a); // Adpcm right only, 8 MHz / 512.
    write(dma3 + 4, 0x80);
    write(dma3 + 5, 0x32);
    write(dma3 + 6, 4);
    write(dma3 + 0x25, 0x6a);
    write(dma3 + 0x29, 5);
    write(dma3 + 0x31, 5);
    write(dma3 + 0x0a, 4096, word);
    write(dma3 + 0x0c, 0x00ff, word);
    write(dma3 + 0x0e, 0x1000, word);
    write(dma3 + 0x14, 0x00e9, word);
    write(dma3 + 0x16, 0x2003, word);
    write(dma3 + 7, 0x88);
    write(adpcmControl, 2);
    code.push_back(0x60fe);
    auto roms = images(code);
    // A periodic triangle with 32 ADPCM nibbles per period, each changing the predictor by +6 or -6.
    for (unsigned i = 0; i < 4096; ++i) {
        roms.ipl[0x11000 + i] = (i % 16) < 8 ? 0x11 : 0x99;
    }
    return roms;
}

void guestAudio(const char* romPath)
{
    const auto roms = guestAudioRom();
    const auto capture = [&roms] {
        X68000 machine(roms);
        machine.reset();
        machine.bus().captureAudio(true);
        run(machine, 45'000);
        return machine.bus().takeAudio();
    };
    const auto pcm = capture();
    expect(pcm.size() > 2500 && pcm == capture(), "A fresh guest run reproduces every captured stereo frame");
    expect(std::ranges::any_of(pcm | std::views::take(800), [](auto frame) { return frame.left > 500 && frame.right == 0; }),
        "The 68000 guest keys a tone through YM2151 on the left before DMA playback");
    bool bothPlaying = false;
    int dcSum = 0;
    for (std::size_t i = 0; i < pcm.size(); ++i) {
        const auto frame = pcm[i];
        bothPlaying |= i >= 1500 && frame.left < -500 && std::abs(frame.right + dcSum / 512 - 1504) <= 1;
        dcSum += frame.right;
    }
    expect(bothPlaying, "The guest's DMA plays a distinct ADPCM signal on the right while FM continues on the left");
    if (romPath) {
        std::ofstream output(romPath, std::ios::binary);
        output.write(reinterpret_cast<const char*>(roms.ipl.data()), static_cast<std::streamsize>(roms.ipl.size()));
        output.close();
        expect(static_cast<bool>(output), "Write the synthetic audio IPL fixture");
    }
}

// Adapted from the ace88 audio resampling tests. See third_party/ace88/LICENSE.
void audioResampling()
{
    constexpr int inputRate = X68000Audio::sampleRate;
    for (const float level : {30000.f, 75000.f}) {
        const std::vector<X68000AudioSample> steady(inputRate / 50, {level, -level});
        const auto expectedLevel = 0.5 * level / X68000AudioSample::fullScale;
        for (const int rate : {inputRate, 48'000}) {
            std::vector<X68000AudioSample> output;
            AudioResampler(rate).convert(steady, output);
            expect(output.size() > std::size_t(rate / 100)
                && std::abs(output.back().left - expectedLevel) < 0.00001
                && std::abs(output.back().right + expectedLevel) < 0.00001,
                "The native-rate and Sinc paths attenuate and normalize without clipping");
        }
    }
    std::vector<X68000AudioSample> input(inputRate / 8);
    for (std::size_t i = 0; i < input.size(); ++i) {
        const auto phase = 2 * std::numbers::pi * static_cast<double>(i) / inputRate;
        input[i] = {static_cast<float>(8000 * std::sin(1000 * phase)),
            static_cast<float>(12000 * std::sin(30'000 * phase))};
    }
    for (const int rate : {44'100, 48'000, 96'000}) {
        AudioResampler resampler(rate);
        std::vector<X68000AudioSample> whole, part, split;
        resampler.convert(input, whole);
        const auto expected = input.size() * rate / inputRate;
        expect(whole.size() <= expected && whole.size() + rate / 500 >= expected,
            "Host sample count matches the requested rate, with bounded filter lookahead");
        const auto amplitude = [&](int hz, float X68000AudioSample::*channel) {
            double real = 0, imaginary = 0;
            const int count = rate / 10;
            for (int i = 0; i < count; ++i) {
                const double angle = 2 * std::numbers::pi * hz * i / rate;
                const double sample = whole[rate / 100 + i].*channel;
                real += sample * std::cos(angle);
                imaginary += sample * std::sin(angle);
            }
            return 2 * std::hypot(real, imaginary) / count * X68000AudioSample::fullScale;
        };
        expect(std::abs(amplitude(1000, &X68000AudioSample::left) - 4000) < 80
            && amplitude(1000, &X68000AudioSample::right) < 5, "In-band level and stereo isolation");
        if (rate < inputRate) {
            expect(amplitude(rate - 30'000, &X68000AudioSample::right) < 12,
                "The above-Nyquist tone folds back at less than -60 dB");
        }

        resampler.reset();
        AudioResampler limited(rate), reference(rate);
        std::vector<X68000AudioSample> expectedPart, limitedPart;
        const std::span<const X68000AudioSample> source(input);
        for (std::size_t offset = 0; offset < source.size();) {
            const auto chunk = source.subspan(offset).first(std::min(137u + offset % 83, source.size() - offset));
            resampler.convert(chunk, part);
            split.insert(split.end(), part.begin(), part.end());
            reference.convert(chunk, expectedPart);
            const std::size_t limit = (offset % 3) * 11;
            limited.convert(chunk, limitedPart, limit);
            expect(std::ranges::equal(limitedPart, std::span(expectedPart).first(std::min(limit, expectedPart.size()))),
                "Queue limits discard only the excess output while advancing filter history and phase");
            offset += chunk.size();
        }
        expect(whole == split, "Arbitrary chunks preserve the filter history and exact phase");
        resampler.reset();
        const std::vector<X68000AudioSample> silent(input.size());
        resampler.convert(silent, part);
        expect(part.size() == whole.size()
            && std::ranges::all_of(part, [](auto frame) { return frame == X68000AudioSample{}; }),
            "Reset removes old samples and phase");
    }
    std::vector<X68000AudioSample> output;
    AudioResampler(inputRate).convert(input, output, 3);
    expect(output.size() == 3 && output[0] == X68000AudioSample{},
        "The native-rate path honors the queue limit");
}

}

int main(int argc, char** argv)
{
    const std::string_view test = argc > 1 ? argv[1] : "";
    if (test == "opm") {
        opmTimers();
    } else if (test == "dma") {
        audioDma();
    } else if (test == "pcm") {
        adpcmPcm();
    } else if (test == "adpcm_resumption") {
        adpcmResumption();
    } else if (test == "adpcm_padding") {
        adpcmPadding();
    } else if (test == "analog") {
        analogAudio();
    } else if (test == "guest") {
        guestAudio(argc == 3 ? argv[2] : nullptr);
    } else if (test == "resampling") {
        audioResampling();
    } else {
        return EXIT_FAILURE;
    }
}
