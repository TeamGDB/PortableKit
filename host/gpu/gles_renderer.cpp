#include "gles_renderer.hpp"

#include "texture_decode.hpp"

#include "../profile.hpp"
#include "input/bindings.hpp"
#include "settings/settings.hpp"
#include "ui/input_script.hpp"

#include <SDL2/SDL.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <set>
#include <thread>

namespace portablekit::gpu {
namespace {

constexpr std::uint32_t kPspWidth = 480;
constexpr std::uint32_t kPspHeight = 272;
constexpr std::uint32_t kVramBase = 0x04000000u;

const char *kVertexShader = R"GLSL(
#version 100
attribute vec4 a_position;
attribute vec3 a_normal;
attribute vec2 a_texcoord;
attribute vec4 a_color;
uniform mat4 u_mvp;
uniform mat4 u_world;
uniform vec2 u_uv_scale;
uniform vec2 u_uv_offset;
uniform float u_through;
// The GE texture matrix register is not applied here, matching the Vulkan
// reference, which transforms texcoords by scale/offset only (through-mode
// texcoords are in texels and scale by the inverse texture size). Applying
// the upload register matrix instead reads the wrong texels whenever a game
// leaves a non-identity matrix in the register.
uniform float u_lighting_enabled;
// Shared with the fragment shader, which sets mediump; the precisions must
// match or the program fails to link.
uniform mediump float u_has_vertex_color;
uniform vec3 u_material_update;  // x/y/z: the vertex colour replaces the ambient/diffuse/specular material colour
uniform vec3 u_emissive;
uniform float u_specular_power;
uniform vec4 u_material_ambient;
uniform vec4 u_material_diffuse;   // rgb; w: 1 keeps specular apart
uniform vec4 u_material_specular;  // rgb; w: reverse normals
uniform vec4 u_ambient;
uniform vec4 u_view_z;
// Also read by the fragment shader (mediump there); keep the precisions equal.
uniform mediump vec4 u_fog_params;  // x: end, y: scale, z: enabled
uniform vec4 u_light_position[4];    // xyz; w: enabled
uniform vec4 u_light_direction[4];   // xyz; w: type (0 directional, 1 point, 2 spot)
uniform vec4 u_light_attenuation[4]; // xyz: constant, linear, quadratic; w: kind
uniform vec4 u_light_spot[4];        // x: exponent, y: cutoff
uniform vec4 u_light_ambient[4];
uniform vec4 u_light_diffuse[4];
uniform vec4 u_light_specular[4];
varying vec2 v_texcoord;
varying vec4 v_color;
varying vec3 v_specular;
varying float v_fog;

// The GE's per-vertex lighting, in world space, as in the Vulkan reference
// shader (shaders/ge.vert): emissive, plus the global ambient times the
// material ambient, plus each enabled light's ambient, diffuse and specular
// terms scaled by distance attenuation and the spot cone. The material
// update mask makes the vertex colour stand in for the ambient (bit 0),
// diffuse (bit 1) and specular (bit 2) material colours.
void light_vertex(out vec4 color, out vec3 separate_specular) {
    float has_color = u_has_vertex_color;
    vec4 ambient_material = mix(u_material_ambient, a_color, has_color * u_material_update.x);
    vec3 diffuse_material = mix(u_material_diffuse.rgb, a_color.rgb, has_color * u_material_update.y);
    vec3 specular_material = mix(u_material_specular.rgb, a_color.rgb, has_color * u_material_update.z);
    float power = u_specular_power;

    vec3 world_position = (u_world * vec4(a_position.xyz, 1.0)).xyz;
    vec3 normal = mat3(u_world) * a_normal;
    float length_squared = dot(normal, normal);
    normal = length_squared > 0.0 ? normal * inversesqrt(length_squared) : vec3(0.0, 0.0, 1.0);
    if (u_material_specular.w > 0.5) normal = -normal;

    vec3 sum = u_emissive + u_ambient.rgb * ambient_material.rgb;
    vec3 specular = vec3(0.0);
    for (int i = 0; i < 4; ++i) {
        if (u_light_position[i].w < 0.5) continue;
        int type = int(u_light_direction[i].w + 0.5);
        int kind = int(u_light_attenuation[i].w + 0.5);
        vec3 to_light = u_light_position[i].xyz;
        float scale = 1.0;
        if (type != 0) {
            to_light -= world_position;
            float distance = length(to_light);
            vec3 k = u_light_attenuation[i].xyz;
            scale = clamp(1.0 / max(k.x + k.y * distance + k.z * distance * distance, 0.00000001), 0.0, 1.0);
        }
        to_light = dot(to_light, to_light) > 0.0 ? normalize(to_light) : vec3(0.0, 0.0, 1.0);
        if (type == 2) {
            vec3 axis = u_light_direction[i].xyz;
            axis = dot(axis, axis) > 0.0 ? normalize(axis) : vec3(0.0, 0.0, 1.0);
            float angle = dot(axis, -to_light);
            scale *= angle >= u_light_spot[i].y ? pow(max(angle, 0.0), u_light_spot[i].x) : 0.0;
        }
        float n_dot_l = dot(normal, to_light);
        float diffuse = max(n_dot_l, 0.0);
        if (kind == 2) diffuse = pow(diffuse, power);
        sum += (u_light_ambient[i].rgb * ambient_material.rgb +
                u_light_diffuse[i].rgb * diffuse_material * diffuse) * scale;
        if (kind == 1 && n_dot_l >= 0.0) {
            // The viewer is taken to look down z, as the GE does.
            vec3 half_vector = normalize(to_light + vec3(0.0, 0.0, 1.0));
            specular += u_light_specular[i].rgb * specular_material *
                        pow(max(dot(normal, half_vector), 0.0), power) * scale;
        }
    }
    float alpha = u_ambient.a * ambient_material.a;
    if (u_material_diffuse.w > 0.5) {
        separate_specular = clamp(specular, 0.0, 1.0);
    } else {
        sum += specular;
        separate_specular = vec3(0.0);
    }
    color = clamp(vec4(sum, alpha), 0.0, 1.0);
}

void main() {
    v_texcoord = a_texcoord * u_uv_scale + u_uv_offset;
    v_color = a_color;
    v_specular = vec3(0.0);
    v_fog = 1.0;
    if (u_through > 0.5) {
        vec2 ndc = vec2(a_position.x / 480.0 * 2.0 - 1.0, 1.0 - a_position.y / 272.0 * 2.0);
        gl_Position = vec4(ndc, clamp(a_position.z / 65535.0, 0.0, 1.0), 1.0);
    } else {
        if (u_lighting_enabled > 0.5) light_vertex(v_color, v_specular);
        // Fog runs linearly from 1 (clear) to 0 (fogged) with view-space z,
        // which is negative in front of the camera: (z + end) * scale.
        if (u_fog_params.z > 0.5)
            v_fog = (dot(u_view_z, vec4(a_position.xyz, 1.0)) + u_fog_params.x) * u_fog_params.y;
        // PSP clip z is [-w, w] as in OpenGL; keep it for GLES. Vulkan remaps
        // to [0, w] only because Vulkan clips against that range.
        gl_Position = u_mvp * vec4(a_position.xyz, 1.0);
    }
}
)GLSL";

const char *kFragmentShader = R"GLSL(
#version 100
precision mediump float;
uniform sampler2D u_texture;
uniform float u_use_texture;
uniform float u_texture_function;
uniform float u_alpha_reference;
uniform float u_alpha_function;
uniform float u_alpha_test_enabled;
uniform vec4 u_material_color;
uniform float u_has_vertex_color;
uniform vec3 u_fog_color;
uniform vec4 u_fog_params;  // z: enabled
varying vec2 v_texcoord;
varying vec4 v_color;
varying vec3 v_specular;
varying float v_fog;
void main() {
    // As in the Vulkan reference fragment shader, colour selection happens
    // before this stage: lit draws arrive already lit, and unlit draws
    // without a vertex colour had the material colour substituted while
    // staging their vertices. Always start from the interpolated colour.
    vec4 color = v_color;
    if (u_use_texture > 0.5) {
        vec4 texel = texture2D(u_texture, v_texcoord);
        int function = int(u_texture_function + 0.5);
        if (function == 0) {          // modulate
            color *= texel;
        } else if (function == 1) {   // decal
            color = vec4(mix(color.rgb, texel.rgb, texel.a), color.a);
        } else if (function == 2) {   // blend
            color = vec4(mix(color.rgb, texel.rgb, texel.rgb), color.a * texel.a);
        } else {                      // replace, and every other value, as in
                                      // the Vulkan reference shader. The GE's
                                      // add (4) is not distinguished there; if
                                      // a game needs it, that is where the
                                      // change belongs, not only here.
            color = texel;
        }
    }

    // A separate specular term is added after texturing, then fog blends
    // towards its colour; neither touches alpha.
    color.rgb = min(color.rgb + v_specular, vec3(1.0));
    if (u_fog_params.z > 0.5) color.rgb = mix(u_fog_color, color.rgb, clamp(v_fog, 0.0, 1.0));

    if (u_alpha_test_enabled > 0.5) {
        int alpha_function = int(u_alpha_function + 0.5);
        float reference = u_alpha_reference / 255.0;
        float alpha = color.a;
        bool passed = true;
        if (alpha_function == 1) passed = false;
        else if (alpha_function == 2) passed = abs(alpha - reference) < 0.002;
        else if (alpha_function == 3) passed = abs(alpha - reference) >= 0.002;
        else if (alpha_function == 4) passed = alpha < reference;
        else if (alpha_function == 5) passed = alpha <= reference;
        else if (alpha_function == 6) passed = alpha > reference;
        else if (alpha_function == 7) passed = alpha >= reference;
        if (!passed) discard;
    }
    gl_FragColor = color;
}
)GLSL";

