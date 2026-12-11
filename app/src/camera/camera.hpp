#pragma once

#include <glm/glm.hpp>

#include <chrono>
#include <cstdint>
#include <memory>

/**
 * @brief a Raspberry Pi camera (e.g. on CSI-0) read through libcamera, which
 * delivers frames already processed by the ISP as XRGB8888: bytes B, G, R, x,
 * the same layout as the KMS screens' buffers.
 *
 * Frames arrive on libcamera's own thread; waitFrame() hands the newest one to
 * the caller and returns the one it had before to the camera, so a slow reader
 * always gets the latest picture and never stalls the camera.
 */
class Camera {
public:
    struct Frame {
        const uint8_t* pixels = nullptr;   // XRGB8888 rows, top row first
        glm::uvec2 size{0};
        uint32_t stride = 0;               // bytes from one row to the next
        uint64_t sequence = 0;             // the sensor's frame counter
        // Where the picture comes from on the sensor, for working out directions:
        glm::vec2 sensor{0.0f};            // the sensor's active area, in its pixels
        glm::vec4 crop{0.0f};              // the part of it this picture shows: x, y, width, height
    };

    /// opens the index'th camera libcamera finds (lists them all on stdout) and
    /// starts it, asking for frames about `size` big (the ISP picks the nearest
    /// size it can make) at no fewer than `minFps` frames a second: in dim
    /// light it turns up the gain rather than exposing for longer
    Camera(size_t index, glm::uvec2 size, float minFps = 30.0f);
    ~Camera();
    Camera(const Camera&) = delete;
    Camera& operator=(const Camera&) = delete;

    /// waits up to `timeout` for a frame newer than the last one taken; true if
    /// there is one, now in frame()
    bool waitFrame(std::chrono::milliseconds timeout);
    /// the frame waitFrame() last took, valid until the next waitFrame()
    Frame frame() const;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};
