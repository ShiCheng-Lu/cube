#pragma once

#include "tracking/face-detector.hpp"

#include <glm/glm.hpp>

/**
 * @brief how the camera sits on the cube and what its lens does.
 *
 * It sits at the corner the three panels share (the cube's origin), looking
 * straight out along the cube's diagonal (1, 1, -1), with the top of its
 * picture toward the TOP panel. The lens is a fisheye, modelled as
 * equidistant: a point's distance from the picture's middle is proportional
 * to its angle off the lens's axis.
 */
struct CameraMount {
    float fovDegrees = 160.0f;   // across the sensor's diagonal
    float rollDegrees = 0.0f;    // the camera turned counter-clockwise (as it looks) from upright
};

/// the average distance between a person's pupils, in cube units (97 mm)
constexpr float kEyeSpacing = 63.0f / 97.0f;

/**
 * @brief where in the cube's space a face's eyes are, from where they are in
 * the camera's picture
 */
class EyeLocator {
public:
    explicit EyeLocator(const CameraMount& mount);

    /// the unit direction from the camera to a point of the picture (in its
    /// pixels) that shows `crop` (x, y, width, height) of a sensor `sensor` big
    glm::vec3 direction(glm::vec2 picturePoint, glm::vec2 pictureSize, glm::vec2 sensor, glm::vec4 crop) const;

    /// the point between the eyes, in cube units: the eyes' directions, at the
    /// distance where they'd be kEyeSpacing apart
    glm::vec3 locate(const Face& face, glm::vec2 pictureSize, glm::vec2 sensor, glm::vec4 crop) const;

private:
    float halfFov_;
    glm::vec3 right_, down_, forward_;   // the camera's axes in the cube's space
};

/**
 * @brief the One Euro filter (Casiez et al. 2012), which MediaPipe smooths its
 * landmarks with: heavy smoothing while the eye is nearly still (no jitter),
 * light while it moves (little lag)
 */
class OneEuroFilter {
public:
    /// minCutoff: Hz of smoothing when still; beta: how much faster it follows
    /// per cube unit per second of movement
    explicit OneEuroFilter(float minCutoff = 1.0f, float beta = 1.0f, float derivativeCutoff = 1.0f)
        : minCutoff_(minCutoff), beta_(beta), derivativeCutoff_(derivativeCutoff) {}

    /// the smoothed value of `value`, measured at `seconds`
    glm::vec3 operator()(glm::vec3 value, double seconds);
    void reset() { started_ = false; }

private:
    float minCutoff_, beta_, derivativeCutoff_;
    bool started_ = false;
    glm::vec3 value_{0.0f}, speed_{0.0f};
    double seconds_ = 0.0;
};
