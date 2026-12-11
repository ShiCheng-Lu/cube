#pragma once

#include "tracking/face-detector.hpp"

#include <glm/glm.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>

/**
 * @brief one face followed from frame to frame, spending as little as it can.
 *
 * Following: MediaPipe's FaceLandmarker does the same, looking only around
 * where the face was in the last frame, so the face fills the model's input
 * however far away it is. One small detection a frame.
 *
 * Searching, with no face: the whole picture, then overlapping squares of it,
 * smaller and smaller. The model finds a face down to about 1/8 of its input's
 * width, so a face far from a wide lens is only found in a small square.
 * Several detectors look through the squares side by side, at low priority so
 * the renderer always comes first. A pass through all the squares spans a few
 * frames; every frame also looks at the whole picture, so someone close is
 * found at once.
 *
 * When to search: flat out for a while after starting (whoever started it is
 * probably looking at it) and after losing a face (they're probably still
 * there). Otherwise only when the picture has changed since the last full
 * pass found nothing (the same picture would give the same answer), and then
 * a pass at most every half second.
 */
class FaceFollower {
public:
    explicit FaceFollower(const std::filesystem::path& model, int searchThreads = 4);
    ~FaceFollower();
    FaceFollower(const FaceFollower&) = delete;
    FaceFollower& operator=(const FaceFollower&) = delete;

    /// the face in this frame, if there is one
    std::optional<Face> find(const uint8_t* pixels, glm::uvec2 size, uint32_t stride);

    /// what the last find() did
    enum class Activity { Following, Searching, Waiting };
    Activity activity() const;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};
