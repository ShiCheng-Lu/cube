#include "tracking/eye-tracker.hpp"

#include "camera/camera.hpp"
#include "tracking/face-follower.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <exception>
#include <mutex>
#include <thread>

namespace {
using Clock = std::chrono::steady_clock;
constexpr auto kForgetAfter = std::chrono::milliseconds(700);   // no face this long: the eye is unknown
constexpr int kConfirmFrames = 3;   // a new face counts once followed this many frames in a row (not a false find)
}

struct EyeTracker::Impl {
    FaceFollower follower;
    EyeLocator locator;
    OneEuroFilter filter;
    Camera camera;

    mutable std::mutex mutex;
    glm::vec3 eye{0.0f};
    Clock::time_point seen{};   // when a face was last found
    bool everSeen = false;
    int streak = 0;   // frames in a row with a face (on the thread only)

    std::mutex listenerMutex;
    std::function<void(const Camera::Frame&)> listener;

    std::atomic<bool> stop{false};
    std::thread thread;   // last, so it starts after everything above is ready

    Impl(size_t cameraIndex, const std::filesystem::path& faceModel, const CameraMount& mount)
        // 1296 x 972: the OV5647's full view at 30+ fps (2x2 binned)
        : follower(faceModel), locator(mount), camera(cameraIndex, {1296, 972}),
          thread([this] { run(); }) {}

    void run() {
        Clock::time_point start = Clock::now();
        try {
            while (!stop) {
                if (!camera.waitFrame(std::chrono::milliseconds(200))) continue;
                Camera::Frame frame = camera.frame();
                {
                    std::lock_guard lock(listenerMutex);
                    if (listener) listener(frame);
                }
                std::optional<Face> face = follower.find(frame.pixels, frame.size, frame.stride);
                Clock::time_point now = Clock::now();
                if (!face) {
                    streak = 0;
                    continue;
                }
                ++streak;
                glm::vec3 located = locator.locate(*face, glm::vec2(frame.size), frame.sensor, frame.crop);

                std::lock_guard lock(mutex);
                // Following the viewer: through a missed frame or two. Otherwise
                // a new face, which counts once it's been followed for a few
                // frames, smoothed from its own first position.
                bool following = everSeen && now - seen <= kForgetAfter;
                if (!following && streak == 1) filter.reset();
                glm::vec3 smoothed = filter(located, std::chrono::duration<double>(now - start).count());
                if (following || streak >= kConfirmFrames) {
                    eye = smoothed;
                    seen = now;
                    everSeen = true;
                }
            }
        } catch (const std::exception& e) {
            std::fprintf(stderr, "eye tracking stopped: %s\n", e.what());
        }
    }
};

EyeTracker::EyeTracker(size_t cameraIndex, const std::filesystem::path& faceModel, const CameraMount& mount)
    : impl_(std::make_unique<Impl>(cameraIndex, faceModel, mount)) {}

EyeTracker::~EyeTracker() {
    impl_->stop = true;
    impl_->thread.join();
}

void EyeTracker::setFrameListener(std::function<void(const Camera::Frame&)> listener) {
    std::lock_guard lock(impl_->listenerMutex);
    impl_->listener = std::move(listener);
}

std::optional<glm::vec3> EyeTracker::eye() const {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->everSeen || Clock::now() - impl_->seen > kForgetAfter) return std::nullopt;
    return impl_->eye;
}
