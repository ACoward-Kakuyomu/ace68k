#include "machine/x68000_hard_disk.h"

#include <algorithm>
#include <bit>
#include <string_view>
#include <utility>

namespace ace68k {
namespace {

constexpr unsigned bdid = 0, sctl = 1, scmd = 2, ints = 4, psns = 5, ssts = 6, pctl = 8;
constexpr unsigned dreg = 10, temp = 11, tch = 12, tcl = 14;
constexpr unsigned complete = 0x10, disconnected = 0x20, timeout = 4, service = 8;
constexpr unsigned invalidCommand = 0x20, invalidAddress = 0x21, writeProtected = 0x27;
constexpr unsigned readFailure = 0x11, writeFailure = 0x0c;
constexpr unsigned sasiTrackSectors = 33;

}

bool X68000HardDisk::canMount(X68000DiskInterface interface, unsigned id) const
{
    return id < hardDiskTargetCount(interface) && (interface_ == interface
        || std::ranges::none_of(targets_, [](const Target& target) { return target.bytes != 0; }));
}

bool X68000HardDisk::mount(X68000DiskInterface interface, std::vector<std::uint8_t> bytes, bool writeProtected, unsigned id)
{
    if (!canMount(interface, id) || bytes.empty() || bytes.size() % hardDiskSectorSize(interface)
        || bytes.size() > maxHardDiskBytes(interface)) {
        return false;
    }
    interface_ = interface;
    const auto length = bytes.size();
    targets_[id] = Target{std::move(bytes), {}, length, writeProtected};
    reset();
    return true;
}

bool X68000HardDisk::mountFile(X68000DiskInterface interface, const std::filesystem::path& path, bool writeProtected, unsigned id)
{
    if (!canMount(interface, id)) return false;
    auto mode = std::ios::in | std::ios::binary | std::ios::ate;
    if (!writeProtected) mode |= std::ios::out;
    std::fstream file(path, mode);
    const auto length = static_cast<std::streamoff>(file.tellg());
    if (length <= 0 || length % hardDiskSectorSize(interface)
        || static_cast<std::uint64_t>(length) > maxHardDiskBytes(interface)) {
        return false;
    }
    interface_ = interface;
    targets_[id] = Target{{}, std::move(file), static_cast<std::uint64_t>(length), writeProtected};
    reset();
    return true;
}

bool X68000HardDisk::readSector()
{
    const auto offset = diskOffset_ + position_;
    auto& disk = target();
    if (!disk.file.is_open()) {
        std::copy_n(disk.image.data() + offset, sectorSize(), sector_.begin());
        return true;
    }
    disk.file.clear();
    return static_cast<bool>(disk.file.seekg(static_cast<std::streamoff>(offset))
        .read(reinterpret_cast<char*>(sector_.data()), sectorSize()));
}

bool X68000HardDisk::writeDisk(std::uint64_t offset, std::span<const std::uint8_t> bytes)
{
    auto& disk = target();
    if (!disk.file.is_open()) {
        std::ranges::copy(bytes, disk.image.data() + offset);
        return true;
    }
    disk.file.clear();
    return static_cast<bool>(disk.file.seekp(static_cast<std::streamoff>(offset))
        .write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())).flush());
}

void X68000HardDisk::format(std::uint64_t offset, std::uint64_t length)
{
    if (target().writeProtected) {
        finish(writeProtected);
        return;
    }
    activity_ |= length != 0;
    static constexpr std::array<std::uint8_t, 64 * 1024> zeros{};
    while (length) {
        const auto count = std::min<std::uint64_t>(length, zeros.size());
        if (!writeDisk(offset, std::span(zeros).first(static_cast<std::size_t>(count)))) {
            finish(writeFailure);
            return;
        }
        offset += count;
        length -= count;
    }
    finish();
}

void X68000HardDisk::clearBus()
{
    phase_ = Phase::free;
    commandBytes_ = 0;
    position_ = length_ = 0;
    ack_ = transferring_ = attention_ = selectionTimedOut_ = false;
}

void X68000HardDisk::reset()
{
    clearBus();
    for (auto& disk : targets_) disk.sense = 0;
    status_ = 0;
    spc_.fill(0);
    counter_ = 0;
    irq_ = false;
    activity_ = false;
}

