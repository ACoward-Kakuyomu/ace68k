#include "machine/x68000.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace ace68k {
namespace {

constexpr std::uint32_t addressMask = 0xffffff;
constexpr std::uint32_t rom1Start = 0xff0000;
constexpr std::uint32_t rom1Size = 0x10000;
constexpr std::uint32_t iplStart = 0x1000000 - X68000Roms::iplSize;
constexpr std::uint32_t cgromStart = 0xf00000;
constexpr std::uint32_t cgromEnd = cgromStart + X68000Roms::cgromSize;
constexpr std::uint32_t areaBlockSize = 8 * 1024;
constexpr std::uint32_t areaSetStart = 0xe86000;
constexpr std::uint32_t areaSetEnd = 0xe88000;
constexpr std::uint32_t systemPortStart = 0xe8e000;
constexpr std::uint32_t systemPortEnd = 0xe90000;
constexpr unsigned keyboardClockPort = 3;
constexpr unsigned highResolutionClockBit = 0x02;
constexpr std::uint32_t cpuModeWordOffset = 0x0a;
constexpr std::uint32_t sramStart = 0xed0000;
constexpr std::uint32_t sramEnd = sramStart + X68000Sram{}.size();
constexpr std::uint32_t dmaBase = 0xe84000;
constexpr std::uint32_t hardDiskBase = 0xe96000;
constexpr std::uint32_t midiBase = 0xeafa00;
constexpr std::uint32_t windrvPort = 0xe9f000;

std::optional<unsigned> sasiRegister(std::uint32_t address)
{
    if ((address & 0xffe038) == hardDiskBase) return (address & 6) / 2;
    return std::nullopt;
}
constexpr std::uint32_t scsiExternalBase = 0xea0000;
constexpr std::uint32_t scsiInternalRomBase = 0xfc0000;
constexpr unsigned hardDmaByteNs = 1'000;
constexpr unsigned fdcInterrupt = 4, fddInterrupt = 2, sasiInterrupt = 8;
constexpr unsigned slowCycleNs = 100;
constexpr unsigned fastCycleNs = 60;
// XVI at 10 MHz: published VRAM read timings, with estimated RAM refresh included in the baseline.
constexpr unsigned gvramWaitNs = 97;
constexpr unsigned tvramWaitNs = 211;
// XVI at 10 MHz: TST.B on MFP GPIP takes 430 ns longer than the RAM reference.
constexpr unsigned mfpReadWaitNs = 430;
constexpr unsigned busClocks = 4;
constexpr unsigned dataLatchHalfClocks = 7; // End of S6.
constexpr unsigned iplTailHalfClocks = 3; // End of S4 to the end of the bus cycle.
constexpr unsigned iackStartClocks = 6 + busClocks; // Internal cycles and saved PC low word.
constexpr unsigned fastGvramWaitNs = (gvramWaitNs * fastCycleNs + slowCycleNs / 2) / slowCycleNs;
constexpr unsigned fastTvramWaitNs = (tvramWaitNs * fastCycleNs + slowCycleNs / 2) / slowCycleNs;
constexpr unsigned fastMfpReadWaitNs = (mfpReadWaitNs * fastCycleNs + slowCycleNs / 2) / slowCycleNs;

unsigned ramBytes(unsigned mib)
{
    if (mib < 1 || mib > 12) {
        throw std::invalid_argument("RAM must be between 1 and 12 MiB");
    }
    return mib * 1024 * 1024;
}

bool cpuModePort(std::uint32_t address)
{
    return address >= systemPortStart && address < systemPortEnd && (address & 0x0e) == cpuModeWordOffset;
}

enum class IoDevice { none, mfp, scc, rtc, ppi, system, fdc, ioc, printer, opm, adpcm };
struct IoRegister {
    IoDevice device;
    unsigned reg;
};

IoRegister decodeIo(std::uint32_t address)
{
    switch (address & 0xffe000) {
    case 0xe88000:
        if ((address & 0x3e) < 0x30) {
            return {IoDevice::mfp, (address & 0x3e) >> 1};
        }
        break;
    case 0xe8a000: return {IoDevice::rtc, (address & 0x1e) >> 1};
    case 0xe8c000: return {IoDevice::printer, (address & 2) >> 1};
    case 0xe90000: case 0xe92000:
        if ((address & 0x1ffe) < 4) {
            return {address & 0x2000 ? IoDevice::adpcm : IoDevice::opm, (address & 2) >> 1};
        }
        break;
    case 0xe94000: return {IoDevice::fdc, (address & 6) >> 1};
    case 0xe98000: return {IoDevice::scc, (address & 6) >> 1};
    case 0xe9a000: return {IoDevice::ppi, (address & 6) >> 1};
    case 0xe9c000:
        if ((address & 0x0e) < 4) {
            return {IoDevice::ioc, (address & 2) >> 1};
        }
        break;
    case systemPortStart: {
        const auto reg = (address & 0x0e) >> 1;
        if (reg <= 3 || reg == 6) {
            return {IoDevice::system, reg};
        }
        break;
    }
    }
    return {IoDevice::none, 0};
}

bool isSupervisor(FunctionCode function)
{
    return function == FunctionCode::supervisorData || function == FunctionCode::supervisorProgram;
}

bool isUser(FunctionCode function)
{
    return function == FunctionCode::userData || function == FunctionCode::userProgram;
}

std::uint16_t readMemory(const std::vector<std::uint8_t>& memory, std::uint32_t offset, AccessWidth width)
{
    const auto first = static_cast<std::uint16_t>(memory[offset]);
    if (width == AccessWidth::byte) {
        return first;
    }
    return static_cast<std::uint16_t>((first << 8) | memory[offset + 1]);
}

}

