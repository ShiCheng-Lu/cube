#include "tracking/face-follower.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#ifdef __linux__
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kSearchAtStart = std::chrono::seconds(10);    // flat out after starting
constexpr auto kSearchAfterLost = std::chrono::seconds(5);   // and after losing the face
constexpr auto kPassEvery = std::chrono::milliseconds(500);  // otherwise a pass at most this often
constexpr auto kFrameBudget = std::chrono::milliseconds(25); // searching, per frame

// The picture has changed when this many of its blocks (16 x 16 pixels) have
// changed brightness by more than this (0..255). A person walking in, even far
// off, changes many; sensor noise, averaged over a block, none.
constexpr int kBlock = 16;
constexpr float kBlockChange = 10.0f;
constexpr int kChangedBlocks = 3;

/// a block's brightness: the green of every 4th pixel of every 4th row
std::vector<float> thumbnail(const uint8_t* pixels, glm::uvec2 size, uint32_t stride) {
    glm::uvec2 blocks = size / uint32_t(kBlock);
    std::vector<float> result(size_t(blocks.x) * blocks.y);
    for (uint32_t by = 0; by < blocks.y; ++by) {
        for (uint32_t bx = 0; bx < blocks.x; ++bx) {
            uint32_t sum = 0;
            for (int y = 0; y < kBlock; y += 4) {
                const uint8_t* row = pixels + size_t(by * kBlock + uint32_t(y)) * stride + size_t(bx * kBlock) * 4;
                for (int x = 0; x < kBlock; x += 4) sum += row[x * 4 + 1];
            }
            result[size_t(by) * blocks.x + bx] = float(sum) / float((kBlock / 4) * (kBlock / 4));
        }
    }
    return result;
}

bool changed(const std::vector<float>& a, const std::vector<float>& b) {
    if (a.size() != b.size()) return true;
    int count = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::abs(a[i] - b[i]) > kBlockChange && ++count >= kChangedBlocks) return true;
    }
    return false;
}

/// the search's squares, largest first: each size finds faces from 1/8 of it,
/// and overlaps its neighbours by a third, so a face up to a third of it is
/// whole in one of them; the next size up takes the faces bigger than that
std::vector<glm::vec4> searchSquares(glm::uvec2 size) {
    std::vector<glm::vec4> squares;
    float shortSide = float(glm::min(size.x, size.y));
    for (float fraction : {0.67f, 0.45f, 0.3f, 0.2f}) {
        float side = fraction * shortSide;
        auto starts = [side](float length) {
            int count = int(std::ceil((length - side) / (side * 2.0f / 3.0f))) + 1;
            std::vector<float> result;
            for (int i = 0; i < count; ++i) {
                result.push_back(count > 1 ? float(i) * (length - side) / float(count - 1) : 0.0f);
            }
            return result;
        };
        for (float y : starts(float(size.y))) {
            for (float x : starts(float(size.x))) squares.emplace_back(x, y, side, side);
        }
    }
    return squares;
}

} // namespace

struct FaceFollower::Impl {
    std::vector<std::unique_ptr<FaceDetector>> detectors;   // one per search thread; [0] also follows

    // The search threads, and the batch of regions they're working through
    std::vector<std::thread> threads;
    std::mutex mutex;
    std::condition_variable wake, finished;
    uint64_t batch = 0;    // counts batches handed out
    int working = 0;
    bool quit = false;
    const uint8_t* pixels = nullptr;
    glm::uvec2 size{0};
    uint32_t stride = 0;
    std::vector<glm::vec4> regions;
    std::atomic<size_t> next{0};   // the next region to take
    Clock::time_point deadline;
    std::vector<std::optional<Face>> found;   // per thread
    std::atomic<bool> anyFound{false};

    // What it's doing
    Activity activity = Activity::Searching;
    std::optional<Face> last;                // the face being followed
    Clock::time_point searchFlatOutUntil;
    std::vector<glm::vec4> squares;
    glm::uvec2 squaresFor{0};
    bool passing = false;                    // part way through a pass
    size_t passAt = 0;                       // its next square
    Clock::time_point passStarted{};
    std::vector<float> passPicture;          // the picture when the pass started
    std::vector<float> nothingIn;            // a picture a full pass found nothing in

    void work(size_t index) {
#ifdef __linux__
        // Below the renderer, which then always gets a core when it wants one
        // (on Linux, nice applies to each thread on its own)
        setpriority(PRIO_PROCESS, id_t(syscall(SYS_gettid)), 10);
#endif
        uint64_t done = 0;
        for (;;) {
            {
                std::unique_lock lock(mutex);
                wake.wait(lock, [&] { return quit || batch != done; });
                if (quit) return;
                done = batch;
            }
            while (!anyFound && Clock::now() < deadline) {
                size_t i = next++;
                if (i >= regions.size()) break;
                std::vector<Face> faces = detectors[index]->detect(pixels, size, stride, regions[i]);
                if (!faces.empty() && (!found[index] || faces.front().score > found[index]->score)) {
                    found[index] = faces.front();
                    anyFound = true;
                }
            }
            std::lock_guard lock(mutex);
            if (--working == 0) finished.notify_all();
        }
    }

