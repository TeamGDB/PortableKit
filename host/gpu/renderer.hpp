#pragma once

#include "ge_state.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

union SDL_Event;
struct SDL_Window;
struct SDL_Gamepad;
struct _SDL_GameController;
using SDL_GameController = _SDL_GameController;

namespace portablekit::gpu {

// PSP pad state gathered from the keyboard, the mouse's buttons and the gamepad.
struct PadState {
    std::uint32_t buttons{};
    std::uint8_t analog_x{0x80u};
    std::uint8_t analog_y{0x80u};
    std::uint8_t right_x{0x80u};
    std::uint8_t right_y{0x80u};
};

inline constexpr std::uint32_t kScriptedMouse = 0xFFFFFF00u;

struct MouseMotion {
    float x{};
    float y{};
};

struct CameraReading {
    bool valid{};
    float yaw{};
    float pitch{};
    float turn{};
    std::array<float, 3> position{};
    std::array<float, 16> view{};
};

struct RendererConfig {
    std::string title{"PortableKit"};
};

// Backend-neutral renderer boundary used by the media HLE layer. The Vulkan
// implementation remains the reference backend; the GLES implementation is
// the first backend behind this interface on the R36S path.
class Renderer {
public:
    Renderer() = default;
    virtual ~Renderer() = default;
    Renderer(const Renderer &) = delete;
    Renderer &operator=(const Renderer &) = delete;

    virtual bool initialize(const RendererConfig &config, std::string &error) = 0;
    virtual void shutdown() = 0;
    [[nodiscard]] virtual bool available() const noexcept = 0;

    virtual bool pump_events() = 0;
    [[nodiscard]] virtual PadState pad() const noexcept = 0;
    virtual void sample_pad() = 0;
    [[nodiscard]] virtual MouseMotion take_mouse_motion() noexcept = 0;
    [[nodiscard]] virtual bool touch_controls_visible() const noexcept = 0;
    [[nodiscard]] virtual bool take_touch_menu() noexcept = 0;
    [[nodiscard]] virtual MouseMotion take_touch_motion() noexcept = 0;
    [[nodiscard]] virtual bool mouse_captured() const noexcept = 0;
    [[nodiscard]] virtual bool quit_requested() const noexcept = 0;

    virtual void begin_frame() = 0;
    virtual void begin_display_list() = 0;
    [[nodiscard]] virtual bool gpu_decode() const = 0;
    [[nodiscard]] virtual bool check_gpu_decode() const = 0;
    virtual void submit(const DrawCall &call, const GuestMemory &memory) = 0;
    virtual void write_back_frame(GuestMemory &memory) = 0;
    virtual void read_back_framebuffer(std::uint32_t source, GuestMemory &memory) = 0;
    virtual bool present(std::uint32_t display_address,
                         std::optional<std::chrono::steady_clock::time_point> moment = std::nullopt) = 0;
    virtual void present_due() = 0;
    virtual void present_until(std::chrono::steady_clock::time_point wake) = 0;
    virtual void pause_interpolation() = 0;
    virtual void set_fast_forward(bool on) = 0;
    [[nodiscard]] virtual float display_refresh() const noexcept = 0;
    [[nodiscard]] virtual double frame_rate_now() const noexcept = 0;
    virtual void upload_frame(std::uint32_t display_address, const std::uint8_t *pixels, std::uint32_t width,
                              std::uint32_t height, std::uint32_t stride) = 0;
    virtual bool capture_frame(const std::string &path) = 0;
    virtual void capture_window(const std::string &path) = 0;
    [[nodiscard]] virtual float game_aspect() const noexcept = 0;
    [[nodiscard]] virtual std::array<std::uint32_t, 2> target_size() const noexcept = 0;
    [[nodiscard]] virtual SDL_Window *window() const noexcept = 0;
    [[nodiscard]] virtual std::string device_name() const = 0;
    [[nodiscard]] virtual SDL_Gamepad *gamepad() const noexcept = 0;
    virtual void set_event_hook(std::function<bool(const SDL_Event &)> hook) = 0;
    virtual void set_game_input(bool enabled) = 0;
    virtual void set_pointer_free(bool free) = 0;
    virtual void set_scripted_key(int position, bool down) = 0;
    virtual void set_scripted_input(bool scripted) = 0;
    virtual void request_quit() noexcept = 0;
    virtual void hold_frame(bool hold) = 0;
    [[nodiscard]] virtual std::uint64_t frames_presented() const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t draws_submitted() const noexcept = 0;
    [[nodiscard]] virtual CameraReading camera() const noexcept = 0;
};

[[nodiscard]] std::string default_window_title();

} // namespace portablekit::gpu
