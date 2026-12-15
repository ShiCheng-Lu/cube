#include "camera/qr-scanner.hpp"

#include <quirc.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>

QrScanner::QrScanner(size_t cameraIndex) : cameraIndex_(cameraIndex), decoder_([this] { decodeLoop(); }) {}

QrScanner::~QrScanner() {
    setActive(false);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    wake_.notify_all();
    decoder_.join();
}

void QrScanner::setActive(bool active) {
    if (active == active_) return;
    active_ = active;
    if (active) {
        std::lock_guard<std::mutex> lock(mutex_);
        found_.reset();
        problem_.clear();
        sawCode_ = false;
        if (!offered_) {
            cameraStop_ = false;
            camera_ = std::thread([this] { cameraLoop(); });
        }
    } else if (camera_.joinable()) {
        cameraStop_ = true;
        camera_.join();
    }
}

void QrScanner::offer(const Camera::Frame& frame) {
    if (!active_) return;
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock() || pending_) return;   // still decoding the last one: skip this

    // Brightness from green, which carries most of it (XRGB8888: B, G, R, x)
    width_ = int(frame.size.x);
    height_ = int(frame.size.y);
    gray_.resize(size_t(width_) * size_t(height_));
    for (int y = 0; y < height_; ++y) {
        const uint8_t* row = frame.pixels + size_t(y) * frame.stride;
        uint8_t* out = gray_.data() + size_t(y) * size_t(width_);
        for (int x = 0; x < width_; ++x) out[x] = row[x * 4 + 1];
    }
    pending_ = true;
    lock.unlock();
    wake_.notify_one();
}

std::optional<std::string> QrScanner::take() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::optional<std::string> found = std::move(found_);
    found_.reset();
    return found;
}

std::string QrScanner::problem() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return problem_;
}

void QrScanner::decodeLoop() {
    quirc* q = quirc_new();
    if (!q) {
        std::lock_guard<std::mutex> lock(mutex_);
        problem_ = "out of memory for the QR decoder";
        return;
    }
    int qw = 0, qh = 0;
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        wake_.wait(lock, [&] { return stop_ || pending_; });
        if (stop_) break;

        // Decoding works on the copy in `gray_`; offer() leaves it alone
        // until pending_ is cleared
        int w = width_, h = height_;
        lock.unlock();
        bool ok = true;
        if (w != qw || h != qh) {
            ok = quirc_resize(q, w, h) == 0;
            qw = w;
            qh = h;
        }
        std::optional<std::string> text;
        bool seen = false;
        if (ok) {
            uint8_t* image = quirc_begin(q, nullptr, nullptr);
            std::memcpy(image, gray_.data(), size_t(w) * size_t(h));
            quirc_end(q);
            int count = quirc_count(q);
            seen = count > 0;
            for (int i = 0; i < count && !text; ++i) {
                quirc_code code;
                quirc_data data;
                quirc_extract(q, i, &code);
                quirc_decode_error_t error = quirc_decode(&code, &data);
                if (error == QUIRC_ERROR_DATA_ECC) {
                    quirc_flip(&code);   // seen in a mirror (or a front camera)
                    error = quirc_decode(&code, &data);
                }
                if (error == QUIRC_SUCCESS) {
                    text = std::string(reinterpret_cast<const char*>(data.payload), size_t(data.payload_len));
                }
            }
        }
        lock.lock();
        sawCode_ = seen;
        if (text && active_) found_ = std::move(text);
        pending_ = false;
    }
    lock.unlock();
    quirc_destroy(q);
}

void QrScanner::cameraLoop() {
    try {
        // The OV5647's full view at 30+ fps, as the eye tracker uses
        Camera camera(cameraIndex_, {1296, 972});
        while (!cameraStop_) {
            if (camera.waitFrame(std::chrono::milliseconds(200))) offer(camera.frame());
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "QR scanning: %s\n", e.what());
        std::lock_guard<std::mutex> lock(mutex_);
        problem_ = e.what();
    }
}
