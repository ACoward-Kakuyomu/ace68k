#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shobjidl.h>
#include <wrl/client.h>
#undef interface
#include <winver.h>

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include "windows_resources.h"
#include "audio_resampler.h"
#include "gamepads.h"
#include "windows_settings.h"
#include "windows_midi.h"
#include "machine/x68000.h"

#include <algorithm>
#include <bitset>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using namespace ace68k;
namespace fs = std::filesystem;

enum class Language { English, Japanese };
enum class Message {
#define ACE68K_UI(id, en, ja) id,
#include "ui_messages.inc"
#undef ACE68K_UI
};

struct UiText {
    const char* utf8[2];
    const wchar_t* utf16[2];
};
constexpr UiText messages[] = {
#define ACE68K_UI(id, en, ja) {{en, ja}, {L##en, L##ja}},
#include "ui_messages.inc"
#undef ACE68K_UI
};

// The language is selected at startup, before any windows or native dialog callbacks.
Language uiLanguage = Language::English;

const char* uiText(Message message)
{
    return messages[static_cast<unsigned>(message)].utf8[static_cast<unsigned>(uiLanguage)];
}

const wchar_t* wide(Message message)
{
    return messages[static_cast<unsigned>(message)].utf16[static_cast<unsigned>(uiLanguage)];
}

Language selectLanguage(std::optional<Language> requested)
{
    // Follow ace88's SDL preferred-locale selection.
    if (requested) return *requested;
    int count = 0;
    auto** locales = SDL_GetPreferredLocales(&count);
    auto result = Language::English;
    for (int i = 0; locales && i < count; ++i) {
        const std::string_view language = locales[i]->language;
        if (language == "en" || language == "ja") {
            result = language == "ja" ? Language::Japanese : Language::English;
            break;
        }
    }
    SDL_free(locales);
    return result;
}

std::wstring utf16(std::string_view value)
{
    if (value.empty()) return {};
    const auto size = static_cast<int>(value.size());
    const auto length = MultiByteToWideChar(CP_UTF8, 0, value.data(), size, nullptr, 0);
    std::wstring result(length, L'\0');
    if (length) MultiByteToWideChar(CP_UTF8, 0, value.data(), size, result.data(), length);
    return result;
}

void localizeDialog(HWND dialog, Message title, std::initializer_list<std::pair<int, Message>> controls)
{
    SetWindowTextW(dialog, wide(title));
    for (const auto& [id, label] : controls) SetDlgItemTextW(dialog, id, wide(label));
}

INT_PTR CALLBACK aboutDialog(HWND dialog, UINT message, WPARAM wparam, LPARAM lparam)
{
    if (message == WM_INITDIALOG) {
        SetWindowTextW(dialog, wide(Message::About));
        SetDlgItemTextW(dialog, ACE68K_ABOUT_DETAILS_ID, reinterpret_cast<const wchar_t*>(lparam));
        return TRUE;
    }
    if (message == WM_CLOSE || (message == WM_COMMAND && (LOWORD(wparam) == IDOK || LOWORD(wparam) == IDCANCEL))) {
        EndDialog(dialog, 0);
        return TRUE;
    }
    return FALSE;
}

void showAbout(HWND owner)
{
    std::wstring path(32768, L'\0');
    const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length == path.size()) throw std::runtime_error(uiText(Message::LocateExe));
    const auto size = GetFileVersionInfoSizeW(path.c_str(), nullptr);
    std::vector<std::byte> resource(size);
    if (!size || !GetFileVersionInfoW(path.c_str(), 0, size, resource.data())) {
        throw std::runtime_error(uiText(Message::ReadVersion));
    }
    const auto read = [&](const wchar_t* field) {
        void* value = nullptr;
        UINT count = 0;
        if (!VerQueryValueW(resource.data(), field, &value, &count) || count <= 1) {
            throw std::runtime_error(uiText(Message::MissingVersion));
        }
        return std::wstring(static_cast<const wchar_t*>(value), count - 1);
    };
    const auto version = read(L"\\StringFileInfo\\" ACE68K_VERSION_STRING_TABLE L"\\FileVersion");
    const auto copyright = read(L"\\StringFileInfo\\" ACE68K_VERSION_STRING_TABLE L"\\LegalCopyright");
    const auto details = std::vformat(wide(Message::Version), std::make_wformat_args(version)) + L"\r\n" + copyright;
    if (DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(ACE68K_ABOUT_DIALOG_ID), owner,
            aboutDialog, reinterpret_cast<LPARAM>(details.c_str())) == -1) {
        throw std::runtime_error(uiText(Message::OpenAbout));
    }
}

enum Menu {
    powerOn = 102, resetMachine, pauseMachine, quitApp,
    speed10, speed16, fullScreen, mouseCapture,
    openSasi, openScsi, openScsiExternal, configureHardDisk, toggleFullSpeed, fullscreenPopup, aboutApp,
    toggleAudioFiltering, createBlankFloppy,
    createBlankHardDisk, openWritableSasi, openWritableScsi, openWritableScsiExternal, bootFromFloppy, toggleDeviceWaits,
    toggleDiskActivity, selectSharedFolder, disableSharedFolder, selectWritableFolder,
    mountFd0 = 130, ejectFd0 = 140, ram1 = 150, sendXf1 = 170, mountWritableFd0 = 180, saveFd0 = 190,
    scalePixelArt = 200, scaleNearest, scaleBilinear,
    floppyCount2 = 210,
    stretch1x = 220,
    joystickChoice = 0x100,
    midiChoice = 0x8000,
};

constexpr unsigned firstXfCode = 0x55;
constexpr unsigned xfKeyCount = 5;
constexpr std::uint64_t menuKeyHoldNs = 80'000'000;
constexpr std::uint64_t diskLampHoldNs = 150'000'000;
constexpr float diskStripHeight = 24;
constexpr float diskLampSpacing = 48;
constexpr int initialVideoWidth = 960;
constexpr int initialVideoHeight = initialVideoWidth * 3 / 4;

float diskStripPixelHeight(float scale)
{
    return std::ceil(diskStripHeight * std::max(0.0f, scale));
}
constexpr std::array menuLabels{Message::Media, Message::Machine, Message::View, Message::Help};
struct ScalingFilter {
    SDL_ScaleMode mode;
    Message label;
};
constexpr std::array scalingFilters{
    ScalingFilter{SDL_SCALEMODE_PIXELART, Message::PixelArt},
    ScalingFilter{SDL_SCALEMODE_NEAREST, Message::Nearest},
    ScalingFilter{SDL_SCALEMODE_LINEAR, Message::Bilinear},
};

struct StartupOptions {
    StartupOverrides overrides;
    fs::path system;
    std::optional<Language> language;
};

constexpr std::string_view usage =
    "Usage: ace68k [options]\n"
    "  --ram MIB               RAM size, 1-12 MiB (default: 2)\n"
    "  --clock MHZ             CPU clock, 10 or 16 MHz (default: 16)\n"
    "  --drives N              Floppy drives, 2-4 (default: 2)\n"
    "  --system-dir DIR        System directory (default: system next to ace68k.exe)\n"
    "  --audio-filtering MODE  XVI audio filtering, on or off (default: on)\n"
    "  --scaling-filter MODE   Display filter: pixelart, nearest, or bilinear (default: pixelart)\n"
    "  --lang auto|ja|en (default: auto)\n"
    "  --help                  Print this help and exit\n";

void writeOutput(DWORD stream, std::string_view message)
{
    auto handle = GetStdHandle(stream);
    if (!handle || handle == INVALID_HANDLE_VALUE) {
        AttachConsole(ATTACH_PARENT_PROCESS);
        handle = GetStdHandle(stream);
    }
    if (handle && handle != INVALID_HANDLE_VALUE) {
        DWORD written{};
        WriteFile(handle, message.data(), static_cast<DWORD>(message.size()), &written, nullptr);
    }
}

StartupOptions parseOptions(std::span<char*> args)
{
    StartupOptions options;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view option(args[i]);
        if (option == "--rom-dir") {
            throw std::invalid_argument("--rom-dir has been replaced by --system-dir");
        }
        if (option != "--ram" && option != "--clock" && option != "--drives" && option != "--system-dir"
            && option != "--audio-filtering" && option != "--scaling-filter" && option != "--lang") {
            throw std::invalid_argument("Unknown option: " + std::string(option));
        }
        if (++i == args.size() || std::string_view(args[i]).empty() || std::string_view(args[i]).starts_with("--")) {
            throw std::invalid_argument("Missing value for " + std::string(option));
        }
        const std::string_view value(args[i]);
        if (option == "--lang") {
            if (value == "ja") options.language = Language::Japanese;
            else if (value == "en") options.language = Language::English;
            else if (value == "auto") options.language.reset();
            else throw std::invalid_argument("--lang must be auto, ja or en");
            continue;
        }
        if (option == "--system-dir") {
            options.system = fs::u8path(value);
            continue;
        }
        if (option == "--audio-filtering") {
            if (value != "on" && value != "off") throw std::invalid_argument("--audio-filtering must be on or off");
            options.overrides.audioFiltering = value == "on";
            continue;
        }
        if (option == "--scaling-filter") {
            const auto filter = std::ranges::find(displayFilterNames, value);
            if (filter == displayFilterNames.end()) {
                throw std::invalid_argument("--scaling-filter must be pixelart, nearest, or bilinear");
            }
            options.overrides.displayFilter = static_cast<DisplayFilter>(filter - displayFilterNames.begin());
            continue;
        }
        unsigned number{};
        const auto end = value.data() + value.size();
        const auto [parsed, error] = std::from_chars(value.data(), end, number);
        if (error != std::errc{} || parsed != end) {
            throw std::invalid_argument("Expected a number for " + std::string(option));
        }
        if (option == "--ram") {
            if (number < 1 || number > 12) throw std::invalid_argument("--ram must be 1-12");
            options.overrides.ramMiB = number;
        } else if (option == "--clock") {
            if (number != 10 && number != 16) throw std::invalid_argument("--clock must be 10 or 16");
            options.overrides.clock = number == 10 ? X68000CpuMode::mhz10 : X68000CpuMode::mhz16;
        } else {
            if (number < X68000Fdc::minDrives || number > X68000Fdc::maxDrives) {
                throw std::invalid_argument("--drives must be 2-4");
            }
            options.overrides.floppyDrives = number;
        }
    }
    return options;
}

void requireSdl(bool success, const char* action)
{
    if (!success) {
        throw std::runtime_error(std::string(action) + ": " + SDL_GetError());
    }
}

std::vector<std::uint8_t> readFile(const fs::path& path, std::uintmax_t maximum)
{
    const auto size = fs::file_size(path);
    if (!size || size > maximum) {
        throw std::runtime_error(uiText(Message::InvalidFileSize));
    }
    std::ifstream input(path, std::ios::binary);
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    if (!input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size))
        || input.peek() != std::char_traits<char>::eof()) {
        throw std::runtime_error(uiText(Message::ReadFile));
    }
    return bytes;
}

fs::path systemDirectory(fs::path directory)
{
    if (directory.empty()) {
        const auto* base = SDL_GetBasePath();
        requireSdl(base != nullptr, uiText(Message::AppDirectory));
        directory = fs::u8path(base) / "system";
    }
    directory = fs::absolute(directory);
    std::error_code error;
    if (!fs::is_directory(directory, error)) {
        const auto path = directory.u8string();
        throw std::runtime_error(uiText(Message::SystemDirectory) + std::string(path.begin(), path.end()));
    }
    return directory;
}

X68000Roms loadStartupRoms(const fs::path& directory)
{
    const auto load = [&directory](const char* name, std::size_t size, bool optional = false) {
        const auto file = directory / name;
        const auto path = file.u8string();
        const std::string description(path.begin(), path.end());
        std::error_code error;
        const auto status = fs::status(file, error);
        if (optional && status.type() == fs::file_type::not_found) return std::vector<std::uint8_t>{};
        if (!fs::is_regular_file(status)) {
            throw std::runtime_error(uiText(Message::MissingRom) + description);
        }
        if (fs::file_size(file, error) != size || error) {
            const auto kib = size / 1024;
            throw std::runtime_error(std::vformat(uiText(Message::RomSize), std::make_format_args(kib, description)));
        }
        std::ifstream input(file, std::ios::binary);
        std::vector<std::uint8_t> bytes(size);
        if (!input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size))
            || input.peek() != std::char_traits<char>::eof() || input.bad()) {
            throw std::runtime_error(uiText(Message::ReadRom) + description);
        }
        return bytes;
    };
    return {
        load("IPLROMXV.DAT", X68000Roms::iplSize),
        load("CGROM.DAT", X68000Roms::cgromSize),
        load("SCSIINROM.DAT", X68000Roms::scsiRomSize, true),
        load("SCSIEXROM.DAT", X68000Roms::scsiRomSize, true),
    };
}