    /// looks through `list` on all the search threads until one finds a face
    /// or the time's up; returns the best face found and how many regions were
    /// looked at (from the front of the list)
    std::pair<std::optional<Face>, size_t> search(const uint8_t* picture, glm::uvec2 pictureSize,
                                                  uint32_t pictureStride, std::vector<glm::vec4> list,
                                                  Clock::time_point until) {
        std::unique_lock lock(mutex);
        pixels = picture;
        size = pictureSize;
        stride = pictureStride;
        regions = std::move(list);
        next = 0;
        deadline = until;
        found.assign(detectors.size(), std::nullopt);
        anyFound = false;
        working = int(threads.size());
        ++batch;
        wake.notify_all();
        finished.wait(lock, [&] { return working == 0; });

        std::optional<Face> best;
        for (const std::optional<Face>& face : found) {
            if (face && (!best || face->score > best->score)) best = face;
        }
        return {best, glm::min(next.load(), regions.size())};
    }
};

FaceFollower::FaceFollower(const std::filesystem::path& model, int searchThreads)
    : impl_(std::make_unique<Impl>()) {
    Impl& d = *impl_;
    for (int i = 0; i < glm::max(searchThreads, 1); ++i) d.detectors.push_back(std::make_unique<FaceDetector>(model));
    for (size_t i = 0; i < d.detectors.size(); ++i) d.threads.emplace_back([&d, i] { d.work(i); });
    d.searchFlatOutUntil = Clock::now() + kSearchAtStart;
}

FaceFollower::~FaceFollower() {
    Impl& d = *impl_;
    {
        std::lock_guard lock(d.mutex);
        d.quit = true;
    }
    d.wake.notify_all();
    for (std::thread& thread : d.threads) thread.join();
}

FaceFollower::Activity FaceFollower::activity() const {
    return impl_->activity;
}

std::optional<Face> FaceFollower::find(const uint8_t* pixels, glm::uvec2 size, uint32_t stride) {
    Impl& d = *impl_;
    Clock::time_point now = Clock::now();

    // Around the last face: a square three times its size, so it fills about a
    // third of the model's input, as the model saw faces in training. On this
    // thread (the search threads are idle meanwhile), at its priority.
    if (d.last) {
        glm::vec2 center = (d.last->min + d.last->max) * 0.5f;
        float side = 3.0f * glm::max(d.last->max.x - d.last->min.x, d.last->max.y - d.last->min.y);
        std::vector<Face> faces =
            d.detectors[0]->detect(pixels, size, stride, glm::vec4(center - side * 0.5f, side, side));
        if (!faces.empty()) {
            d.activity = Activity::Following;
            return d.last = faces.front();
        }
        d.last.reset();
        d.searchFlatOutUntil = now + kSearchAfterLost;
        d.passing = false;
        d.nothingIn.clear();
    }

    if (size != d.squaresFor) {
        d.squares = searchSquares(size);
        d.squaresFor = size;
        d.passing = false;
        d.nothingIn.clear();
    }

    // Whether to search this frame: always while searching flat out, else only
    // in a changed picture, at most a pass every kPassEvery
    std::vector<float> picture = thumbnail(pixels, size, stride);
    if (!d.passing) {
        bool flatOut = now < d.searchFlatOutUntil;
        bool due = now - d.passStarted >= kPassEvery;
        if (!flatOut && (!due || !changed(picture, d.nothingIn))) {
            d.activity = Activity::Waiting;
            return std::nullopt;
        }
        d.passing = true;
        d.passAt = 0;
        d.passStarted = now;
        d.passPicture = picture;
    }

    // This frame's share of the pass, after the whole picture
    d.activity = Activity::Searching;
    std::vector<glm::vec4> regions{glm::vec4(0.0f, 0.0f, float(size.x), float(size.y))};
    regions.insert(regions.end(), d.squares.begin() + std::ptrdiff_t(d.passAt), d.squares.end());
    auto [face, looked] = d.search(pixels, size, stride, std::move(regions), now + kFrameBudget);
    if (looked > 0) d.passAt += looked - 1;

    if (face) {
        d.passing = false;
        return d.last = face;
    }
    if (d.passAt >= d.squares.size()) {   // the whole pass found nothing
        d.passing = false;
        d.nothingIn = d.passPicture;
    }
    return std::nullopt;
}