bool X68000HardDisk::takeActivity()
{
    const bool started = std::exchange(activity_, false);
    return started || (diskData_ && (phase_ == Phase::dataIn || phase_ == Phase::dataOut));
}

std::uint8_t X68000HardDisk::phaseCode() const
{
    switch (phase_) {
    case Phase::dataIn: return 1;
    case Phase::command: return 2;
    case Phase::status: return 3;
    case Phase::messageOut: return 6;
    case Phase::messageIn: return 7;
    default: return 0;
    }
}

void X68000HardDisk::select(std::uint8_t ids)
{
    const auto id = static_cast<unsigned>(std::countr_zero(ids));
    if (!std::has_single_bit(ids) || id >= hardDiskTargetCount(interface_) || !targets_[id].bytes) {
        if (!sasi()) {
            selectionTimedOut_ = true;
            counter_ = 0;
            interrupt(timeout);
        }
        return;
    }
    selectedId_ = id;
    commandBytes_ = 0;
    if (sasi()) {
        phase_ = Phase::selected;
    } else {
        selectionTimedOut_ = false;
        phase_ = attention_ ? Phase::messageOut : Phase::command;
        interrupt(complete);
    }
}

std::uint8_t X68000HardDisk::inputData() const
{
    switch (phase_) {
    case Phase::dataIn: return diskData_ ? sector_[position_ % sectorSize()] : response_[position_];
    case Phase::status: return status_;
    default: return 0;
    }
}

void X68000HardDisk::nextInput()
{
    switch (phase_) {
    case Phase::dataIn:
        if (++position_ == length_) finish();
        else if (diskData_ && position_ % sectorSize() == 0 && !readSector()) finish(readFailure);
        break;
    case Phase::status: phase_ = Phase::messageIn; break;
    case Phase::messageIn:
        clearBus();
        if (sasi()) irq_ = true;
        else interrupt(disconnected);
        break;
    default: break;
    }
}

void X68000HardDisk::outputData(std::uint8_t data)
{
    switch (phase_) {
    case Phase::messageOut: phase_ = Phase::command; break;
    case Phase::command:
        command_[commandBytes_++] = data;
        if (commandBytes_ == (sasi() || command_[0] < 0x20 ? 6u : command_[0] < 0x60 ? 10u : 12u)) {
            execute();
        }
        break;
    case Phase::dataOut: {
        if (!diskData_) {
            // ASSIGN DRIVE supplies the geometry used by the initiator.
            if (++position_ == length_) finish();
            break;
        }
        const auto offset = position_ % sectorSize();
        sector_[offset] = data;
        ++position_;
        if (offset + 1 == sectorSize()
            && !writeDisk(diskOffset_ + position_ - sectorSize(), std::span(sector_).first(sectorSize()))) {
            finish(writeFailure);
            break;
        }
        if (position_ == length_) finish();
        break;
    }
    default: break;
    }
}

void X68000HardDisk::finish(std::uint8_t sense)
{
    status_ = sense ? 2 : 0;
    if (sense) target().sense = sense;
    phase_ = Phase::status;
}

void X68000HardDisk::response(unsigned bytes)
{
    if (!bytes) {
        finish();
        return;
    }
    position_ = 0;
    length_ = bytes;
    diskData_ = false;
    phase_ = Phase::dataIn;
}

