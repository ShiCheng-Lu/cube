#pragma once

#include <glm/glm.hpp>

struct GLFWwindow;

/**
 * @brief desktop window to render into while developing on a PC
 * (no OpenGL context: Vulkan draws into it through a surface)
 */
class WindowDisplay {
public:
    WindowDisplay(int width, int height, const char* title);
    ~WindowDisplay();
    WindowDisplay(const WindowDisplay&) = delete;
    WindowDisplay& operator=(const WindowDisplay&) = delete;

    GLFWwindow* handle() const { return window_; }
    bool shouldClose() const;
    void pollEvents() const;

    /// number of left clicks (press and release without dragging) since the last call
    int takeClicks();

    /// how far, in framebuffer pixels (y down), the mouse has been dragged with
    /// the left button since the last call, if the drag started inside
    /// `region` (x, y, width, height); otherwise 0
    glm::vec2 takeDrag(glm::ivec4 region);

private:
    void onButton(int button, int action);
    void onCursor(double x, double y);

    GLFWwindow* window_ = nullptr;
    int clicks_ = 0;
    bool pressed_ = false;
    glm::vec2 cursor_{0.0f};     // framebuffer pixels
    glm::vec2 pressedAt_{0.0f};
    glm::vec2 dragged_{0.0f};    // since the last takeDrag
    float travelled_ = 0.0f;     // since the press, to tell a click from a drag
};
