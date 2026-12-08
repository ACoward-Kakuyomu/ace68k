#define NOMINMAX
#include <windows.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <mmdeviceapi.h>
#include <wrl.h>
#include <wrl/wrappers/corewrappers.h>

#include "wasapi_pcm.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {

using ace68k::WasapiPcm;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::Event;

void check(HRESULT result, const char* action)
{
    if (FAILED(result))
        throw std::runtime_error(std::string(action) + " failed (HRESULT " + std::to_string(result) + ")");
}

class Activation final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
    IActivateAudioInterfaceCompletionHandler, Microsoft::WRL::FtmBase> {
public:
    Event completed{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    HRESULT result{E_FAIL};
    ComPtr<IUnknown> audio;

    IFACEMETHOD(ActivateCompleted)(IActivateAudioInterfaceAsyncOperation* operation) override
    {
        const auto status = operation->GetActivateResult(&result, audio.GetAddressOf());
        if (FAILED(status))
            result = status;
        SetEvent(completed.Get());
        return S_OK;
    }
};

int record(DWORD pid, unsigned long seconds, const std::filesystem::path& outputPath)
{
    AUDIOCLIENT_ACTIVATION_PARAMS params{};
    params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    params.ProcessLoopbackParams.TargetProcessId = pid;
    params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT property{};
    property.vt = VT_BLOB;
    property.blob.cbSize = sizeof(params);
    property.blob.pBlobData = reinterpret_cast<BYTE*>(&params);
    const auto activation = Microsoft::WRL::Make<Activation>();
    if (!activation || !activation->completed.IsValid())
        throw std::runtime_error("Cannot create the activation event");
    ComPtr<IActivateAudioInterfaceAsyncOperation> operation;
    check(ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient),
        &property, activation.Get(), operation.GetAddressOf()), "Activate process loopback");
    if (WaitForSingleObject(activation->completed.Get(), 5000) != WAIT_OBJECT_0)
        throw std::runtime_error("Process loopback activation did not complete");
    check(activation->result, "Process loopback activation");

    const Event samplesReady{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    if (!samplesReady.IsValid())
        throw std::runtime_error("Cannot create the capture event");
    ComPtr<IAudioClient> client;
    check(activation->audio.As(&client), "Audio client");
    const WAVEFORMATEX format{WAVE_FORMAT_PCM, 2, WasapiPcm::sampleRate,
        WasapiPcm::sampleRate * WasapiPcm::frameBytes, WasapiPcm::frameBytes, 16, 0};
    check(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
        AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
        200000, 0, &format, nullptr), "Initialize");
    check(client->SetEventHandle(samplesReady.Get()), "SetEventHandle");
    ComPtr<IAudioCaptureClient> capture;
    check(client->GetService(IID_PPV_ARGS(capture.GetAddressOf())), "GetService");

    std::ofstream pcm(outputPath, std::ios::binary);
    auto packetPath = outputPath;
    packetPath += L".packets";
    std::ofstream packets(packetPath);
    if (!pcm || !packets)
        throw std::runtime_error("Cannot open the PCM and packet log files");
    packets << "start_frame frames device_position qpc_100ns flags padding_frames\n";
    WasapiPcm timeline(pcm);
    std::uint64_t totalPadding = 0;
    std::uint64_t discontinuities = 0;
    std::uint64_t timestampErrors = 0;
    check(client->Start(), "Start");
    const auto start = GetTickCount64();
    while (GetTickCount64() - start < seconds * 1000ULL) {
        if (WaitForSingleObject(samplesReady.Get(), 100) == WAIT_FAILED)
            throw std::runtime_error("Capture event wait failed");
        for (;;) {
            UINT32 ready = 0;
            check(capture->GetNextPacketSize(&ready), "GetNextPacketSize");
            if (!ready)
                break;

            BYTE* bytes = nullptr;
            DWORD flags = 0;
            UINT32 count = 0;
            UINT64 devicePosition = 0, qpc = 0;
            const auto status = capture->GetBuffer(&bytes, &count, &flags, &devicePosition, &qpc);
            check(status, "GetBuffer");
            if (status == AUDCLNT_S_BUFFER_EMPTY)
                break;

            const bool timestampError = (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) != 0;
            timestampErrors += timestampError;
            discontinuities += (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0;
            const auto* data = (flags & AUDCLNT_BUFFERFLAGS_SILENT) ? nullptr
                             : reinterpret_cast<const char*>(bytes);
            const auto padding = timeline.append(data, count,
                timestampError ? std::nullopt : std::optional<std::uint64_t>{qpc});
            totalPadding += padding;
            packets << timeline.frames() - count << ' ' << count << ' ' << devicePosition
                    << ' ' << qpc << ' ' << flags << ' ' << padding << '\n';
            check(capture->ReleaseBuffer(count), "ReleaseBuffer");
            if (!pcm || !packets)
                throw std::runtime_error("Cannot write the PCM or packet log");
        }
    }
    check(client->Stop(), "Stop");
    pcm.close();
    packets.close();
    if (!pcm || !packets)
        throw std::runtime_error("Cannot finish writing the PCM or packet log");
    std::cout << "frames=" << timeline.frames() << " padded_frames=" << totalPadding
              << " discontinuities=" << discontinuities << " timestamp_errors=" << timestampErrors << '\n';
    return timeline.frames() ? 0 : 1;
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc != 4) {
        std::cerr << "Usage: ace68k_wasapi_capture <PID> <seconds> <output.pcm>\n";
        return 2;
    }
    try {
        std::size_t pidLength = 0, secondsLength = 0;
        const std::wstring pidText(argv[1]), secondsText(argv[2]);
        const auto pid = std::stoul(pidText, &pidLength);
        const auto seconds = std::stoul(secondsText, &secondsLength);
        if (!pid || !seconds || pidLength != pidText.size() || secondsLength != secondsText.size() ||
            pidText.find_first_not_of(L"0123456789") != std::wstring::npos ||
            secondsText.find_first_not_of(L"0123456789") != std::wstring::npos)
            throw std::invalid_argument("PID and seconds must be positive integers");

        check(CoInitializeEx(nullptr, COINIT_MULTITHREADED), "CoInitializeEx");
        struct ComScope { ~ComScope() { CoUninitialize(); } } comScope;
        return record(pid, seconds, argv[3]);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
