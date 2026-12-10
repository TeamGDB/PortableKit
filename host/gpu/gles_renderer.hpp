#pragma once

#include "renderer.hpp"

#include <EGL/egl.h>
#include <GLES3/gl3.h>

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct SDL_Window;
struct _SDL_GameController;
using SDL_GameController = _SDL_GameController;

namespace portablekit::gpu {

// First GLES backend behind portablekit::gpu::Renderer. It uses SDL2 to own
// the window and EGL/GLES for drawing. It draws CPU-decoded GE vertices into
// per-framebuffer FBOs, presents by blitting the flipped target to the
// default framebuffer, and implements capture/readback with glReadPixels.
// Textures are decoded by GPU/texture_decode.cpp, the same code the Vulkan
// backend uses, and fixed-function state (blend, alpha test, depth, cull,
// scissor, viewport, texenv, lighting, fog) follows the Vulkan reference
// shaders' semantics. Frame interpolation is not implemented.
class GlesRenderer final : public Renderer {
public:
    GlesRenderer();
    ~GlesRenderer() override;

    bool initialize(const RendererConfig &config, std::string &error) override;
    void shutdown() override;
    [[nodiscard]] bool available() const noexcept override { return ready_; }

    bool pump_events() override;
    [[nodiscard]] PadState pad() const noexcept override { return pad_; }
    void sample_pad() override;
    [[nodiscard]] MouseMotion take_mouse_motion() noexcept override;
    [[nodiscard]] bool touch_controls_visible() const noexcept override { return false; }
    [[nodiscard]] bool take_touch_menu() noexcept override { return false; }
    [[nodiscard]] MouseMotion take_touch_motion() noexcept override { return {}; }
    [[nodiscard]] bool mouse_captured() const noexcept override { return false; }
    [[nodiscard]] bool quit_requested() const noexcept override { return quit_; }

    void begin_frame() override;
    void begin_display_list() override;
    [[nodiscard]] bool gpu_decode() const override { return false; }
    [[nodiscard]] bool check_gpu_decode() const override { return false; }
    void submit(const DrawCall &call, const GuestMemory &memory) override;
    void write_back_frame(GuestMemory &memory) override;
    void read_back_framebuffer(std::uint32_t source, GuestMemory &memory) override;
    bool present(std::uint32_t display_address,
                 std::optional<std::chrono::steady_clock::time_point> moment = std::nullopt) override;
    void present_due() override {}
    void present_until(std::chrono::steady_clock::time_point wake) override;
    void pause_interpolation() override {}
    void set_fast_forward(bool on) override { fast_forward_ = on; }
    [[nodiscard]] float display_refresh() const noexcept override { return display_hz_; }
    [[nodiscard]] double frame_rate_now() const noexcept override { return game_rate_hint_; }
    void upload_frame(std::uint32_t display_address, const std::uint8_t *pixels, std::uint32_t width,
                      std::uint32_t height, std::uint32_t stride) override;
    bool capture_frame(const std::string &path) override;
    void capture_window(const std::string &path) override;
    [[nodiscard]] float game_aspect() const noexcept override { return 480.0f / 272.0f; }
    [[nodiscard]] std::array<std::uint32_t, 2> target_size() const noexcept override { return target_size_; }
    [[nodiscard]] SDL_Window *window() const noexcept override { return window_; }
    [[nodiscard]] std::string device_name() const override { return device_name_; }
    [[nodiscard]] SDL_Gamepad *gamepad() const noexcept override { return nullptr; }
    void set_event_hook(std::function<bool(const SDL_Event &)> hook) override { event_hook_ = std::move(hook); }
    void set_game_input(bool enabled) override { game_input_enabled_ = enabled; }
    void set_pointer_free(bool free) override { pointer_free_ = free; }
    void set_scripted_key(int position, bool down) override;
    void set_scripted_input(bool scripted) override { scripted_input_ = scripted; }
    void request_quit() noexcept override { quit_ = true; }
    void hold_frame(bool hold) override { hold_frame_ = hold; }
    [[nodiscard]] std::uint64_t frames_presented() const noexcept override { return frames_presented_; }
    [[nodiscard]] std::uint64_t draws_submitted() const noexcept override { return draws_submitted_; }
    [[nodiscard]] CameraReading camera() const noexcept override { return {}; }

private:
    struct Target {
        GLuint color_texture{};
        GLuint depth_renderbuffer{};
        GLuint framebuffer{};
        std::uint32_t width{480};
        std::uint32_t height{272};
        // FBO extent is width/height times this factor: 2 for GE targets,
        // matching the Vulkan reference's internal scale, 1 for a target a
        // CPU-written picture was uploaded into.
        std::uint32_t extent_scale{2};
        std::uint32_t color_address{};
        std::uint32_t color_stride{512};
        std::uint32_t color_format{3};
        std::uint32_t depth_address{};
        bool dirty{};
        bool presented{};
    };