void X68000HardDisk::execute()
{
    const auto op = command_[0];
    auto& disk = target();
    const auto blocks = disk.bytes / sectorSize();
    const auto shortLba = ((command_[1] & 31u) << 16) | (command_[2] << 8) | command_[3];
    if ((command_[1] & 0xe0) && op != 3 && op != 0x12) {
        finish(0x25);
        return;
    }
    response_.fill(0);
    switch (op) {
    case 0: case 1: case 0x1b: case 0x1e: finish(); return;
    case 3: {
        const auto sense = std::exchange(disk.sense, 0);
        if (sasi() || command_[4] <= 4) {
            response_[0] = sense;
            response(sasi() || command_[4] == 0 ? 4u : command_[4]);
        } else {
            response_[0] = 0x70;
            response_[2] = sense == writeProtected ? 7 : sense == readFailure || sense == writeFailure ? 3 : sense ? 5 : 0;
            response_[7] = 10;
            response_[12] = sense;
            response(std::min<unsigned>(18, command_[4]));
        }
        return;
    }
    case 4:
        if (!sasi() && (command_[1] & 0x10)) break;
        format(0, disk.bytes);
        return;
    case 6:
        if (!sasi()) break;
        if (shortLba % sasiTrackSectors || shortLba + sasiTrackSectors > blocks) finish(invalidAddress);
        else format(std::uint64_t{shortLba} * sectorSize(), sasiTrackSectors * sectorSize());
        return;
    case 0x12:
        if (!sasi()) {
            response_[0] = (command_[1] & 0xe0) ? 0x7f : 0;
            response_[2] = 1;
            response_[4] = 31;
            constexpr std::string_view name = "ACE68K  VIRTUAL DISK    1.0 ";
            std::ranges::copy(name, response_.begin() + 8);
            response(std::min<unsigned>(response_.size(), command_[4]));
            return;
        }
        break;
    case 0x1a:
        if (!sasi()) {
            response_[0] = 11;
            response_[2] = disk.writeProtected ? 0x80 : 0;
            response_[3] = 8;
            const auto descriptorBlocks = blocks <= 0xffffff ? blocks : 0;
            response_[5] = static_cast<std::uint8_t>(descriptorBlocks >> 16);
            response_[6] = static_cast<std::uint8_t>(descriptorBlocks >> 8);
            response_[7] = static_cast<std::uint8_t>(descriptorBlocks);
            response_[10] = 2;
            response(std::min<unsigned>(12, command_[4]));
            return;
        }
        break;
    case 0x25:
        if (!sasi()) {
            for (unsigned i = 0; i < 4; ++i) {
                response_[i] = static_cast<std::uint8_t>((blocks - 1) >> (24 - 8 * i));
            }
            response_[6] = 2;
            response(8);
            return;
        }
        break;
    case 0xc2:
        if (sasi()) {
            position_ = 0;
            length_ = 10;
            diskData_ = false;
            phase_ = Phase::dataOut;
            return;
        }
        break;
    case 8: case 0x0a: case 0x0b: case 0x28: case 0x2a: {
        const bool longCdb = (op & 0x20) != 0;
        if (longCdb && sasi()) break;
        const std::uint32_t lba = longCdb
            ? (std::uint32_t{command_[2]} << 24) | (command_[3] << 16) | (command_[4] << 8) | command_[5]
            : shortLba;
        const unsigned count = longCdb ? (command_[7] << 8) | command_[8]
            : command_[4] ? command_[4] : 256;
        if (longCdb && !count) {
            finish();
        } else if (lba >= blocks || (op != 0x0b && count > blocks - lba)) {
            finish(invalidAddress);
        } else if (op == 0x0b) {
            activity_ = true;
            finish();
        } else {
            const bool writing = op == 0x0a || op == 0x2a;
            if (writing && disk.writeProtected) {
                finish(writeProtected);
                return;
            }
            diskOffset_ = std::uint64_t{lba} * sectorSize();
            position_ = 0;
            length_ = std::size_t{count} * sectorSize();
            diskData_ = true;
            activity_ = true;
            phase_ = writing ? Phase::dataOut : Phase::dataIn;
            if (!writing && !readSector()) finish(readFailure);
        }
        return;
    }
    }
    finish(invalidCommand);
}

void X68000HardDisk::interrupt(std::uint8_t flags)
{
    spc_[ints] |= flags;
    irq_ |= (spc_[sctl] & 1) != 0;
}

std::uint8_t X68000HardDisk::acknowledge()
{
    irq_ = false;
    return interface_ == X68000DiskInterface::scsiExternal ? 0xf6 : 0x6c;
}