std::uint32_t masked_guest_address(std::uint32_t address) {
    return address & 0x3FFFFFFFu;
}

// Host-side vertex actually uploaded to the VBO. GeState::Vertex carries the
// colour packed as 0xAABBGGRR in a uint32_t; unpacking it here (instead of
// reinterpret-casting the packed word as four UNSIGNED_BYTE components)
// makes the channel order explicit and endianness-independent.
struct GlesVertex {
    std::array<float, 4> position{};
    std::array<float, 3> normal{};
    std::array<float, 2> texcoord{};
    std::array<float, 4> color{};
};

GLenum to_gl_primitive(PrimitiveType primitive) {
    switch (primitive) {
    case PrimitiveType::Points: return GL_POINTS;
    case PrimitiveType::Lines: return GL_LINES;
    case PrimitiveType::LineStrip: return GL_LINE_STRIP;
    case PrimitiveType::Triangles: return GL_TRIANGLES;
    case PrimitiveType::TriangleStrip: return GL_TRIANGLE_STRIP;
    case PrimitiveType::TriangleFan: return GL_TRIANGLE_FAN;
    case PrimitiveType::Sprites: return GL_TRIANGLES;
    }
    return GL_TRIANGLES;
}

void write_u16le(std::vector<std::uint8_t> &out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xFF));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFF));
}

void write_u32le(std::vector<std::uint8_t> &out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xFF));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFF));
    out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xFF));
    out.push_back(static_cast<std::uint8_t>((value >> 24) & 0xFF));
}

bool write_bmp_file(const std::string &path, const std::vector<std::uint8_t> &rgba_bottom_up_rgb,
                    std::uint32_t width, std::uint32_t height) {
    const std::uint32_t row_bytes = width * 3u;
    const std::uint32_t padded_row = (row_bytes + 3u) & ~3u;
    const std::uint32_t image_bytes = padded_row * height;
    const std::uint32_t file_bytes = 54u + image_bytes;
    std::vector<std::uint8_t> out;
    out.reserve(file_bytes);
    out.push_back('B');
    out.push_back('M');
    write_u32le(out, file_bytes);
    write_u16le(out, 0);
    write_u16le(out, 0);
    write_u32le(out, 54);
    write_u32le(out, 40);
    write_u32le(out, width);
    write_u32le(out, height);
    write_u16le(out, 1);
    write_u16le(out, 24);
    write_u32le(out, 0);
    write_u32le(out, image_bytes);
    write_u32le(out, 2835);
    write_u32le(out, 2835);
    write_u32le(out, 0);
    write_u32le(out, 0);
    out.insert(out.end(), rgba_bottom_up_rgb.begin(), rgba_bottom_up_rgb.end());
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) return false;
    file.write(reinterpret_cast<const char *>(out.data()), static_cast<std::streamsize>(out.size()));
    return static_cast<bool>(file);
}

GLuint compile_shader(GLenum type, const char *source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048]{};
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        std::cerr << "[gles] shader compile failed: " << log << "\n";
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

// Drains the GL error queue, reporting the first errors at each stage (the
// total number of printed lines is capped so a broken state cannot flood the
// log over a long run). Returns how many errors were drained.
int drain_gl_errors(const char *stage) {
    static int printed = 0;
    int count = 0;
    GLenum err = GL_NO_ERROR;
    while ((err = glGetError()) != GL_NO_ERROR) {
        if (printed < 40) {
            std::cerr << "[gles] GL error at " << stage << ": 0x" << std::hex << err << std::dec << "\n";
            ++printed;
        }
        ++count;
    }
    return count;
}

std::array<float, 16> multiply_matrices(const std::array<float, 16> &a, const std::array<float, 16> &b) {
    // Column-major multiply, matching VulkanRenderer::multiply() and
    // interpolation::multiply(): out = a * b for column-major matrices.
    std::array<float, 16> out{};
    for (int column = 0; column < 4; ++column) {
        for (int row = 0; row < 4; ++row) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) sum += a[k * 4 + row] * b[column * 4 + k];
            out[column * 4 + row] = sum;
        }
    }
    return out;
}

} // namespace

std::string default_window_title() { return "PortableKit"; }

GlesRenderer::GlesRenderer() = default;

GlesRenderer::~GlesRenderer() { shutdown(); }

bool GlesRenderer::initialize(const RendererConfig &config, std::string &error) {
    if (ready_) return true;
    if (!make_context(config, error)) return false;
    ready_ = true;
    return true;
}

bool GlesRenderer::make_context(const RendererConfig &config, std::string &error) {
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) {
        error = std::string("SDL2 init failed: ") + SDL_GetError();
        return false;
    }

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

    // On a KMSDRM handheld the panel mode is the window size: ask SDL for
    // the current display mode instead of defaulting to the desktop-sized
    // window, which the driver would crop or scale unpredictably. The
    // render target keeps its own extent; only presentation changes (the
    // fit blit in draw_target_to_screen).
    if (const char *video_driver = std::getenv("SDL_VIDEODRIVER");
        video_driver != nullptr && std::strstr(video_driver, "kmsdrm") != nullptr) {
        SDL_DisplayMode mode{};
        if (SDL_GetCurrentDisplayMode(0, &mode) == 0 && mode.w > 0 && mode.h > 0) {
            window_width_ = static_cast<std::uint32_t>(mode.w);
            window_height_ = static_cast<std::uint32_t>(mode.h);
            std::cerr << "[gles] kmsdrm display " << window_width_ << "x" << window_height_ << "\n";
        }
    }

    window_ = SDL_CreateWindow(config.title.c_str(), SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                               static_cast<int>(window_width_), static_cast<int>(window_height_),
                               SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE);
    if (window_ == nullptr) {
        error = std::string("SDL2 window failed: ") + SDL_GetError();
        SDL_Quit();
        return false;
    }
    {
        int actual_width = 0;
        int actual_height = 0;
        SDL_GetWindowSize(window_, &actual_width, &actual_height);
        if (actual_width > 0 && actual_height > 0) {
            window_width_ = static_cast<std::uint32_t>(actual_width);
            window_height_ = static_cast<std::uint32_t>(actual_height);
        }
    }

    gl_context_ = SDL_GL_CreateContext(window_);
    if (gl_context_ == nullptr) {
        error = std::string("SDL2 GL context failed: ") + SDL_GetError();
        SDL_DestroyWindow(window_);
        window_ = nullptr;
        SDL_Quit();
        return false;
    }
    SDL_GL_MakeCurrent(window_, gl_context_);
    SDL_GL_SetSwapInterval(1);

    if (!compile_program(error)) {
        destroy_context();
        return false;
    }

    const GLubyte *version = glGetString(GL_VERSION);
    const GLubyte *renderer = glGetString(GL_RENDERER);
    device_name_ = std::string("OpenGL ES");
    if (version != nullptr) device_name_ += " ";
    if (version != nullptr) device_name_ += reinterpret_cast<const char *>(version);
    if (renderer != nullptr) {
        device_name_ += " on ";
        device_name_ += reinterpret_cast<const char *>(renderer);
    }
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    // The 1x1 white texture a draw samples when its texture cannot be read,
    // as in the Vulkan backend.
    glGenTextures(1, &white_texture_);
    glBindTexture(GL_TEXTURE_2D, white_texture_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    const std::array<std::uint8_t, 4> white{255, 255, 255, 255};
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    return true;
}