X68000Bus::X68000Bus(X68000Roms roms, const X68000PowerState& power, X68000Config config)
    : roms_(std::move(roms)), ram_(ramBytes(config.ramMiB)), system_(power), fdc_(config.floppyDrives),
      hardDisk_(!roms_.scsiInternal.empty() ? X68000DiskInterface::scsiInternal
          : !roms_.scsiExternal.empty() ? X68000DiskInterface::scsiExternal : X68000DiskInterface::sasi),
      cpuMode_(config.cpuMode), supervisorEnd_(areaBlockSize)
{
    audio_.setAudioFiltering(config.audioFiltering);
    setDeviceWaits(config.deviceWaits);
    if (roms_.ipl.size() != X68000Roms::iplSize) {
        throw std::invalid_argument("IPL ROM must be exactly 128 KiB");
    }
    if (!roms_.cgrom.empty() && roms_.cgrom.size() != X68000Roms::cgromSize) {
        throw std::invalid_argument("CGROM must be exactly 768 KiB");
    }
    const auto validScsiRom = [](const auto& data) { return data.empty() || data.size() == X68000Roms::scsiRomSize; };
    if (!validScsiRom(roms_.scsiInternal) || !validScsiRom(roms_.scsiExternal)
        || (!roms_.scsiInternal.empty() && !roms_.scsiExternal.empty())) {
        throw std::invalid_argument("Use one SCSI ROM of exactly 8 KiB");
    }
}

void X68000Bus::beginReset()
{
    resetDevices();
    supervisorEnd_ = areaBlockSize;
    overlay_ = true;
    clearFault();
}

void X68000Bus::resetDevices()
{
    video_.reset();
    mfp_ = {};
    scc_ = {};
    system_.reset();
    dma_ = {};
    fdc_.reset();
    hardDisk_.reset();
    hardDmaRemainder_ = 0;
    audio_.reset();
    if (midiEnabled_) midi_.reset();
#ifdef _WIN32
    if (share_) share_->reset();
    windrvActivity_ = false;
#endif
    iocEnable_ = iocVector_ = iocSignals_ = iocPending_ = 0;
}

void X68000Bus::setMidiEnabled(bool enabled)
{
    if (midiEnabled_ == enabled) return;
    midi_.reset();
    midiEnabled_ = enabled;
}

bool X68000Bus::mountFloppy(unsigned drive, FloppyImage image, bool deferGuestEject)
{
    const bool mounted = fdc_.mount(drive, std::move(image), deferGuestEject);
    syncDiskInterrupts();
    return mounted;
}

bool X68000Bus::ejectFloppy(unsigned drive)
{
    const bool ejected = fdc_.eject(drive);
    syncDiskInterrupts();
    return ejected;
}

