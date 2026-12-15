#pragma once

#include <glm/glm.hpp>

#include <memory>
#include <string>
#include <vector>

/**
 * @brief a multi-touch screen read through Linux evdev (/dev/input/event*),
 * found by the name its driver gives it, e.g. "JD9365TX touchscreen" for the
 * TOP panel (mipi-driver/touch-jadard-jd9365tx.c).
 *
 * Never blocks: poll() takes whatever has arrived since the last call.
 * Reading /dev/input needs root or the `input` group.
 */
class Touchscreen {
public:
    /// the first input device with this name, or nullptr if there's none
    /// (or it can't be opened: the reason goes to stderr)
    static std::unique_ptr<Touchscreen> open(const std::string& name);

    ~Touchscreen();
    Touchscreen(const Touchscreen&) = delete;
    Touchscreen& operator=(const Touchscreen&) = delete;

    struct Touch {
        int id;           // the same while a finger stays down
        glm::vec2 point;  // 0..1 across the device's range, y down as the device reports it
    };

    /// read what's arrived; false once the device is gone (unplugged, driver unloaded)
    bool poll();
    /// the fingers down as of the last complete report
    const std::vector<Touch>& touches() const;
    /// the device node, e.g. /dev/input/event3
    const std::string& path() const;

private:
    Touchscreen() = default;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