bool GlesRenderer::compile_program(std::string &error) {
    GLuint vert = compile_shader(GL_VERTEX_SHADER, kVertexShader);
    GLuint frag = compile_shader(GL_FRAGMENT_SHADER, kFragmentShader);
    if (vert == 0 || frag == 0) {
        error = "GLES shader compilation failed";
        if (vert) glDeleteShader(vert);
        if (frag) glDeleteShader(frag);
        return false;
    }
    program_ = glCreateProgram();
    glAttachShader(program_, vert);
    glAttachShader(program_, frag);
    glBindAttribLocation(program_, 0, "a_position");
    glBindAttribLocation(program_, 1, "a_normal");
    glBindAttribLocation(program_, 2, "a_texcoord");
    glBindAttribLocation(program_, 3, "a_color");
    glLinkProgram(program_);
    glDeleteShader(vert);
    glDeleteShader(frag);
    GLint linked = GL_FALSE;
    glGetProgramiv(program_, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[2048]{};
        glGetProgramInfoLog(program_, sizeof(log), nullptr, log);
        std::cerr << "[gles] program link failed: " << log << "\n";
        error = "GLES program link failed";
        glDeleteProgram(program_);
        program_ = 0;
        return false;
    }
    attrib_position_ = 0;
    attrib_normal_ = 1;
    attrib_texcoord_ = 2;
    attrib_color_ = 3;
    uniform_mvp_ = glGetUniformLocation(program_, "u_mvp");
    uniform_uv_scale_ = glGetUniformLocation(program_, "u_uv_scale");
    uniform_uv_offset_ = glGetUniformLocation(program_, "u_uv_offset");
    uniform_use_texture_ = glGetUniformLocation(program_, "u_use_texture");
    uniform_texture_function_ = glGetUniformLocation(program_, "u_texture_function");
    uniform_alpha_reference_ = glGetUniformLocation(program_, "u_alpha_reference");
    uniform_alpha_function_ = glGetUniformLocation(program_, "u_alpha_function");
    uniform_alpha_test_enabled_ = glGetUniformLocation(program_, "u_alpha_test_enabled");
    uniform_sampler_ = glGetUniformLocation(program_, "u_texture");
    uniform_material_color_ = glGetUniformLocation(program_, "u_material_color");
    uniform_through_ = glGetUniformLocation(program_, "u_through");
    uniform_lighting_enabled_ = glGetUniformLocation(program_, "u_lighting_enabled");
    uniform_has_vertex_color_ = glGetUniformLocation(program_, "u_has_vertex_color");
    uniform_world_ = glGetUniformLocation(program_, "u_world");
    uniform_material_update_ = glGetUniformLocation(program_, "u_material_update");
    uniform_emissive_ = glGetUniformLocation(program_, "u_emissive");
    uniform_specular_power_ = glGetUniformLocation(program_, "u_specular_power");
    uniform_material_ambient_ = glGetUniformLocation(program_, "u_material_ambient");
    uniform_material_diffuse_ = glGetUniformLocation(program_, "u_material_diffuse");
    uniform_material_specular_ = glGetUniformLocation(program_, "u_material_specular");
    uniform_ambient_ = glGetUniformLocation(program_, "u_ambient");
    uniform_view_z_ = glGetUniformLocation(program_, "u_view_z");
    uniform_fog_color_ = glGetUniformLocation(program_, "u_fog_color");
    uniform_fog_params_ = glGetUniformLocation(program_, "u_fog_params");
    uniform_light_position_ = glGetUniformLocation(program_, "u_light_position");
    uniform_light_direction_ = glGetUniformLocation(program_, "u_light_direction");
    uniform_light_attenuation_ = glGetUniformLocation(program_, "u_light_attenuation");
    uniform_light_spot_ = glGetUniformLocation(program_, "u_light_spot");
    uniform_light_ambient_ = glGetUniformLocation(program_, "u_light_ambient");
    uniform_light_diffuse_ = glGetUniformLocation(program_, "u_light_diffuse");
    uniform_light_specular_ = glGetUniformLocation(program_, "u_light_specular");
    // Reverse normals are folded into u_material_specular.w, as in the reference.

    glGenVertexArrays(1, &vao_);
    glBindVertexArray(vao_);
    glGenBuffers(1, &vbo_);
    glGenBuffers(1, &ebo_);
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo_);
    glEnableVertexAttribArray(static_cast<GLuint>(attrib_position_));
    glEnableVertexAttribArray(static_cast<GLuint>(attrib_normal_));
    glEnableVertexAttribArray(static_cast<GLuint>(attrib_texcoord_));
    glEnableVertexAttribArray(static_cast<GLuint>(attrib_color_));
    glVertexAttribPointer(static_cast<GLuint>(attrib_position_), 4, GL_FLOAT, GL_FALSE, sizeof(GlesVertex),
                          reinterpret_cast<const void *>(offsetof(GlesVertex, position)));
    glVertexAttribPointer(static_cast<GLuint>(attrib_normal_), 3, GL_FLOAT, GL_FALSE, sizeof(GlesVertex),
                          reinterpret_cast<const void *>(offsetof(GlesVertex, normal)));
    glVertexAttribPointer(static_cast<GLuint>(attrib_texcoord_), 2, GL_FLOAT, GL_FALSE, sizeof(GlesVertex),
                          reinterpret_cast<const void *>(offsetof(GlesVertex, texcoord)));
    glVertexAttribPointer(static_cast<GLuint>(attrib_color_), 4, GL_FLOAT, GL_FALSE, sizeof(GlesVertex),
                          reinterpret_cast<const void *>(offsetof(GlesVertex, color)));
    glBindVertexArray(0);
    return true;
}

void GlesRenderer::destroy_context() {
    for (auto &[address, target] : targets_) {
        (void)address;
        if (target.color_texture) glDeleteTextures(1, &target.color_texture);
        if (target.depth_renderbuffer) glDeleteRenderbuffers(1, &target.depth_renderbuffer);
        if (target.framebuffer) glDeleteFramebuffers(1, &target.framebuffer);
    }
    targets_.clear();
    for (auto &[key, texture] : textures_) {
        (void)key;
        // Entries whose texture could not be read share the white texture,
        // deleted below.
        if (texture.object && texture.object != white_texture_) glDeleteTextures(1, &texture.object);
    }
    textures_.clear();
    if (white_texture_) glDeleteTextures(1, &white_texture_);
    white_texture_ = 0;
    if (vbo_) glDeleteBuffers(1, &vbo_);
    if (ebo_) glDeleteBuffers(1, &ebo_);
    if (vao_) glDeleteVertexArrays(1, &vao_);
    if (program_) glDeleteProgram(program_);
    vbo_ = ebo_ = vao_ = program_ = 0;
    if (gl_context_ != nullptr) {
        SDL_GL_DeleteContext(gl_context_);
        gl_context_ = nullptr;
    }
    if (window_ != nullptr) {
        SDL_DestroyWindow(window_);
        window_ = nullptr;
    }
    if (gamepad_ != nullptr) {
        SDL_GameControllerClose(gamepad_);
        gamepad_ = nullptr;
    }
    SDL_Quit();
}

void GlesRenderer::shutdown() {
    if (!ready_ && window_ == nullptr && gl_context_ == nullptr) return;
    destroy_context();
    ready_ = false;
}

void GlesRenderer::begin_frame() {
    if (!ready_) return;
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
}

void GlesRenderer::begin_display_list() {
    // Textures are keyed by their decoded contents, so a list boundary needs
    // no cache reset here.
}

bool GlesRenderer::pump_events() {
    if (quit_) return false;
    SDL_Event event;
    while (SDL_PollEvent(&event) != 0) {
        if (event_hook_ && event_hook_(event)) continue;
        handle_sdl_event(event);
        if (quit_) return false;
    }
    note_pad_from_sdl();
    return !quit_;
}

void GlesRenderer::handle_sdl_event(const SDL_Event &event) {
    if (event.type == SDL_QUIT) {
        quit_ = true;
        return;
    }
    if (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_RESIZED) {
        window_width_ = static_cast<std::uint32_t>(std::max(1, event.window.data1));
        window_height_ = static_cast<std::uint32_t>(std::max(1, event.window.data2));
        return;
    }
    if (event.type == SDL_KEYDOWN || event.type == SDL_KEYUP) {
        const bool down = event.type == SDL_KEYDOWN;
        const int scancode = static_cast<int>(event.key.keysym.scancode);
        if (scancode >= 0 && scancode < 512) {
            scripted_key_down_[static_cast<std::size_t>(scancode)] = down;
        }
    }
    if (event.type == SDL_MOUSEMOTION) {
        pending_mouse_.x += static_cast<float>(event.motion.xrel);
        pending_mouse_.y += static_cast<float>(event.motion.yrel);
    }
}