bool X68000Bus::mountHardDisk(X68000DiskInterface interface, std::vector<std::uint8_t> bytes, bool writeProtected, unsigned id)
{
    if ((!roms_.scsiInternal.empty() && interface != X68000DiskInterface::scsiInternal)
        || (!roms_.scsiExternal.empty() && interface != X68000DiskInterface::scsiExternal)) {
        return false;
    }
    return hardDisk_.mount(interface, std::move(bytes), writeProtected, id);
}

bool X68000Bus::mountHardDiskFile(X68000DiskInterface interface, const std::filesystem::path& path, bool writeProtected, unsigned id)
{
    if ((!roms_.scsiInternal.empty() && interface != X68000DiskInterface::scsiInternal)
        || (!roms_.scsiExternal.empty() && interface != X68000DiskInterface::scsiExternal)) {
        return false;
    }
    return hardDisk_.mountFile(interface, path, writeProtected, id);
}

std::optional<unsigned> X68000Bus::hardDiskRegister(std::uint32_t address) const
{
    if ((address & 0xffe000) == hardDiskBase) {
        const unsigned offset = address & 0x3e;
        if (hardDisk_.interface() == X68000DiskInterface::scsiInternal && offset >= 0x20) {
            return (offset - 0x20) / 2;
        }
        if (hardDisk_.interface() == X68000DiskInterface::sasi) return sasiRegister(address);
    }
    if (hardDisk_.interface() == X68000DiskInterface::scsiExternal
        && address >= scsiExternalBase && address < scsiExternalBase + 0x20) {
        return (address - scsiExternalBase) / 2;
    }
    return std::nullopt;
}

std::optional<std::uint16_t> X68000Bus::peekPeripheral(std::uint32_t address, AccessWidth width) const
{
    const auto [device, reg] = decodeIo(address);
    if (device == IoDevice::none) {
        return std::nullopt;
    }
    if (width == AccessWidth::byte && !(address & 1)) {
        return device == IoDevice::system ? std::optional<std::uint16_t>{0xff} : std::nullopt;
    }
    std::uint16_t value = width == AccessWidth::word ? 0xff00 : 0;
    switch (device) {
    case IoDevice::mfp: value |= mfp_.read(reg); break;
    case IoDevice::scc: value |= scc_.read(reg); break;
    case IoDevice::rtc: value |= system_.readRtc(reg); break;
    case IoDevice::ppi: value |= system_.readPpi(reg); break;
    case IoDevice::fdc: value |= fdc_.read(reg); break;
    case IoDevice::ioc: value |= reg ? iocVector_ : (iocSignals_ << 5) | 0x20 | iocEnable_; break;
    case IoDevice::printer: value |= 0xff; break;
    case IoDevice::opm: value |= audio_.readOpm(reg); break;
    case IoDevice::adpcm: value |= audio_.readAdpcm(reg); break;
    case IoDevice::system:
        value |= system_.readSystemPort(reg);
        if (reg == keyboardClockPort && video_.highResolutionClock()) {
            value |= highResolutionClockBit;
        }
        break;
    case IoDevice::none: break;
    }
    return value;
}

bool X68000Bus::writePeripheral(std::uint32_t address, AccessWidth width, std::uint16_t value)
{
    const auto [device, reg] = decodeIo(address);
    if (device == IoDevice::none) {
        return false;
    }
    if (width == AccessWidth::byte && !(address & 1)) {
        return device == IoDevice::system;
    }
    const auto data = static_cast<std::uint8_t>(value);
    switch (device) {
    case IoDevice::mfp: mfp_.write(reg, data); break;
    case IoDevice::scc: scc_.write(reg, data); break;
    case IoDevice::rtc: system_.writeRtc(reg, data); break;
    case IoDevice::ppi:
        system_.writePpi(reg, data);
        if (reg >= 2) {
            audio_.setPpi(system_.readPpi(2));
        }
        break;
    case IoDevice::fdc:
        fdc_.write(reg, data);
        syncDiskInterrupts();
        break;
    case IoDevice::ioc:
        if (reg) {
            iocVector_ = data & 0xfc;
        } else {
            iocEnable_ = data & 0x0f;
        }
        break;
    case IoDevice::opm:
        audio_.writeOpm(reg, data);
        mfp_.setOpmIrq(audio_.opmIrq());
        fdc_.setForcedReady(audio_.forceFloppyReady());
        break;
    case IoDevice::adpcm: audio_.writeAdpcm(reg, data); break;
    case IoDevice::printer: break;
    case IoDevice::system:
        system_.writeSystemPort(reg, data);
        if (reg == keyboardClockPort) {
            mfp_.setKeyboardEnabled(system_.keyboardEnabled());
            video_.setHighResolutionClock((data & highResolutionClockBit) != 0);
            syncVideoPins();
        }
        break;
    case IoDevice::none: break;
    }
    return true;
}