fs::path chooseFile(HWND owner, const wchar_t* title, const wchar_t* filter,
    const std::wstring& suggested = {}, const wchar_t* defaultExtension = nullptr)
{
    std::wstring file(32768, L'\0');
    std::ranges::copy(suggested, file.begin());
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.lpstrTitle = title;
    dialog.lpstrFilter = filter;
    dialog.nFilterIndex = 1;
    dialog.lpstrFile = file.data();
    dialog.nMaxFile = static_cast<DWORD>(file.size());
    dialog.lpstrDefExt = defaultExtension;
    dialog.Flags = OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_DONTADDTORECENT;
    if (!defaultExtension) dialog.Flags |= OFN_FILEMUSTEXIST;
    if (!(defaultExtension ? GetSaveFileNameW(&dialog) : GetOpenFileNameW(&dialog))) {
        if (CommDlgExtendedError()) throw std::runtime_error(uiText(Message::FileDialogError));
        return {};
    }
    return fs::path(file.c_str());
}

fs::path chooseSharedFolder(HWND owner)
{
    const auto check = [](HRESULT result) {
        if (FAILED(result)) throw std::runtime_error(uiText(Message::FileDialogError));
    };
    check(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
    struct Apartment { ~Apartment() { CoUninitialize(); } } apartment;
    Microsoft::WRL::ComPtr<IFileOpenDialog> dialog;
    check(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)));
    check(dialog->SetOptions(FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST
        | FOS_NOCHANGEDIR | FOS_DONTADDTORECENT));
    check(dialog->SetTitle(wide(Message::SharedFolder)));
    const auto result = dialog->Show(owner);
    if (result == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return {};
    check(result);
    Microsoft::WRL::ComPtr<IShellItem> folder;
    check(dialog->GetResult(&folder));
    PWSTR path{};
    check(folder->GetDisplayName(SIGDN_FILESYSPATH, &path));
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> name(path, CoTaskMemFree);
    return fs::path(name.get());
}

constexpr std::array diskBusLabels{Message::Sasi, Message::InternalScsi, Message::ExternalScsi};

const wchar_t* hardDiskFilter(X68000DiskInterface bus)
{
    return bus == X68000DiskInterface::sasi ? wide(Message::SasiFilter)
        : wide(Message::ScsiFilter);
}

struct HardDiskSettingsDialog {
    const fs::path& system;
    const X68000Roms& roms;
    std::vector<HardDiskConnection> disks;
};

struct EditHardDisk {
    HardDiskSettingsDialog& settings;
    std::size_t index;
    HardDiskConnection disk;
};

INT_PTR CALLBACK editHardDiskDialog(HWND dialog, UINT msg, WPARAM wparam, LPARAM lparam)
{
    if (msg == WM_INITDIALOG) {
        SetWindowLongPtrW(dialog, DWLP_USER, lparam);
        localizeDialog(dialog, Message::HardDiskConnection, {
            {ACE68K_LABEL_FIRST_ID, Message::Connection}, {ACE68K_LABEL_SECOND_ID, Message::Image},
            {ACE68K_DISK_BROWSE_ID, Message::Browse}, {ACE68K_DISK_WRITABLE_ID, Message::WritableInPlace},
            {IDCANCEL, Message::Cancel},
        });
        const auto& disk = reinterpret_cast<EditHardDisk*>(lparam)->disk;
        for (const auto label : diskBusLabels) {
            SendDlgItemMessageW(dialog, ACE68K_DISK_BUS_ID, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(wide(label)));
        }
        for (unsigned id = 0; id < hardDiskTargetCount(X68000DiskInterface::scsiInternal); ++id) {
            const auto label = std::to_wstring(id);
            SendDlgItemMessageW(dialog, ACE68K_DISK_TARGET_ID, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        }
        SendDlgItemMessageW(dialog, ACE68K_DISK_BUS_ID, CB_SETCURSEL, static_cast<unsigned>(disk.bus), 0);
        SendDlgItemMessageW(dialog, ACE68K_DISK_TARGET_ID, CB_SETCURSEL, disk.id, 0);
        EnableWindow(GetDlgItem(dialog, ACE68K_DISK_TARGET_ID), disk.bus != X68000DiskInterface::sasi);
        SetDlgItemTextW(dialog, ACE68K_DISK_PATH_ID, disk.path.c_str());
        CheckDlgButton(dialog, ACE68K_DISK_WRITABLE_ID, disk.writable ? BST_CHECKED : BST_UNCHECKED);
        return TRUE;
    }
    if (msg != WM_COMMAND) return FALSE;
    auto& edit = *reinterpret_cast<EditHardDisk*>(GetWindowLongPtrW(dialog, DWLP_USER));
    const auto bus = static_cast<X68000DiskInterface>(SendDlgItemMessageW(dialog, ACE68K_DISK_BUS_ID, CB_GETCURSEL, 0, 0));
    try {
        switch (LOWORD(wparam)) {
        case ACE68K_DISK_BUS_ID:
            if (HIWORD(wparam) == CBN_SELCHANGE) {
                EnableWindow(GetDlgItem(dialog, ACE68K_DISK_TARGET_ID), bus != X68000DiskInterface::sasi);
                if (bus == X68000DiskInterface::sasi) SendDlgItemMessageW(dialog, ACE68K_DISK_TARGET_ID, CB_SETCURSEL, 0, 0);
            }
            return TRUE;
        case ACE68K_DISK_BROWSE_ID: {
            const auto path = chooseFile(dialog, wide(Message::SelectHardDisk), hardDiskFilter(bus));
            if (!path.empty()) SetDlgItemTextW(dialog, ACE68K_DISK_PATH_ID, path.c_str());
            return TRUE;
        }
        case IDOK: {
            if ((bus == X68000DiskInterface::scsiInternal && edit.settings.roms.scsiInternal.empty())
                || (bus == X68000DiskInterface::scsiExternal && edit.settings.roms.scsiExternal.empty())) {
                throw std::runtime_error(uiText(Message::MissingScsiRom));
            }
            const auto field = GetDlgItem(dialog, ACE68K_DISK_PATH_ID);
            const auto length = GetWindowTextLengthW(field);
            if (!length) throw std::runtime_error(uiText(Message::NoHardDiskImage));
            std::wstring text(length + 1, L'\0');
            text.resize(GetWindowTextW(field, text.data(), length + 1));
            auto path = (edit.settings.system / text).lexically_normal();
            if (!path.is_absolute()) throw std::runtime_error(uiText(Message::HardDiskPath));
            const bool writable = IsDlgButtonChecked(dialog, ACE68K_DISK_WRITABLE_ID) == BST_CHECKED;
            const auto id = static_cast<unsigned>(SendDlgItemMessageW(dialog, ACE68K_DISK_TARGET_ID, CB_GETCURSEL, 0, 0));
            auto updated = edit.settings.disks;
            const auto relative = path.lexically_relative(edit.settings.system);
            HardDiskConnection disk{bus, !relative.empty() && *relative.begin() != L".." ? relative : path, writable, id};
            if (edit.index == updated.size()) updated.push_back(std::move(disk));
            else updated[edit.index] = std::move(disk);
            validateHardDiskConnections(updated);
            X68000HardDisk validation(bus);
            if (!validation.mountFile(bus, path, !writable, id)) {
                throw std::runtime_error(uiText(Message::InvalidHardDisk));
            }
            edit.settings.disks = std::move(updated);
            EndDialog(dialog, IDOK);
            return TRUE;
        }
        case IDCANCEL:
            EndDialog(dialog, IDCANCEL);
            return TRUE;
        }
    } catch (const std::exception& error) {
        MessageBoxW(dialog, utf16(error.what()).c_str(), wide(Message::HardDiskConnection), MB_OK | MB_ICONERROR);
        return TRUE;
    }
    return FALSE;
}

INT_PTR CALLBACK hardDiskSettingsDialog(HWND dialog, UINT msg, WPARAM wparam, LPARAM lparam)
{
    if (msg == WM_INITDIALOG) {
        SetWindowLongPtrW(dialog, DWLP_USER, lparam);
        localizeDialog(dialog, Message::HardDisks, {
            {ACE68K_LABEL_FIRST_ID, Message::ListHeading}, {ACE68K_DISK_ADD_ID, Message::Add},
            {ACE68K_DISK_EDIT_ID, Message::Edit}, {ACE68K_DISK_REMOVE_ID, Message::Remove}, {IDCANCEL, Message::Cancel},
        });
    } else if (msg != WM_COMMAND) return FALSE;
    auto& edit = *reinterpret_cast<HardDiskSettingsDialog*>(GetWindowLongPtrW(dialog, DWLP_USER));
    const auto list = GetDlgItem(dialog, ACE68K_DISK_LIST_ID);
    auto selected = static_cast<std::size_t>(SendMessageW(list, LB_GETCURSEL, 0, 0));
    const auto bus = edit.disks.empty() ? X68000DiskInterface::sasi : edit.disks.front().bus;
    switch (msg == WM_INITDIALOG ? 0 : LOWORD(wparam)) {
    case ACE68K_DISK_ADD_ID: case ACE68K_DISK_EDIT_ID: {
        const bool adding = LOWORD(wparam) == ACE68K_DISK_ADD_ID;
        if (adding) {
            if (edit.disks.size() >= hardDiskTargetCount(bus)) return TRUE;
            selected = edit.disks.size();
        } else if (selected >= edit.disks.size()) {
            return TRUE;
        }
        EditHardDisk entry{edit, selected, adding ? HardDiskConnection{bus, {}, false, 0} : edit.disks[selected]};
        if (adding) {
            while (std::ranges::any_of(edit.disks, [&](const auto& disk) { return disk.id == entry.disk.id; })) {
                ++entry.disk.id;
            }
        }
        if (DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(ACE68K_DISK_EDIT_DIALOG_ID), dialog,
            editHardDiskDialog, reinterpret_cast<LPARAM>(&entry)) == -1) {
            MessageBoxW(dialog, wide(Message::HardDiskDialogFailed), wide(Message::HardDisks), MB_OK | MB_ICONERROR);
        }
        break;
    }
    case ACE68K_DISK_REMOVE_ID:
        if (selected < edit.disks.size()) edit.disks.erase(edit.disks.begin() + selected);
        break;
    case IDOK: case IDCANCEL: EndDialog(dialog, LOWORD(wparam)); return TRUE;
    case 0: break;
    default: return FALSE;
    }
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    int extent = 0;
    const auto dc = GetDC(list);
    const auto oldFont = dc ? SelectObject(dc, reinterpret_cast<HGDIOBJ>(SendMessageW(list, WM_GETFONT, 0, 0))) : nullptr;
    for (const auto& disk : edit.disks) {
        const auto text = std::wstring(wide(diskBusLabels[static_cast<unsigned>(disk.bus)])) + L" / "
            + std::to_wstring(disk.id) + L" / " + wide(disk.writable ? Message::Writable : Message::ReadOnly)
            + L" / " + disk.path.wstring();
        SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str()));
        if (dc) {
            SIZE size{};
            GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(text.size()), &size);
            extent = std::max(extent, static_cast<int>(size.cx));
        }
    }
    if (dc) {
        SelectObject(dc, oldFont);
        ReleaseDC(list, dc);
    }
    SendMessageW(list, LB_SETHORIZONTALEXTENT, extent + 8, 0);
    if (!edit.disks.empty()) SendMessageW(list, LB_SETCURSEL, selected < edit.disks.size() ? selected : 0, 0);
    EnableWindow(GetDlgItem(dialog, ACE68K_DISK_ADD_ID), edit.disks.empty()
        || edit.disks.size() < hardDiskTargetCount(edit.disks.front().bus));
    EnableWindow(GetDlgItem(dialog, ACE68K_DISK_EDIT_ID), !edit.disks.empty());
    EnableWindow(GetDlgItem(dialog, ACE68K_DISK_REMOVE_ID), !edit.disks.empty());
    return TRUE;
}