void GlesRenderer::note_pad_from_sdl() {
    SDL_PumpEvents();
    // Open the first gamepad. The input script's virtual pad takes over
    // from a real one, as in the Vulkan backend, so a controller within
    // reach does not steal a scripted run.
    const auto open_at = [this](int index) {
        gamepad_ = SDL_GameControllerOpen(index);
        if (gamepad_ != nullptr) {
            const char *name = SDL_GameControllerName(gamepad_);
            std::cout << "[pad] " << (name != nullptr ? name : "gamepad") << " connected\n";
        }
    };
    if (gamepad_ == nullptr) {
        for (int index = 0; index < SDL_NumJoysticks(); ++index) {
            if (SDL_IsGameController(index)) {
                open_at(index);
                break;
            }
        }
    } else {
        const char *current_name = SDL_GameControllerName(gamepad_);
        if (current_name == nullptr || std::strcmp(current_name, portablekit::kInputScriptName) != 0) {
            for (int index = 0; index < SDL_NumJoysticks(); ++index) {
                const char *name = SDL_IsGameController(index) ? SDL_GameControllerNameForIndex(index) : nullptr;
                if (name != nullptr && std::strcmp(name, portablekit::kInputScriptName) == 0) {
                    SDL_GameControllerClose(gamepad_);
                    gamepad_ = nullptr;
                    open_at(index);
                    break;
                }
            }
        }
    }

    const settings::Settings &player = settings::current();
    const Uint8 *keys = SDL_GetKeyboardState(nullptr);
    const input::PadInput typed = input::read(player.bindings, [&](input::Binding binding) {
        if (input::mouse_button_of(binding) != 0) return false;
        const int position = input::key_position(binding);
        return position >= 0 && position < 512 &&
               ((keys != nullptr && position < 512 && keys[position]) ||
                scripted_key_down_[static_cast<std::size_t>(position)]);
    });
    PadState next{};
    next.buttons = typed.buttons;
    int analog_x = typed.stick_x;
    int analog_y = typed.stick_y;
    if (player.right_stick == settings::RightStick::Camera) {
        next.right_x = static_cast<std::uint8_t>(0x80 + typed.camera_x);
        next.right_y = static_cast<std::uint8_t>(0x80 + typed.camera_y);
    } else if (player.right_stick == settings::RightStick::DPad) {
        if (typed.camera_x < 0) next.buttons |= 0x0080u;
        if (typed.camera_x > 0) next.buttons |= 0x0020u;
        if (typed.camera_y < 0) next.buttons |= 0x0010u;
        if (typed.camera_y > 0) next.buttons |= 0x0040u;
    }

    if (gamepad_ != nullptr) {
        // The same mapping as read_gamepad() in the Vulkan reference: bits
        // follow SceCtrlButtons, south/east are confirm/back by the
        // console's setting, analog triggers press L/R past the trigger
        // point, and both sticks go through the radial deadzone rescale.
        // (Trigger profiles, tilt jumps and touch controls are Vulkan/UI
        // backend features this skeleton does not carry.)
        const std::uint32_t confirm = portablekit::game().confirm_button == 1u ? 0x4000u : 0x2000u;
        const std::uint32_t back = confirm ^ 0x6000u;
        const auto held = [&](SDL_GameControllerButton button, std::uint32_t bit) {
            if (SDL_GameControllerGetButton(gamepad_, button)) next.buttons |= bit;
        };
        held(SDL_CONTROLLER_BUTTON_DPAD_UP, 0x0010u);
        held(SDL_CONTROLLER_BUTTON_DPAD_RIGHT, 0x0020u);
        held(SDL_CONTROLLER_BUTTON_DPAD_DOWN, 0x0040u);
        held(SDL_CONTROLLER_BUTTON_DPAD_LEFT, 0x0080u);
        held(SDL_CONTROLLER_BUTTON_LEFTSHOULDER, 0x0100u);
        held(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, 0x0200u);
        held(SDL_CONTROLLER_BUTTON_START, 0x0008u);
        held(SDL_CONTROLLER_BUTTON_BACK, 0x0001u);
        held(SDL_CONTROLLER_BUTTON_Y, 0x1000u);
        held(SDL_CONTROLLER_BUTTON_X, 0x8000u);
        held(SDL_CONTROLLER_BUTTON_A, player.confirm_south ? confirm : back);
        held(SDL_CONTROLLER_BUTTON_B, player.confirm_south ? back : confirm);
        const auto axis = [&](SDL_GameControllerAxis id) {
            return std::clamp(static_cast<float>(SDL_GameControllerGetAxis(gamepad_, id)) / 32767.0f, -1.0f, 1.0f);
        };
        if (axis(SDL_CONTROLLER_AXIS_TRIGGERLEFT) > player.trigger) next.buttons |= 0x0100u;
        if (axis(SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > player.trigger) next.buttons |= 0x0200u;
        // Rescale the live range past the dead zone, as the reference does,
        // otherwise leaving the zone snaps the stick to a sixth of travel.
        const auto deflect = [&](float x, float y, std::uint8_t &out_x, std::uint8_t &out_y) {
            const float length = std::sqrt(x * x + y * y);
            if (length <= player.dead_zone) return;
            const float scale = std::min((length - player.dead_zone) / (1.0f - player.dead_zone), 1.0f) / length;
            out_x = static_cast<std::uint8_t>(std::clamp(0x80 + static_cast<int>(x * scale * 127.0f), 0, 255));
            out_y = static_cast<std::uint8_t>(std::clamp(0x80 + static_cast<int>(y * scale * 127.0f), 0, 255));
        };
        const float right_x = axis(SDL_CONTROLLER_AXIS_RIGHTX);
        const float right_y = axis(SDL_CONTROLLER_AXIS_RIGHTY);
        if (player.right_stick == settings::RightStick::DPad) {
            if (right_x < -player.right_stick_zone) next.buttons |= 0x0080u;
            if (right_x > player.right_stick_zone) next.buttons |= 0x0020u;
            if (right_y < -player.right_stick_zone) next.buttons |= 0x0010u;
            if (right_y > player.right_stick_zone) next.buttons |= 0x0040u;
        } else if (player.right_stick == settings::RightStick::Camera) {
            deflect(player.invert_camera_x ? -right_x : right_x, player.invert_camera_y ? -right_y : right_y,
                    next.right_x, next.right_y);
        }
        std::uint8_t nub_x = 0x80u;
        std::uint8_t nub_y = 0x80u;
        deflect(axis(SDL_CONTROLLER_AXIS_LEFTX), axis(SDL_CONTROLLER_AXIS_LEFTY), nub_x, nub_y);
        analog_x += static_cast<int>(nub_x) - 0x80;
        analog_y += static_cast<int>(nub_y) - 0x80;
    }
    next.analog_x = static_cast<std::uint8_t>(std::clamp(0x80 + analog_x, 0, 255));
    next.analog_y = static_cast<std::uint8_t>(std::clamp(0x80 + analog_y, 0, 255));

    // This skeleton has no in-game menu yet; Select+Start is the frontend
    // chord that leaves the game through the normal quit path.
    {
        static bool hotkey_held = false;
        const bool chord = (next.buttons & 0x0001u) != 0u && (next.buttons & 0x0008u) != 0u;
        if (chord && !hotkey_held) {
            std::cout << "[pad] menu hotkey (Select+Start): quit requested\n";
            quit_ = true;
        }
        hotkey_held = chord;
    }

    if (portablekit::env("TRACE_PAD") != nullptr &&
        (next.buttons != pad_.buttons || next.analog_x != pad_.analog_x || next.analog_y != pad_.analog_y ||
         next.right_x != pad_.right_x || next.right_y != pad_.right_y)) {
        std::cout << "[pad] buttons 0x" << std::hex << next.buttons << std::dec << " analog "
                  << static_cast<int>(next.analog_x) << "," << static_cast<int>(next.analog_y) << " right "
                  << static_cast<int>(next.right_x) << "," << static_cast<int>(next.right_y) << "\n";
    }
    pad_ = next;
}

void GlesRenderer::sample_pad() { note_pad_from_sdl(); }

MouseMotion GlesRenderer::take_mouse_motion() noexcept {
    MouseMotion motion = pending_mouse_;
    pending_mouse_ = {};
    return motion;
}

void GlesRenderer::set_scripted_key(int position, bool down) {
    if (position >= 0 && position < 512) {
        scripted_key_down_[static_cast<std::size_t>(position)] = down;
    }
}

void GlesRenderer::present_until(std::chrono::steady_clock::time_point wake) {
    const auto now = std::chrono::steady_clock::now();
    if (wake > now) {
        std::this_thread::sleep_until(wake);
    }
}

GlesRenderer::Target &GlesRenderer::target_for_address(std::uint32_t address, std::uint32_t width,
                                                         std::uint32_t height, std::uint32_t stride,
                                                         std::uint32_t format, std::uint32_t extent_scale) {
    const std::uint32_t key = masked_guest_address(address);
    auto [it, inserted] = targets_.try_emplace(key);
    Target &target = it->second;
    target.color_address = key;
    if (inserted || !ensure_target_size(target, width, height, stride, format, extent_scale)) {
        target.width = std::max(1u, width);
        target.height = std::max(1u, height);
        target.color_stride = stride == 0 ? 512 : stride;
        target.color_format = format;
        target.extent_scale = extent_scale == 0 ? 1u : extent_scale;
        const std::uint32_t extent_width = target.width * target.extent_scale;
        const std::uint32_t extent_height = target.height * target.extent_scale;
        if (target.color_texture == 0) glGenTextures(1, &target.color_texture);
        if (target.depth_renderbuffer == 0) glGenRenderbuffers(1, &target.depth_renderbuffer);
        if (target.framebuffer == 0) glGenFramebuffers(1, &target.framebuffer);
        glBindTexture(GL_TEXTURE_2D, target.color_texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(extent_width),
                     static_cast<GLsizei>(extent_height), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindRenderbuffer(GL_RENDERBUFFER, target.depth_renderbuffer);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, static_cast<GLsizei>(extent_width),
                              static_cast<GLsizei>(extent_height));
        glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target.color_texture, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, target.depth_renderbuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
    return target;
}

bool GlesRenderer::ensure_target_size(Target &target, std::uint32_t width, std::uint32_t height,
                                      std::uint32_t stride, std::uint32_t format, std::uint32_t extent_scale) {
    return target.color_texture != 0 && target.width == width && target.height == height &&
           target.color_stride == stride && target.color_format == format &&
           target.extent_scale == (extent_scale == 0 ? 1u : extent_scale);
}

GlesRenderer::Target &GlesRenderer::target_for(const DrawCall &call) {
    const std::uint32_t address = masked_guest_address(call.target.color_address);
    const std::uint32_t format = call.target.color_format;
    // DrawCall stores the PSP framebuffer size in the render target created by
    // GeState; the skeleton uses the native PSP size and scales at present.
    return target_for_address(address, kPspWidth, kPspHeight,
                              call.target.color_stride == 0 ? 512 : call.target.color_stride, format);
}

void GlesRenderer::submit(const DrawCall &call, const GuestMemory &memory) {
    if (!ready_ || call.vertices.empty()) return;
    GLenum entry_err = GL_NO_ERROR;
    int entry_err_count = 0;
    while ((entry_err = glGetError()) != GL_NO_ERROR) {
        if (entry_err_count < 3) {
            std::cerr << "[gles-fixed] GL error at submit entry: 0x" << std::hex << entry_err << std::dec
                      << " through=" << (call.through ? 1 : 0) << " clear=" << (call.clear_mode ? 1 : 0)
                      << " prim=" << static_cast<int>(call.primitive) << " verts=" << call.vertices.size()
                      << " tex=" << (call.texture.enabled ? 1 : 0) << " fmt=" << static_cast<int>(call.texture.format)
                      << " tw=" << call.texture.width << " th=" << call.texture.height << "\n";
        }
        ++entry_err_count;
    }
    Target &target = target_for(call);

    glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
    // The Vulkan reference renders each 480x272 guest framebuffer into a 2x
    // target (960x544 by default). The FBO texture itself is allocated at
    // that extent in target_for_address(); the viewport below only selects
    // the drawing rectangle within it.
    const float scale_x = static_cast<float>(target.width * target.extent_scale) / static_cast<float>(kPspWidth);
    const float scale_y = static_cast<float>(target.height * target.extent_scale) / static_cast<float>(kPspHeight);
    glViewport(0, 0, static_cast<GLsizei>(target.width * target.extent_scale), static_cast<GLsizei>(target.height * target.extent_scale));
    if (call.clear_mode) {
        // sceGuClear is a screen-sized through sprite with CLEARMODE: the
        // framebuffer/depth writes are the clear itself. Vulkan forces the
        // depth test on/always for this case (depth writes are tied to the
        // test in Vulkan) and gates the writes with a colour mask taken from
        // clear_flags (bit 8: RGB, bit 9: alpha, bit 10: depth); the sprite
        // is drawn with the texture bypassed, so its colour is the vertex
        // colour, or the material colour for a draw without one. The GLES
        // equivalent is a masked, scissored glClear with that same colour.
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_TRUE);
        glDisable(GL_BLEND);
        const auto &cvp = call.viewport;
        const std::uint32_t csx1 = std::min(cvp.scissor_x1, kPspWidth - 1u);
        const std::uint32_t csy1 = std::min(cvp.scissor_y1, kPspHeight - 1u);
        const std::uint32_t csx2 = std::min(std::max(cvp.scissor_x2, csx1), kPspWidth - 1u);
        const std::uint32_t csy2 = std::min(std::max(cvp.scissor_y2, csy1), kPspHeight - 1u);
        const auto cedge = [](float value, float scale, std::uint32_t limit) {
            return static_cast<GLint>(std::clamp(std::lround(value * scale), 0L, static_cast<long>(limit)));
        };
        const GLint cleft = cedge(static_cast<float>(csx1), scale_x, target.width * target.extent_scale);
        const GLint cright = std::max(cleft, cedge(static_cast<float>(csx2 + 1u), scale_x, target.width * target.extent_scale));
        const GLint cbottom = std::max(cedge(static_cast<float>(csy1), scale_y, target.height * target.extent_scale),
                                       cedge(static_cast<float>(csy2 + 1u), scale_y, target.height * target.extent_scale));
        // glScissor takes a bottom-left origin; the GE scissor is top-origin.
        glEnable(GL_SCISSOR_TEST);
        glScissor(cleft, static_cast<GLint>(target.height * target.extent_scale) - cbottom,
                  std::max<GLsizei>(0, cright - cleft),
                  std::max<GLsizei>(0, cbottom - cedge(static_cast<float>(csy1), scale_y, target.height * target.extent_scale)));
        const bool clear_rgb = (call.clear_flags & 1u) != 0;
        const bool clear_alpha = (call.clear_flags & 2u) != 0;
        const bool clear_depth = (call.clear_flags & 4u) != 0;
        glColorMask(clear_rgb ? GL_TRUE : GL_FALSE, clear_rgb ? GL_TRUE : GL_FALSE,
                    clear_rgb ? GL_TRUE : GL_FALSE, clear_alpha ? GL_TRUE : GL_FALSE);
        GLbitfield bits = 0;
        if (clear_rgb || clear_alpha) bits |= GL_COLOR_BUFFER_BIT;
        if (clear_depth) bits |= GL_DEPTH_BUFFER_BIT;
        if (bits != 0) {
            const std::uint32_t clear_color =
                call.has_vertex_color ? call.vertices.front().color : call.material_color;
            const float r = static_cast<float>(clear_color & 0xFFu) / 255.0f;
            const float g = static_cast<float>((clear_color >> 8) & 0xFFu) / 255.0f;
            const float b = static_cast<float>((clear_color >> 16) & 0xFFu) / 255.0f;
            const float a = static_cast<float>((clear_color >> 24) & 0xFFu) / 255.0f;
            glClearColor(r, g, b, a);
            glClearDepthf(0.0f);
            glClear(bits);
        }
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDisable(GL_SCISSOR_TEST);
        // The clear sprite itself must not be drawn again below.
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        target.dirty = true;
        ++draws_submitted_;
        return;
    }

    if (call.depth.test_enabled) {
        glEnable(GL_DEPTH_TEST);
        glDepthMask(call.depth.write_enabled ? GL_TRUE : GL_FALSE);
        GLenum func = GL_LEQUAL;
        switch (call.depth.function & 7u) {
        case 0: func = GL_NEVER; break;
        case 1: func = GL_ALWAYS; break;
        case 2: func = GL_EQUAL; break;
        case 3: func = GL_NOTEQUAL; break;
        case 4: func = GL_LESS; break;
        case 5: func = GL_LEQUAL; break;
        case 6: func = GL_GREATER; break;
        case 7: func = GL_GEQUAL; break;
        }
        glDepthFunc(func);
    } else {
        glDisable(GL_DEPTH_TEST);
    }

    if (call.blend.enabled) {
        glEnable(GL_BLEND);
        // The GE blend factors, mapped as the Vulkan reference maps them
        // (to_blend_factor in vulkan_renderer.cpp): factor 0 names the other
        // pixel, 10 is a fixed colour from a GE register (one blend constant
        // on this side; when both sides are fixed and add to white the
        // destination is its complement), 16/17 are one/zero, and alpha is
        // not blended. Factors 6..9 are the doubled variants and collapse
        // onto 2..5, as in the reference.
        const auto resolve_fixed = [](std::uint32_t factor, std::uint32_t color) {
            if (factor != 10u) return factor;
            const std::uint32_t rgb = color & 0x00FFFFFFu;
            if (rgb == 0x00FFFFFFu) return 16u;
            if (rgb == 0u) return 17u;
            return factor;
        };
        const auto to_gl_factor = [](std::uint32_t factor, bool source) -> GLenum {
            switch (factor) {
            case 0u: return source ? GL_DST_COLOR : GL_SRC_COLOR;
            case 1u: return source ? GL_ONE_MINUS_DST_COLOR : GL_ONE_MINUS_SRC_COLOR;
            case 2u: return GL_SRC_ALPHA;
            case 3u: return GL_ONE_MINUS_SRC_ALPHA;
            case 4u: return GL_DST_ALPHA;
            case 5u: return GL_ONE_MINUS_DST_ALPHA;
            case 6u: return GL_SRC_ALPHA;
            case 7u: return GL_ONE_MINUS_SRC_ALPHA;
            case 8u: return GL_DST_ALPHA;
            case 9u: return GL_ONE_MINUS_DST_ALPHA;
            case 10u: return GL_CONSTANT_COLOR;
            case 16u: return GL_ONE;
            case 17u: return GL_ZERO;
            case 18u: return GL_ONE_MINUS_CONSTANT_COLOR;
            default: return source ? GL_ONE : GL_ZERO;
            }
        };
        std::uint32_t src_factor = resolve_fixed(call.blend.source_factor, call.blend.fixed_source);
        std::uint32_t dst_factor = resolve_fixed(call.blend.destination_factor, call.blend.fixed_destination);
        if (src_factor == 10u && dst_factor == 10u &&
            ((call.blend.fixed_source + call.blend.fixed_destination) & 0x00FFFFFFu) == 0x00FFFFFFu)
            dst_factor = 18u;
        if (src_factor == 10u || dst_factor == 10u || dst_factor == 18u) {
            const std::uint32_t fixed = src_factor == 10u ? call.blend.fixed_source : call.blend.fixed_destination;
            glBlendColor(static_cast<float>(fixed & 0xFFu) / 255.0f, static_cast<float>((fixed >> 8u) & 0xFFu) / 255.0f,
                         static_cast<float>((fixed >> 16u) & 0xFFu) / 255.0f, 1.0f);
        }
        glBlendFuncSeparate(to_gl_factor(src_factor, true), to_gl_factor(dst_factor, false), GL_ONE, GL_ZERO);
        GLenum equation = GL_FUNC_ADD;
        switch (call.blend.equation) {
        case 1u: equation = GL_FUNC_SUBTRACT; break;
        case 2u: equation = GL_FUNC_REVERSE_SUBTRACT; break;
        case 3u: equation = GL_MIN; break;
        case 4u: equation = GL_MAX; break;
        default: break;
        }
        glBlendEquation(equation);
    } else {
        glDisable(GL_BLEND);
    }

    if (call.culling_enabled && !call.through && call.primitive != PrimitiveType::Sprites) {
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        // glFrontFace (not glCullFace) carries the winding; the viewport
        // block below flips it when exactly one GE axis scale is negative.
        glFrontFace(call.cull_clockwise ? GL_CW : GL_CCW);
    } else {
        glDisable(GL_CULL_FACE);
    }

    const auto &vp = call.viewport;
    // Mirror VulkanRenderer's GE viewport folding: for transformed draws the
    // GE viewport maps NDC to screen as screen = ndc*scale + offset-region.
    // Through draws keep the full target viewport set above. Vulkan accepts a
    // negative viewport height for the GE's flipping y scale; GLES requires
    // non-negative width/height and a bottom-left origin, so the same mapping
    // is expressed as a positive window (y flipped against the target
    // height) and any resulting winding flip goes to glFrontFace.
    if (!call.through && vp.x_scale != 0.0f && vp.y_scale != 0.0f) {
        const float vx = (vp.x_offset - vp.offset_x - vp.x_scale) * scale_x;
        const float vy = (vp.y_offset - vp.offset_y - vp.y_scale) * scale_y;
        const float vw = 2.0f * vp.x_scale * scale_x;
        const float vh = 2.0f * vp.y_scale * scale_y;
        const float fb_height = static_cast<float>(target.height * target.extent_scale);
        float wx = vx;
        float ww = vw;
        bool flip_x = false;
        if (ww < 0.0f) {
            wx = vx + vw;
            ww = -vw;
            flip_x = true;
        }
        // In GL bottom-origin terms the signed height is -vh (Vulkan's
        // top-origin y grows downwards, GL's upwards).
        float wy = fb_height - vy;
        float wh = -vh;
        bool flip_y = false;
        if (wh < 0.0f) {
            wy = wy + wh;
            wh = -wh;
            flip_y = true;
        }
        // Vulkan defines the front face in its top-origin framebuffer, where
        // the signed viewport area is vw * vh. The positive GL window always
        // has positive area, so flip glFrontFace exactly when that signed
        // area is negative (the usual GE case: vw > 0, vh < 0).
        const bool winding_flipped = flip_x != (vh < 0.0f);
        if (winding_flipped) {
            glFrontFace(call.cull_clockwise ? GL_CCW : GL_CW);
        }
        (void)flip_y;
        glViewport(static_cast<GLint>(std::lround(wx)), static_cast<GLint>(std::lround(wy)),
                   static_cast<GLsizei>(std::lround(ww)), static_cast<GLsizei>(std::lround(wh)));
        if (vp.z_scale != 0.0f) {
            glDepthRangef(static_cast<GLclampf>(std::clamp((vp.z_offset - vp.z_scale) / 65535.0f, 0.0f, 1.0f)),
                         static_cast<GLclampf>(std::clamp((vp.z_offset + vp.z_scale) / 65535.0f, 0.0f, 1.0f)));
        } else {
            glDepthRangef(0.0f, 1.0f);
        }
    } else {
        glDepthRangef(0.0f, 1.0f);
    }

    const std::uint32_t sx1 = std::min(vp.scissor_x1, kPspWidth - 1u);
    const std::uint32_t sy1 = std::min(vp.scissor_y1, kPspHeight - 1u);
    const std::uint32_t sx2 = std::min(std::max(vp.scissor_x2, sx1), kPspWidth - 1u);
    const std::uint32_t sy2 = std::min(std::max(vp.scissor_y2, sy1), kPspHeight - 1u);
    const auto edge = [](float value, float scale, std::uint32_t limit) {
        return static_cast<GLint>(std::clamp(std::lround(value * scale), 0L, static_cast<long>(limit)));
    };
    const GLint left = edge(static_cast<float>(sx1), scale_x, target.width * target.extent_scale);
    const GLint top = edge(static_cast<float>(sy1), scale_y, target.height * target.extent_scale);
    const GLint right = std::max(left, edge(static_cast<float>(sx2 + 1u), scale_x, target.width * target.extent_scale));
    const GLint bottom = std::max(top, edge(static_cast<float>(sy2 + 1u), scale_y, target.height * target.extent_scale));
    glEnable(GL_SCISSOR_TEST);
    // glScissor's origin is bottom-left; the GE scissor edges are top-origin,
    // as in the Vulkan scissor rect.
    glScissor(left, static_cast<GLint>(target.height * target.extent_scale) - bottom, std::max<GLsizei>(0, right - left),
              std::max<GLsizei>(0, bottom - top));

    glUseProgram(program_);
    // Log-only checkpoint: aborting the draw here turned any earlier state
    // error (e.g. the old negative-height glViewport) into a silently
    // missing draw, which is how frames ended up black.
    (void)drain_gl_errors("use-program");
    auto mvp = multiply_matrices(call.projection, multiply_matrices(call.view, call.world));
    if (uniform_mvp_ >= 0) glUniformMatrix4fv(uniform_mvp_, 1, GL_FALSE, mvp.data());
    // Texcoord transform as in the Vulkan reference: through-mode texcoords
    // are in texels, transformed ones are scaled by the UV registers.
    {
        float scale_u = call.texture.scale_u;
        float scale_v = call.texture.scale_v;
        float offset_u = call.texture.offset_u;
        float offset_v = call.texture.offset_v;
        if (call.through && call.texture.width != 0u) {
            scale_u = 1.0f / static_cast<float>(call.texture.width);
            scale_v = call.texture.height != 0u ? 1.0f / static_cast<float>(call.texture.height) : 1.0f;
            offset_u = 0.0f;
            offset_v = 0.0f;
        }
        if (uniform_uv_scale_ >= 0) glUniform2f(uniform_uv_scale_, scale_u, scale_v);
        if (uniform_uv_offset_ >= 0) glUniform2f(uniform_uv_offset_, offset_u, offset_v);
    }
    if (uniform_world_ >= 0) glUniformMatrix4fv(uniform_world_, 1, GL_FALSE, call.world.data());
    {
        // Lighting and fog uniforms, packed as the Vulkan reference packs its
        // environment and object blocks (unpack_color there).
        const auto unpack = [](std::uint32_t color, float alpha) {
            return std::array<float, 4>{static_cast<float>(color & 0xFFu) / 255.0f,
                                         static_cast<float>((color >> 8u) & 0xFFu) / 255.0f,
                                         static_cast<float>((color >> 16u) & 0xFFu) / 255.0f, alpha};
        };
        const LightingState &state = call.lighting;
        const bool fogged = call.fog.enabled && !call.through;
        if (uniform_ambient_ >= 0) {
            const auto v = unpack(state.ambient_color, static_cast<float>(state.ambient_alpha) / 255.0f);
            glUniform4fv(uniform_ambient_, 1, v.data());
        }
        if (uniform_emissive_ >= 0) {
            const auto v = unpack(state.material_emissive, 1.0f);
            glUniform3f(uniform_emissive_, v[0], v[1], v[2]);
        }
        if (uniform_specular_power_ >= 0) glUniform1f(uniform_specular_power_, state.specular_power);
        if (uniform_material_ambient_ >= 0) {
            const auto v = unpack(call.material_color, static_cast<float>(call.material_color >> 24u) / 255.0f);
            glUniform4fv(uniform_material_ambient_, 1, v.data());
        }
        if (uniform_material_diffuse_ >= 0) {
            const auto v = unpack(state.material_diffuse, static_cast<float>(state.mode));
            glUniform4fv(uniform_material_diffuse_, 1, v.data());
        }
        if (uniform_material_specular_ >= 0) {
            const auto v = unpack(state.material_specular, state.reverse_normals ? 1.0f : 0.0f);
            glUniform4fv(uniform_material_specular_, 1, v.data());
        }
        if (uniform_material_update_ >= 0)
            glUniform3f(uniform_material_update_, (state.material_update & 1u) != 0u ? 1.0f : 0.0f,
                        (state.material_update & 2u) != 0u ? 1.0f : 0.0f,
                        (state.material_update & 4u) != 0u ? 1.0f : 0.0f);
        if (uniform_fog_params_ >= 0)
            glUniform4f(uniform_fog_params_, call.fog.end, call.fog.scale, fogged ? 1.0f : 0.0f, 0.0f);
        if (uniform_fog_color_ >= 0) {
            const auto v = unpack(call.fog.color, 1.0f);
            glUniform3f(uniform_fog_color_, v[0], v[1], v[2]);
        }
        {
            const auto view_world = multiply_matrices(call.view, call.world);
            const std::array<float, 4> view_z{view_world[2], view_world[6], view_world[10], view_world[14]};
            if (uniform_view_z_ >= 0) glUniform4fv(uniform_view_z_, 1, view_z.data());
        }
        if (uniform_light_position_ >= 0) {
            std::array<std::array<float, 4>, 4> positions{};
            std::array<std::array<float, 4>, 4> directions{};
            std::array<std::array<float, 4>, 4> attenuations{};
            std::array<std::array<float, 4>, 4> spots{};
            std::array<std::array<float, 4>, 4> ambients{};
            std::array<std::array<float, 4>, 4> diffuses{};
            std::array<std::array<float, 4>, 4> speculars{};
            for (std::size_t i = 0; i < state.lights.size(); ++i) {
                const LightState &light = state.lights[i];
                positions[i] = {light.position[0], light.position[1], light.position[2], light.enabled ? 1.0f : 0.0f};
                directions[i] = {light.direction[0], light.direction[1], light.direction[2],
                                 static_cast<float>(light.type)};
                attenuations[i] = {light.attenuation[0], light.attenuation[1], light.attenuation[2],
                                   static_cast<float>(light.kind)};
                spots[i] = {light.spot_exponent, light.spot_cutoff, 0.0f, 0.0f};
                ambients[i] = unpack(light.ambient, 1.0f);
                diffuses[i] = unpack(light.diffuse, 1.0f);
                speculars[i] = unpack(light.specular, 1.0f);
            }
            glUniform4fv(uniform_light_position_, 4, reinterpret_cast<const float *>(positions.data()));
            glUniform4fv(uniform_light_direction_, 4, reinterpret_cast<const float *>(directions.data()));
            glUniform4fv(uniform_light_attenuation_, 4, reinterpret_cast<const float *>(attenuations.data()));
            glUniform4fv(uniform_light_spot_, 4, reinterpret_cast<const float *>(spots.data()));
            glUniform4fv(uniform_light_ambient_, 4, reinterpret_cast<const float *>(ambients.data()));
            glUniform4fv(uniform_light_diffuse_, 4, reinterpret_cast<const float *>(diffuses.data()));
            glUniform4fv(uniform_light_specular_, 4, reinterpret_cast<const float *>(speculars.data()));
        }
    }
    if (uniform_use_texture_ >= 0) glUniform1f(uniform_use_texture_, call.texture.enabled ? 1.0f : 0.0f);
    if (uniform_texture_function_ >= 0) glUniform1f(uniform_texture_function_, static_cast<float>(call.texture.function));
    if (uniform_alpha_reference_ >= 0) glUniform1f(uniform_alpha_reference_, static_cast<float>(call.alpha_test.reference));
    if (uniform_alpha_function_ >= 0) glUniform1f(uniform_alpha_function_, static_cast<float>(call.alpha_test.function));
    if (uniform_alpha_test_enabled_ >= 0)
        glUniform1f(uniform_alpha_test_enabled_,
                    (call.alpha_test.enabled && call.alpha_test.function != 0u) ? 1.0f : 0.0f);
    if (uniform_sampler_ >= 0) glUniform1i(uniform_sampler_, 0);
    if (uniform_through_ >= 0) glUniform1f(uniform_through_, call.through ? 1.0f : 0.0f);
    if (uniform_lighting_enabled_ >= 0) glUniform1f(uniform_lighting_enabled_, call.lighting_enabled ? 1.0f : 0.0f);
    if (uniform_has_vertex_color_ >= 0) glUniform1f(uniform_has_vertex_color_, call.has_vertex_color ? 1.0f : 0.0f);
    if (uniform_material_color_ >= 0) {
        const float r = static_cast<float>(call.material_color & 0xFFu) / 255.0f;
        const float g = static_cast<float>((call.material_color >> 8) & 0xFFu) / 255.0f;
        const float b = static_cast<float>((call.material_color >> 16) & 0xFFu) / 255.0f;
        const float a = static_cast<float>((call.material_color >> 24) & 0xFFu) / 255.0f;
        glUniform4f(uniform_material_color_, r, g, b, a);
    }

    if (call.texture.enabled) {
        // Decoded by the shared texture_decode.cpp and keyed by its contents:
        // every format the GE takes (direct colour, CLUT4/8/16/32, DXT1/3/5,
        // swizzled), with the sample state mapped per draw below. A texture
        // that cannot be read falls back to the white texture, as in the
        // Vulkan backend.
        glActiveTexture(GL_TEXTURE0);
        const std::uint64_t key = texture_key(memory, call.texture);
        auto found = textures_.find(key);
        if (found == textures_.end()) {
            std::vector<std::uint32_t> texels;
            GLuint object = white_texture_;
            if (decode_texture(memory, call.texture, texels) && !texels.empty()) {
                glGenTextures(1, &object);
                glBindTexture(GL_TEXTURE_2D, object);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER,
                                call.texture.mag_filter != 0u ? GL_LINEAR : GL_NEAREST);
                bool mipmaps = false;
                GLenum min_filter = GL_LINEAR;
                switch (call.texture.min_filter) {
                case 0u: min_filter = GL_NEAREST; break;
                case 1u: min_filter = GL_LINEAR; break;
                case 2u: min_filter = GL_NEAREST_MIPMAP_NEAREST; mipmaps = true; break;
                case 3u: min_filter = GL_LINEAR_MIPMAP_NEAREST; mipmaps = true; break;
                case 4u: min_filter = GL_NEAREST_MIPMAP_LINEAR; mipmaps = true; break;
                default: min_filter = GL_LINEAR_MIPMAP_LINEAR; mipmaps = true; break;
                }
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min_filter);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S,
                                call.texture.wrap_s != 0u ? GL_CLAMP_TO_EDGE : GL_REPEAT);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T,
                                call.texture.wrap_t != 0u ? GL_CLAMP_TO_EDGE : GL_REPEAT);
                // decode_texture() texels are 0xAABBGGRR: RGBA byte order.
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(call.texture.width),
                             static_cast<GLsizei>(call.texture.height), 0, GL_RGBA, GL_UNSIGNED_BYTE,
                             texels.data());
                if (mipmaps) glGenerateMipmap(GL_TEXTURE_2D);
            }
            Texture texture;
            texture.object = object;
            texture.address = call.texture.address;
            texture.buffer_width = call.texture.buffer_width;
            texture.width = call.texture.width;
            texture.height = call.texture.height;
            texture.format = call.texture.format;
            texture.swizzled = call.texture.swizzled;
            texture.clut_address = call.texture.clut_address;
            texture.clut_format = call.texture.clut_format;
            texture.clut_shift = call.texture.clut_shift;
            texture.clut_mask = call.texture.clut_mask;
            texture.clut_offset = call.texture.clut_offset;
            if (textures_.size() >= 1024u) {
                // Evict the least recently used entry, as the reference does
                // (its cache limit is larger; this backend rechecks less).
                auto oldest = textures_.begin();
                for (auto it = textures_.begin(); it != textures_.end(); ++it)
                    if (it->second.last_used < oldest->second.last_used) oldest = it;
                if (oldest->second.object != 0 && oldest->second.object != white_texture_)
                    glDeleteTextures(1, &oldest->second.object);
                textures_.erase(oldest);
            }
            found = textures_.emplace(key, std::move(texture)).first;
            glBindTexture(GL_TEXTURE_2D, found->second.object);
        } else {
            glBindTexture(GL_TEXTURE_2D, found->second.object);
        }
        found->second.last_used = ++texture_clock_;
    } else {
        glBindTexture(GL_TEXTURE_2D, 0);
    }

    // Stage the vertices with the packed 0xAABBGGRR colour unpacked to
    // floats; uploading GeState::Vertex directly would reinterpret the
    // packed word as four UNSIGNED_BYTE components. An unlit draw whose
    // vertex type has no colour takes the material colour instead, exactly
    // as to_gpu() in the Vulkan reference does; lit draws keep the vertex
    // colour for light_vertex() to consume.
    const bool use_material_color = !call.has_vertex_color && !call.lighting_enabled;
    std::vector<GlesVertex> staged;
    staged.resize(call.vertices.size());
    for (std::size_t i = 0; i < call.vertices.size(); ++i) {
        const Vertex &src = call.vertices[i];
        const std::uint32_t packed_color = use_material_color ? call.material_color : src.color;
        GlesVertex &dst = staged[i];
        dst.position = src.position;
        dst.normal = src.normal;
        dst.texcoord = src.texcoord;
        dst.color = {static_cast<float>(packed_color & 0xFFu) / 255.0f,
                     static_cast<float>((packed_color >> 8u) & 0xFFu) / 255.0f,
                     static_cast<float>((packed_color >> 16u) & 0xFFu) / 255.0f,
                     static_cast<float>((packed_color >> 24u) & 0xFFu) / 255.0f};
    }

    glBindVertexArray(vao_);
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(staged.size() * sizeof(GlesVertex)),
                 staged.data(), GL_STREAM_DRAW);
    {
        GLenum pre_draw_err = GL_NO_ERROR;
        int pre_count = 0;
        while ((pre_draw_err = glGetError()) != GL_NO_ERROR) {
            if (pre_count < 3) {
                std::cerr << "[gles-fixed] GL error before draw: 0x" << std::hex << pre_draw_err << std::dec
                          << " through=" << (call.through ? 1 : 0) << " clear=" << (call.clear_mode ? 1 : 0)
                          << " prim=" << static_cast<int>(call.primitive) << " verts=" << call.vertices.size()
                          << " idx=" << call.indices.size() << "\n";
            }
            ++pre_count;
        }
        if (pre_count >= 3) {
            std::cerr << "[gles-fixed] (+" << (pre_count - 3) << " more GL errors before draw)\n";
        }
    }
    const bool indexed = !call.indices.empty();
    GLsizei count = 0;
    if (indexed) {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo_);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(call.indices.size() * sizeof(std::uint16_t)),
                     call.indices.data(), GL_STREAM_DRAW);
        count = static_cast<GLsizei>(call.indices.size());
    } else {
        count = static_cast<GLsizei>(call.vertices.size());
    }
    const GLenum mode = to_gl_primitive(call.primitive);
    if (indexed) {
        glDrawElements(mode, count, GL_UNSIGNED_SHORT, nullptr);
    } else {
        glDrawArrays(mode, 0, count);
    }
    (void)drain_gl_errors("post-draw");
    glBindVertexArray(0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    target.dirty = true;
    ++draws_submitted_;
}