std::optional<std::uint16_t> X68000Bus::peekRam(
    std::uint32_t address, AccessWidth width, FunctionCode function) const
{
    if (width == AccessWidth::word && (address & 1)) {
        return std::nullopt;
    }
    const bool supervisor = isSupervisor(function);
    if (overlay_ && address < rom1Size) {
        if (supervisor) {
            return readMemory(roms_.ipl, rom1Start - iplStart + address, width);
        }
        return std::nullopt;
    }
    if (supervisor || (isUser(function) && address >= supervisorEnd_)) {
        return readMemory(ram_, address, width);
    }
    return std::nullopt;
}

std::optional<std::uint16_t> X68000Bus::peek(
    std::uint32_t address, AccessWidth width, FunctionCode function) const
{
    address &= addressMask;
    if (address < ram_.size()) {
        return peekRam(address, width, function);
    }
    if (width == AccessWidth::word && (address & 1)) {
        return std::nullopt;
    }
    if (isSupervisor(function)) {
        if (address == windrvPort && width == AccessWidth::byte && function == FunctionCode::supervisorData) {
            // WINDRV.SYS probes directly, without a bus error handler.
            return windrvCpu_ ? 'W' : 'X';
        }
        if (address >= iplStart) {
            return readMemory(roms_.ipl, address - iplStart, width);
        }
        if (address >= cgromStart && address < cgromEnd && !roms_.cgrom.empty()) {
            return readMemory(roms_.cgrom, address - cgromStart, width);
        }
        if (address >= scsiInternalRomBase && address < scsiInternalRomBase + roms_.scsiInternal.size()) {
            return readMemory(roms_.scsiInternal, address - scsiInternalRomBase, width);
        }
        if (address >= scsiExternalBase + 0x20 && address < scsiExternalBase + roms_.scsiExternal.size()) {
            return readMemory(roms_.scsiExternal, address - scsiExternalBase, width);
        }
        if (width == AccessWidth::word || (address & 1)) {
            const unsigned high = width == AccessWidth::word ? 0xff00 : 0;
            if (midiEnabled_ && (address & 0xfffff0) == midiBase) {
                return high | midi_.read((address - midiBase) / 2);
            }
            if (const auto reg = hardDiskRegister(address)) return high | hardDisk_.peek(*reg);
            // The IPL probes SASI while booting from floppy, with no SASI target attached.
            if (const auto reg = sasiRegister(address)) return high | (*reg < 2 ? 0 : 0xff);
        }
        if (cpuModePort(address)) {
            const unsigned mode = cpuMode_ == X68000CpuMode::mhz10 ? 0xff : 0xfe;
            return width == AccessWidth::word ? 0xff00 | mode : (address & 1) ? mode : 0xff;
        }
        if ((address & 0xffe000) == dmaBase) {
            const auto index = address & 0xff;
            const auto first = dma_.read(index);
            return width == AccessWidth::word ? (first << 8) | dma_.read(index + 1) : first;
        }
        if (address >= sramStart && address < sramEnd) {
            const auto& sram = system_.sram();
            const auto offset = address - sramStart;
            return width == AccessWidth::word ? (sram[offset] << 8) | sram[offset + 1] : sram[offset];
        }
        if (const auto result = peekPeripheral(address, width)) {
            return result;
        }
        return video_.read(address, width);
    }
    return std::nullopt;
}

void X68000Bus::setDeviceWaits(bool enabled)
{
    deviceWaits_ = enabled;
    fdc_.setTimingWaits(enabled);
}