bool rawFloppyExtension(const fs::path& path)
{
    const auto ext = path.extension().wstring();
    return _wcsicmp(ext.c_str(), L".xdf") == 0 || _wcsicmp(ext.c_str(), L".hdm") == 0;
}

constexpr std::uint64_t mebibyte = 1024 * 1024;
constexpr std::array sasiSizes{10u, 20u, 40u};

struct BlankHardDisk {
    X68000DiskInterface interface{X68000DiskInterface::sasi};
    std::uint64_t bytes{};
};

INT_PTR CALLBACK blankHardDiskDialog(HWND dialog, UINT msg, WPARAM wparam, LPARAM lparam)
{
    constexpr auto maxScsiMiB = maxHardDiskBytes(X68000DiskInterface::scsiInternal) / mebibyte;
    switch (msg) {
    case WM_INITDIALOG:
        SetWindowLongPtrW(dialog, DWLP_USER, lparam);
        localizeDialog(dialog, Message::CreateHardDisk, {
            {ACE68K_LABEL_FIRST_ID, Message::Format}, {ACE68K_LABEL_SECOND_ID, Message::SasiSize},
            {ACE68K_LABEL_THIRD_ID, Message::ScsiSize}, {ACE68K_LABEL_FOURTH_ID, Message::ScsiLimit},
            {IDOK, Message::Next}, {IDCANCEL, Message::Cancel},
        });
        SendDlgItemMessageW(dialog, ACE68K_HARD_DISK_TYPE_ID, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"SASI (HDF)"));
        SendDlgItemMessageW(dialog, ACE68K_HARD_DISK_TYPE_ID, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"SCSI (HDS)"));
        SendDlgItemMessageW(dialog, ACE68K_HARD_DISK_TYPE_ID, CB_SETCURSEL, 0, 0);
        for (auto size : sasiSizes) {
            const auto label = std::to_wstring(size) + L" MiB";
            SendDlgItemMessageW(dialog, ACE68K_HARD_DISK_SASI_SIZE_ID, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        }
        SendDlgItemMessageW(dialog, ACE68K_HARD_DISK_SASI_SIZE_ID, CB_SETCURSEL, 0, 0);
        SetDlgItemInt(dialog, ACE68K_HARD_DISK_SCSI_SIZE_ID, 40, FALSE);
        EnableWindow(GetDlgItem(dialog, ACE68K_HARD_DISK_SCSI_SIZE_ID), FALSE);
        return TRUE;
    case WM_COMMAND: {
        const auto id = LOWORD(wparam);
        const bool scsi = SendDlgItemMessageW(dialog, ACE68K_HARD_DISK_TYPE_ID, CB_GETCURSEL, 0, 0) == 1;
        if (id == ACE68K_HARD_DISK_TYPE_ID && HIWORD(wparam) == CBN_SELCHANGE) {
            EnableWindow(GetDlgItem(dialog, ACE68K_HARD_DISK_SASI_SIZE_ID), !scsi);
            EnableWindow(GetDlgItem(dialog, ACE68K_HARD_DISK_SCSI_SIZE_ID), scsi);
            return TRUE;
        }
        if (id == IDOK) {
            BOOL valid = TRUE;
            const auto size = scsi ? GetDlgItemInt(dialog, ACE68K_HARD_DISK_SCSI_SIZE_ID, &valid, FALSE)
                : sasiSizes[SendDlgItemMessageW(dialog, ACE68K_HARD_DISK_SASI_SIZE_ID, CB_GETCURSEL, 0, 0)];
            if (!valid || size == 0 || size > maxScsiMiB) {
                MessageBoxW(dialog, wide(Message::ScsiSizeRange), wide(Message::InvalidScsiSize), MB_ICONERROR);
                SetFocus(GetDlgItem(dialog, ACE68K_HARD_DISK_SCSI_SIZE_ID));
                return TRUE;
            }
            auto& blank = *reinterpret_cast<BlankHardDisk*>(GetWindowLongPtrW(dialog, DWLP_USER));
            blank = {scsi ? X68000DiskInterface::scsiInternal : X68000DiskInterface::sasi, size * mebibyte};
            EndDialog(dialog, IDOK);
            return TRUE;
        }
        if (id == IDCANCEL) {
            EndDialog(dialog, IDCANCEL);
            return TRUE;
        }
        break;
    }
    }
    return FALSE;
}

void saveNewHardDisk(const fs::path& path, std::uint64_t bytes)
{
    ULARGE_INTEGER free{};
    if (!GetDiskFreeSpaceExW(path.parent_path().c_str(), &free, nullptr, nullptr)) {
        throw std::runtime_error(uiText(Message::CheckSpace));
    }
    if (free.QuadPart < bytes) throw std::runtime_error(uiText(Message::NotEnoughSpace));
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_FILE_EXISTS) throw std::runtime_error(uiText(Message::FileExists));
        throw std::runtime_error(uiText(Message::NewHardDiskError));
    }
    FILE_ALLOCATION_INFO allocation{};
    FILE_END_OF_FILE_INFO length{};
    allocation.AllocationSize.QuadPart = length.EndOfFile.QuadPart = static_cast<LONGLONG>(bytes);
    const bool saved = SetFileInformationByHandle(file, FileAllocationInfo, &allocation, sizeof(allocation))
        && SetFileInformationByHandle(file, FileEndOfFileInfo, &length, sizeof(length)) && FlushFileBuffers(file);
    if (!saved) {
        FILE_DISPOSITION_INFO discard{TRUE};
        SetFileInformationByHandle(file, FileDispositionInfo, &discard, sizeof(discard));
    }
    CloseHandle(file);
    if (!saved) throw std::runtime_error(uiText(Message::AllocateHardDisk));
}

void saveNewFloppy(const fs::path& path, std::span<const std::uint8_t> bytes)
{
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_FILE_EXISTS) throw std::runtime_error(uiText(Message::FileExists));
        throw std::runtime_error(uiText(Message::NewFloppyError));
    }
    DWORD written{};
    const bool saved = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr)
        && written == bytes.size() && FlushFileBuffers(file);
    if (!saved) {
        FILE_DISPOSITION_INFO discard{TRUE};
        SetFileInformationByHandle(file, FileDispositionInfo, &discard, sizeof(discard));
    }
    CloseHandle(file);
    if (!saved) throw std::runtime_error(uiText(Message::WriteFloppy));
}

unsigned guestCode(SDL_Scancode key)
{
    constexpr std::array<SDL_Scancode, 53> mainRow{
        SDL_SCANCODE_ESCAPE, SDL_SCANCODE_1, SDL_SCANCODE_2, SDL_SCANCODE_3, SDL_SCANCODE_4,
        SDL_SCANCODE_5, SDL_SCANCODE_6, SDL_SCANCODE_7, SDL_SCANCODE_8, SDL_SCANCODE_9,
        SDL_SCANCODE_0, SDL_SCANCODE_MINUS, SDL_SCANCODE_EQUALS, SDL_SCANCODE_INTERNATIONAL3, SDL_SCANCODE_BACKSPACE,
        SDL_SCANCODE_TAB, SDL_SCANCODE_Q, SDL_SCANCODE_W, SDL_SCANCODE_E, SDL_SCANCODE_R,
        SDL_SCANCODE_T, SDL_SCANCODE_Y, SDL_SCANCODE_U, SDL_SCANCODE_I, SDL_SCANCODE_O,
        SDL_SCANCODE_P, SDL_SCANCODE_LEFTBRACKET, SDL_SCANCODE_RIGHTBRACKET, SDL_SCANCODE_RETURN,
        SDL_SCANCODE_A, SDL_SCANCODE_S, SDL_SCANCODE_D, SDL_SCANCODE_F, SDL_SCANCODE_G,
        SDL_SCANCODE_H, SDL_SCANCODE_J, SDL_SCANCODE_K, SDL_SCANCODE_L, SDL_SCANCODE_SEMICOLON,
        SDL_SCANCODE_APOSTROPHE, SDL_SCANCODE_BACKSLASH, SDL_SCANCODE_Z, SDL_SCANCODE_X, SDL_SCANCODE_C,
        SDL_SCANCODE_V, SDL_SCANCODE_B, SDL_SCANCODE_N, SDL_SCANCODE_M, SDL_SCANCODE_COMMA,
        SDL_SCANCODE_PERIOD, SDL_SCANCODE_SLASH, SDL_SCANCODE_INTERNATIONAL1, SDL_SCANCODE_SPACE,
    };
    const auto mainKey = std::ranges::find(mainRow, key);
    if (mainKey != mainRow.end()) return static_cast<unsigned>(mainKey - mainRow.begin()) + 1;
    if (key >= SDL_SCANCODE_F1 && key <= SDL_SCANCODE_F10) return 0x63 + key - SDL_SCANCODE_F1;
    if (key >= SDL_SCANCODE_F13 && key <= SDL_SCANCODE_F17) return firstXfCode + key - SDL_SCANCODE_F13;
    switch (key) {
    case SDL_SCANCODE_HOME: return 0x36;
    case SDL_SCANCODE_DELETE: return 0x37;
    case SDL_SCANCODE_PAGEUP: return 0x38;
    case SDL_SCANCODE_PAGEDOWN: return 0x39;
    case SDL_SCANCODE_LEFT: return 0x3b;
    case SDL_SCANCODE_UP: return 0x3c;
    case SDL_SCANCODE_RIGHT: return 0x3d;
    case SDL_SCANCODE_DOWN: return 0x3e;
    case SDL_SCANCODE_KP_DIVIDE: return 0x40;
    case SDL_SCANCODE_KP_MULTIPLY: return 0x41;
    case SDL_SCANCODE_KP_MINUS: return 0x42;
    case SDL_SCANCODE_KP_7: return 0x43;
    case SDL_SCANCODE_KP_8: return 0x44;
    case SDL_SCANCODE_KP_9: return 0x45;
    case SDL_SCANCODE_KP_PLUS: return 0x46;
    case SDL_SCANCODE_KP_4: return 0x47;
    case SDL_SCANCODE_KP_5: return 0x48;
    case SDL_SCANCODE_KP_6: return 0x49;
    case SDL_SCANCODE_KP_EQUALS: return 0x4a;
    case SDL_SCANCODE_KP_1: return 0x4b;
    case SDL_SCANCODE_KP_2: return 0x4c;
    case SDL_SCANCODE_KP_3: return 0x4d;
    case SDL_SCANCODE_KP_ENTER: return 0x4e;
    case SDL_SCANCODE_KP_0: return 0x4f;
    case SDL_SCANCODE_KP_PERIOD: return 0x51;
    case SDL_SCANCODE_PAUSE: return 0x61;
    case SDL_SCANCODE_PRINTSCREEN: return 0x62;
    case SDL_SCANCODE_INSERT: return 0x5e;
    case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_RSHIFT: return 0x70;
    case SDL_SCANCODE_LCTRL: case SDL_SCANCODE_RCTRL: return 0x71;
    case SDL_SCANCODE_LALT: case SDL_SCANCODE_RALT: return 0x72;
    default: return 0;
    }
}

