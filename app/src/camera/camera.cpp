#include "camera/camera.hpp"

#include <libcamera/control_ids.h>
#include <libcamera/libcamera.h>
#include <libcamera/property_ids.h>
#include <sys/mman.h>

#include <condition_variable>
#include <cstdio>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

struct Camera::Impl {
    std::unique_ptr<libcamera::CameraManager> manager;
    std::shared_ptr<libcamera::Camera> camera;
    std::unique_ptr<libcamera::CameraConfiguration> config;
    std::unique_ptr<libcamera::FrameBufferAllocator> allocator;
    libcamera::Stream* stream = nullptr;
    std::vector<std::unique_ptr<libcamera::Request>> requests;
    struct Mapping {
        void* base = nullptr;
        size_t length = 0;
        const uint8_t* pixels = nullptr;
    };
    std::map<const libcamera::FrameBuffer*, Mapping> mappings;
    glm::vec2 sensor{0.0f};   // active area, in sensor pixels
    bool acquired = false;
    bool started = false;

    std::mutex mutex;
    std::condition_variable newFrame;
    libcamera::Request* ready = nullptr;   // newest finished frame, not yet taken
    libcamera::Request* held = nullptr;    // the frame the caller is reading

    /// also when the constructor fails partway
    ~Impl() {
        if (camera) {
            if (started) camera->stop();   // cancels whatever is still queued
            camera->requestCompleted.disconnect(this);
        }
        requests.clear();
        for (auto& [buffer, mapping] : mappings) munmap(mapping.base, mapping.length);
        mappings.clear();
        if (allocator && stream) allocator->free(stream);
        allocator.reset();
        if (acquired) camera->release();
        camera.reset();
        if (manager) manager->stop();
    }

    /// back to the camera, to be filled again. Camera::queueRequest is thread-safe.
    void requeue(libcamera::Request* request) {
        request->reuse(libcamera::Request::ReuseBuffers);
        camera->queueRequest(request);
    }

    /// on libcamera's thread
    void onRequestCompleted(libcamera::Request* request) {
        if (request->status() == libcamera::Request::RequestCancelled) return;   // stopping
        std::lock_guard lock(mutex);
        if (ready) requeue(ready);   // never taken: a newer one replaces it
        ready = request;
        newFrame.notify_one();
    }
};