void X68000Bus::addVramWait(std::uint32_t address)
{
    if (address >= X68000Video::gvramBase && address < X68000Video::crtcBase && cpuBusWaitNs_) {
        const bool graphics = address < X68000Video::tvramBase;
        *cpuBusWaitNs_ += cpuMode_ == X68000CpuMode::mhz10
            ? (graphics ? gvramWaitNs : tvramWaitNs)
            : (graphics ? fastGvramWaitNs : fastTvramWaitNs);
    }
}

void X68000Bus::advanceCpuPhase(std::uint32_t offset)
{
    if (offset > cpuPhaseNs_) {
        // DMA can use this same bus while peripherals run; its transfers belong to the devices.
        const auto cpuCycle = std::exchange(cpuCycleNs_, 0);
        const auto wait = std::exchange(cpuBusWaitNs_, std::nullopt);
        advance(offset - cpuPhaseNs_);
        cpuBusWaitNs_ = wait;
        cpuCycleNs_ = cpuCycle;
        cpuPhaseNs_ = offset;
    }
}

unsigned X68000Bus::finishCpuStep(std::uint32_t elapsed, std::uint32_t interruptTail)
{
    if (interruptTail && elapsed - interruptTail > cpuPhaseNs_) {
        // DMA may perform a transfer or fetch a descriptor when we reach the
        // sample. Keep both service points while a channel can use the bus.
        if (!dma_.acceptsRequest(X68000Dma::floppyChannel)
            && !dma_.acceptsRequest(X68000Dma::adpcmChannel)
            && !dma_.acceptsRequest(X68000Dma::hardDiskChannel)) {
            const auto level = advance(elapsed - cpuPhaseNs_, interruptTail);
            cpuPhaseNs_ = elapsed;
            return level;
        }
        advanceCpuPhase(elapsed - interruptTail);
    }
    const auto level = interruptTail ? interruptLevel() : 0;
    advanceCpuPhase(elapsed);
    return level;
}

std::optional<std::uint16_t> X68000Bus::read(
    std::uint32_t address, AccessWidth width, FunctionCode function)
{
    address &= addressMask;
    const auto transferStart = cpuTransferNs_;
    cpuTransferNs_ += busClocks * cpuCycleNs_;
    if (address < ram_.size()) {
        if (const auto result = peekRam(address, width, function)) {
            return result;
        }
    } else {
        const bool gpip = (address & 0xffe03e) == 0xe88000 && isSupervisor(function)
            && (width == AccessWidth::word || (address & 1));
        if (gpip && cpuCycleNs_) {
            // A 68000 read latches data at the end of S6, after any DTACK wait.
            const auto wait = !deviceWaits_ ? 0
                : cpuMode_ == X68000CpuMode::mhz10 ? mfpReadWaitNs : fastMfpReadWaitNs;
            advanceCpuPhase(transferStart + cpuCycleNs_ * dataLatchHalfClocks / 2
                + cpuBusWaitNs_.value_or(0) + wait);
        }
        const auto result = peek(address, width, function);
        if (!result) {
            if (!fault_) fault_ = X68000BusFault{address, width, function, false};
            return std::nullopt;
        }
        addVramWait(address);
        if (address >= rom1Start) {
            overlay_ = false;
        } else if (width == AccessWidth::word || (address & 1)) {
            const auto [device, reg] = decodeIo(address);
            if (const auto hardReg = hardDiskRegister(address)) {
                hardDisk_.consume(*hardReg);
            } else if (device == IoDevice::mfp) {
                if (cpuBusWaitNs_) {
                    *cpuBusWaitNs_ += cpuMode_ == X68000CpuMode::mhz10 ? mfpReadWaitNs : fastMfpReadWaitNs;
                }
                mfp_.consumeRead(reg);
            } else if (device == IoDevice::scc) {
                scc_.consumeRead(reg);
            } else if (device == IoDevice::fdc) {
                fdc_.consumeRead(reg);
                syncDiskInterrupts();
            }
        }
        return result;
    }
    if (!fault_) {
        fault_ = X68000BusFault{address, width, function, false};
    }
    return std::nullopt;
}