void GlesRenderer::draw_target_to_screen(const Target &target) {
    SDL_GL_MakeCurrent(window_, gl_context_);
    // Fit the target into the window preserving aspect. The R36S panel is
    // 640x480 (4:3) and the guest frame is 480x272: a 2x integer scale
    // (960x544) does not fit the panel and a 1x integer scale wastes it, so
    // fit-to-window with letterbox bars (cleared black below) is the
    // display path. On a desktop window matching the target aspect this
    // computes the full rect, i.e. the previous behaviour.
    const float target_aspect = static_cast<float>(target.width * target.extent_scale) /
                                static_cast<float>(target.height * target.extent_scale);
    GLint view_w = static_cast<GLint>(window_width_);
    GLint view_h = static_cast<GLint>(window_height_);
    if (static_cast<float>(view_w) > static_cast<float>(view_h) * target_aspect) {
        view_w = static_cast<GLint>(std::lround(static_cast<float>(view_h) * target_aspect));
    } else {
        view_h = static_cast<GLint>(std::lround(static_cast<float>(view_w) / target_aspect));
    }
    const GLint view_x = (static_cast<GLint>(window_width_) - view_w) / 2;
    const GLint view_y = (static_cast<GLint>(window_height_) - view_h) / 2;
    {
        static bool logged = false;
        if (!logged) {
            std::cerr << "[gles] present fit viewport " << view_x << "," << view_y << " " << view_w << "x" << view_h
                      << " into window " << window_width_ << "x" << window_height_ << "\n";
            logged = true;
        }
    }
    glViewport(view_x, view_y, view_w, view_h);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    // The skeleton blit productizes presentation: draw a fullscreen quad with
    // the target texture. A tiny inline program keeps this self-contained.
    static GLuint blit_program = 0;
    static GLuint blit_vao = 0;
    static GLuint blit_vbo = 0;
    if (blit_program == 0) {
        const char *vs = "#version 100\nattribute vec2 a_pos; attribute vec2 a_uv; varying vec2 v_uv;"
                         "void main(){ v_uv=a_uv; gl_Position=vec4(a_pos,0.0,1.0); }";
        const char *fs = "#version 100\nprecision mediump float; uniform sampler2D u_tex; varying vec2 v_uv;"
                         "void main(){ gl_FragColor=texture2D(u_tex, v_uv); }";
        GLuint v = compile_shader(GL_VERTEX_SHADER, vs);
        GLuint f = compile_shader(GL_FRAGMENT_SHADER, fs);
        if (v && f) {
            blit_program = glCreateProgram();
            glAttachShader(blit_program, v);
            glAttachShader(blit_program, f);
            glBindAttribLocation(blit_program, 0, "a_pos");
            glBindAttribLocation(blit_program, 1, "a_uv");
            glLinkProgram(blit_program);
        }
        if (v) glDeleteShader(v);
        if (f) glDeleteShader(f);
        glGenVertexArrays(1, &blit_vao);
        glGenBuffers(1, &blit_vbo);
        const float verts[] = {-1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1};
        glBindVertexArray(blit_vao);
        glBindBuffer(GL_ARRAY_BUFFER, blit_vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<const void *>(0));
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), reinterpret_cast<const void *>(2 * sizeof(float)));
        glBindVertexArray(0);
    }
    if (blit_program == 0) return;
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glUseProgram(blit_program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, target.color_texture);
    // The blit downscales the 2x target to the panel; linear filtering
    // avoids the aliasing the target's nearest sampling would give there.
    // (Filter state does not affect rendering into the target or readback.)
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glUniform1i(glGetUniformLocation(blit_program, "u_tex"), 0);
    glBindVertexArray(blit_vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
}

