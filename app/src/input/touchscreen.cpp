#include "input/touchscreen.hpp"

#include <linux/input.h>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>

namespace {

constexpr int kMaxSlots = 16;

struct Axis {
    int min = 0;
    int max = 1;
    float normalize(int value) const { return float(value - min) / float(std::max(max - min, 1)); }
};

Axis axisOf(int fd, int code) {
    input_absinfo info{};
    if (ioctl(fd, EVIOCGABS(code), &info) != 0) return {};
    return {info.minimum, info.maximum};
}

} // namespace

struct Touchscreen::Impl {
    int fd = -1;
    std::string path;
    Axis x, y;

    // Protocol B: one slot per finger, tracking id -1 when it's lifted
    struct Slot {
        int id = -1;
        int x = 0;
        int y = 0;
    };
    std::array<Slot, kMaxSlots> slots;
    int slotCount = 0;   // how many the device has (at most kMaxSlots)
    int slot = 0;
    bool dropped = false;   // events were lost: skip until the next report
    std::vector<Touch> touches;

    ~Impl() {
        if (fd >= 0) close(fd);
    }

    void commit() {
        touches.clear();
        for (int i = 0; i < slotCount; ++i) {
            const Slot& s = slots[size_t(i)];
            if (s.id >= 0) touches.push_back({s.id, {x.normalize(s.x), y.normalize(s.y)}});
        }
    }

    /// after SYN_DROPPED: ask the kernel where every slot stands now
    void resync() {
        for (unsigned code : {ABS_MT_TRACKING_ID, ABS_MT_POSITION_X, ABS_MT_POSITION_Y}) {
            struct {
                uint32_t code;
                int32_t values[kMaxSlots];
            } request{};
            request.code = code;
            if (ioctl(fd, EVIOCGMTSLOTS(sizeof(request)), &request) != 0) continue;
            // The kernel fills only the device's own slots
            for (int i = 0; i < slotCount; ++i) {
                int& field = code == ABS_MT_TRACKING_ID ? slots[size_t(i)].id
                           : code == ABS_MT_POSITION_X  ? slots[size_t(i)].x
                                                        : slots[size_t(i)].y;
                field = request.values[i];
            }
        }
        input_absinfo current{};
        if (ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &current) == 0) slot = current.value;
    }
};

std::unique_ptr<Touchscreen> Touchscreen::open(const std::string& name) {
    namespace fs = std::filesystem;
    std::error_code error;
    std::vector<fs::path> nodes;
    for (const auto& entry : fs::directory_iterator("/dev/input", error)) {
        if (entry.path().filename().string().rfind("event", 0) == 0) nodes.push_back(entry.path());
    }
    std::sort(nodes.begin(), nodes.end());

    for (const fs::path& node : nodes) {
        // The name is readable without opening the device, so permission
        // problems are only reported for the one wanted
        std::FILE* file = std::fopen(("/sys/class/input" / node.filename() / "device/name").c_str(), "r");
        if (!file) continue;
        char found[256] = {};
        bool read = std::fgets(found, sizeof(found), file) != nullptr;
        std::fclose(file);
        if (!read) continue;
        found[std::strcspn(found, "\n")] = '\0';
        if (name != found) continue;

        int fd = ::open(node.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            std::fprintf(stderr, "%s (%s): %s%s\n", node.c_str(), name.c_str(), std::strerror(errno),
                         errno == EACCES ? " (add yourself to the input group: sudo usermod -aG input $USER)" : "");
            return nullptr;
        }
        std::unique_ptr<Touchscreen> touchscreen(new Touchscreen);
        touchscreen->impl_ = std::make_unique<Impl>();
        Impl& d = *touchscreen->impl_;
        d.fd = fd;
        d.path = node.string();
        input_absinfo slots{};
        d.slotCount = ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &slots) == 0 ? std::min(slots.maximum + 1, kMaxSlots) : 1;
        d.x = axisOf(fd, ABS_MT_POSITION_X);
        d.y = axisOf(fd, ABS_MT_POSITION_Y);
        d.resync();
        d.commit();
        return touchscreen;
    }
    return nullptr;
}

Touchscreen::~Touchscreen() = default;

bool Touchscreen::poll() {
    Impl& d = *impl_;
    std::array<input_event, 64> events;
    for (;;) {
        ssize_t n = read(d.fd, events.data(), sizeof(events));
        if (n < 0) return errno == EAGAIN || errno == EINTR;
        if (n == 0) return false;
        for (size_t i = 0; i < size_t(n) / sizeof(input_event); ++i) {
            const input_event& e = events[i];
            if (e.type == EV_SYN) {
                if (e.code == SYN_DROPPED) {
                    d.dropped = true;
                } else if (e.code == SYN_REPORT) {
                    if (d.dropped) {
                        d.resync();
                        d.dropped = false;
                    }
                    d.commit();
                }
                continue;
            }
            if (e.type != EV_ABS || d.dropped) continue;
            if (e.code == ABS_MT_SLOT) {
                d.slot = e.value;
                continue;
            }
            if (d.slot < 0 || d.slot >= d.slotCount) continue;
            Impl::Slot& s = d.slots[size_t(d.slot)];
            switch (e.code) {
            case ABS_MT_TRACKING_ID: s.id = e.value; break;
            case ABS_MT_POSITION_X: s.x = e.value; break;
            case ABS_MT_POSITION_Y: s.y = e.value; break;
            default: break;
            }
        }
    }
}

const std::vector<Touchscreen::Touch>& Touchscreen::touches() const {
    return impl_->touches;
}

const std::string& Touchscreen::path() const {
    return impl_->path;
}
