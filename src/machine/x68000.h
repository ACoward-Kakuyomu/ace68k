#pragma once

#include "machine/x68000_audio.h"
#include "machine/x68000_dma.h"
#include "machine/x68000_fdc.h"
#include "machine/x68000_hard_disk.h"
#include "machine/x68000_mfp.h"
#include "machine/x68000_midi.h"
#include "machine/x68000_scc.h"
#include "machine/x68000_system_io.h"
#include "machine/x68000_video.h"
#ifdef _WIN32
#include "machine/windrv_share.h"
#endif

#include <vector>

namespace ace68k {

enum class X68000CpuMode { mhz10, mhz16 };

struct X68000Config {
    unsigned ramMiB{2};
    X68000CpuMode cpuMode{X68000CpuMode::mhz10};
    bool audioFiltering{};
    unsigned floppyDrives{X68000Fdc::minDrives};
    bool deviceWaits{true};
    std::filesystem::path sharedFolder;
    bool sharedFolderWritable{};
};

struct X68000Roms {
    static constexpr std::size_t iplSize = 128 * 1024;
    static constexpr std::size_t cgromSize = 768 * 1024;
    static constexpr std::size_t scsiRomSize = 8 * 1024;

    std::vector<std::uint8_t> ipl;
    std::vector<std::uint8_t> cgrom;
    std::vector<std::uint8_t> scsiInternal;
    std::vector<std::uint8_t> scsiExternal;
};

struct X68000BusFault {
    std::uint32_t address;
    AccessWidth width;
    FunctionCode function;
    bool write;
};

class X68000Bus final : public CpuBus {
public:
    explicit X68000Bus(X68000Roms roms, const X68000PowerState& power = {}, X68000Config config = {});

    void beginReset();
    void resetDevices() override;
    std::optional<std::uint8_t> acknowledgeInterrupt(unsigned level) override;
    unsigned interruptLevel() const;
    std::optional<std::uint16_t> read(std::uint32_t address, AccessWidth width, FunctionCode function) override;
    bool write(std::uint32_t address, AccessWidth width, FunctionCode function, std::uint16_t value) override;
    std::optional<std::uint16_t> peek(std::uint32_t address, AccessWidth width, FunctionCode function) const;
    const std::optional<X68000BusFault>& fault() const { return fault_; }
    void clearFault() { fault_.reset(); }
    const X68000Video& video() const { return video_; }
    void captureAudio(bool enabled) { audio_.capture(enabled); }
    void setAudioFiltering(bool enabled) { audio_.setAudioFiltering(enabled); }
    void setDeviceWaits(bool enabled);
    std::vector<X68000AudioSample> takeAudio() { return audio_.takeSamples(); }
    void setMidiEnabled(bool enabled);
    std::vector<std::uint8_t> takeMidi() { return midi_.takeOutput(); }
    const X68000Sram& sram() const { return system_.sram(); }
    bool mountFloppy(unsigned drive, FloppyImage image, bool deferGuestEject = false);
    bool takeFloppyEjectRequest(unsigned drive) { return fdc_.takeGuestEjectRequest(drive); }
    bool ejectFloppy(unsigned drive);
    std::span<const std::uint8_t> floppyImage(unsigned drive) const { return fdc_.image(drive); }
    bool mountHardDisk(X68000DiskInterface interface, std::vector<std::uint8_t> bytes, bool writeProtected, unsigned id = 0);
    bool mountHardDiskFile(X68000DiskInterface interface, const std::filesystem::path& path, bool writeProtected, unsigned id = 0);
    std::span<const std::uint8_t> hardDiskImage() const { return hardDisk_.image(); }
    static constexpr unsigned hardDiskActivityBit = 1u << X68000Fdc::maxDrives;
    // Consume brief accesses and report operations that are still in progress.
    unsigned takeDiskActivity()
    {
        return fdc_.takeActivity() | (hardDisk_.takeActivity() ? hardDiskActivityBit : 0);
    }
#ifdef _WIN32
    bool takeWindrvActivity()
    {
        if (!windrvActivity_) return false;
        windrvActivity_ = false;
        return true;
    }
#endif

private:
    friend class X68000;

    std::optional<std::uint16_t> peekRam(std::uint32_t address, AccessWidth width, FunctionCode function) const;
    std::optional<std::uint16_t> peekPeripheral(std::uint32_t address, AccessWidth width) const;
    bool writePeripheral(std::uint32_t address, AccessWidth width, std::uint16_t value);
    void executeWindrv();
    void addVramWait(std::uint32_t address);
    void advanceCpuPhase(std::uint32_t offset);
    unsigned finishCpuStep(std::uint32_t elapsed, std::uint32_t interruptTail);
    void syncVideoPins();
    void syncDiskInterrupts();
    void serviceDiskDma();
    void serviceAudioDma();
    std::optional<unsigned> hardDiskRegister(std::uint32_t address) const;
    bool hardDmaRequested() const;
    unsigned advance(std::uint32_t ns, std::uint32_t interruptTail = 0);
    std::uint32_t nextEvent() const;

    X68000Roms roms_;
    std::vector<std::uint8_t> ram_;
    X68000Video video_;
    X68000Mfp mfp_;
    X68000Scc scc_;
    X68000SystemIo system_;
    X68000Dma dma_;
    X68000Fdc fdc_;
    X68000HardDisk hardDisk_;
    X68000Audio audio_;
    X68000Midi midi_;
    bool midiEnabled_{};
    CpuState* windrvCpu_{};
#ifdef _WIN32
    std::optional<WindrvShare> share_;
    bool windrvActivity_{};
#endif
    unsigned iocEnable_{};
    unsigned iocVector_{};
    unsigned iocSignals_{};
    unsigned iocPending_{};
    unsigned hardDmaRemainder_{};
    X68000CpuMode cpuMode_{};
    bool overlay_{};
    std::uint32_t supervisorEnd_{};
    std::optional<X68000BusFault> fault_;
    bool deviceWaits_{};
    std::optional<std::uint32_t> cpuBusWaitNs_;
    std::uint32_t cpuCycleNs_{};
    std::uint32_t cpuTransferNs_{};
    std::uint32_t cpuPhaseNs_{};
};

class X68000 {
public:
    explicit X68000(X68000Roms roms, const X68000PowerState& power = {}, X68000Config config = {});
    X68000(const X68000&) = delete;
    X68000& operator=(const X68000&) = delete;

    void reset();
    void setCpuMode(X68000CpuMode mode) { bus_.cpuMode_ = mode; }
    StepResult step();
    void key(std::uint8_t scanCode, bool pressed);
    void mouse(int dx, int dy, bool left, bool right);
    void joystick(unsigned port, std::uint8_t pressed);
    const CpuState& cpuState() const { return cpu_.state(); }
    X68000Bus& bus() { return bus_; }
    std::uint64_t cycles() const { return cycles_; }
    std::uint64_t nanoseconds() const { return nanoseconds_; }

private:
    X68000Bus bus_;
    M68000 cpu_;
    std::uint64_t cycles_{};
    std::uint64_t nanoseconds_{};
};

}
