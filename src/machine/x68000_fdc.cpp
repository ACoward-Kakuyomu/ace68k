#include "machine/x68000_fdc.h"

#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <stdexcept>
#include <utility>

namespace ace68k {
namespace {

constexpr unsigned byteNs = 16'000;
constexpr unsigned revolutionNs = 166'666'667;
// IBM MFM at 500 kbit/s. A raw 2HD track needs synthesized gaps and index position.
constexpr unsigned firstIdNs = (80 + 12 + 4 + 50 + 12) * byteNs;
constexpr unsigned idNs = (4 + 4 + 2) * byteNs;
constexpr unsigned idToFirstByteNs = idNs + (22 + 12 + 4 + 1) * byteNs;
constexpr unsigned sectorPitchNs = idToFirstByteNs
    + (FloppyImage::sectorBytes - 1 + 2 + 0x74 + 12) * byteNs;
constexpr unsigned rqm = 0x80, dio = 0x40, exm = 0x20, busy = 0x10;
constexpr unsigned abnormal = 0x40, seekEnd = 0x20, equipmentCheck = 0x10, notReady = 8;
constexpr unsigned writeProtected = 0x02, overrun = 0x10;
constexpr unsigned sectorSizeCode = 3;
constexpr unsigned formatIdBytes = 4 * FloppyImage::sectorsPerTrack;

unsigned timeUntilId(unsigned position, unsigned sector)
{
    const auto id = firstIdNs + sector * sectorPitchNs;
    return id >= position ? id - position : revolutionNs - position + id;
}

// μPD765 command framing, as used by ace88 core/floppy_controller.cpp.
unsigned commandLength(std::uint8_t command)
{
    switch (command & 31) {
    case 0x03: case 0x0f: return 3;
    case 0x04: case 0x07: case 0x0a: return 2;
    case 0x05: case 0x06: return 9;
    case 0x0d: return 6;
    default: return 1;
    }
}

}

X68000Fdc::X68000Fdc(unsigned connectedDrives) : connectedDrives_(connectedDrives)
{
    if (connectedDrives < minDrives || connectedDrives > maxDrives) {
        throw std::invalid_argument("Floppy drive count must be 2-4");
    }
}

void X68000Fdc::reset()
{
    for (auto& drive : drives_) {
        drive.seekStatus.reset();
        drive.seekTime = 0;
        drive.cylinder = 0;
        drive.nextId = 0;
        drive.motor = drive.ejectLocked = false;
        drive.guestEjectRequested = false;
    }
    phase_ = Phase::idle;
    sector_ = {};
    timeNs_ = 0;
    stepNs_ = byteTime_ = 0;
    byteReady_ = boundary_ = resultIrq_ = mediaIrq_ = nonDma_ = forcedReady_ = false;
    driveControl_ = 0;
    activity_ = 0;
}

unsigned X68000Fdc::takeActivity()
{
    auto active = std::exchange(activity_, 0);
    if (transferring() || phase_ == Phase::readId) active |= 1u << unit_;
    for (unsigned drive = 0; drive < connectedDrives_; ++drive) {
        if (drives_[drive].seekTime) active |= 1u << drive;
    }
    return active;
}

bool X68000Fdc::canChangeMedia(unsigned drive) const
{
    return connected(drive) && !((transferring() || phase_ == Phase::readId) && drive == unit_)
        && !drives_[drive].ejectLocked;
}

bool X68000Fdc::mount(unsigned drive, FloppyImage image, bool deferGuestEject)
{
    if (!canChangeMedia(drive)) return false;
    drives_[drive].image = std::move(image);
    drives_[drive].deferGuestEject = deferGuestEject;
    drives_[drive].guestEjectRequested = false;
    drives_[drive].nextId = 0;
    drives_[drive].rotationStart = timeNs_;
    mediaIrq_ = true;
    return true;
}

bool X68000Fdc::eject(unsigned drive)
{
    if (!canChangeMedia(drive)) return false;
    mediaIrq_ |= drives_[drive].image.has_value();
    drives_[drive].image.reset();
    drives_[drive].guestEjectRequested = false;
    return true;
}

bool X68000Fdc::takeGuestEjectRequest(unsigned drive)
{
    return connected(drive) && std::exchange(drives_[drive].guestEjectRequested, false);
}

std::span<const std::uint8_t> X68000Fdc::image(unsigned drive) const
{
    if (connected(drive) && drives_[drive].image) {
        return drives_[drive].image->bytes();
    }
    return {};
}

bool X68000Fdc::ready(unsigned drive) const
{
    return forcedReady_ || (drives_[drive].motor && drives_[drive].image.has_value());
}

bool X68000Fdc::irq() const
{
    return resultIrq_ || std::ranges::any_of(drives_, [](const Drive& drive) { return drive.seekStatus.has_value(); });
}

std::uint8_t X68000Fdc::read(unsigned reg) const
{
    switch (reg) {
    case 0: {
        unsigned seeking = 0;
        for (unsigned i = 0; i < connectedDrives_; ++i)
            if (drives_[i].seekTime) seeking |= 1u << i;
        switch (phase_) {
        case Phase::idle: return static_cast<std::uint8_t>(rqm | seeking);
        case Phase::command: return static_cast<std::uint8_t>(rqm | busy | seeking);
        case Phase::result: return static_cast<std::uint8_t>(rqm | dio | busy | seeking);
        case Phase::readId: return static_cast<std::uint8_t>(busy | dio | seeking);
        case Phase::read: case Phase::write: case Phase::format:
            return static_cast<std::uint8_t>(busy | seeking | (nonDma_ ? exm : 0)
                | (phase_ == Phase::read ? dio : 0) | (byteReady_ ? rqm : 0));
        }
        break;
    }
    case 1:
        if (phase_ == Phase::result) {
            return result_[resultIndex_];
        }
        if (phase_ == Phase::read && byteReady_) {
            return sector_[dataIndex_];
        }
        return 0xff;
    case 2:
        for (unsigned i = 0; i < connectedDrives_; ++i) {
            if ((driveControl_ & (1u << i)) && drives_[i].image) {
                return 0x80;
            }
        }
        return 0;
    }
    return 0xff;
}

void X68000Fdc::consumeRead(unsigned reg)
{
    if (reg != 1) {
        return;
    }
    if (phase_ == Phase::result) {
        resultIrq_ = false;
        if (++resultIndex_ == resultCount_) {
            phase_ = Phase::idle;
        }
    } else if (phase_ == Phase::read && byteReady_) {
        endByte();
    }
}

void X68000Fdc::write(unsigned reg, std::uint8_t value)
{
    switch (reg) {
    case 1:
        if (phase_ == Phase::idle) {
            commandCount_ = 0;
            commandLength_ = commandLength(value);
            phase_ = Phase::command;
        }
        if (phase_ == Phase::command) {
            command_[commandCount_++] = value;
            if (commandCount_ == commandLength_) {
                execute();
            }
        } else if ((phase_ == Phase::write || phase_ == Phase::format) && byteReady_) {
            writeBuffer_[dataIndex_] = value;
            endByte();
        }
        break;
    case 2:
        mediaIrq_ = false;
        for (unsigned i = 0; i < connectedDrives_; ++i) {
            if ((driveControl_ & (1u << i)) && !(value & (1u << i))) {
                drives_[i].ejectLocked = (driveControl_ & 0x40) != 0;
                if ((driveControl_ & 0x20) && canChangeMedia(i)) {
                    if (drives_[i].deferGuestEject && drives_[i].image) drives_[i].guestEjectRequested = true;
                    else eject(i);
                }
            }
        }
        driveControl_ = value;
        break;
    case 3:
        if (connected(value & 3)) {
            auto& drive = drives_[value & 3];
            const bool motor = (value & 0x80) != 0;
            if (motor && !drive.motor) drive.rotationStart = timeNs_;
            drive.motor = motor;
        }
        mediaIrq_ = false;
        break;
    }
}

void X68000Fdc::execute()
{
    const unsigned code = command_[0] & 31;
    if (code == 8) {
        for (auto& drive : drives_) {
            if (drive.seekStatus) {
                result(std::array{*drive.seekStatus, drive.cylinder}, false);
                drive.seekStatus.reset();
                return;
            }
        }
        result(std::array<std::uint8_t, 1>{0x80}, false);
        return;
    }
    if (code == 3) {
        stepNs_ = (16 - (command_[1] >> 4)) * 1'000'000;
        nonDma_ = (command_[2] & 1) != 0;
        phase_ = Phase::idle;
        return;
    }
    unit_ = command_[1] & 3;
    head_ = (command_[1] >> 2) & 1;
    auto& drive = drives_[unit_];
    if (code == 4) {
        const auto st3 = (head_ << 2) | unit_ | (connected(unit_) ? 8 | (drive.cylinder == 0 ? 0x10 : 0) : 0)
            | (ready(unit_) ? 0x20 : 0) | ((drive.image && drive.image->writeProtected()) ? 0x40 : 0);
        result(std::array{static_cast<std::uint8_t>(st3)}, false);
    } else if (code == 7 || code == 0x0f) {
        unsigned status = seekEnd | unit_ | (head_ << 2);
        if (connected(unit_)) {
            const auto target = static_cast<std::uint8_t>(code == 7 ? 0 : command_[2]);
            if (target != drive.cylinder && drive.image && ready(unit_)) activity_ |= 1u << unit_;
            drive.seekTime = timingWaits_ && ready(unit_) && drive.image && drive.image->raw2Hd()
                ? stepNs_ * static_cast<unsigned>(std::abs(int(target) - drive.cylinder)) : 0;
            if (drive.seekTime) {
                drive.seekTarget = target;
                drive.seekResult = static_cast<std::uint8_t>(status);
                phase_ = Phase::idle;
                return;
            }
            drive.cylinder = target;
            drive.nextId = 0;
            if (!ready(unit_)) status |= abnormal | notReady;
        } else {
            // IOCS probes the Track 0 signal with forced READY enabled.
            status |= abnormal | (forcedReady_ ? equipmentCheck : notReady);
        }
        drive.seekStatus = static_cast<std::uint8_t>(status);
        phase_ = Phase::idle;
    } else if (code == 0x0a) {
        id_ = {drive.cylinder, static_cast<std::uint8_t>(head_), 0, 0};
        if (!ready(unit_)) {
            finish(abnormal | notReady);
            return;
        }
        if (!drive.image) {
            finish(abnormal, 4);
            return;
        }
        if (timingWaits_ && drive.motor && drive.image->raw2Hd() && drive.cylinder < FloppyImage::cylinders) {
            const auto position = static_cast<unsigned>((timeNs_ - drive.rotationStart) % revolutionNs);
            const auto next = position <= firstIdNs ? 0
                : ((position - firstIdNs + sectorPitchNs - 1) / sectorPitchNs) % FloppyImage::sectorsPerTrack;
            id_ = *drive.image->id(drive.cylinder, head_, next);
            activity_ |= 1u << unit_;
            phase_ = Phase::readId;
            byteTime_ = timeUntilId(position, next) + idNs;
            return;
        }
        auto next = drive.image->id(drive.cylinder, head_, drive.nextId);
        if (!next) {
            drive.nextId = 0;
            next = drive.image->id(drive.cylinder, head_, 0);
        }
        if (!next) {
            finish(abnormal, 4);
            return;
        }
        id_ = *next;
        activity_ |= 1u << unit_;
        ++drive.nextId;
        finish(0);
    } else if (code == 5 || code == 6) {
        id_ = {command_[2], command_[3], command_[4], command_[5]};
        phase_ = code == 6 ? Phase::read : Phase::write;
        beginSector();
    } else if (code == 0x0d) {
        beginFormat();
    } else {
        result(std::array<std::uint8_t, 1>{0x80}, false);
    }
}

void X68000Fdc::beginFormat()
{
    const auto& drive = drives_[unit_];
    id_ = {drive.cylinder, static_cast<std::uint8_t>(head_), 0, command_[2]};
    if (!ready(unit_) || !drive.image) {
        finish(abnormal | notReady);
    } else if (drive.image->writeProtected()) {
        finish(abnormal, writeProtected);
    } else if (!drive.image->raw2Hd() || !(command_[0] & 0x40)
        || command_[2] != sectorSizeCode || command_[3] != FloppyImage::sectorsPerTrack
        || drive.cylinder > FloppyImage::cylinders
        || (drive.cylinder == FloppyImage::cylinders && head_ != 0)) {
        finish(abnormal | equipmentCheck);
    } else {
        phase_ = Phase::format;
        activity_ |= 1u << unit_;
        dataIndex_ = 0;
        byteReady_ = boundary_ = false;
        byteTime_ = byteNs;
    }
}

void X68000Fdc::completeFormat()
{
    auto& drive = drives_[unit_];
    unsigned records = 0;
    for (unsigned i = 0; i < formatIdBytes; i += 4) {
        id_ = {writeBuffer_[i], writeBuffer_[i + 1], writeBuffer_[i + 2], writeBuffer_[i + 3]};
        if (id_.cylinder != drive.cylinder || id_.head != head_ || id_.sizeCode != sectorSizeCode
            || id_.record == 0 || id_.record > FloppyImage::sectorsPerTrack
            || (records & (1u << id_.record))) {
            finish(abnormal | equipmentCheck);
            return;
        }
        records |= 1u << id_.record;
    }
    if (!ready(unit_)) {
        finish(abnormal | notReady);
        return;
    }
    // FORMAT.X v2.20 may also format cylinder 77/head 0, beyond the raw image.
    if (drive.cylinder < FloppyImage::cylinders) {
        drive.image->fillRawTrack(drive.cylinder, head_, command_[5]);
        drive.nextId = 0;
    }
    finish(0);
}

void X68000Fdc::beginSector(bool continuing)
{
    auto& drive = drives_[unit_];
    if (!ready(unit_)) {
        finish(abnormal | notReady);
        return;
    }
    if (!drive.image) {
        finish(abnormal, 4);
        return;
    }
    if (phase_ == Phase::write && drive.image->writeProtected()) {
        finish(abnormal, writeProtected);
        return;
    }
    if (id_.cylinder != drive.cylinder || id_.head != head_ || id_.record > command_[6]) {
        finish(abnormal, 4, id_.cylinder != drive.cylinder ? 0x10 : 0);
        return;
    }
    for (unsigned i = 0; const auto candidate = drive.image->id(drive.cylinder, head_, i); ++i) {
        if (*candidate == id_) {
            sectorIndex_ = i;
            sector_ = drive.image->read(drive.cylinder, head_, i);
            if (id_.sizeCode > 3 || sector_.size() != (128u << id_.sizeCode)) {
                break;
            }
            activity_ |= 1u << unit_;
            dataIndex_ = 0;
            boundary_ = byteReady_ = false;
            byteTime_ = continuing ? 0 : byteNs;
            if (timingWaits_ && drive.motor && drive.image->raw2Hd()) {
                const auto position = static_cast<unsigned>((timeNs_ - drive.rotationStart) % revolutionNs);
                byteTime_ = timeUntilId(position, i) + idToFirstByteNs;
            }
            return;
        }
    }
    finish(abnormal, 4);
}

void X68000Fdc::endByte()
{
    byteReady_ = false;
    byteTime_ = byteNs;
    ++dataIndex_;
    if (phase_ == Phase::format) {
        if (dataIndex_ == formatIdBytes) completeFormat();
        return;
    }
    if (dataIndex_ == sector_.size()) {
        if (phase_ == Phase::write) {
            auto& drive = drives_[unit_];
            drive.image->write(drive.cylinder, head_, sectorIndex_, std::span(writeBuffer_).first(dataIndex_));
        }
        boundary_ = true;
    }
}

bool X68000Fdc::nextSector()
{
    if (id_.record < command_[6]) {
        ++id_.record;
        return true;
    }
    if ((command_[0] & 0x80) && head_ == 0) {
        id_.record = 1;
        id_.head = 1;
        head_ = 1;
        return true;
    }
    return false;
}

void X68000Fdc::result(std::span<const std::uint8_t> data, bool interrupt)
{
    std::ranges::copy(data, result_.begin());
    resultIndex_ = 0;
    resultCount_ = static_cast<unsigned>(data.size());
    phase_ = Phase::result;
    resultIrq_ = interrupt;
    byteTime_ = 0;
    boundary_ = byteReady_ = false;
    sector_ = {};
}

void X68000Fdc::finish(std::uint8_t st0, std::uint8_t st1, std::uint8_t st2)
{
    result(std::array{static_cast<std::uint8_t>(st0 | (head_ << 2) | unit_), st1, st2,
        id_.cylinder, id_.head, id_.record, id_.sizeCode}, true);
}

void X68000Fdc::terminalCount()
{
    if (phase_ == Phase::format) {
        finish(abnormal, overrun);
    } else if (transferring()) {
        finish(0);
    }
}

void X68000Fdc::advance(std::uint32_t ns)
{
    while (ns) {
        const auto deadline = nextEvent();
        const auto interval = std::min(ns, deadline.value_or(ns));
        advance(interval, deadline);
        ns -= interval;
    }
}

void X68000Fdc::advance(std::uint32_t ns, std::optional<std::uint32_t> deadline)
{
    // The machine has already limited this interval to the controller deadline.
    // Keep rotation time running even with no transfer or seek scheduled.
    assert(!deadline || ns <= *deadline);
    timeNs_ += ns;
    if (!deadline) return;
    for (unsigned i = 0; i < connectedDrives_; ++i) {
        auto& drive = drives_[i];
        if (drive.seekTime && !(drive.seekTime -= ns)) {
            drive.cylinder = drive.seekTarget;
            drive.nextId = 0;
            drive.seekStatus = static_cast<std::uint8_t>(drive.seekResult
                | (ready(i) ? 0 : abnormal | notReady));
        }
    }
    if (!byteTime_ || (byteTime_ -= ns)) return;
    if (phase_ == Phase::readId) {
        finish(ready(unit_) ? 0 : abnormal | notReady);
        return;
    }
    if (byteReady_) {
        finish(abnormal, overrun);
        return;
    }
    if (boundary_) {
        if (!nextSector()) {
            finish(abnormal, 0x80);
            return;
        }
        beginSector(true);
        if (!transferring() || byteTime_) return;
    }
    byteReady_ = true;
    byteTime_ = byteNs;
}

std::optional<std::uint32_t> X68000Fdc::nextEvent() const
{
    auto next = byteTime_;
    for (unsigned i = 0; i < connectedDrives_; ++i) {
        const auto seek = drives_[i].seekTime;
        if (seek && (!next || seek < next)) next = seek;
    }
    return next ? std::optional{next} : std::nullopt;
}

}
