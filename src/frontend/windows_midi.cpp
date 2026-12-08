#include "frontend/windows_midi.h"

#include <chrono>
#include <stdexcept>

namespace ace68k {

std::vector<std::vector<std::uint8_t>> MidiMessages::append(std::span<const std::uint8_t> bytes)
{
    std::vector<std::vector<std::uint8_t>> messages;
    for (const auto byte : bytes) {
        if (byte >= 0xf8) {
            messages.push_back({byte});
            continue;
        }
        if (!pending_.empty() && pending_.front() == 0xf0) {
            if (byte == 0xf7 || byte < 0x80) {
                pending_.push_back(byte);
                if (byte == 0xf7) {
                    messages.push_back(std::move(pending_));
                    pending_.clear();
                }
                continue;
            }
        }
        if (byte >= 0x80) {
            pending_.assign(1, byte);
            running_ = byte < 0xf0 ? byte : 0;
            if (byte == 0xf0) continue;
            if (running_) {
                length_ = (byte & 0xe0) == 0xc0 ? 2 : 3;
            } else {
                length_ = byte == 0xf2 ? 3 : (byte == 0xf1 || byte == 0xf3) ? 2 : 1;
            }
        } else {
            if (pending_.empty()) {
                if (!running_) continue;
                pending_.push_back(running_);
            }
            pending_.push_back(byte);
        }
        if (pending_.size() == length_) {
            messages.push_back(std::move(pending_));
            pending_.clear();
        }
    }
    return messages;
}

std::vector<WindowsMidiOutput::Port> WindowsMidiOutput::ports()
{
    std::vector<Port> result;
    const auto count = midiOutGetNumDevs();
    for (unsigned id = 0; id < count; ++id) {
        MIDIOUTCAPSW caps{};
        if (midiOutGetDevCapsW(id, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            result.push_back({id, caps.szPname});
        }
    }
    return result;
}

WindowsMidiOutput::WindowsMidiOutput(unsigned id)
{
    const auto status = midiOutOpen(&handle_, id, 0, 0, CALLBACK_NULL);
    if (status != MMSYSERR_NOERROR) {
        throw std::runtime_error("Cannot open the selected MIDI output (WinMM " + std::to_string(status) + ").");
    }
    try {
        thread_ = std::thread([this] { run(); });
    } catch (...) {
        midiOutClose(handle_);
        throw;
    }
}

WindowsMidiOutput::~WindowsMidiOutput()
{
    {
        std::lock_guard lock(mutex_);
        closing_ = true;
        queue_.clear();
    }
    changed_.notify_one();
    thread_.join();
}

void WindowsMidiOutput::silence(bool resetParser)
{
    if (resetParser) parser_ = {};
    {
        std::lock_guard lock(mutex_);
        queue_.clear();
        reset_ = true;
    }
    changed_.notify_one();
}

void WindowsMidiOutput::submit(std::span<const std::uint8_t> bytes, bool audible)
{
    if (bytes.empty()) return;
    auto messages = parser_.append(bytes);
    if (!audible || messages.empty()) return;
    {
        std::lock_guard lock(mutex_);
        for (auto& message : messages) queue_.push_back(std::move(message));
    }
    changed_.notify_one();
}

unsigned WindowsMidiOutput::takeError()
{
    std::lock_guard lock(mutex_);
    const auto error = error_;
    error_ = 0;
    return error;
}

void WindowsMidiOutput::run()
{
    for (;;) {
        std::vector<std::uint8_t> message;
        bool reset = false;
        {
            std::unique_lock lock(mutex_);
            changed_.wait(lock, [this] { return closing_ || reset_ || !queue_.empty(); });
            if (closing_) break;
            if (reset_) {
                reset_ = false;
                reset = true;
            } else {
                message = std::move(queue_.front());
                queue_.pop_front();
            }
        }
        const auto status = reset ? midiOutReset(handle_) : send(message);
        if (status != MMSYSERR_NOERROR) {
            std::lock_guard lock(mutex_);
            error_ = status;
        }
    }
    midiOutReset(handle_);
    midiOutClose(handle_);
}

MMRESULT WindowsMidiOutput::send(std::vector<std::uint8_t>& message)
{
    if (message.front() != 0xf0) {
        DWORD data = 0;
        for (unsigned i = 0; i < message.size(); ++i) data |= DWORD{message[i]} << (8 * i);
        return midiOutShortMsg(handle_, data);
    }

    MIDIHDR header{};
    header.lpData = reinterpret_cast<LPSTR>(message.data());
    header.dwBufferLength = static_cast<DWORD>(message.size());
    const auto prepared = midiOutPrepareHeader(handle_, &header, sizeof(header));
    if (prepared != MMSYSERR_NOERROR) return prepared;
    const auto sent = midiOutLongMsg(handle_, &header, sizeof(header));
    MMRESULT released;
    while ((released = midiOutUnprepareHeader(handle_, &header, sizeof(header))) == MIDIERR_STILLPLAYING) {
        std::unique_lock lock(mutex_);
        if (changed_.wait_for(lock, std::chrono::milliseconds(2), [this] { return closing_ || reset_; })) {
            lock.unlock();
            midiOutReset(handle_);
        }
    }
    return sent != MMSYSERR_NOERROR ? sent : released;
}

}