class Frontend {
public:
    Frontend(fs::path system, WindowsSettings configured, const WindowsSettings& effective, X68000Roms roms, X68000Sram sram);
    ~Frontend();
    void run();

private:
    static LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
        UINT_PTR, DWORD_PTR context);
    enum class Boot { normal, floppy, temporary };
    void buildMenu();
    void buildFloppyMenus(unsigned previousCount);
    void resizeWindowed(std::optional<WindowPosition> position = std::nullopt);
    void rememberWindowPosition();
    void setFullscreen(bool enabled);
    unsigned showFullscreenMenu();
    void updateCursor();
    void command(unsigned action);
    void boot(Boot mode = Boot::normal, std::optional<HardDiskConnection> temporary = std::nullopt);
    void persistSram();
    void storeSettings(WindowsSettings settings);
    void updateTitle();
    void updateDriveMenu(unsigned drive);
    void updateJoystickMenu();
    bool saveFloppy(unsigned drive);
    bool confirmFloppyChanges(unsigned drive);
    bool confirmFloppyChanges();
    void event(const SDL_Event& e);
    void key(const SDL_KeyboardEvent& event);
    void setGuestKey(unsigned code, bool down);
    void releaseInputs();
    void captureMouse(bool enabled);
    bool advance(unsigned menuKey);
    bool resetAudioStream();
    bool queueAudio();
    void setRenderVSync(bool enabled);
    void drawDiskLamps(unsigned lamps, const SDL_FRect& bounds, float scale);
    void render();

    std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> window_{nullptr, SDL_DestroyWindow};
    std::unique_ptr<SDL_Renderer, decltype(&SDL_DestroyRenderer)> renderer_{nullptr, SDL_DestroyRenderer};
    std::unique_ptr<SDL_Texture, decltype(&SDL_DestroyTexture)> texture_{nullptr, SDL_DestroyTexture};
    std::unique_ptr<SDL_AudioStream, decltype(&SDL_DestroyAudioStream)> stream_{nullptr, SDL_DestroyAudioStream};
    std::optional<AudioResampler> resampler_;
    std::vector<X68000AudioSample> convertedAudio_;
    HWND hwnd_{};
    HMENU menu_{};
    HMENU mediaMenu_{};
    HMENU scalingMenu_{};
    HMENU stretchMenu_{};
    unsigned scalingFilter_;
    std::array<HMENU, Gamepads::portCount> joystickMenus_{};
    std::vector<SDL_JoystickID> joystickChoices_;
    Gamepads gamepads_;
    HMENU midiMenu_{};
    std::vector<WindowsMidiOutput::Port> midiPorts_;
    std::unique_ptr<WindowsMidiOutput> midiOutput_;
    unsigned selectedMidi_{};
    bool joystickMenuChanged_{};
    const fs::path system_;
    const X68000Roms roms_;
    WindowsSettings configured_;
    std::optional<WindowPosition> windowedPosition_;
    X68000Sram savedSram_;
    std::optional<HardDiskConnection> temporaryDisk_;
    fs::path sharedFolder_;
    bool sharedFolderWritable_{};
    struct MountedFloppy {
        fs::path path;
        std::vector<std::uint8_t> saved;
        bool writable() const { return !saved.empty(); }
    };
    std::vector<MountedFloppy> floppies_;
    X68000Config config_;
    unsigned runningRam_{};
    std::unique_ptr<X68000> machine_;
    std::bitset<SDL_SCANCODE_COUNT> pressed_;
    std::array<unsigned, 128> keyOwners_{};
    struct HeldMenuKey {
        unsigned code;
        std::uint64_t releaseAt;
    };
    std::optional<HeldMenuKey> heldMenuKey_;
    std::optional<std::uint64_t> bootOptKeyAt_;
    unsigned pendingCommand_{};
    unsigned width_{};
    unsigned height_{};
    std::uint64_t frameNumber_{};
    std::uint64_t hostTime_{};
    std::uint64_t deadline_{};
    std::uint64_t nextPresent_{};
    std::array<std::uint64_t, X68000Fdc::maxDrives + 1> diskLampUntil_{};
    unsigned displayedDiskLamps_{};
    std::uint64_t speedSampleHost_{};
    std::uint64_t speedSampleGuest_{};
    std::optional<double> speedRatio_;
    bool running_{true};
    bool paused_{};
    bool fullSpeed_{};
    bool unavailable_{};
    bool menuOpen_{};
    bool resetHostClock_{};
    bool captured_{};
    bool audioPlaying_{};
    bool redraw_{true};
};

LRESULT CALLBACK Frontend::windowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
    UINT_PTR, DWORD_PTR context)
{
    auto& app = *reinterpret_cast<Frontend*>(context);
    switch (message) {
    case WM_COMMAND:
        if (lparam == 0 && HIWORD(wparam) == 0) {
            app.pendingCommand_ = LOWORD(wparam);
            return 0;
        }
        break;
    case WM_ENTERMENULOOP: app.menuOpen_ = true; app.resetHostClock_ = true; break;
    case WM_EXITMENULOOP: app.menuOpen_ = false; app.resetHostClock_ = true; break;
    }
    return DefSubclassProc(window, message, wparam, lparam);
}

Frontend::Frontend(fs::path system, WindowsSettings configured, const WindowsSettings& effective, X68000Roms roms, X68000Sram sram)
    : scalingFilter_(scalePixelArt + static_cast<unsigned>(effective.displayFilter)), system_(std::move(system)),
      roms_(std::move(roms)), configured_(std::move(configured)), savedSram_(std::move(sram)),
      floppies_(effective.machine.floppyDrives), config_(effective.machine)
{
    window_.reset(SDL_CreateWindow("ace68k", initialVideoWidth, initialVideoHeight,
        SDL_WINDOW_HIGH_PIXEL_DENSITY));
    requireSdl(bool(window_), uiText(Message::WindowError));
    renderer_.reset(SDL_CreateRenderer(window_.get(), nullptr));
    requireSdl(bool(renderer_), uiText(Message::RendererError));
    setRenderVSync(true);
    requireSdl(SDL_SetRenderDrawColor(renderer_.get(), 16, 19, 23, 255), uiText(Message::SetBackground));
    hwnd_ = static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(window_.get()),
        SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    if (!hwnd_ || !SetWindowSubclass(hwnd_, windowProc, 1, reinterpret_cast<DWORD_PTR>(this))) {
        throw std::runtime_error(uiText(Message::AttachMenu));
    }
    buildMenu();
    resizeWindowed(configured_.windowPosition);
    if (configured_.fullscreen) setFullscreen(true);
    if (SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        stream_.reset(SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, nullptr, nullptr, nullptr));
    }
    boot();
}

Frontend::~Frontend()
{
    RemoveWindowSubclass(hwnd_, windowProc, 1);
    SetMenu(hwnd_, nullptr);
    DestroyMenu(menu_);
}

void Frontend::buildMenu()
{
    menu_ = CreateMenu();
    const auto add = [](HMENU menu, unsigned action, const wchar_t* title) {
        AppendMenuW(menu, MF_STRING, action, title);
    };
    const auto popup = [](HMENU parent, const wchar_t* title) {
        const auto child = CreatePopupMenu();
        AppendMenuW(parent, MF_POPUP, reinterpret_cast<UINT_PTR>(child), title);
        return child;
    };
    const auto media = mediaMenu_ = popup(menu_, wide(menuLabels[0]));
    buildFloppyMenus(0);
    const auto hardDisk = popup(media, wide(Message::TempBoot));
    const auto addHardDisk = [&](const wchar_t* label, unsigned readOnly, unsigned writable, bool available) {
        const auto disk = popup(hardDisk, label);
        add(disk, readOnly, wide(Message::ReadOnlyMenu));
        add(disk, writable, wide(Message::WritableInPlaceMenu));
        if (!available) EnableMenuItem(hardDisk, GetMenuItemCount(hardDisk) - 1, MF_BYPOSITION | MF_GRAYED);
    };
    addHardDisk(L"SASI (.hdf)", openSasi, openWritableSasi, true);
    addHardDisk(wide(Message::InternalScsiImage), openScsi, openWritableScsi, !roms_.scsiInternal.empty());
    addHardDisk(wide(Message::ExternalScsiImage), openScsiExternal, openWritableScsiExternal, !roms_.scsiExternal.empty());
    const auto shared = popup(media, wide(Message::SharedFolder));
    add(shared, disableSharedFolder, wide(Message::Disabled));
    add(shared, selectSharedFolder, wide(Message::SelectSharedFolder));
    add(shared, selectWritableFolder, wide(Message::SelectWritableFolder));
    AppendMenuW(media, MF_SEPARATOR, 0, nullptr);
    add(media, createBlankFloppy, wide(Message::NewFloppy));
    add(media, createBlankHardDisk, wide(Message::NewHardDisk));

    const auto machine = popup(menu_, wide(menuLabels[1]));
    add(machine, powerOn, wide(Message::ColdBoot));
    add(machine, bootFromFloppy, wide(Message::BootFloppy));
    add(machine, resetMachine, wide(Message::Reset));
    add(machine, pauseMachine, wide(Message::Pause));
    add(machine, toggleFullSpeed, wide(Message::FullSpeed));
    midiMenu_ = popup(machine, wide(Message::Midi));
    add(midiMenu_, midiChoice, wide(Message::Disabled));
    midiPorts_ = WindowsMidiOutput::ports();
    if (midiPorts_.size() > 0x7fff) midiPorts_.resize(0x7fff);
    for (unsigned i = 0; i < midiPorts_.size(); ++i) {
        auto name = midiPorts_[i].name;
        for (std::size_t at = 0; (at = name.find(L'&', at)) != std::wstring::npos; at += 2) name.insert(at, 1, L'&');
        add(midiMenu_, midiChoice + i + 1, name.c_str());
    }
    CheckMenuRadioItem(midiMenu_, midiChoice, midiChoice + static_cast<unsigned>(midiPorts_.size()), midiChoice, MF_BYCOMMAND);
    const auto joystick = popup(machine, wide(Message::Joystick));
    for (unsigned port = 0; port < joystickMenus_.size(); ++port) {
        joystickMenus_[port] = popup(joystick, (wide(Message::PortPrefix) + std::to_wstring(port + 1)).c_str());
    }
    updateJoystickMenu();
    AppendMenuW(machine, MF_SEPARATOR, 0, nullptr);
    add(machine, speed10, L"10 MHz");
    add(machine, speed16, L"16 MHz");
    const auto settings = popup(machine, wide(Message::Settings));
    add(settings, configureHardDisk, wide(Message::HardDisksMenu));
    const auto drives = popup(settings, wide(Message::Drives));
    for (unsigned count = X68000Fdc::minDrives; count <= X68000Fdc::maxDrives; ++count) {
        add(drives, floppyCount2 + count - X68000Fdc::minDrives, std::to_wstring(count).c_str());
    }
    AppendMenuW(settings, MF_SEPARATOR, 0, nullptr);
    scalingMenu_ = popup(settings, wide(Message::Scaling));
    for (unsigned i = 0; i < scalingFilters.size(); ++i) {
        add(scalingMenu_, scalePixelArt + i, wide(scalingFilters[i].label));
    }
    CheckMenuRadioItem(scalingMenu_, scalePixelArt, scaleBilinear, scalingFilter_, MF_BYCOMMAND);
    add(settings, toggleAudioFiltering, wide(Message::Audio));
    add(settings, toggleDeviceWaits, wide(Message::Waits));
    const auto memory = popup(machine, wide(Message::Ram));
    for (unsigned mib = 1; mib <= 12; ++mib) {
        add(memory, ram1 + mib - 1, (std::to_wstring(mib) + L" MiB").c_str());
    }
    const auto xfKeys = popup(machine, wide(Message::SendXf));
    for (unsigned i = 0; i < xfKeyCount; ++i) {
        add(xfKeys, sendXf1 + i, (L"XF" + std::to_wstring(i + 1)).c_str());
    }
    AppendMenuW(machine, MF_SEPARATOR, 0, nullptr);
    add(machine, quitApp, wide(Message::Exit));
    const auto view = popup(menu_, wide(menuLabels[2]));
    add(view, fullScreen, wide(Message::Fullscreen));
    add(view, mouseCapture, wide(Message::Capture));
    add(view, toggleDiskActivity, wide(Message::DiskActivity));
    stretchMenu_ = popup(view, wide(Message::Stretch));
    for (unsigned i = 0; i < windowStretchFactors.size(); ++i) {
        add(stretchMenu_, stretch1x + i,
            std::format(L"{:.1f}{}", windowStretchFactors[i], uiLanguage == Language::Japanese ? L"倍" : L"×").c_str());
    }
    const auto help = popup(menu_, wide(menuLabels[3]));
    add(help, aboutApp, wide(Message::AboutMenu));
    if (!SetMenu(hwnd_, menu_)) throw std::runtime_error(uiText(Message::AddMenu));
}

void Frontend::buildFloppyMenus(unsigned previousCount)
{
    for (unsigned i = 0; i < previousCount; ++i) DeleteMenu(mediaMenu_, 0, MF_BYPOSITION);
    for (unsigned drive = 0; drive < floppies_.size(); ++drive) {
        const auto floppy = CreatePopupMenu();
        const auto insert = CreatePopupMenu();
        InsertMenuW(mediaMenu_, drive, MF_BYPOSITION | MF_POPUP, reinterpret_cast<UINT_PTR>(floppy),
            (wide(Message::DrivePrefix) + std::to_wstring(drive)).c_str());
        AppendMenuW(floppy, MF_POPUP, reinterpret_cast<UINT_PTR>(insert), wide(Message::Insert));
        AppendMenuW(insert, MF_STRING, mountFd0 + drive, wide(Message::ReadOnlyMenu));
        AppendMenuW(insert, MF_STRING, mountWritableFd0 + drive, wide(Message::WritableFloppy));
        AppendMenuW(floppy, MF_STRING, saveFd0 + drive, wide(Message::SaveAsMenu));
        AppendMenuW(floppy, MF_STRING, ejectFd0 + drive, wide(Message::Eject));
        updateDriveMenu(drive);
    }
}