bool GlesRenderer::read_target_rgba(const Target &target, std::vector<std::uint8_t> &pixels,
                                    std::uint32_t &width, std::uint32_t &height) {
    if (target.color_texture == 0) return false;
    width = target.width * target.extent_scale;
    height = target.height * target.extent_scale;
    pixels.resize(static_cast<std::size_t>(width) * height * 4u);
    glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        std::cerr << "[gles] framebuffer incomplete for capture: 0x" << std::hex << status << std::dec << "\n";
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return false;
    }
    glFinish();
    GLenum draw_err = GL_NO_ERROR;
    int draw_err_count = 0;
    while ((draw_err = glGetError()) != GL_NO_ERROR) {
        if (draw_err_count < 3) {
            std::cerr << "[gles] deferred GL error before capture: 0x" << std::hex << draw_err << std::dec << "\n";
        }
        ++draw_err_count;
    }
    if (draw_err_count >= 3) {
        std::cerr << "[gles] (+" << (draw_err_count - 3) << " more deferred GL errors before capture)\n";
    }
    glReadPixels(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height), GL_RGBA, GL_UNSIGNED_BYTE,
                 pixels.data());
    const GLenum err = glGetError();
    if (err != GL_NO_ERROR) {
        std::cerr << "[gles] glReadPixels failed: 0x" << std::hex << err << std::dec << "\n";
    }
    // glReadPixels returns the bottom row first. Normalize to the top-first
    // layout both callers expect (the Vulkan capture/readback order), so
    // write_bmp's bottom-up BMP flip and guest readback see row 0 at the top
    // exactly once instead of being flipped twice.
    const std::size_t row_bytes = static_cast<std::size_t>(width) * 4u;
    for (std::uint32_t y = 0; y < height / 2u; ++y) {
        std::uint8_t *top_row = pixels.data() + static_cast<std::size_t>(y) * row_bytes;
        std::uint8_t *bottom_row = pixels.data() + static_cast<std::size_t>(height - 1u - y) * row_bytes;
        std::swap_ranges(top_row, top_row + row_bytes, bottom_row);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return true;
}

