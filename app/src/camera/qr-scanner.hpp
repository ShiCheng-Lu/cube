#pragma once

#include "camera/camera.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

/**
 * @brief reads QR codes held up to the camera, while it's turned on.
 *
 * Frames come either from whoever already runs the camera (the eye tracker,
 * through offer()), or, without one, from the camera itself, opened only while
 * scanning. Decoding (quirc) runs on a thread of its own: offer() just copies
 * a frame's brightness when that thread is free, so the camera's reader is
 * never held up, and frames that arrive while it's busy are skipped.
 */
class QrScanner {
public:
    /// `cameraIndex`: the camera to open while scanning if nothing offers frames
    explicit QrScanner(size_t cameraIndex);
    ~QrScanner();
    QrScanner(const QrScanner&) = delete;
    QrScanner& operator=(const QrScanner&) = delete;

    /// someone else reads the camera and passes its frames to offer()
    void useOfferedFrames() { offered_ = true; }

    /// turns scanning on or off (off forgets what was found and frees the
    /// camera, if it was opened here)
    void setActive(bool active);
    bool active() const { return active_; }

    /// a frame from the camera; cheap unless scanning and the decoder is free.
    /// Any thread.
    void offer(const Camera::Frame& frame);

    /// the text of a code read since the last call, once
    std::optional<std::string> take();
    /// a code is in view but couldn't be read yet (too small, blurred, ...)
    bool sawCode() const { return sawCode_; }
    /// why the camera couldn't be opened, if it couldn't
    std::string problem() const;

    /// what the camera sees while scanning, small, to line a code up with
    struct Preview {
        glm::uvec2 size{0};                 // 0 until a frame has come in
        std::vector<uint8_t> rgba;          // top row first, mirrored like a looking glass
        // the codes found in the last frame decoded: their corners, 0..1
        // across the picture (y down), in the order quirc gives them
        std::vector<std::array<glm::vec2, 4>> codes;
        uint64_t number = 0;                // counts changes
    };
    /// copies the preview into `out` if it changed since `out` was filled; any thread
    bool preview(Preview& out) const;

private:
    void decodeLoop();
    void cameraLoop();

    size_t cameraIndex_;
    bool offered_ = false;
    std::atomic<bool> active_{false};
    std::atomic<bool> sawCode_{false};

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    bool stop_ = false;
    bool pending_ = false;          // `gray_` holds a frame to decode
    std::vector<uint8_t> gray_;     // one byte per pixel
    int width_ = 0, height_ = 0;
    std::optional<std::string> found_;
    std::string problem_;
    std::thread decoder_;

    mutable std::mutex previewMutex_;   // never held with mutex_
    Preview preview_;

    std::atomic<bool> cameraStop_{false};
    std::thread camera_;            // reading the camera itself, while active
};