void Frontend::updateJoystickMenu()
{
    joystickChoices_ = {0};
    std::vector<std::wstring> labels{wide(Message::None)};
    for (const auto& device : gamepads_.devices()) {
        // WM_COMMAND carries a 16-bit menu ID, with one choice per port.
        if (joystickChoice + (joystickChoices_.size() + 1) * Gamepads::portCount > midiChoice) break;
        joystickChoices_.push_back(device.id);
        const auto* name = SDL_GetGamepadName(device.handle.get());
        const auto text = name ? utf16(name) : std::wstring{};
        std::wstring label = std::to_wstring(labels.size()) + L". ";
        for (const wchar_t ch : text.empty() ? wide(Message::Gamepad) : text) {
            if (ch == L'&') label += ch;
            label += ch;
        }
        labels.push_back(std::move(label));
    }
    for (unsigned port = 0; port < joystickMenus_.size(); ++port) {
        const auto menu = joystickMenus_[port];
        while (DeleteMenu(menu, 0, MF_BYPOSITION)) {}
        for (unsigned choice = 0; choice < joystickChoices_.size(); ++choice) {
            const auto checked = joystickChoices_[choice] == gamepads_.assigned(port) ? MF_CHECKED : MF_UNCHECKED;
            AppendMenuW(menu, MF_STRING | checked, joystickChoice + choice * Gamepads::portCount + port,
                labels[choice].c_str());
        }
    }
    joystickMenuChanged_ = false;
}

void Frontend::resizeWindowed(std::optional<WindowPosition> position)
{
    if (SDL_GetWindowFlags(window_.get()) & SDL_WINDOW_FULLSCREEN) return;
    const auto factor = windowStretchFactors[static_cast<unsigned>(configured_.windowStretch)];
    const int width = static_cast<int>(initialVideoWidth * factor);
    int height = static_cast<int>(initialVideoHeight * factor);
    if (configured_.diskActivity) {
        height += static_cast<int>(diskStripPixelHeight(SDL_GetWindowDisplayScale(window_.get())));
    }

    requireSdl(SDL_SetWindowSize(window_.get(), width, height) && SDL_SyncWindow(window_.get()),
        uiText(Message::SetDisplaySize));
    RECT outer{};
    if (!GetWindowRect(hwnd_, &outer)) throw std::runtime_error(uiText(Message::SetDisplaySize));
    const LONG outerWidth = outer.right - outer.left;
    const LONG outerHeight = outer.bottom - outer.top;
    LONG x = outer.left, y = outer.top;
    MONITORINFO monitor{sizeof(MONITORINFO)};
    const auto target = position ? MonitorFromPoint(POINT{position->x, position->y}, MONITOR_DEFAULTTONEAREST)
                                 : MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    if (GetMonitorInfoW(target, &monitor)) {
        // Keep the title and menu reachable even when the selected scale exceeds the work area.
        const auto& work = monitor.rcWork;
        if (position) {
            x = position->x;
            y = position->y;
        }
        x = std::clamp(x, work.left, std::max(work.left, work.right - outerWidth));
        y = std::clamp(y, work.top, std::max(work.top, work.bottom - outerHeight));
    }
    if ((x != outer.left || y != outer.top)
        && !SetWindowPos(hwnd_, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE)) {
        throw std::runtime_error(uiText(Message::SetDisplaySize));
    }
    rememberWindowPosition();
}

void Frontend::rememberWindowPosition()
{
    if (SDL_GetWindowFlags(window_.get()) & SDL_WINDOW_FULLSCREEN || IsIconic(hwnd_)) return;
    RECT outer{};
    if (GetWindowRect(hwnd_, &outer)) {
        windowedPosition_ = WindowPosition{static_cast<int>(outer.left), static_cast<int>(outer.top)};
    }
}

void Frontend::setFullscreen(bool enabled)
{
    if (enabled) rememberWindowPosition();
    if (!enabled && !SetMenu(hwnd_, menu_)) {
        throw std::runtime_error(uiText(Message::RestoreMenu));
    }
    if (!SDL_SetWindowFullscreen(window_.get(), enabled)) {
        if (!enabled) SetMenu(hwnd_, nullptr);
        requireSdl(false, uiText(Message::ChangeScreen));
    }
    if (enabled && !SetMenu(hwnd_, nullptr)) {
        SDL_SetWindowFullscreen(window_.get(), false);
        throw std::runtime_error(uiText(Message::HideMenu));
    }
    requireSdl(SDL_SyncWindow(window_.get()), uiText(Message::SyncScreen));
    if (!enabled) resizeWindowed(windowedPosition_);
    redraw_ = true;
}

unsigned Frontend::showFullscreenMenu()
{
    const std::unique_ptr<std::remove_pointer_t<HMENU>, decltype(&DestroyMenu)> popup(CreatePopupMenu(), DestroyMenu);
    POINT position{};
    if (!popup || !GetCursorPos(&position)
        || !AppendMenuW(popup.get(), MF_STRING, fullScreen, wide(Message::ExitFullscreen))
        || !AppendMenuW(popup.get(), MF_SEPARATOR, 0, nullptr)) {
        throw std::runtime_error(uiText(Message::CreateFullscreenMenu));
    }
    int added = 0;
    for (const auto label : menuLabels) {
        if (!AppendMenuW(popup.get(), MF_POPUP, reinterpret_cast<UINT_PTR>(GetSubMenu(menu_, added)), wide(label))) break;
        ++added;
    }
    const bool complete = added == static_cast<int>(menuLabels.size());
    const auto selection = complete ? TrackPopupMenuEx(popup.get(), TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
        position.x, position.y, hwnd_, nullptr) : 0;
    // Keep the shared submenus with the windowed menu bar when the popup is destroyed.
    while (added > 0) {
        RemoveMenu(popup.get(), added + 1, MF_BYPOSITION);
        --added;
    }
    if (!complete) throw std::runtime_error(uiText(Message::AttachFullscreenMenu));
    return static_cast<unsigned>(selection);
}

void Frontend::updateCursor()
{
    constexpr auto playing = SDL_WINDOW_FULLSCREEN | SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_MOUSE_FOCUS;
    const auto flags = SDL_GetWindowFlags(window_.get());
    const bool visible = !captured_ && (flags & playing) != playing;
    if (visible != SDL_CursorVisible()) {
        requireSdl(visible ? SDL_ShowCursor() : SDL_HideCursor(), uiText(Message::CursorVisibility));
    }
}

FloppyImage loadFloppy(const fs::path& path, bool writable = false)
{
    if (writable && !rawFloppyExtension(path)) {
        throw std::runtime_error(uiText(Message::WritableFloppyType));
    }
    auto bytes = readFile(path, 64 * 1024 * 1024);
    auto extension = path.extension().wstring();
    std::ranges::transform(extension, extension.begin(), [](wchar_t c) {
        return c >= L'A' && c <= L'Z' ? c + (L'a' - L'A') : c;
    });
    std::optional<FloppyImage> image;
    if (extension == L".d88") image = FloppyImage::d88(bytes, 0, true);
    else if (extension == L".dim") image = FloppyImage::dim(std::move(bytes), true);
    else image = FloppyImage::xdf(std::move(bytes), !writable);
    if (!image) throw std::runtime_error(uiText(Message::FloppyType));
    return std::move(*image);
}

void Frontend::updateDriveMenu(unsigned drive)
{
    const auto menu = GetSubMenu(GetSubMenu(menu_, 0), drive);
    const auto& disk = floppies_[drive];
    std::wstring label = wide(Message::Insert);
    if (!disk.path.empty()) {
        label += L" (";
        for (const wchar_t ch : disk.path.filename().wstring()) {
            if (ch == L'&') label += ch;
            label += ch;
        }
        label += L')';
    }
    MENUITEMINFOW item{sizeof(item)};
    item.fMask = MIIM_STRING;
    item.dwTypeData = label.data();
    SetMenuItemInfoW(menu, 0, TRUE, &item);
    EnableMenuItem(menu, saveFd0 + drive, MF_BYCOMMAND | (disk.writable() ? MF_ENABLED : MF_GRAYED));
    EnableMenuItem(menu, ejectFd0 + drive, MF_BYCOMMAND | (disk.path.empty() ? MF_GRAYED : MF_ENABLED));
}

bool Frontend::saveFloppy(unsigned drive)
{
    auto& disk = floppies_[drive];
    if (!disk.writable()) return false;
    const auto extension = disk.path.extension().wstring();
    auto destination = chooseFile(hwnd_, wide(Message::SaveFloppy),
        wide(Message::WritableFloppyFilter), disk.path.stem().wstring() + L"-saved" + extension,
        extension.c_str() + 1);
    if (destination.empty()) return false;
    if (!rawFloppyExtension(destination)) throw std::runtime_error(uiText(Message::SaveFloppyType));
    const auto bytes = machine_->bus().floppyImage(drive);
    saveNewFloppy(destination, bytes);
    std::ranges::copy(bytes, disk.saved.begin());
    disk.path = std::move(destination);
    updateDriveMenu(drive);
    return true;
}

bool Frontend::confirmFloppyChanges(unsigned drive)
{
    const auto& disk = floppies_[drive];
    if (!disk.writable() || std::ranges::equal(machine_->bus().floppyImage(drive), disk.saved)) return true;
    const auto name = disk.path.filename().u8string();
    const auto message = uiText(Message::DrivePrefix) + std::to_string(drive) + ": " + std::string(name.begin(), name.end());
    const SDL_MessageBoxButtonData buttons[] {
        {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, uiText(Message::Cancel)},
        {0, 1, uiText(Message::Discard)},
        {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 2, uiText(Message::SaveAs)},
    };
    const SDL_MessageBoxData box{SDL_MESSAGEBOX_WARNING, window_.get(), uiText(Message::Unsaved),
        message.c_str(), static_cast<int>(std::size(buttons)), buttons, nullptr};
    int choice = -1;
    requireSdl(SDL_ShowMessageBox(&box, &choice), uiText(Message::SaveConfirmation));
    return choice == 1 || (choice == 2 && saveFloppy(drive));
}

bool Frontend::confirmFloppyChanges()
{
    for (unsigned drive = 0; drive < floppies_.size(); ++drive) {
        if (!confirmFloppyChanges(drive)) return false;
    }
    return true;
}

void Frontend::storeSettings(WindowsSettings settings)
{
    saveSettings(system_, settings);
    configured_ = std::move(settings);
}

void Frontend::persistSram()
{
    if (!machine_ || temporaryDisk_) return;
    const auto& current = machine_->bus().sram();
    if (current == savedSram_) return;
    saveSram(system_, current);
    savedSram_ = current;
}