void X68000Bus::executeWindrv()
{
    constexpr unsigned invalidCommand = 0x5003;
    const auto request = windrvCpu_->a[5] & addressMask;
    auto& result = windrvCpu_->d[0];
    result = invalidCommand;
    if (request >= ram_.size() || (overlay_ && request < rom1Size)) return;
    const auto length = ram_[request];
    if (length < 5 || length > ram_.size() - request) return;
    auto* header = ram_.data() + request;
    // Human68k 3.02 puts the starting drive immediately after its 22-byte init packet.
    const unsigned command = header[2] & 0x7f;
    if (command == 0x40 && length >= 22 && ram_.size() - request > 22 && header[22] < 26) {
        header[13] = 1;
        result = 0;
#ifdef _WIN32
        share_->reset();
    } else if (command != 0x40 && length >= 26 && !overlay_) {
        result = header[1] == 0 ? share_->execute(ram_, header) : 0x5001;
        windrvActivity_ = true;
#endif
    }
    // Human68k stores the device error low byte first, unlike normal RAM words.
    header[3] = static_cast<std::uint8_t>(result);
    header[4] = static_cast<std::uint8_t>(result >> 8);
}

bool X68000Bus::write(std::uint32_t address, AccessWidth width, FunctionCode function, std::uint16_t value)
{
    address &= addressMask;
    cpuTransferNs_ += busClocks * cpuCycleNs_;
    const bool supervisor = isSupervisor(function);
    if (width == AccessWidth::byte || (address & 1) == 0) {
        if (address < ram_.size() && !(overlay_ && address < rom1Size)
            && (supervisor || (isUser(function) && address >= supervisorEnd_))) {
            if (width == AccessWidth::word) {
                ram_[address++] = static_cast<std::uint8_t>(value >> 8);
            }
            ram_[address] = static_cast<std::uint8_t>(value);
            return true;
        }
        if (address == windrvPort && width == AccessWidth::byte && function == FunctionCode::supervisorData
            && windrvCpu_ && cpuCycleNs_) {
            executeWindrv();
            return true;
        }
        if (supervisor && address >= areaSetStart && address < areaSetEnd
            && (width == AccessWidth::word || (address & 1))) {
            supervisorEnd_ = ((value & 0xffu) + 1) * areaBlockSize;
            return true;
        }
        if (supervisor && cpuModePort(address)) {
            return true;
        }
        if (supervisor && (address & 0xffe000) == dmaBase) {
            auto index = address & 0xff;
            if (width == AccessWidth::word) {
                dma_.write(index++, static_cast<std::uint8_t>(value >> 8));
            }
            dma_.write(index, static_cast<std::uint8_t>(value));
            return true;
        }
        if (supervisor && address >= sramStart && address < sramEnd) {
            auto offset = address - sramStart;
            if (width == AccessWidth::word) {
                system_.writeSram(offset++, static_cast<std::uint8_t>(value >> 8));
            }
            system_.writeSram(offset, static_cast<std::uint8_t>(value));
            return true;
        }
        if (supervisor && (width == AccessWidth::word || (address & 1))) {
            if (midiEnabled_ && (address & 0xfffff0) == midiBase) {
                midi_.write((address - midiBase) / 2, static_cast<std::uint8_t>(value));
                return true;
            }
            if (const auto reg = hardDiskRegister(address)) {
                hardDisk_.write(*reg, static_cast<std::uint8_t>(value));
                return true;
            }
            if (sasiRegister(address)) return true;
        }
        if (supervisor && writePeripheral(address, width, value)) {
            return true;
        }
        if (supervisor && video_.write(address, width, value)) {
            addVramWait(address);
            if (address >= X68000Video::crtcBase && address < X68000Video::crtcBase + 0x30) {
                syncVideoPins();
            }
            return true;
        }
    }
    if (!fault_) {
        fault_ = X68000BusFault{address, width, function, true};
    }
    return false;
}

void X68000Bus::syncVideoPins()
{
    const auto signal = video_.signals();
    mfp_.setVideoPins(signal.hsync, signal.rasterCompare, signal.verticalDisplay);
}

