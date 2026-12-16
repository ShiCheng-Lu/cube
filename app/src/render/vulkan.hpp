#pragma once

#include <glm/glm.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>

struct GLFWwindow;
class AnimatedModel;

/**
 * @brief a screen the renderer draws to without a window system (KmsDisplay):
 * a ring of linear 32-bit buffers, B G R X bytes per pixel and `pitch` bytes
 * per row, that the renderer fills and hands back with present()
 */
class ScanoutTarget {
public:
    virtual ~ScanoutTarget() = default;
    virtual glm::uvec2 size() const = 0;
    virtual uint32_t pitch() const = 0;
    virtual uint32_t bufferCount() const = 0;
    /// a new dma-buf fd for buffer `index` (the caller owns it), or -1 if it can't be shared
    virtual int exportBuffer(uint32_t index) const = 0;
    /// the CPU's mapping of buffer `index`
    virtual void* mapBuffer(uint32_t index) const = 0;
    /// a buffer that's neither on screen nor about to be: safe to draw into
    virtual uint32_t acquire() = 0;
    /// show buffer `index` from the next vblank
    virtual void present(uint32_t index) = 0;
};

/**
 * @brief draws a skinned AnimatedModel with Vulkan 1.3 (dynamic rendering),
 * either into a GLFW window (two frames in flight) or straight onto screens
 * without a window system (ScanoutTarget, one frame at a time).
 *
 * Each frame the model is skinned once by a compute shader, then drawn once per
 * view, so extra views only cost a matrix multiply per vertex.
 */
class Renderer {
public:
    /// one picture of the scene and where it goes
    struct View {
        glm::mat4 viewProj;           // world -> clip
        glm::mat4 model{1.0f};        // model -> world, for the animated model only
        glm::ivec4 rect{0};           // x, y, width, height in pixels, from the top-left
        bool lines = false;           // draw the overlay lines on top of everything
        uint32_t target = 0;          // which screen (index into the targets); 0 for the window
        bool mesh = true;             // draw the scene: the model and the scene lines (off: only the overlay)
        // Planes in world space (normal, offset): only what's on their positive
        // side is drawn. All zero: no limit.
        std::array<glm::vec4, 4> clip{};
    };

    /// overlay line endpoints in world space, two per line
    struct LineVertex {
        glm::vec3 position;
        glm::vec3 color;
    };

    /// a corner of a glyph's quad: where, where in the font's atlas, its color
    struct TextVertex {
        glm::vec3 position;
        glm::vec2 uv;
        glm::vec3 color;
    };

    /// 2D shapes drawn on top of one screen's views (x right, y down, z
    /// ignored): a menu, touch markers. Not turned with the screen's picture.
    struct Overlay {
        uint32_t target = 0;                     // which screen; 0 for the window
        glm::ivec4 rect{0};                      // where (x, y, width, height); empty: the whole screen
        glm::vec2 space{0.0f};                   // the coordinates spanning `rect`; zero: its pixels
        // Or, instead of `space`: from the overlay's coordinates to clip space
        // over `rect`, to lay the overlay onto a surface in a 3D view
        std::optional<glm::mat4> toClip;
        // Planes in the overlay's coordinates (normal, offset): only what's on
        // their positive side is drawn. All zero: no limit beyond `rect`.
        std::array<glm::vec4, 4> clip{};
        std::span<const LineVertex> triangles;   // three per filled triangle
        std::span<const LineVertex> lines;       // two per line
        std::span<const TextVertex> text;        // three per triangle, drawn last; needs setFont
        // three per triangle, cut from the picture given to setPicture, drawn
        // over `triangles` (positions and uv as for text; color tints it)
        std::span<const TextVertex> picture;
    };

    /// `sceneLines` are part of the scene, hidden behind the model like any
    /// geometry; `overlay` lines are drawn on top of everything, in views with
    /// `lines` set. `shaderDir` holds the compiled shaders (skin.comp.spv, mesh.*.spv, line.*.spv).
    Renderer(GLFWwindow* window, const AnimatedModel& model, std::span<const LineVertex> sceneLines,
             std::span<const LineVertex> overlay, const std::filesystem::path& shaderDir);
    /// draw onto these screens instead of a window; they must outlive the renderer
    Renderer(std::span<ScanoutTarget* const> targets, const AnimatedModel& model,
             std::span<const LineVertex> sceneLines, std::span<const LineVertex> overlay,
             const std::filesystem::path& shaderDir);
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    /// size in pixels of the window's swapchain, or of screen `target`
    glm::uvec2 size(uint32_t target = 0) const;

    /// the font atlas Overlay::text is cut from: a signed distance field,
    /// `width` x `height` bytes, 128 on a glyph's outline and more inside
    void setFont(uint32_t width, uint32_t height, std::span<const uint8_t> pixels);

    /// the picture Overlay::picture is cut from, for the frames drawn from now
    /// on: `width` x `height` RGBA pixels, top row first. Cheap enough for
    /// every frame of a camera at a few hundred pixels across.
    void setPicture(uint32_t width, uint32_t height, std::span<const uint8_t> rgba);

    /// draw one frame; `bones` is the palette from AnimatedModel::evaluate,
    /// `overlays` go on top. With screens, returns once every screen has the
    /// frame queued for vblank.
    void drawFrame(std::span<const View> views, std::span<const glm::mat4> bones,
                   std::span<const Overlay> overlays = {});

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
