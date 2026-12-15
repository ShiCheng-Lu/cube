#pragma once

#include <glm/glm.hpp>

#include <vector>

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

    /// how far the mouse moved with the right button held since the last
    /// call, in framebuffer pixels
    glm::vec2 takeRightDrag();
    /// whether the left button is down, and where the mouse is (framebuffer pixels, y down)
    bool leftDown() const;
    glm::vec2 cursor() const;
    /// keys pressed since the last call (GLFW key codes, e.g. 'V')
    std::vector<int> takeKeyPresses();

private:
    GLFWwindow* window_ = nullptr;
    glm::vec2 rightDrag_{0.0f};
    glm::vec2 lastCursor_{0.0f};
    std::vector<int> keyPresses_;
};