unsigned X68000Bus::advance(std::uint32_t ns, std::uint32_t interruptTail)
{
    const auto advancePorts = [this](std::uint32_t interval) {
        system_.advance(interval);
        scc_.advance(interval);
        if (midiEnabled_) midi_.advance(interval);
    };
    advancePorts(ns - interruptTail);
    if (ns) {
        serviceAudioDma();
    }
    unsigned sampledLevel = 0;
    while (ns) {
        const bool hardRequest = hardDmaRequested();
        if (!hardRequest) hardDmaRemainder_ = 0;
        const auto floppyEvent = fdc_.nextEvent();
        auto event = floppyEvent.value_or(UINT32_MAX);
        event = std::min(event, audio_.nextEvent().value_or(event));
        if (hardRequest) event = std::min(event, hardDmaByteNs - hardDmaRemainder_);
        const auto videoEdge = video_.nextSyncEdge(std::min(ns, event));
        event = videoEdge.value_or(event);
        auto interval = std::min(ns, event);
        if (interruptTail && interval > ns - interruptTail
            && (event <= interval || mfp_.nextEvent().value_or(UINT32_MAX) <= interval)) {
            // An event could change IPL across the sample. With no events, the
            // clock interval can straddle the sample and IPL will be the same.
            interval = ns - interruptTail;
        }
        mfp_.advance(interval);
        video_.advance(interval);
        fdc_.advance(interval, floppyEvent);
        audio_.advance(interval);
        serviceDiskDma();
        if (hardRequest && (hardDmaRemainder_ += interval) == hardDmaByteNs) {
            hardDmaRemainder_ = 0;
            const auto cpuFault = fault_;
            dma_.service(*this, X68000Dma::hardDiskChannel, true);
            fault_ = cpuFault;
        }
        serviceAudioDma();
        if (videoEdge == interval) syncVideoPins();
        mfp_.setOpmIrq(audio_.opmIrq());
        ns -= interval;
        if (interruptTail && ns <= interruptTail) {
            sampledLevel = interruptLevel();
            advancePorts(interruptTail);
            interruptTail = 0;
        }
    }
    return sampledLevel;
}

bool X68000Bus::hardDmaRequested() const
{
    return hardDisk_.dmaRequest() && dma_.acceptsRequest(X68000Dma::hardDiskChannel);
}

void X68000Bus::syncDiskInterrupts()
{
    const unsigned signals = (fdc_.irq() ? fdcInterrupt : 0) | (fdc_.mediaIrq() ? fddInterrupt : 0);
    iocPending_ = (iocPending_ | (signals & ~iocSignals_)) & signals;
    iocSignals_ = signals;
}

void X68000Bus::serviceDiskDma()
{
    const auto cpuFault = fault_;
    if (dma_.service(*this, X68000Dma::floppyChannel, fdc_.drq())) {
        fdc_.terminalCount();
    }
    fault_ = cpuFault;
    syncDiskInterrupts();
}

void X68000Bus::serviceAudioDma()
{
    if (audio_.dmaRequest()) {
        const auto cpuFault = fault_;
        dma_.service(*this, X68000Dma::adpcmChannel, true);
        fault_ = cpuFault;
    }
}

std::uint32_t X68000Bus::nextEvent() const
{
    auto next = mfp_.nextEvent().value_or(UINT32_MAX);
    next = std::min(next, scc_.nextEvent().value_or(next));
    next = std::min(next, fdc_.nextEvent().value_or(next));
    next = std::min(next, audio_.nextEvent().value_or(next));
    if (midiEnabled_) next = std::min(next, midi_.nextEvent().value_or(next));
    if (hardDmaRequested()) next = std::min(next, hardDmaByteNs - hardDmaRemainder_);
    next = video_.nextSyncEdge(next).value_or(next);
    return next == UINT32_MAX ? 0 : next;
}

unsigned X68000Bus::interruptLevel() const
{
    if (mfp_.requesting()) {
        return 6;
    }
    if (scc_.requesting()) {
        return 5;
    }
    if (midiEnabled_ && midi_.requesting()) return 4;
    if (dma_.requesting()) {
        return 3;
    }
    if (hardDisk_.irqLevel() && (hardDisk_.interface() != X68000DiskInterface::sasi || (iocEnable_ & sasiInterrupt))) {
        return hardDisk_.irqLevel();
    }
    return (iocPending_ & iocEnable_) ? 1 : 0;
}

