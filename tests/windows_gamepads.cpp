#include "frontend/gamepads.h"
#include "machine/x68000.h"

#include <SDL3/SDL.h>
#include <cstdlib>
#include <iostream>

using namespace ace68k;

namespace {

void expect(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << ": " << SDL_GetError() << '\n';
        std::exit(1);
    }
}

SDL_JoystickID attach(const char* name)
{
    SDL_VirtualJoystickDesc desc{};
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.name = name;
    const auto id = SDL_AttachVirtualJoystick(&desc);
    expect(id != 0, "Attach a virtual SDL gamepad");
    return id;
}

void verify()
{
    X68000Roms roms;
    roms.ipl.resize(X68000Roms::iplSize);
    X68000 machine(std::move(roms));
    auto& bus = machine.bus();
    Gamepads pads;
    const auto port = [&bus](unsigned index) {
        return bus.peek(0xe9a001 + 2 * index, AccessWidth::byte, FunctionCode::supervisorData);
    };
    const auto read = [&] {
        SDL_UpdateJoysticks();
        pads.writeTo(machine, true);
    };
    const auto first = attach("Test gamepad 1");
    const auto second = attach("Test gamepad 2");
    pads.add(first);
    pads.add(second);
    expect(pads.assigned(0) == first && pads.assigned(1) == second, "Assign two ports independently");
    auto* a = SDL_GetJoystickFromID(first);
    auto* b = SDL_GetJoystickFromID(second);
    expect(a && b, "Open both SDL gamepads");
    expect(SDL_SetJoystickVirtualAxis(a, SDL_GAMEPAD_AXIS_LEFTX, 16000) &&
        SDL_SetJoystickVirtualAxis(a, SDL_GAMEPAD_AXIS_LEFTY, -16000) &&
        SDL_SetJoystickVirtualButton(a, SDL_GAMEPAD_BUTTON_SOUTH, true) &&
        SDL_SetJoystickVirtualButton(b, SDL_GAMEPAD_BUTTON_EAST, true), "Set distinct inputs");
    read();
    expect(port(0) == 0xd6 && port(1) == 0xbf, "Analog diagonal and trigger A affect only port 1");

    expect(SDL_SetJoystickVirtualButton(a, SDL_GAMEPAD_BUTTON_DPAD_LEFT, true) &&
        SDL_SetJoystickVirtualButton(a, SDL_GAMEPAD_BUTTON_EAST, true) &&
        SDL_SetJoystickVirtualAxis(a, SDL_GAMEPAD_AXIS_LEFTY, -4000), "Set priority, dead zone and both buttons");
    read();
    expect(port(0) == 0x9b && port(1) == 0xbf, "D-pad has priority and both triggers work");
    pads.writeTo(machine, false);
    expect(port(0) == 0xff && port(1) == 0xff, "Focus loss releases both ports");
    read();
    pads.select(0, second);
    read();
    expect(port(0) == 0xbf && port(1) == 0x9b, "Selecting an occupied device swaps the ports");

    expect(SDL_DetachVirtualJoystick(first), "Detach while inputs are still held");
    read();
    expect(port(0) == 0xbf && port(1) == 0xff, "A disconnected controller immediately releases only its own port");
    pads.remove(first);
    read();
    expect(pads.assigned(1) == 0 && port(0) == 0xbf && port(1) == 0xff, "Removal keeps the other port assigned");

    pads.select(0, 0);
    const auto third = attach("Test gamepad 3");
    pads.add(third);
    read();
    expect(pads.assigned(0) == 0 && port(0) == 0xff, "An explicitly disconnected port stays empty");
    expect(SDL_DetachVirtualJoystick(second) && SDL_DetachVirtualJoystick(third), "Detach the test devices");
}

} // namespace

int main()
{
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    expect(SDL_Init(SDL_INIT_GAMEPAD), "Initialize SDL gamepads");
    verify();
    SDL_Quit();
}