void Frontend::boot(Boot mode, std::optional<HardDiskConnection> temporary)
{
    if (mode == Boot::floppy) {
        if (floppies_[0].path.empty()) throw std::runtime_error(uiText(Message::NeedBootFloppy));
        temporary = temporaryDisk_;
    }
    auto settings = configured_;
    const auto missing = temporary ? std::vector<fs::path>{} : removeMissingHardDisks(system_, settings);
    const auto disks = temporary ? std::span<const HardDiskConnection>(&*temporary, 1)
        : std::span<const HardDiskConnection>(settings.hardDisks);
    const auto bus = disks.empty() ? X68000DiskInterface::sasi : disks.front().bus;
    X68000Roms roms{roms_.ipl, roms_.cgrom};
    X68000PowerState power;
    if (mode != Boot::temporary) {
        power.sram = machine_ && (!temporaryDisk_ || mode == Boot::floppy)
            ? machine_->bus().sram() : savedSram_;
    }
    if (bus != X68000DiskInterface::sasi) {
        const bool internal = bus == X68000DiskInterface::scsiInternal;
        const auto& rom = internal ? roms_.scsiInternal : roms_.scsiExternal;
        if (rom.empty()) throw std::runtime_error(internal ? uiText(Message::NeedInternalRom)
            : uiText(Message::NeedExternalRom));
        (internal ? roms.scsiInternal : roms.scsiExternal) = rom;
    }
    if (mode == Boot::temporary) {
        // Seed the zeroed temporary SRAM for the selected IPL boot route.
        constexpr std::array<std::uint8_t, 8> sramId{0x82, 0x77, 0x36, 0x38, 0x30, 0x30, 0x30, 0x57};
        std::ranges::copy(sramId, power.sram.begin());
        power.sram[9] = static_cast<std::uint8_t>(config_.ramMiB << 4);
        power.sram[0x1d] = 0x10;
        power.sram[0x28] = 15;
        // Use the XVI IPL's default text palette for a subsequent floppy boot.
        constexpr std::array<std::uint8_t, 12> textPalette{0x00, 0x00, 0xf8, 0x3e, 0xff, 0xc0,
            0xff, 0xfe, 0xde, 0x6c, 0x40, 0x22};
        std::ranges::copy(textPalette, power.sram.begin() + 0x2e);
        if (bus == X68000DiskInterface::sasi) {
            power.sram[0x18] = 0x80;
            power.sram[0x5a] = 1;
        } else {
            const bool internal = bus == X68000DiskInterface::scsiInternal;
            power.sram[0x18] = 0xa0;
            power.sram[0x0d] = internal ? 0xfc : 0xea;
            power.sram[0x0f] = internal ? 0 : 0x20;
        }
    }
    auto bootConfig = config_;
    if (!temporary && WindrvShare::available(sharedFolder_)) {
        bootConfig.sharedFolder = sharedFolder_;
        bootConfig.sharedFolderWritable = sharedFolderWritable_;
    }
    auto next = std::make_unique<X68000>(std::move(roms), power, bootConfig);
    for (const auto& disk : disks) {
        if (!next->bus().mountHardDiskFile(disk.bus, system_ / disk.path, !disk.writable, disk.id)) {
            const auto path = (system_ / disk.path).u8string();
            throw std::runtime_error(uiText(Message::OpenDiskMode) + std::string(path.begin(), path.end()));
        }
    }
    for (unsigned drive = 0; drive < std::min<std::size_t>(floppies_.size(), config_.floppyDrives); ++drive) {
        const auto& disk = floppies_[drive];
        if (!disk.path.empty() && !disk.writable()) next->bus().mountFloppy(drive, loadFloppy(disk.path));
    }
    if (machine_ && !confirmFloppyChanges()) return;
    persistSram();
    for (unsigned drive = 0; drive < std::min<std::size_t>(floppies_.size(), config_.floppyDrives); ++drive) {
        const auto& disk = floppies_[drive];
        if (disk.writable()) next->bus().mountFloppy(drive, *FloppyImage::xdf(disk.saved, false), true);
    }
    next->reset();
    if (midiOutput_) {
        midiOutput_->silence(true);
        next->bus().setMidiEnabled(true);
    }
    releaseInputs();
    machine_ = std::move(next);
    temporaryDisk_ = std::move(temporary);
    if (floppies_.size() != config_.floppyDrives) {
        const auto previous = static_cast<unsigned>(floppies_.size());
        floppies_.resize(config_.floppyDrives);
        buildFloppyMenus(previous);
        DrawMenuBar(hwnd_);
    }
    bootOptKeyAt_ = mode == Boot::floppy ? std::optional<std::uint64_t>{0} : std::nullopt;
    runningRam_ = config_.ramMiB;
    paused_ = unavailable_ = false;
    deadline_ = machine_->nanoseconds();
    frameNumber_ = 0;
    redraw_ = resetHostClock_ = true;
    diskLampUntil_.fill(0);
    updateTitle();
    if (!missing.empty()) {
        std::string warning = uiText(Message::MissingConfiguredDisks);
        for (const auto& file : missing) {
            const auto path = file.u8string();
            warning += '\n';
            warning.append(path.begin(), path.end());
        }
        configured_ = std::move(settings);
        try {
            saveSettings(system_, configured_);
            warning += uiText(Message::RemovedMissingDisks);
        } catch (const std::exception& error) {
            warning += uiText(Message::CannotSaveDiskRemoval);
            warning += error.what();
        }
        if (!SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, "ace68k", warning.c_str(), window_.get())) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "%s", warning.c_str());
        }
    }
}