bool GlesRenderer::write_bmp(const std::string &path, const std::vector<std::uint8_t> &rgba,
                             std::uint32_t width, std::uint32_t height) {
    if (rgba.size() != static_cast<std::size_t>(width) * height * 4u) return false;
    const std::uint32_t row_bytes = width * 3u;
    const std::uint32_t padded = (row_bytes + 3u) & ~3u;
    std::vector<std::uint8_t> bottom_up(static_cast<std::size_t>(padded) * height, 0);
    for (std::uint32_t y = 0; y < height; ++y) {
        const std::uint32_t src_y = height - 1u - y;
        for (std::uint32_t x = 0; x < width; ++x) {
            const std::size_t src = (static_cast<std::size_t>(src_y) * width + x) * 4u;
            const std::size_t dst = static_cast<std::size_t>(y) * padded + static_cast<std::size_t>(x) * 3u;
            bottom_up[dst + 0] = rgba[src + 2];
            bottom_up[dst + 1] = rgba[src + 1];
            bottom_up[dst + 2] = rgba[src + 0];
        }
    }
    return write_bmp_file(path, bottom_up, width, height);
}

bool GlesRenderer::present(std::uint32_t display_address,
                           std::optional<std::chrono::steady_clock::time_point> moment) {
    (void)moment;
    if (!ready_) return false;
    const std::uint32_t key = masked_guest_address(display_address);
    auto found = targets_.find(key);
    if (found == targets_.end()) {
        // Present the most recently drawn target if the guest flipped to an
        // address the skeleton has not allocated separately yet.
        if (!targets_.empty()) found = std::prev(targets_.end());
        else return false;
    }
    Target &target = found->second;
    presented_target_ = key;
    last_writeback_target_ = key;
    if (!hold_frame_) {
        draw_target_to_screen(target);
        SDL_GL_SwapWindow(window_);
    }
    target.presented = true;
    target.dirty = false;
    ++frames_presented_;
    return true;
}

