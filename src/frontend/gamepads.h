#pragma once

#include <SDL3/SDL_gamepad.h>

#include <array>
#include <memory>
#include <vector>

namespace ace68k {

class X68000;

class Gamepads {
public:
    static constexpr unsigned portCount = 2;
    struct Device {
        SDL_JoystickID id;
        std::unique_ptr<SDL_Gamepad, decltype(&SDL_CloseGamepad)> handle;
    };

    bool add(SDL_JoystickID id);
    bool remove(SDL_JoystickID id);
    void select(unsigned port, SDL_JoystickID id);
    SDL_JoystickID assigned(unsigned port) const { return ports_[port].id; }
    const std::vector<Device>& devices() const { return devices_; }
    void writeTo(X68000& machine, bool enabled) const;

private:
    struct Port {
        SDL_JoystickID id{};
        bool automatic{true};
    };
    std::array<Port, portCount> ports_;
    std::vector<Device> devices_;
};

} // namespace ace68k
