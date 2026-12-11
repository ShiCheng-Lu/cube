#include "tracking/eye-geometry.hpp"

#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <cmath>

EyeLocator::EyeLocator(const CameraMount& mount) : halfFov_(glm::radians(mount.fovDegrees) * 0.5f) {
    // Looking along the diagonal, upright: its up is the cube's +y, flattened
    // onto the picture's plane. Picture axes: x right, y down, as the camera
    // looks (so the viewer's left is on the picture's right).
    forward_ = glm::normalize(glm::vec3(1.0f, 1.0f, -1.0f));
    glm::vec3 up = glm::normalize(glm::vec3(0.0f, 1.0f, 0.0f) - forward_.y * forward_);
    down_ = -up;
    right_ = glm::cross(down_, forward_);

    // Turned counter-clockwise as it looks, i.e. clockwise about its axis
    // (which points away from it)
    glm::mat3 roll(glm::rotate(glm::mat4(1.0f), -glm::radians(mount.rollDegrees), forward_));
    right_ = roll * right_;
    down_ = roll * down_;
}

glm::vec3 EyeLocator::direction(glm::vec2 picturePoint, glm::vec2 pictureSize, glm::vec2 sensor,
                                glm::vec4 crop) const {
    // To the sensor's pixels, from its middle (where the lens's axis is)
    glm::vec2 onSensor = glm::vec2(crop.x, crop.y) + picturePoint * glm::vec2(crop.z, crop.w) / pictureSize;
    glm::vec2 offset = onSensor - sensor * 0.5f;

    // Equidistant fisheye: the sensor's half-diagonal is half the field of view
    float pixelsPerRadian = glm::length(sensor) * 0.5f / halfFov_;
    float r = glm::length(offset);
    if (r < 1e-6f) return forward_;
    float angle = r / pixelsPerRadian;
    glm::vec2 sideways = offset / r * std::sin(angle);
    return glm::normalize(sideways.x * right_ + sideways.y * down_ + std::cos(angle) * forward_);
}

glm::vec3 EyeLocator::locate(const Face& face, glm::vec2 pictureSize, glm::vec2 sensor, glm::vec4 crop) const {
    glm::vec3 right = direction(face.keypoints[Face::RightEye], pictureSize, sensor, crop);
    glm::vec3 left = direction(face.keypoints[Face::LeftEye], pictureSize, sensor, crop);
    float apart = std::acos(glm::clamp(glm::dot(right, left), -1.0f, 1.0f));   // angle between the eyes
    float distance = kEyeSpacing * 0.5f / std::tan(glm::max(apart, 1e-4f) * 0.5f);
    return glm::normalize(right + left) * distance;
}

glm::vec3 OneEuroFilter::operator()(glm::vec3 value, double seconds) {
    if (!started_) {
        started_ = true;
        value_ = value;
        speed_ = glm::vec3(0.0f);
        seconds_ = seconds;
        return value;
    }
    float dt = float(seconds - seconds_);
    if (dt <= 0.0f) dt = 1.0f / 30.0f;
    seconds_ = seconds;

    // How much of the new value to take, for a low-pass filter at `cutoff` Hz
    auto alpha = [dt](float cutoff) {
        float tau = 1.0f / (2.0f * glm::pi<float>() * cutoff);
        return 1.0f / (1.0f + tau / dt);
    };
    speed_ = glm::mix(speed_, (value - value_) / dt, alpha(derivativeCutoff_));
    value_ = glm::mix(value_, value, alpha(minCutoff_ + beta_ * glm::length(speed_)));
    return value_;
}