std::optional<std::uint8_t> X68000Bus::acknowledgeInterrupt(unsigned level)
{
    if (cpuCycleNs_) {
        // Six internal clocks and the stack write precede IACK. Sample the vector at S6.
        advanceCpuPhase(cpuCycleNs_ * (2 * iackStartClocks + dataLatchHalfClocks) / 2
            + cpuBusWaitNs_.value_or(0));
        cpuTransferNs_ = cpuCycleNs_ * (iackStartClocks + busClocks);
    }
    switch (level) {
    case 6: return mfp_.acknowledge();
    case 5: return scc_.acknowledge();
    case 4: return midiEnabled_ && midi_.requesting() ? std::optional{midi_.vector()} : std::nullopt;
    case 3: return dma_.acknowledge();
    case 2: return hardDisk_.irqLevel() == 2 ? std::optional{hardDisk_.acknowledge()} : std::nullopt;
    case 1:
        if (hardDisk_.irqLevel() == 1 && hardDisk_.interface() == X68000DiskInterface::scsiInternal) {
            return hardDisk_.acknowledge();
        }
        if (iocPending_ & iocEnable_ & fdcInterrupt) {
            iocPending_ &= ~fdcInterrupt;
            return static_cast<std::uint8_t>(iocVector_);
        }
        if (iocPending_ & iocEnable_ & fddInterrupt) {
            iocPending_ &= ~fddInterrupt;
            return static_cast<std::uint8_t>(iocVector_ | 1);
        }
        if (hardDisk_.irqLevel() == 1 && (iocEnable_ & sasiInterrupt)) {
            hardDisk_.acknowledge();
            return static_cast<std::uint8_t>(iocVector_ | 2);
        }
        return std::nullopt;
    default: return std::nullopt;
    }
}

X68000::X68000(X68000Roms roms, const X68000PowerState& power, X68000Config config)
    : bus_(std::move(roms), power, config), cpu_(bus_)
{
    if (!config.sharedFolder.empty()) {
#ifdef _WIN32
        bus_.share_.emplace(config.sharedFolder, config.sharedFolderWritable);
#endif
        bus_.windrvCpu_ = &cpu_.state();
    }
}

void X68000::reset()
{
    bus_.beginReset();
    cpu_.setInterruptLevel(0);
    cpu_.reset();
}

void X68000::key(std::uint8_t scanCode, bool pressed)
{
    if (scanCode < 0x80) {
        bus_.mfp_.key(scanCode | (pressed ? 0 : 0x80));
    }
}

void X68000::mouse(int dx, int dy, bool left, bool right)
{
    bus_.scc_.mouse(dx, dy, left, right);
}

void X68000::joystick(unsigned port, std::uint8_t pressed)
{
    bus_.system_.joystick(port, pressed);
}

StepResult X68000::step()
{
    bus_.clearFault();
    const auto cycleNs = bus_.cpuMode_ == X68000CpuMode::mhz10 ? slowCycleNs : fastCycleNs;
    const auto stepCpu = [&] {
        bus_.cpuCycleNs_ = cycleNs;
        bus_.cpuTransferNs_ = 0;
        bus_.cpuPhaseNs_ = 0;
        if (bus_.deviceWaits_) {
            bus_.cpuBusWaitNs_ = 0;
        }
        const auto result = cpu_.step();
        const auto elapsed = result.cycles * cycleNs
            + std::exchange(bus_.cpuBusWaitNs_, std::nullopt).value_or(0);
        bus_.cpuCycleNs_ = 0;
        if (elapsed) {
            // Use the last bus cycle's S4 for IPL. A pin change in the tail is seen
            // by the following instruction, even if it has arrived at the boundary.
            const bool irqUnmasked = (cpu_.state().sr & 0x0700) < 0x0600;
            cpu_.setInterruptLevel(bus_.finishCpuStep(elapsed, irqUnmasked ? iplTailHalfClocks * cycleNs / 2 : 0));
            cycles_ += result.cycles;
        }
        // A fault may end the step after some bus time has already passed.
        nanoseconds_ += bus_.cpuPhaseNs_;
        return result;
    };
    if (cpu_.state().stopped) cpu_.setInterruptLevel(bus_.interruptLevel());
    auto result = stepCpu();
    if (result.status == StepStatus::stopped) {
        if (const auto idle = bus_.nextEvent()) {
            nanoseconds_ += idle;
            bus_.advance(idle);
            cpu_.setInterruptLevel(bus_.interruptLevel());
            result = stepCpu();
        }
    }
    return result;
}

}
