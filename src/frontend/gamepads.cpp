#include "gamepads.h"

#include "machine/x68000.h"

#include <algorithm>
#include <utility>

namespace ace68k {
namespace {

std::uint8_t pressed(SDL_Gamepad* pad)
{
    constexpr int deadZone = 8192;
    const bool left = SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_LEFT);
    const bool right = SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
    const bool up = SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_UP);
    const bool down = SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_DOWN);
    const int x = left || right ? int(right) - int(left) :
        SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX);
    const int y = up || down ? int(down) - int(up) :
        SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY);
    const int xThreshold = left || right ? 0 : deadZone;
    const int yThreshold = up || down ? 0 : deadZone;
    return (y < -yThreshold ? 0x01 : 0) | (y > yThreshold ? 0x02 : 0) |
        (x < -xThreshold ? 0x04 : 0) | (x > xThreshold ? 0x08 : 0) |
        (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_SOUTH) ? 0x20 : 0) |
        (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_EAST) ? 0x40 : 0);
}

} // namespace

bool Gamepads::add(SDL_JoystickID id)
{
    if (std::ranges::find(devices_, id, &Device::id) != devices_.end()) return false;
    auto* handle = SDL_OpenGamepad(id);
    if (!handle) return false;
    devices_.push_back({id, {handle, SDL_CloseGamepad}});
    const auto port = std::ranges::find_if(ports_, [](const Port& entry) { return entry.automatic && !entry.id; });
    if (port != ports_.end()) port->id = id;
    return true;
}

bool Gamepads::remove(SDL_JoystickID id)
{
    if (!std::erase_if(devices_, [id](const Device& device) { return device.id == id; })) return false;
    for (auto& port : ports_) {
        if (port.id == id) port.id = 0;
    }
    return true;
}

void Gamepads::select(unsigned port, SDL_JoystickID id)
{
    if (id && std::ranges::find(devices_, id, &Device::id) == devices_.end()) return;
    auto& target = ports_[port];
    auto& other = ports_[1 - port];
    if (id && other.id == id) {
        other.id = target.id;
        other.automatic = false;
    }
    target = {id, false};
}

void Gamepads::writeTo(X68000& machine, bool enabled) const
{
    for (unsigned port = 0; port < ports_.size(); ++port) {
        const auto device = std::ranges::find(devices_, ports_[port].id, &Device::id);
        auto* pad = device == devices_.end() ? nullptr : device->handle.get();
        machine.joystick(port, enabled && pad && SDL_GamepadConnected(pad) ? pressed(pad) : 0);
    }
}

} // namespace ace68k