Camera::Camera(size_t index, glm::uvec2 size, float minFps) : impl_(std::make_unique<Impl>()) {
    Impl& d = *impl_;
    d.manager = std::make_unique<libcamera::CameraManager>();
    if (d.manager->start() != 0) throw std::runtime_error("can't start libcamera");

    std::vector<std::shared_ptr<libcamera::Camera>> cameras = d.manager->cameras();
    for (size_t i = 0; i < cameras.size(); ++i) {
        std::printf("  %c camera %zu: %s\n", i == index ? '*' : ' ', i, cameras[i]->id().c_str());
    }
    if (cameras.empty()) throw std::runtime_error("no cameras found (is it connected, and detected by rpicam-hello --list-cameras?)");
    if (index >= cameras.size()) throw std::runtime_error("no camera " + std::to_string(index));
    d.camera = cameras[index];
    if (d.camera->acquire() != 0) throw std::runtime_error("camera in use by another program");
    d.acquired = true;

    d.config = d.camera->generateConfiguration({libcamera::StreamRole::Viewfinder});
    if (!d.config) throw std::runtime_error("camera can't make a viewfinder stream");
    libcamera::StreamConfiguration& streamConfig = d.config->at(0);
    streamConfig.pixelFormat = libcamera::formats::XRGB8888;
    streamConfig.size = libcamera::Size(size.x, size.y);
    streamConfig.bufferCount = 4;
    if (d.config->validate() == libcamera::CameraConfiguration::Invalid) {
        throw std::runtime_error("camera can't be configured");
    }
    if (streamConfig.pixelFormat != libcamera::formats::XRGB8888) {
        throw std::runtime_error("camera can't deliver XRGB8888 (offers " + streamConfig.pixelFormat.toString() + ")");
    }
    if (d.camera->configure(d.config.get()) != 0) throw std::runtime_error("can't configure the camera");
    std::printf("camera: %s\n", streamConfig.toString().c_str());

    const libcamera::ControlList& properties = d.camera->properties();
    if (auto areas = properties.get(libcamera::properties::PixelArrayActiveAreas); areas && !areas->empty()) {
        d.sensor = glm::vec2((*areas)[0].width, (*areas)[0].height);
    } else {
        // (PixelArraySize, the old fallback, is PixelArrayArea in newer
        // libcamera: neither name builds with both.) Without the active area,
        // take the picture as the whole sensor.
        d.sensor = glm::vec2(streamConfig.size.width, streamConfig.size.height);
    }

    d.stream = streamConfig.stream();
    d.allocator = std::make_unique<libcamera::FrameBufferAllocator>(d.camera);
    if (d.allocator->allocate(d.stream) < 0) throw std::runtime_error("can't allocate camera buffers");

    for (const std::unique_ptr<libcamera::FrameBuffer>& buffer : d.allocator->buffers(d.stream)) {
        // One plane for XRGB8888; map the whole dma-buf it lives in
        const libcamera::FrameBuffer::Plane& plane = buffer->planes()[0];
        size_t length = plane.offset + plane.length;
        void* base = mmap(nullptr, length, PROT_READ, MAP_SHARED, plane.fd.get(), 0);
        if (base == MAP_FAILED) throw std::runtime_error("can't map a camera buffer");
        d.mappings[buffer.get()] = {base, length, static_cast<const uint8_t*>(base) + plane.offset};

        std::unique_ptr<libcamera::Request> request = d.camera->createRequest();
        if (!request || request->addBuffer(d.stream, buffer.get()) != 0) {
            throw std::runtime_error("can't make a camera request");
        }
        d.requests.push_back(std::move(request));
    }

    d.camera->requestCompleted.connect(&d, &Impl::onRequestCompleted);
    // Frame times from as short as the sensor mode allows up to 1 / minFps
    libcamera::ControlList controls(libcamera::controls::controls);
    controls.set(libcamera::controls::FrameDurationLimits, {int64_t(1000), int64_t(1e6f / minFps)});
    if (d.camera->start(&controls) != 0) throw std::runtime_error("can't start the camera");
    d.started = true;
    for (std::unique_ptr<libcamera::Request>& request : d.requests) d.camera->queueRequest(request.get());
}

Camera::~Camera() = default;

bool Camera::waitFrame(std::chrono::milliseconds timeout) {
    Impl& d = *impl_;
    std::unique_lock lock(d.mutex);
    if (!d.newFrame.wait_for(lock, timeout, [&] { return d.ready != nullptr; })) return false;
    if (d.held) d.requeue(d.held);
    d.held = d.ready;
    d.ready = nullptr;
    return true;
}

Camera::Frame Camera::frame() const {
    const Impl& d = *impl_;
    if (!d.held) return {};
    const libcamera::FrameBuffer* buffer = d.held->findBuffer(d.stream);
    const libcamera::StreamConfiguration& streamConfig = d.config->at(0);
    Frame frame{d.mappings.at(buffer).pixels, glm::uvec2(streamConfig.size.width, streamConfig.size.height),
                streamConfig.stride, buffer->metadata().sequence, d.sensor, glm::vec4(0.0f)};

    // The ISP reports the crop with each frame; without it, assume the
    // largest centered area of the picture's shape
    if (auto crop = d.held->metadata().get(libcamera::controls::ScalerCrop)) {
        frame.crop = glm::vec4(crop->x, crop->y, crop->width, crop->height);
    } else {
        glm::vec2 size(frame.size);
        float scale = glm::min(d.sensor.x / size.x, d.sensor.y / size.y);
        frame.crop = glm::vec4((d.sensor - size * scale) * 0.5f, size * scale);
    }
    return frame;
}