void Frontend::updateTitle()
{
    std::wstring title = L"ace68k";
    title += config_.cpuMode == X68000CpuMode::mhz10 ? L" - 10 MHz" : L" - 16 MHz";
    title += L" / " + std::to_wstring(runningRam_) + L" MiB";
    if (fullSpeed_ && speedRatio_) {
        const auto ratio = *speedRatio_;
        const int decimals = ratio < 1 ? 3 : ratio < 10 ? 2 : 1;
        title += std::format(L" - {:.{}f}x", ratio, decimals);
    }
    SetWindowTextW(hwnd_, title.c_str());
    CheckMenuItem(menu_, speed10, MF_BYCOMMAND | (config_.cpuMode == X68000CpuMode::mhz10 ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(menu_, speed16, MF_BYCOMMAND | (config_.cpuMode == X68000CpuMode::mhz16 ? MF_CHECKED : MF_UNCHECKED));
    for (unsigned n = 1; n <= 12; ++n) {
        CheckMenuItem(menu_, ram1 + n - 1, MF_BYCOMMAND | (n == config_.ramMiB ? MF_CHECKED : MF_UNCHECKED));
    }
    for (unsigned count = X68000Fdc::minDrives; count <= X68000Fdc::maxDrives; ++count) {
        CheckMenuItem(menu_, floppyCount2 + count - X68000Fdc::minDrives,
            MF_BYCOMMAND | (count == config_.floppyDrives ? MF_CHECKED : MF_UNCHECKED));
    }
    CheckMenuItem(menu_, pauseMachine, MF_BYCOMMAND | (paused_ ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuRadioItem(menu_, selectSharedFolder, selectWritableFolder,
        sharedFolder_.empty() ? disableSharedFolder : sharedFolderWritable_ ? selectWritableFolder : selectSharedFolder,
        MF_BYCOMMAND);
    CheckMenuItem(menu_, toggleFullSpeed, MF_BYCOMMAND | (fullSpeed_ ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(menu_, toggleAudioFiltering, MF_BYCOMMAND | (config_.audioFiltering ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(menu_, toggleDeviceWaits, MF_BYCOMMAND | (config_.deviceWaits ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(menu_, mouseCapture, MF_BYCOMMAND | (captured_ ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(menu_, toggleDiskActivity, MF_BYCOMMAND | (configured_.diskActivity ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuRadioItem(stretchMenu_, stretch1x, stretch1x + static_cast<unsigned>(windowStretchFactors.size()) - 1,
        stretch1x + static_cast<unsigned>(configured_.windowStretch), MF_BYCOMMAND);
    CheckMenuItem(menu_, fullScreen, MF_BYCOMMAND
        | (SDL_GetWindowFlags(window_.get()) & SDL_WINDOW_FULLSCREEN ? MF_CHECKED : MF_UNCHECKED));
}

void Frontend::command(unsigned action)
{
    if (action >= midiChoice) {
        const auto selection = action - midiChoice;
        if (selection == selectedMidi_ || selection > midiPorts_.size()) return;
        auto output = selection ? std::make_unique<WindowsMidiOutput>(midiPorts_[selection - 1].id) : nullptr;
        midiOutput_ = std::move(output);
        selectedMidi_ = selection;
        if (machine_) machine_->bus().setMidiEnabled(bool(midiOutput_));
        CheckMenuRadioItem(midiMenu_, midiChoice, midiChoice + static_cast<unsigned>(midiPorts_.size()), action, MF_BYCOMMAND);
        return;
    }
    if (action >= joystickChoice) {
        const auto index = action - joystickChoice;
        const auto choice = index / Gamepads::portCount;
        if (choice < joystickChoices_.size()) {
            gamepads_.select(index % Gamepads::portCount, joystickChoices_[choice]);
            joystickMenuChanged_ = true;
        }
        return;
    }
    const bool writable = action >= mountWritableFd0 && action < mountWritableFd0 + floppies_.size();
    if (writable || (action >= mountFd0 && action < mountFd0 + floppies_.size())) {
        const auto drive = action - (writable ? mountWritableFd0 : mountFd0);
        auto path = chooseFile(hwnd_, writable ? wide(Message::InsertWritable) : wide(Message::InsertReadOnly),
            writable ? wide(Message::WritableFloppyFilter) : wide(Message::FloppyFilter));
        if (!path.empty()) {
            auto image = loadFloppy(path, writable);
            if (!confirmFloppyChanges(drive)) return;
            MountedFloppy disk{std::move(path), {}};
            if (writable) disk.saved.assign(image.bytes().begin(), image.bytes().end());
            if (!machine_->bus().mountFloppy(drive, std::move(image), writable)) {
                throw std::runtime_error(uiText(Message::DriveBusy));
            }
            floppies_[drive] = std::move(disk);
            updateDriveMenu(drive);
        }
    } else if (action >= saveFd0 && action < saveFd0 + floppies_.size()) {
        saveFloppy(action - saveFd0);
    } else if (action >= ejectFd0 && action < ejectFd0 + floppies_.size()) {
        const auto drive = action - ejectFd0;
        if (!confirmFloppyChanges(drive)) return;
        if (!machine_->bus().ejectFloppy(drive)) {
            throw std::runtime_error(uiText(Message::DriveBusy));
        }
        floppies_[drive] = {};
        updateDriveMenu(drive);
    } else if (action >= ram1 && action < ram1 + 12) {
        auto settings = configured_;
        settings.machine.ramMiB = action - ram1 + 1;
        storeSettings(std::move(settings));
        config_.ramMiB = configured_.machine.ramMiB;
    } else if (action >= floppyCount2 && action <= floppyCount2 + X68000Fdc::maxDrives - X68000Fdc::minDrives) {
        auto settings = configured_;
        settings.machine.floppyDrives = action - floppyCount2 + X68000Fdc::minDrives;
        storeSettings(std::move(settings));
        config_.floppyDrives = configured_.machine.floppyDrives;
    } else if (action == toggleDiskActivity || (action >= stretch1x && action < stretch1x + windowStretchFactors.size())) {
        auto settings = configured_;
        if (action == toggleDiskActivity) settings.diskActivity = !settings.diskActivity;
        else settings.windowStretch = static_cast<WindowStretch>(action - stretch1x);
        storeSettings(std::move(settings));
        resizeWindowed();
        redraw_ = true;
    } else {
        switch (action) {
        case openSasi: case openScsi: case openScsiExternal:
        case openWritableSasi: case openWritableScsi: case openWritableScsiExternal: {
            const bool writableDisk = action >= openWritableSasi && action <= openWritableScsiExternal;
            const auto interface = (action == openSasi || action == openWritableSasi) ? X68000DiskInterface::sasi
                : (action == openScsi || action == openWritableScsi) ? X68000DiskInterface::scsiInternal : X68000DiskInterface::scsiExternal;
            if ((interface == X68000DiskInterface::scsiInternal && roms_.scsiInternal.empty())
                || (interface == X68000DiskInterface::scsiExternal && roms_.scsiExternal.empty())) break;
            auto path = chooseFile(hwnd_, writableDisk ? wide(Message::OpenWritableDisk) : wide(Message::OpenReadOnlyDisk),
                hardDiskFilter(interface));
            if (path.empty()) break;
            boot(Boot::temporary, HardDiskConnection{interface, std::move(path), writableDisk});
            break;
        }
        case selectSharedFolder: case selectWritableFolder: {
            auto path = chooseSharedFolder(hwnd_);
            if (path.empty()) break;
            if (!WindrvShare::available(path)) throw std::runtime_error(uiText(Message::InvalidSharedFolder));
            if (action == selectWritableFolder) {
                const auto warning = path.wstring() + L"\n\n" + wide(Message::ConfirmWritableFolder);
                if (MessageBoxW(hwnd_, warning.c_str(), wide(Message::SharedFolder),
                        MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) break;
            }
            sharedFolder_ = std::move(path);
            sharedFolderWritable_ = action == selectWritableFolder;
            break;
        }
        case disableSharedFolder: sharedFolder_.clear(); sharedFolderWritable_ = false; break;
        case configureHardDisk: {
            HardDiskSettingsDialog dialog{system_, roms_, configured_.hardDisks};
            const auto result = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(ACE68K_DISK_SETTINGS_DIALOG_ID),
                hwnd_, hardDiskSettingsDialog, reinterpret_cast<LPARAM>(&dialog));
            if (result == -1) throw std::runtime_error(uiText(Message::OpenHardDiskSettings));
            if (result == IDOK) {
                auto settings = configured_;
                settings.hardDisks = std::move(dialog.disks);
                storeSettings(std::move(settings));
            }
            break;
        }
        case createBlankFloppy: {
            const auto path = chooseFile(hwnd_, wide(Message::CreateFloppy),
                wide(Message::BlankFloppyFilter), L"blank", L"xdf");
            if (path.empty()) break;
            if (!rawFloppyExtension(path)) throw std::runtime_error(uiText(Message::SaveFloppyType));
            saveNewFloppy(path, FloppyImage::blankXdf());
            break;
        }
        case createBlankHardDisk: {
            BlankHardDisk blank;
            const auto result = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(ACE68K_HARD_DISK_DIALOG_ID),
                hwnd_, blankHardDiskDialog, reinterpret_cast<LPARAM>(&blank));
            if (result == -1) throw std::runtime_error(uiText(Message::OpenNewHardDisk));
            if (result != IDOK) break;
            const bool isSasi = blank.interface == X68000DiskInterface::sasi;
            const auto extension = isSasi ? L"hdf" : L"hds";
            const auto path = chooseFile(hwnd_, wide(Message::SaveBlankDisk),
                isSasi ? wide(Message::BlankSasiFilter) : wide(Message::BlankScsiFilter),
                L"blank", extension);
            if (path.empty()) break;
            if (_wcsicmp(path.extension().c_str(), isSasi ? L".hdf" : L".hds") != 0) {
                throw std::runtime_error(isSasi ? uiText(Message::SaveSasiFormat) : uiText(Message::SaveScsiFormat));
            }
            saveNewHardDisk(path, blank.bytes);
            break;
        }
        case powerOn: boot(); break;
        case bootFromFloppy: boot(Boot::floppy); break;
        case resetMachine:
            bootOptKeyAt_.reset();
            if (midiOutput_) midiOutput_->silence(true);
            machine_->reset();
            frameNumber_ = 0;
            paused_ = unavailable_ = false;
            redraw_ = true;
            break;
        case pauseMachine:
            if (machine_ && !unavailable_) {
                paused_ = !paused_;
                if (paused_ && midiOutput_) midiOutput_->silence(false);
            }
            break;
        case toggleFullSpeed:
            fullSpeed_ = !fullSpeed_;
            if (fullSpeed_ && midiOutput_) midiOutput_->silence(false);
            setRenderVSync(!fullSpeed_);
            speedRatio_.reset();
            break;
        case toggleAudioFiltering: {
            auto settings = configured_;
            settings.machine.audioFiltering = !config_.audioFiltering;
            storeSettings(std::move(settings));
            config_.audioFiltering = configured_.machine.audioFiltering;
            if (machine_) machine_->bus().setAudioFiltering(config_.audioFiltering);
            break;
        }
        case toggleDeviceWaits: {
            auto settings = configured_;
            settings.machine.deviceWaits = !config_.deviceWaits;
            storeSettings(std::move(settings));
            config_.deviceWaits = configured_.machine.deviceWaits;
            if (machine_) machine_->bus().setDeviceWaits(config_.deviceWaits);
            break;
        }
        case speed10: case speed16: {
            auto settings = configured_;
            settings.machine.cpuMode = action == speed10 ? X68000CpuMode::mhz10 : X68000CpuMode::mhz16;
            storeSettings(std::move(settings));
            config_.cpuMode = configured_.machine.cpuMode;
            if (machine_) machine_->setCpuMode(config_.cpuMode);
            break;
        }
        case fullScreen: setFullscreen(!(SDL_GetWindowFlags(window_.get()) & SDL_WINDOW_FULLSCREEN)); break;
        case mouseCapture: captureMouse(!captured_); break;
        case scalePixelArt: case scaleNearest: case scaleBilinear: {
            const auto mode = scalingFilters[action - scalePixelArt].mode;
            auto settings = configured_;
            settings.displayFilter = static_cast<DisplayFilter>(action - scalePixelArt);
            storeSettings(std::move(settings));
            scalingFilter_ = action;
            if (texture_) requireSdl(SDL_SetTextureScaleMode(texture_.get(), mode), uiText(Message::SetScaling));
            CheckMenuRadioItem(scalingMenu_, scalePixelArt, scaleBilinear, action, MF_BYCOMMAND);
            redraw_ = true;
            break;
        }
        case aboutApp: showAbout(hwnd_); break;
        case quitApp:
            if (confirmFloppyChanges()) {
                persistSram();
                rememberWindowPosition();
                auto settings = configured_;
                settings.windowPosition = windowedPosition_;
                settings.fullscreen = (SDL_GetWindowFlags(window_.get()) & SDL_WINDOW_FULLSCREEN) != 0;
                storeSettings(std::move(settings));
                running_ = false;
            }
            break;
        }
    }
    updateTitle();
}

void Frontend::captureMouse(bool enabled)
{
    requireSdl(SDL_SetWindowRelativeMouseMode(window_.get(), enabled), uiText(Message::MouseCapture));
    captured_ = enabled;
    if (!enabled && machine_) machine_->mouse(0, 0, false, false);
    updateTitle();
}

void Frontend::key(const SDL_KeyboardEvent& event)
{
    if (event.repeat) return;
    switch (event.scancode) {
    case SDL_SCANCODE_F11: if (event.down) pendingCommand_ = mouseCapture; return;
    case SDL_SCANCODE_F12: if (event.down) pendingCommand_ = toggleFullSpeed; return;
    case SDL_SCANCODE_END: if (event.down) pendingCommand_ = resetMachine; return;
    default: break;
    }
    const unsigned code = guestCode(event.scancode);
    if (!machine_ || !code || paused_ || unavailable_ || pressed_[event.scancode] == event.down) return;
    pressed_.set(event.scancode, event.down);
    setGuestKey(code, event.down);
}

void Frontend::setGuestKey(unsigned code, bool down)
{
    auto& owners = keyOwners_[code];
    if (down ? owners++ == 0 : --owners == 0) {
        machine_->key(static_cast<std::uint8_t>(code), down);
    }
}

void Frontend::releaseInputs()
{
    if (machine_) {
        for (unsigned code = 1; code < keyOwners_.size(); ++code) {
            if (keyOwners_[code]) machine_->key(static_cast<std::uint8_t>(code), false);
        }
        machine_->mouse(0, 0, false, false);
        gamepads_.writeTo(*machine_, false);
    }
    pressed_.reset();
    keyOwners_.fill(0);
    heldMenuKey_.reset();
}

void Frontend::event(const SDL_Event& e)
{
    switch (e.type) {
    case SDL_EVENT_QUIT: case SDL_EVENT_WINDOW_CLOSE_REQUESTED: pendingCommand_ = quitApp; break;
    case SDL_EVENT_WINDOW_EXPOSED: case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: redraw_ = true; break;
    case SDL_EVENT_WINDOW_MOVED: rememberWindowPosition(); break;
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
        resizeWindowed();
        redraw_ = true;
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        releaseInputs();
        if (captured_) captureMouse(false);
        break;
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: key(e.key); break;
    case SDL_EVENT_GAMEPAD_ADDED: joystickMenuChanged_ |= gamepads_.add(e.gdevice.which); break;
    case SDL_EVENT_GAMEPAD_REMOVED: joystickMenuChanged_ |= gamepads_.remove(e.gdevice.which); break;
    case SDL_EVENT_GAMEPAD_REMAPPED: joystickMenuChanged_ = true; break;
    case SDL_EVENT_MOUSE_MOTION: case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: {
        const bool fullscreen = SDL_GetWindowFlags(window_.get()) & SDL_WINDOW_FULLSCREEN;
        if (fullscreen && e.type != SDL_EVENT_MOUSE_MOTION && e.button.button == SDL_BUTTON_RIGHT) {
            if (e.type == SDL_EVENT_MOUSE_BUTTON_UP) pendingCommand_ = fullscreenPopup;
            break;
        }
        if (machine_ && captured_ && !paused_ && !unavailable_) {
            const auto buttons = SDL_GetMouseState(nullptr, nullptr);
            const auto move = e.type == SDL_EVENT_MOUSE_MOTION;
            machine_->mouse(move ? static_cast<int>(e.motion.xrel) : 0, move ? static_cast<int>(e.motion.yrel) : 0,
                (buttons & SDL_BUTTON_LMASK) != 0, !fullscreen && (buttons & SDL_BUTTON_RMASK) != 0);
        }
        break;
    }
    }
}

bool Frontend::resetAudioStream()
{
    audioPlaying_ = false;
    if (resampler_) resampler_->reset();
    return SDL_PauseAudioStreamDevice(stream_.get()) && SDL_ClearAudioStream(stream_.get());
}

bool Frontend::queueAudio()
{
    SDL_AudioSpec device{};
    if (!SDL_GetAudioStreamFormat(stream_.get(), nullptr, &device) || device.freq <= 0) {
        return false;
    }
    if (!resampler_ || resampler_->outputRate() != device.freq) {
        if (resampler_ && !resetAudioStream()) return false;
        const SDL_AudioSpec input{SDL_AUDIO_F32, 2, device.freq};
        if (!SDL_SetAudioStreamFormat(stream_.get(), &input, nullptr)) return false;
        resampler_.emplace(device.freq);
    }

    constexpr int frameBytes = sizeof(X68000AudioSample);
    static_assert(frameBytes == 2 * sizeof(float) && offsetof(X68000AudioSample, right) == sizeof(float));
    std::int64_t capacityFrames = device.freq / 8;
    std::int64_t periodFrames = device.freq / 100;
    if (fullSpeed_ || !audioPlaying_) {
        SDL_AudioSpec playback{};
        int bufferFrames{};
        if (SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(stream_.get()), &playback, &bufferFrames)
            && playback.freq > 0 && bufferFrames > 0) {
            periodFrames = std::max<std::int64_t>(1, std::int64_t{bufferFrames} * device.freq / playback.freq);
        }
    }
    if (fullSpeed_) capacityFrames = periodFrames;
    const int queuedBytes = SDL_GetAudioStreamQueued(stream_.get());
    if (queuedBytes < 0) return false;
    const auto queuedFrames = queuedBytes / frameBytes;
    const auto freeFrames = std::max<std::int64_t>(0, capacityFrames - queuedFrames);
    const auto pcm = machine_->bus().takeAudio();
    resampler_->convert(pcm, convertedAudio_, static_cast<std::size_t>(freeFrames));
    const int frames = static_cast<int>(convertedAudio_.size());
    if (frames && !SDL_PutAudioStreamData(stream_.get(), convertedAudio_.data(), frames * frameBytes)) return false;
    if (!audioPlaying_ && queuedFrames + frames >= std::min(periodFrames, capacityFrames)) {
        audioPlaying_ = SDL_ResumeAudioStreamDevice(stream_.get());
        return audioPlaying_;
    }
    return true;
}

bool Frontend::advance(unsigned menuKey)
{
    const auto now = SDL_GetTicksNS();
    if (std::exchange(resetHostClock_, false)) {
        releaseInputs();
        if (stream_ && !resetAudioStream()) stream_.reset();
        if (machine_) {
            deadline_ = machine_->nanoseconds();
            machine_->bus().captureAudio(bool(stream_));
            speedSampleGuest_ = deadline_;
        }
        hostTime_ = now;
        speedSampleHost_ = now;
        nextPresent_ = 0;
    }
    const auto elapsed = std::min<std::uint64_t>(now - std::exchange(hostTime_, now), 100'000'000);
    if (machine_) gamepads_.writeTo(*machine_,
        (SDL_GetWindowFlags(window_.get()) & SDL_WINDOW_INPUT_FOCUS) != 0);
    if (!machine_ || paused_ || unavailable_ || menuOpen_) return false;
    const auto start = machine_->nanoseconds();
    if (menuKey) {
        setGuestKey(menuKey, true);
        heldMenuKey_ = HeldMenuKey{menuKey, start + menuKeyHoldNs};
    }
    constexpr std::uint64_t executionSliceNs = 4'000'000;
    deadline_ = fullSpeed_ ? start + executionSliceNs : deadline_ + elapsed;
    while (machine_->nanoseconds() < deadline_) {
        const auto before = machine_->nanoseconds();
        if (bootOptKeyAt_ && before >= *bootOptKeyAt_) {
            // The IPL samples the serial keyboard during startup while OPT.1 is held.
            constexpr std::uint64_t releaseNs = 2'200'000'000;
            constexpr std::uint8_t opt1 = 0x72;
            machine_->key(opt1, before < releaseNs);
            if (before < releaseNs) *bootOptKeyAt_ += 20'000'000;
            else bootOptKeyAt_.reset();
        }
        const auto result = machine_->step();
        if (heldMenuKey_ && machine_->nanoseconds() >= heldMenuKey_->releaseAt) {
            setGuestKey(heldMenuKey_->code, false);
            heldMenuKey_.reset();
        }
        if (result.status == StepStatus::unimplemented || result.status == StepStatus::halted) {
            unavailable_ = true;
            if (midiOutput_) midiOutput_->silence(true);
            updateTitle();
            break;
        }
        if (machine_->nanoseconds() == before) {
            deadline_ = before;
            break;
        }
        if (machine_->bus().takeWindrvActivity()) {
            const auto completed = SDL_GetTicksNS();
            if (completed - now >= executionSliceNs) {
                // Service events between synchronous requests. Keep the guest deadline,
                // but don't turn a slow host I/O slice into another catch-up burst.
                hostTime_ = completed;
                break;
            }
        }
    }
    if (stream_ && !queueAudio()) {
        stream_.reset();
        machine_->bus().captureAudio(false);
    }
    if (midiOutput_) {
        midiOutput_->submit(machine_->bus().takeMidi(), !fullSpeed_ && !unavailable_);
        if (const auto error = midiOutput_->takeError()) SDL_LogWarn(SDL_LOG_CATEGORY_AUDIO, "MIDI output error %u", error);
    }
    if (fullSpeed_ && !unavailable_ && now - speedSampleHost_ >= 500'000'000) {
        const auto measuredAt = SDL_GetTicksNS();
        const auto guest = machine_->nanoseconds();
        speedRatio_ = static_cast<double>(guest - speedSampleGuest_) / static_cast<double>(measuredAt - speedSampleHost_);
        speedSampleHost_ = measuredAt;
        speedSampleGuest_ = guest;
        updateTitle();
    }
    return machine_->nanoseconds() != start;
}

void Frontend::setRenderVSync(bool enabled)
{
    if (!SDL_SetRenderVSync(renderer_.get(), enabled ? 1 : SDL_RENDERER_VSYNC_DISABLED)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_RENDER, "Cannot %s V-Sync: %s",
            enabled ? "enable" : "disable", SDL_GetError());
    }
}

void Frontend::drawDiskLamps(unsigned lamps, const SDL_FRect& bounds, float scale)
{
    constexpr std::array labels{"FD0", "FD1", "FD2", "FD3", "HDD"};
    SDL_SetRenderDrawColor(renderer_.get(), 33, 39, 47, 255);
    SDL_RenderFillRect(renderer_.get(), &bounds);
    scale = std::min(scale, bounds.w / (diskLampSpacing * static_cast<float>(floppies_.size() + 1) + 8));
    SDL_SetRenderScale(renderer_.get(), scale, scale);
    const float left = bounds.x / scale;
    const float y = (bounds.y + bounds.h / 2) / scale - 4;
    for (std::size_t slot = 0; slot <= floppies_.size(); ++slot) {
        const auto device = slot == floppies_.size() ? X68000Fdc::maxDrives : slot;
        const float x = left + 8 + diskLampSpacing * static_cast<float>(slot);
        const SDL_FRect lamp{x, y, 8, 8};
        if (lamps & (1u << device)) SDL_SetRenderDrawColor(renderer_.get(), 255, 190, 67, 255);
        else SDL_SetRenderDrawColor(renderer_.get(), 104, 112, 124, 255);
        SDL_RenderFillRect(renderer_.get(), &lamp);
        SDL_SetRenderDrawColor(renderer_.get(), 211, 222, 233, 255);
        SDL_RenderDebugText(renderer_.get(), x + 12, y, labels[device]);
    }
    SDL_SetRenderScale(renderer_.get(), 1, 1);
    SDL_SetRenderDrawColor(renderer_.get(), 16, 19, 23, 255);
}

void Frontend::render()
{
    const auto* frame = machine_ ? &machine_->bus().video().frame() : nullptr;
    const bool hasFrame = frame && !frame->rgb.empty();
    const bool changed = hasFrame && frame->number != frameNumber_;
    const auto now = SDL_GetTicksNS();
    const bool showLamps = configured_.diskActivity;
    unsigned lamps = 0;
    if (showLamps) {
        for (std::size_t i = 0; i < diskLampUntil_.size(); ++i) {
            if (now < diskLampUntil_[i]) lamps |= 1u << i;
        }
    }
    if (!redraw_ && !changed && lamps == displayedDiskLamps_) return;
    if (fullSpeed_) {
        if (!redraw_ && now < nextPresent_) return;
        nextPresent_ = now + 16'666'667;
    }
    redraw_ = false;
    displayedDiskLamps_ = lamps;
    int outputWidth{}, outputHeight{};
    float stripScale = 0;
    if (showLamps) {
        requireSdl(SDL_GetRenderOutputSize(renderer_.get(), &outputWidth, &outputHeight), uiText(Message::SetDisplaySize));
        stripScale = std::min({SDL_GetWindowDisplayScale(window_.get()),
            outputWidth / (diskLampSpacing * static_cast<float>(floppies_.size() + 1) + 8),
            (outputHeight - 1) / diskStripHeight});
    }
    const float stripHeight = diskStripPixelHeight(stripScale);
    const float videoHeight = outputHeight - stripHeight;
    SDL_FRect strip{0, videoHeight, static_cast<float>(outputWidth), stripHeight};
    requireSdl(SDL_RenderClear(renderer_.get()), uiText(Message::ClearDisplay));
    if (hasFrame) {
        if (!texture_ || width_ != frame->width || height_ != frame->height) {
            width_ = frame->width;
            height_ = frame->height;
            texture_.reset(SDL_CreateTexture(renderer_.get(), SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_STREAMING,
                static_cast<int>(width_), static_cast<int>(height_)));
            requireSdl(bool(texture_), uiText(Message::CreateTexture));
            requireSdl(SDL_SetTextureScaleMode(texture_.get(), scalingFilters[scalingFilter_ - scalePixelArt].mode),
                uiText(Message::SetScaling));
        }
        if (changed) {
            requireSdl(SDL_UpdateTexture(texture_.get(), nullptr, frame->rgb.data(), static_cast<int>(width_ * 4)),
                uiText(Message::UploadFrame));
            frameNumber_ = frame->number;
        }
        const int logicalWidth = static_cast<int>(width_ * frame->pixelAspectWidth);
        const int logicalHeight = static_cast<int>(height_ * frame->pixelAspectHeight);
        SDL_FRect destination{};
        if (stripScale > 0) {
            requireSdl(SDL_SetRenderLogicalPresentation(renderer_.get(), 0, 0, SDL_LOGICAL_PRESENTATION_DISABLED),
                uiText(Message::SetDisplaySize));
            const float scale = std::min(static_cast<float>(outputWidth) / logicalWidth, videoHeight / logicalHeight);
            destination.w = logicalWidth * scale;
            destination.h = logicalHeight * scale;
            destination.x = (outputWidth - destination.w) / 2;
            destination.y = (videoHeight - destination.h) / 2;
            if (SDL_GetWindowFlags(window_.get()) & SDL_WINDOW_FULLSCREEN) {
                strip.x = destination.x;
                strip.w = destination.w;
            }
        } else {
            requireSdl(SDL_SetRenderLogicalPresentation(renderer_.get(), logicalWidth, logicalHeight,
                SDL_LOGICAL_PRESENTATION_LETTERBOX), uiText(Message::SetDisplaySize));
        }
        requireSdl(SDL_RenderTexture(renderer_.get(), texture_.get(), nullptr, stripScale > 0 ? &destination : nullptr),
            uiText(Message::DrawDisplay));
    } else {
        SDL_SetRenderLogicalPresentation(renderer_.get(), 0, 0, SDL_LOGICAL_PRESENTATION_DISABLED);
        SDL_SetRenderDrawColor(renderer_.get(), 211, 222, 233, 255);
        // SDL's debug font only provides ASCII glyphs.
        SDL_RenderDebugText(renderer_.get(), 24, 28, uiLanguage == Language::Japanese ? "..." : "Waiting for guest video...");
        SDL_SetRenderDrawColor(renderer_.get(), 16, 19, 23, 255);
    }
    if (stripScale > 0) drawDiskLamps(lamps, strip, stripScale);
    requireSdl(SDL_RenderPresent(renderer_.get()), uiText(Message::PresentDisplay));
}

void Frontend::run()
{
    hostTime_ = SDL_GetTicksNS();
    while (running_) {
        SDL_Event e{};
        while (SDL_PollEvent(&e)) event(e);
        unsigned menuKey = 0;
        if (auto action = std::exchange(pendingCommand_, 0u)) {
            const bool popup = action == fullscreenPopup;
            try {
                if (popup) {
                    if (captured_) requireSdl(SDL_SetWindowRelativeMouseMode(window_.get(), false), uiText(Message::ReleaseMouse));
                    requireSdl(SDL_ShowCursor(), uiText(Message::ShowMenuCursor));
                    action = showFullscreenMenu();
                }
                if (action >= sendXf1 && action < sendXf1 + xfKeyCount) {
                    menuKey = firstXfCode + action - sendXf1;
                } else if (action) {
                    command(action);
                }
            } catch (const std::exception& error) {
                SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "ace68k", error.what(), window_.get());
            }
            if (popup && captured_ && running_) {
                captureMouse((SDL_GetWindowFlags(window_.get()) & SDL_WINDOW_INPUT_FOCUS) != 0);
            }
            resetHostClock_ = true;
        }
        if (!running_) break;
        if (joystickMenuChanged_ && !menuOpen_) updateJoystickMenu();
        updateCursor();
        const bool advanced = advance(menuKey);
        if (advanced) {
            const auto activity = machine_->bus().takeDiskActivity();
            if (activity) {
                const auto until = SDL_GetTicksNS() + diskLampHoldNs;
                for (std::size_t i = 0; i < diskLampUntil_.size(); ++i) {
                    if (activity & (1u << i)) diskLampUntil_[i] = until;
                }
            }
        }
        for (unsigned drive = 0; drive < floppies_.size(); ++drive) {
            if (floppies_[drive].path.empty()) continue;
            if (!pendingCommand_ && machine_->bus().takeFloppyEjectRequest(drive)) pendingCommand_ = ejectFd0 + drive;
            if (machine_->bus().floppyImage(drive).empty()) {
                floppies_[drive] = {};
                updateDriveMenu(drive);
            }
        }
        render();
        if (!advanced || (!fullSpeed_ && machine_->nanoseconds() >= deadline_)) SDL_Delay(1);
    }
}

}

int main(int argc, char** argv)
{
    const std::span args(argv + 1, static_cast<std::size_t>(argc - 1));
    if (std::ranges::any_of(args, [](const char* arg) { return std::string_view(arg) == "--help"; })) {
        writeOutput(STD_OUTPUT_HANDLE, usage);
        return 0;
    }
    StartupOptions options;
    try {
        options = parseOptions(args);
    } catch (const std::invalid_argument& error) {
        writeOutput(STD_ERROR_HANDLE, std::string(error.what()) + "\n");
        return 2;
    }
    try {
        uiLanguage = selectLanguage(options.language);
        const auto iconResource = std::to_string(ACE68K_ICON_RESOURCE_ID);
        SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON, iconResource.c_str());
        SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON_SMALL, iconResource.c_str());
        requireSdl(SDL_Init(SDL_INIT_VIDEO), uiText(Message::InitSdl));
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_INPUT, "Cannot initialize gamepads: %s", SDL_GetError());
        }
        const auto system = systemDirectory(options.system);
        const auto configured = loadSettings(system);
        Frontend app(system, configured, options.overrides.applyTo(configured),
            loadStartupRoms(system), loadSram(system));
        app.run();
    } catch (const std::exception& error) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, uiText(Message::StartupError), error.what(), nullptr);
        SDL_Quit();
        return 1;
    }
    SDL_Quit();
    return 0;
}
