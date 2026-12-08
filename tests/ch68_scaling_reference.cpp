#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <array>
#include <charconv>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

void check(bool ok, const char* step)
{
    if (!ok) throw std::runtime_error(std::string(step) + ": " + SDL_GetError());
}

int positiveSize(std::string_view value)
{
    int size{};
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, size);
    if (parsed.ec != std::errc{} || parsed.ptr != end || size <= 0)
        throw std::invalid_argument("Expected a positive output dimension");
    return size;
}

int main(int argc, char** argv)
{
    if (argc != 5) {
        std::cerr << "Usage: ch68_scaling_reference <title.ppm> <width> <height> <output-prefix>\n";
        return 2;
    }
    try {
        const int outputWidth = positiveSize(argv[2]);
        const int outputHeight = positiveSize(argv[3]);
        check(SDL_Init(SDL_INIT_VIDEO), "init video");
        auto* window = SDL_CreateWindow("Reference", 900, 720, SDL_WINDOW_HIDDEN);
        check(window != nullptr, "create window");
        auto* renderer = SDL_CreateRenderer(window, "direct3d11");
        check(renderer != nullptr, "create renderer");
        std::cout << "Renderer " << SDL_GetRendererName(renderer) << " SDL " << SDL_GetVersion() << '\n';
        std::ifstream source(argv[1], std::ios::binary);
        std::string magic;
        int width, height, maxValue;
        if (!(source >> magic >> width >> height >> maxValue) || magic != "P6" ||
            maxValue != 255 || source.get() != '\n') {
            throw std::runtime_error("Expected an RGB PPM from ace68k_trace");
        }
        if (width != 256 || height != 512) {
            throw std::runtime_error("Expected the 256x512 title frame, got "
                + std::to_string(width) + "x" + std::to_string(height) + " from ace68k_trace");
        }
        std::vector<char> rgb(width * height * 3);
        if (!source.read(rgb.data(), rgb.size())) throw std::runtime_error("Incomplete title image");
        auto* original = SDL_CreateSurfaceFrom(width, height, SDL_PIXELFORMAT_RGB24, rgb.data(), width * 3);
        check(original != nullptr, "wrap raw title");
        auto* frame = SDL_ConvertSurface(original, SDL_PIXELFORMAT_XRGB8888);
        check(frame != nullptr, "convert raw title");
        auto* texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_XRGB8888,
            SDL_TEXTUREACCESS_STREAMING, frame->w, frame->h);
        check(texture && SDL_UpdateTexture(texture, nullptr, frame->pixels, frame->pitch), "upload raw title");
        auto* output = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_TARGET,
            outputWidth, outputHeight);
        check(output && SDL_SetRenderTarget(renderer, output), "set render target");
        check(SDL_SetRenderLogicalPresentation(renderer, frame->w * 16, frame->h * 9,
            SDL_LOGICAL_PRESENTATION_LETTERBOX), "set logical 8:9");
        const std::array names{"pixelart", "nearest", "bilinear"};
        constexpr std::array modes{SDL_SCALEMODE_PIXELART, SDL_SCALEMODE_NEAREST, SDL_SCALEMODE_LINEAR};
        for (unsigned i = 0; i < modes.size(); ++i) {
            check(SDL_SetTextureScaleMode(texture, modes[i]), "set filtering");
            check(SDL_SetRenderDrawColor(renderer, 16, 19, 23, 255), "set background");
            check(SDL_RenderClear(renderer) && SDL_RenderTexture(renderer, texture, nullptr, nullptr), "render");
            auto* shot = SDL_RenderReadPixels(renderer, nullptr);
            check(shot != nullptr, "read viewport");
            const auto file = std::string(argv[4]) + names[i] + ".bmp";
            check(SDL_SaveBMP(shot, file.c_str()), "write reference");
            SDL_DestroySurface(shot);
        }
        SDL_DestroySurface(frame);
        SDL_DestroySurface(original);
        SDL_DestroyTexture(texture);
        SDL_DestroyTexture(output);
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
