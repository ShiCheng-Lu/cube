#pragma once

#include <glm/glm.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

/// one face found in a picture, in the picture's pixels (x right, y down)
struct Face {
    /// the keypoints, in BlazeFace's order. Right and left are the person's own,
    /// so on an unmirrored picture their right eye is on the left.
    enum Keypoint { RightEye, LeftEye, NoseTip, Mouth, RightEar, LeftEar, KeypointCount };

    glm::vec2 min{0.0f}, max{0.0f};   // the box around it
    std::array<glm::vec2, KeypointCount> keypoints{};
    float score = 0.0f;               // 0..1, how sure the model is
};

/**
 * @brief MediaPipe's FaceDetector, without MediaPipe: its BlazeFace model run
 * with TensorFlow Lite, with the same pre- and post-processing.
 *
 * The picture is letterboxed (keeping its shape) into the model's 128 x 128
 * input, and every face found is returned; overlapping finds of one face are
 * merged into one. Each frame is detected on its own, as MediaPipe's
 * FaceDetector does in every running mode.
 */
class FaceDetector {
public:
    /// minScore and minSuppression are MediaPipe's min_detection_confidence
    /// and min_suppression_threshold; threads, how many run each detection
    /// (for a model this small, separate detectors side by side scale better)
    explicit FaceDetector(const std::filesystem::path& model, float minScore = 0.5f, float minSuppression = 0.3f,
                          int threads = 1);
    ~FaceDetector();
    FaceDetector(const FaceDetector&) = delete;
    FaceDetector& operator=(const FaceDetector&) = delete;

    /// faces in an XRGB8888 picture (bytes B, G, R, x, as the camera delivers),
    /// best first
    std::vector<Face> detect(const uint8_t* pixels, glm::uvec2 size, uint32_t stride);
    /// the same, looking only in `region` of the picture (x, y, width, height in
    /// its pixels; may reach past its edges), which is scaled to the model's
    /// input: a small face far away is found better in a region around it
    std::vector<Face> detect(const uint8_t* pixels, glm::uvec2 size, uint32_t stride, glm::vec4 region);

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};