void GlesRenderer::write_back_frame(GuestMemory &memory) {
    if (!ready_ || !presented_target_) return;
    auto found = targets_.find(*presented_target_);
    if (found == targets_.end()) return;
    read_back_framebuffer(found->second.color_address, memory);
}

void GlesRenderer::read_back_framebuffer(std::uint32_t source, GuestMemory &memory) {
    if (!ready_) return;
    const std::uint32_t key = masked_guest_address(source);
    auto found = targets_.find(key);
    if (found == targets_.end()) return;
    Target &target = found->second;
    if (!target.dirty && !target.presented) return;
    std::vector<std::uint8_t> pixels;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    if (!read_target_rgba(target, pixels, width, height)) return;
    // The extent is the guest size times extent_scale; average each block
    // back down to one guest pixel (the reference blits linearly to the
    // guest size), then pack into the target's guest format: 0:5650,
    // 1:5551, 2:4444, 3:8888, at the target's stride.
    const std::uint32_t scale = target.extent_scale == 0 ? 1u : target.extent_scale;
    const std::uint32_t stride = target.color_stride;
    const std::uint32_t guest_width = target.width;
    const std::uint32_t guest_height = target.height;
    const std::uint32_t bpp = target.color_format == 3u ? 4u : 2u;
    const auto quantise = [](std::uint32_t value, std::uint32_t levels) {
        return (value * (levels - 1u) + 127u) / 255u;
    };
    for (std::uint32_t gy = 0; gy < guest_height; ++gy) {
        for (std::uint32_t gx = 0; gx < guest_width; ++gx) {
            std::array<std::uint32_t, 4> sum{};
            for (std::uint32_t sy = 0; sy < scale; ++sy) {
                for (std::uint32_t sx = 0; sx < scale; ++sx) {
                    const std::uint32_t ex = gx * scale + sx;
                    const std::uint32_t ey = gy * scale + sy;
                    if (ex >= width || ey >= height) continue;
                    const std::size_t at = (static_cast<std::size_t>(ey) * width + ex) * 4u;
                    sum[0] += pixels[at];
                    sum[1] += pixels[at + 1u];
                    sum[2] += pixels[at + 2u];
                    sum[3] += pixels[at + 3u];
                }
            }
            const std::uint32_t samples = scale * scale;
            const std::uint32_t r = sum[0] / samples;
            const std::uint32_t g = sum[1] / samples;
            const std::uint32_t b = sum[2] / samples;
            const std::uint32_t a = sum[3] / samples;
            std::uint32_t packed = 0;
            switch (target.color_format) {
            case 0u: packed = quantise(r, 32u) | (quantise(g, 64u) << 5u) | (quantise(b, 32u) << 11u); break;
            case 1u:
                packed = quantise(r, 32u) | (quantise(g, 32u) << 5u) | (quantise(b, 32u) << 10u) |
                         ((a >= 128u ? 1u : 0u) << 15u);
                break;
            case 2u:
                packed = quantise(r, 16u) | (quantise(g, 16u) << 4u) | (quantise(b, 16u) << 8u) |
                         (quantise(a, 16u) << 12u);
                break;
            default: break;
            }
            const std::uint32_t dst = target.color_address + (gy * stride + gx) * bpp;
            std::uint8_t *out = memory.raw_pointer(dst, bpp);
            if (out == nullptr) continue;
            if (bpp == 4u) {
                out[0] = static_cast<std::uint8_t>(b);
                out[1] = static_cast<std::uint8_t>(g);
                out[2] = static_cast<std::uint8_t>(r);
                out[3] = static_cast<std::uint8_t>(a);
            } else {
                out[0] = static_cast<std::uint8_t>(packed & 0xFFu);
                out[1] = static_cast<std::uint8_t>((packed >> 8u) & 0xFFu);
            }
        }
    }
    target.dirty = false;
}

void GlesRenderer::upload_frame(std::uint32_t display_address, const std::uint8_t *pixels, std::uint32_t width,
                                std::uint32_t height, std::uint32_t stride) {
    if (!ready_ || pixels == nullptr || width == 0 || height == 0) return;
    // A CPU-written picture replaces the whole target at guest size, so its
    // extent is 1:1 rather than the GE targets' internal scale.
    Target &target = target_for_address(display_address, width, height, stride, 3, 1);
    glBindTexture(GL_TEXTURE_2D, target.color_texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(width), static_cast<GLsizei>(height), 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, pixels);
    target.dirty = true;
}

bool GlesRenderer::capture_frame(const std::string &path) {
    if (!ready_ || !presented_target_) return false;
    auto found = targets_.find(*presented_target_);
    if (found == targets_.end()) found = targets_.begin();
    if (found == targets_.end()) return false;
    std::vector<std::uint8_t> pixels;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    if (!read_target_rgba(found->second, pixels, width, height)) return false;
    return write_bmp(path, pixels, width, height);
}

void GlesRenderer::capture_window(const std::string &path) {
    pending_capture_window_ = path;
    capture_window_requested_ = true;
    ++capture_requests_;
    if (presented_target_) {
        auto found = targets_.find(*presented_target_);
        if (found != targets_.end()) {
            std::vector<std::uint8_t> pixels;
            std::uint32_t width = 0;
            std::uint32_t height = 0;
            if (read_target_rgba(found->second, pixels, width, height)) {
                write_bmp(path, pixels, width, height);
            }
        }
    }
    capture_window_requested_ = false;
}

} // namespace portablekit::gpu
