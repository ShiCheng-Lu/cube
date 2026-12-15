#pragma once

#include "camera/camera.hpp"
#include "tracking/eye-geometry.hpp"

#include <glm/glm.hpp>

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>

/**
 * @brief follows the viewer's eyes with the camera, on a thread of its own so
 * the screens never wait for it: each camera frame, find the face, place the
 * point between its eyes in the cube's space, and smooth it.
 */
class EyeTracker {
public:
    /// opens and starts the camera (throws if it can't) and the face model
    EyeTracker(size_t cameraIndex, const std::filesystem::path& faceModel, const CameraMount& mount);
    ~EyeTracker();
    EyeTracker(const EyeTracker&) = delete;
    EyeTracker& operator=(const EyeTracker&) = delete;

    /// the viewer's eyes, in cube units from the shared corner; none when no
    /// face has been seen for a moment
    std::optional<glm::vec3> eye() const;

    /// also hands each camera frame to `listener`, on the tracker's thread
    /// before it looks for a face (so keep it quick): for others that need the
    /// camera while the tracker has it, e.g. a QR scanner
    void setFrameListener(std::function<void(const Camera::Frame&)> listener);

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};
