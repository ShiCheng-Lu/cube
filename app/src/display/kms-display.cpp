#include "video_out/kms-display.hpp"

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>

namespace {

constexpr uint32_t kBufferCount = 3;   // on screen, waiting for vblank, being drawn

std::runtime_error drmError(const std::string& what) {
    return std::runtime_error(what + ": " + std::strerror(errno));
}

template <auto Free>
struct DrmFree {
    template <class T>
    void operator()(T* p) const { Free(p); }
};
using Resources = std::unique_ptr<drmModeRes, DrmFree<drmModeFreeResources>>;
using Connector = std::unique_ptr<drmModeConnector, DrmFree<drmModeFreeConnector>>;
using Encoder = std::unique_ptr<drmModeEncoder, DrmFree<drmModeFreeEncoder>>;

/// an open display device; screens on the same device (vc4's two HDMI ports) share it
struct Card {
    int fd;
    std::string path;
    Card(int fd, std::string path) : fd(fd), path(std::move(path)) {}
    ~Card() { close(fd); }
    Card(const Card&) = delete;
    Card& operator=(const Card&) = delete;
};

std::string connectorName(const drmModeConnector& connector) {
    const char* type = drmModeGetConnectorTypeName(connector.connector_type);
    return std::string(type ? type : "Unknown") + "-" + std::to_string(connector.connector_type_id);
}

/// index into res.crtcs of a CRTC that can drive `connector` and isn't in `used`, or -1
int pickCrtc(int fd, const drmModeRes& res, const drmModeConnector& connector, uint32_t used) {
    auto isFree = [&](int i) { return !(used & (1u << i)); };

    // The CRTC already driving it (the console's), so nothing else gets rerouted
    if (connector.encoder_id) {
        Encoder encoder(drmModeGetEncoder(fd, connector.encoder_id));
        for (int i = 0; encoder && encoder->crtc_id && i < res.count_crtcs; ++i) {
            if (res.crtcs[i] == encoder->crtc_id && isFree(i)) return i;
        }
    }
    for (int e = 0; e < connector.count_encoders; ++e) {
        Encoder encoder(drmModeGetEncoder(fd, connector.encoders[e]));
        for (int i = 0; encoder && i < res.count_crtcs; ++i) {
            if ((encoder->possible_crtcs & (1u << i)) && isFree(i)) return i;
        }
    }
    return -1;
}

} // namespace

struct KmsDisplay::Impl {
    struct Dumb {
        uint32_t handle = 0;
        uint32_t fb = 0;
        void* map = MAP_FAILED;
        size_t size = 0;
    };

    std::shared_ptr<Card> card;
    std::string name;
    uint32_t connector;
    uint32_t crtc;
    drmModeModeInfo mode;
    uint32_t pitch = 0;
    std::array<Dumb, kBufferCount> buffers;
    drmModeCrtc* saved = nullptr;   // what was on screen before (the console)
    int front = 0;                  // buffer on screen
    int pending = -1;               // buffer waiting for vblank, if any

    Impl(std::shared_ptr<Card> card_, std::string name_, uint32_t connector_, uint32_t crtc_,
         const drmModeModeInfo& mode_)
        : card(std::move(card_)), name(std::move(name_)), connector(connector_), crtc(crtc_), mode(mode_) {
        try {
            createBuffers();
            saved = drmModeGetCrtc(card->fd, crtc);
            if (drmModeSetCrtc(card->fd, crtc, buffers[0].fb, 0, 0, &connector, 1, &mode) != 0) {
                throw drmError(name + ": can't set " + mode.name);
            }
        } catch (...) {
            release();
            throw;
        }
    }
    ~Impl() { release(); }

    void createBuffers() {
        int fd = card->fd;
        for (Dumb& b : buffers) {
            drm_mode_create_dumb create{};
            create.width = mode.hdisplay;
            create.height = mode.vdisplay;
            create.bpp = 32;
            if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &create) != 0) throw drmError(name + ": can't allocate a buffer");
            b.handle = create.handle;
            b.size = create.size;
            pitch = create.pitch;

            uint32_t handles[4] = {b.handle}, pitches[4] = {pitch}, offsets[4] = {0};
            if (drmModeAddFB2(fd, mode.hdisplay, mode.vdisplay, DRM_FORMAT_XRGB8888, handles, pitches, offsets,
                              &b.fb, 0) != 0) {
                throw drmError(name + ": can't make a framebuffer");
            }

            drm_mode_map_dumb map{};
            map.handle = b.handle;
            if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map) != 0) throw drmError(name + ": can't map a buffer");
            b.map = mmap(nullptr, b.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, off_t(map.offset));
            if (b.map == MAP_FAILED) throw drmError(name + ": can't map a buffer");
            std::memset(b.map, 0, b.size);
        }
    }

    void release() {
        int fd = card->fd;
        try {
            waitForFlip();
        } catch (const std::exception&) {
        }
        if (saved) {
            if (saved->mode_valid) {
                drmModeSetCrtc(fd, crtc, saved->buffer_id, saved->x, saved->y, &connector, 1, &saved->mode);
            }
            drmModeFreeCrtc(saved);
            saved = nullptr;
        }
        for (Dumb& b : buffers) {
            if (b.map != MAP_FAILED) munmap(b.map, b.size);
            if (b.fb) drmModeRmFB(fd, b.fb);
            if (b.handle) {
                drm_mode_destroy_dumb destroy{};
                destroy.handle = b.handle;
                drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
            }
            b = {};
        }
    }

    static void onPageFlip(int, unsigned, unsigned, unsigned, void* data) {
        Impl* d = static_cast<Impl*>(data);
        if (d->pending >= 0) d->front = d->pending;
        d->pending = -1;
    }

    /// block until the queued flip has happened. Flip events for other screens
    /// on the same device are handled on the way.
    void waitForFlip() {
        drmEventContext events{};
        events.version = 2;
        events.page_flip_handler = onPageFlip;
        while (pending >= 0) {
            pollfd p{card->fd, POLLIN, 0};
            int ready = poll(&p, 1, 1000);
            if (ready < 0) {
                if (errno == EINTR) continue;
                throw drmError(name + ": waiting for vblank");
            }
            if (ready == 0) {   // display turned off under us: don't hang
                std::fprintf(stderr, "%s: no vblank for 1 s\n", name.c_str());
                front = pending;
                pending = -1;
                return;
            }
            drmHandleEvent(card->fd, &events);
        }
    }
};