    struct Texture {
        GLuint object{};
        std::uint32_t address{};
        std::uint32_t buffer_width{};
        std::uint16_t width{};
        std::uint16_t height{};
        TextureFormat format{};
        bool swizzled{};
        std::uint32_t clut_address{};
        std::uint32_t clut_format{};
        std::uint32_t clut_shift{};
        std::uint32_t clut_mask{};
        std::uint32_t clut_offset{};
        std::uint64_t last_used{};
    };

    bool make_context(const RendererConfig &config, std::string &error);
    void destroy_context();
    bool compile_program(std::string &error);
    Target &target_for(const DrawCall &call);
    Target &target_for_address(std::uint32_t address, std::uint32_t width = 480, std::uint32_t height = 272,
                                std::uint32_t stride = 512, std::uint32_t format = 3, std::uint32_t extent_scale = 2);
    bool ensure_target_size(Target &target, std::uint32_t width, std::uint32_t height, std::uint32_t stride,
                            std::uint32_t format, std::uint32_t extent_scale);
    void draw_target_to_screen(const Target &target);
    bool read_target_rgba(const Target &target, std::vector<std::uint8_t> &pixels, std::uint32_t &width,
                          std::uint32_t &height);
    bool write_bmp(const std::string &path, const std::vector<std::uint8_t> &rgba, std::uint32_t width,
                   std::uint32_t height);
    void note_pad_from_sdl();
    void handle_sdl_event(const SDL_Event &event);

    SDL_Window *window_{};
    SDL_GameController *gamepad_{};
    void *gl_context_{};
    EGLDisplay display_{EGL_NO_DISPLAY};
    EGLContext context_{EGL_NO_CONTEXT};
    EGLSurface surface_{EGL_NO_SURFACE};
    bool ready_{};
    bool quit_{};
    bool hold_frame_{};
    bool pointer_free_{};
    bool game_input_enabled_{true};
    bool scripted_input_{};
    bool fast_forward_{};
    float display_hz_{};
    double game_rate_hint_{60.0};
    std::string device_name_{"OpenGL ES (SDL2/EGL)"};
    std::array<std::uint32_t, 2> target_size_{960, 544};
    std::uint32_t window_width_{960};
    std::uint32_t window_height_{544};

    GLuint program_{};
    GLuint vao_{};
    GLuint vbo_{};
    GLuint ebo_{};
    GLint attrib_position_{-1};
    GLint attrib_normal_{-1};
    GLint attrib_texcoord_{-1};
    GLint attrib_color_{-1};
    GLint uniform_mvp_{-1};
    GLint uniform_uv_scale_{-1};
    GLint uniform_uv_offset_{-1};
    GLint uniform_view_z_{-1};
    GLint uniform_fog_color_{-1};
    GLint uniform_fog_params_{-1};
    GLint uniform_use_texture_{-1};
    GLint uniform_texture_function_{-1};
    GLint uniform_alpha_reference_{-1};
    GLint uniform_alpha_function_{-1};
    GLint uniform_alpha_test_enabled_{-1};
    GLint uniform_sampler_{-1};
    GLint uniform_material_color_{-1};
    GLint uniform_through_{-1};
    GLint uniform_lighting_enabled_{-1};
    GLint uniform_has_vertex_color_{-1};
    GLint uniform_world_{-1};
    GLint uniform_material_update_{-1};
    GLint uniform_material_ambient_{-1};
    GLint uniform_material_diffuse_{-1};
    GLint uniform_material_specular_{-1};
    GLint uniform_emissive_{-1};
    GLint uniform_specular_power_{-1};
    GLint uniform_ambient_{-1};
    GLint uniform_light_position_{-1};
    GLint uniform_light_direction_{-1};
    GLint uniform_light_attenuation_{-1};
    GLint uniform_light_spot_{-1};
    GLint uniform_light_ambient_{-1};
    GLint uniform_light_diffuse_{-1};
    GLint uniform_light_specular_{-1};

    std::map<std::uint32_t, Target> targets_;
    std::map<std::uint64_t, Texture> textures_;
    std::uint64_t texture_clock_{};
    GLuint white_texture_{};
    std::optional<std::uint32_t> presented_target_;
    std::optional<std::uint32_t> last_writeback_target_;
    PadState pad_{};
    MouseMotion pending_mouse_{};
    std::array<bool, 512> scripted_keys_{};
    std::function<bool(const SDL_Event &)> event_hook_;
    bool scripted_key_down_[512]{};
    std::uint64_t frames_presented_{};
    std::uint64_t draws_submitted_{};
    std::uint64_t capture_requests_{};
    bool capture_window_requested_{};
    std::string pending_capture_window_;
};

} // namespace portablekit::gpu