std::uint8_t X68000HardDisk::peek(unsigned reg) const
{
    if (sasi()) {
        switch (reg) {
        case 0: return inputData();
        case 1:
            if (phase_ == Phase::free) return 0;
            if (phase_ == Phase::selected) return 2;
            return static_cast<std::uint8_t>(3 | (phaseCode() << 2));
        default: return 0xff;
        }
    }
    switch (reg) {
    case psns:
        if (selectionTimedOut_) return 0x10 | (attention_ ? 0x20 : 0);
        if (phase_ == Phase::free) return 0;
        return static_cast<std::uint8_t>(8 | phaseCode() | (attention_ ? 0x20 : 0) | (ack_ ? 0x40 : 0x80));
    case ssts:
        return static_cast<std::uint8_t>((selectionTimedOut_ ? 0xa0 : phase_ == Phase::free ? 0 : 0x80)
            | (transferring_ ? 0x30 : 0)
            | (!counter_ ? 4 : 0) | (!(spc_[pctl] & 1) || !counter_ ? 1 : 0)
            | ((spc_[pctl] & 1) && counter_ >= 8 ? 2 : 0));
    case dreg: return (transferring_ && (phaseCode() & 1)) ? inputData() : spc_[dreg];
    default:
        if (reg >= tch && reg <= tcl) return static_cast<std::uint8_t>(counter_ >> (8 * (tcl - reg)));
        return spc_[reg];
    }
}

void X68000HardDisk::countTransfer(Phase previous)
{
    --counter_;
    if (!counter_ || phase_ != previous) {
        transferring_ = false;
        interrupt(counter_ ? service : complete);
    }
}

void X68000HardDisk::consume(unsigned reg)
{
    if (sasi()) {
        if (reg == 0) nextInput();
    } else if (reg == dreg && transferring_ && counter_ && (phaseCode() & 1)) {
        const auto previous = phase_;
        spc_[dreg] = inputData();
        nextInput();
        countTransfer(previous);
    }
}

void X68000HardDisk::scsiCommand(std::uint8_t data)
{
    if (data & 0x10) {
        clearBus();
        interrupt(1);
        return;
    }
    switch (data & 0xe0) {
    case 0: clearBus(); break;
    case 0x20:
        select(static_cast<std::uint8_t>(spc_[temp] & ~spc_[bdid]));
        break;
    case 0x40: attention_ = false; break;
    case 0x60: attention_ = true; break;
    case 0x80:
        transferring_ = phase_ != Phase::free && counter_ != 0 && (spc_[pctl] & 7) == phaseCode();
        if (!transferring_) interrupt(service);
        break;
    case 0xa0: transferring_ = false; break;
    case 0xc0: ack_ = false; break;
    case 0xe0:
        if (phase_ != Phase::free && !ack_) {
            if (phaseCode() & 1) {
                spc_[temp] = inputData();
                nextInput();
            } else {
                outputData(spc_[temp]);
            }
            ack_ = phase_ != Phase::free;
        }
        break;
    }
}

void X68000HardDisk::write(unsigned reg, std::uint8_t data)
{
    if (sasi()) {
        switch (reg) {
        case 0: outputData(data); break;
        case 1: if (phase_ == Phase::selected) phase_ = Phase::command; break;
        case 2: reset(); break;
        case 3: if (data && phase_ == Phase::free) select(data); break;
        }
        return;
    }
    switch (reg) {
    case bdid: spc_[bdid] = static_cast<std::uint8_t>(1u << (data & 7)); break;
    case sctl:
        if (data & 0x80) reset();
        spc_[sctl] = data;
        if (!(data & 1)) irq_ = false;
        break;
    case scmd: spc_[scmd] = data; scsiCommand(data); break;
    case ints: {
        const bool clearTimeout = selectionTimedOut_ && (spc_[ints] & data & timeout);
        spc_[ints] &= ~data;
        if (!spc_[ints]) irq_ = false;
        if (clearTimeout) {
            if (std::exchange(counter_, 0)) interrupt(timeout);
            else selectionTimedOut_ = false;
        }
        break;
    }
    case dreg:
        spc_[dreg] = data;
        if (transferring_ && counter_ && !(phaseCode() & 1)) {
            const auto previous = phase_;
            outputData(data);
            countTransfer(previous);
        }
        break;
    default:
        if (reg >= tch && reg <= tcl) {
            const unsigned shift = 8 * (tcl - reg);
            counter_ = (counter_ & ~(0xffu << shift)) | (unsigned{data} << shift);
        } else if (reg == pctl || reg == temp || reg == 3) {
            spc_[reg] = data;
        }
        break;
    }
}

bool X68000HardDisk::dmaRequest() const
{
    if (sasi()) return phase_ != Phase::free && phase_ != Phase::selected;
    return transferring_ && !(spc_[scmd] & 4);
}

}