std::vector<std::unique_ptr<KmsDisplay>> KmsDisplay::openAll() {
    namespace fs = std::filesystem;
    std::vector<fs::path> paths;
    std::error_code error;
    for (const fs::directory_entry& entry : fs::directory_iterator("/dev/dri", error)) {
        if (entry.path().filename().string().rfind("card", 0) == 0) paths.push_back(entry.path());
    }
    std::sort(paths.begin(), paths.end());

    std::vector<std::unique_ptr<KmsDisplay>> displays;
    for (const fs::path& path : paths) {
        int fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            std::fprintf(stderr, "%s: %s (is the user in the video group?)\n", path.c_str(), std::strerror(errno));
            continue;
        }
        auto card = std::make_shared<Card>(fd, path.string());

        Resources res(drmModeGetResources(fd));
        if (!res || res->count_connectors == 0) continue;   // render-only, e.g. the v3d GPU
        uint64_t dumb = 0;
        if (drmGetCap(fd, DRM_CAP_DUMB_BUFFER, &dumb) != 0 || !dumb) continue;
        if (!drmIsMaster(fd)) {
            std::fprintf(stderr, "%s: another program is driving this display (a desktop?); stop it first\n",
                         path.c_str());
            continue;
        }

        uint32_t usedCrtcs = 0;
        for (int c = 0; c < res->count_connectors; ++c) {
            Connector connector(drmModeGetConnector(fd, res->connectors[c]));
            if (!connector || connector->connection != DRM_MODE_CONNECTED || connector->count_modes == 0) continue;
            std::string name = connectorName(*connector);

            const drmModeModeInfo* mode = &connector->modes[0];
            for (int m = 0; m < connector->count_modes; ++m) {
                if (connector->modes[m].type & DRM_MODE_TYPE_PREFERRED) {
                    mode = &connector->modes[m];
                    break;
                }
            }

            int crtc = pickCrtc(fd, *res, *connector, usedCrtcs);
            if (crtc < 0) {
                std::fprintf(stderr, "%s: no free CRTC, skipping it\n", name.c_str());
                continue;
            }
            usedCrtcs |= 1u << crtc;

            try {
                displays.push_back(std::unique_ptr<KmsDisplay>(new KmsDisplay(std::make_unique<Impl>(
                    card, name, connector->connector_id, res->crtcs[crtc], *mode))));
            } catch (const std::exception& e) {
                std::fprintf(stderr, "%s\n", e.what());
            }
        }
    }
    return displays;
}

KmsDisplay::KmsDisplay(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
KmsDisplay::~KmsDisplay() = default;

const std::string& KmsDisplay::name() const {
    return impl_->name;
}

float KmsDisplay::refreshRate() const {
    const drmModeModeInfo& m = impl_->mode;
    if (m.htotal == 0 || m.vtotal == 0) return float(m.vrefresh);
    return float(m.clock) * 1000.0f / (float(m.htotal) * float(m.vtotal));
}

glm::uvec2 KmsDisplay::size() const {
    return {impl_->mode.hdisplay, impl_->mode.vdisplay};
}

uint32_t KmsDisplay::pitch() const {
    return impl_->pitch;
}

uint32_t KmsDisplay::bufferCount() const {
    return kBufferCount;
}

int KmsDisplay::exportBuffer(uint32_t index) const {
    int fd = -1;
    if (drmPrimeHandleToFD(impl_->card->fd, impl_->buffers[index].handle, DRM_CLOEXEC | DRM_RDWR, &fd) != 0) {
        return -1;
    }
    return fd;
}

void* KmsDisplay::mapBuffer(uint32_t index) const {
    return impl_->buffers[index].map;
}

uint32_t KmsDisplay::acquire() {
    for (uint32_t i = 0; i < kBufferCount; ++i) {
        if (int(i) != impl_->front && int(i) != impl_->pending) return i;
    }
    return 0;   // unreachable with three buffers and at most one pending flip
}

void KmsDisplay::present(uint32_t index) {
    Impl& d = *impl_;
    d.waitForFlip();   // one flip at a time
    if (drmModePageFlip(d.card->fd, d.crtc, d.buffers[index].fb, DRM_MODE_PAGE_FLIP_EVENT, &d) == 0) {
        d.pending = int(index);
        return;
    }
    // e.g. the CRTC was switched off: set the mode again (this one blocks)
    if (drmModeSetCrtc(d.card->fd, d.crtc, d.buffers[index].fb, 0, 0, &d.connector, 1, &d.mode) != 0) {
        throw drmError(d.name + ": can't show a frame");
    }
    d.front = int(index);
}
