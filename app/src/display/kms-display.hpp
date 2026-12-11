#pragma once

#include "render/vulkan.hpp"

#include <memory>
#include <string>
#include <vector>

/**
 * @brief one connected screen driven straight through Linux KMS, with no X11 or
 * Wayland: e.g. HDMI-A-1 (vc4) or DSI-1 (the Pi 5's RP1) on a headless Pi.
 *
 * Owns three linear XRGB8888 buffers allocated by the display device itself, so
 * the screen can always scan them out: one on screen, one waiting for vblank,
 * one free to draw into. Needs to be the only program driving the display (no
 * desktop running); whatever was on screen before (the console) comes back
 * when it's destroyed.
 */
class KmsDisplay final : public ScanoutTarget {
public:
    /// every connected screen on every display device, in /dev/dri/card* order
    static std::vector<std::unique_ptr<KmsDisplay>> openAll();

    ~KmsDisplay() override;
    KmsDisplay(const KmsDisplay&) = delete;
    KmsDisplay& operator=(const KmsDisplay&) = delete;

    /// connector name, as in /sys/class/drm: "HDMI-A-1", "DSI-1", ...
    const std::string& name() const;
    /// refresh rate of the mode in use, in Hz
    float refreshRate() const;

    glm::uvec2 size() const override;
    uint32_t pitch() const override;
    uint32_t bufferCount() const override;
    int exportBuffer(uint32_t index) const override;
    void* mapBuffer(uint32_t index) const override;
    uint32_t acquire() override;
    void present(uint32_t index) override;

    struct Impl;

private:
    explicit KmsDisplay(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};
