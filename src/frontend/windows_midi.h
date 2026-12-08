#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>
#include <mmsystem.h>

namespace ace68k {

class MidiMessages {
public:
    std::vector<std::vector<std::uint8_t>> append(std::span<const std::uint8_t> bytes);

private:
    std::vector<std::uint8_t> pending_;
    std::uint8_t running_{};
    std::size_t length_{};
};

class WindowsMidiOutput {
public:
    struct Port { unsigned id; std::wstring name; };
    static std::vector<Port> ports();

    explicit WindowsMidiOutput(unsigned id);
    ~WindowsMidiOutput();
    void submit(std::span<const std::uint8_t> bytes, bool audible);
    void silence(bool resetParser);
    unsigned takeError();

private:
    void run();
    MMRESULT send(std::vector<std::uint8_t>& message);

    HMIDIOUT handle_{};
    MidiMessages parser_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<std::vector<std::uint8_t>> queue_;
    bool reset_{};
    bool closing_{};
    unsigned error_{};
    std::thread thread_;
};

}
