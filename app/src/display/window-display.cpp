#include "display/window-display.hpp"

#include <GLFW/glfw3.h>

#include <algorithm>
#include <cstdio>
#include <stdexcept>

WindowDisplay::WindowDisplay(int width, int height, const char* title) {
    glfwSetErrorCallback([](int code, const char* message) {
        std::fprintf(stderr, "GLFW error %d: %s\n", code, message);
    });
    if (!glfwInit()) throw std::runtime_error("failed to initialize GLFW");

    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    window_ = glfwCreateWindow(width, height, title, nullptr, nullptr);
    if (!window_) {
        glfwTerminate();
        throw std::runtime_error("failed to create window");
    }

    glfwSetWindowUserPointer(window_, this);
    glfwSetCursorPosCallback(window_, [](GLFWwindow* window, double, double) {
        auto* self = static_cast<WindowDisplay*>(glfwGetWindowUserPointer(window));
        glm::vec2 at = self->cursor();
        if (glfwGetMouseButton(window, GLFW_MOUSE_BUTTON_RIGHT) == GLFW_PRESS) {
            self->rightDrag_ += at - self->lastCursor_;
        }
        self->lastCursor_ = at;
    });
    glfwSetKeyCallback(window_, [](GLFWwindow* window, int key, int, int action, int) {
        auto* self = static_cast<WindowDisplay*>(glfwGetWindowUserPointer(window));
        if (action == GLFW_PRESS) self->keyPresses_.push_back(key);
    });
}

WindowDisplay::~WindowDisplay() {
    glfwDestroyWindow(window_);
    glfwTerminate();
}

bool WindowDisplay::shouldClose() const {
    return glfwWindowShouldClose(window_);
}

void WindowDisplay::pollEvents() const {
    glfwPollEvents();
}

glm::vec2 WindowDisplay::takeRightDrag() {
    glm::vec2 drag = rightDrag_;
    rightDrag_ = glm::vec2(0.0f);
    return drag;
}

std::vector<int> WindowDisplay::takeKeyPresses() {
    std::vector<int> keys;
    keys.swap(keyPresses_);
    return keys;
}

bool WindowDisplay::leftDown() const {
    return glfwGetMouseButton(window_, GLFW_MOUSE_BUTTON_LEFT) == GLFW_PRESS;
}

glm::vec2 WindowDisplay::cursor() const {
    // Cursor positions are in screen coordinates, which differ from
    // framebuffer pixels on high-DPI screens
    double x = 0.0, y = 0.0;
    glfwGetCursorPos(window_, &x, &y);
    int windowWidth = 1, windowHeight = 1, width = 1, height = 1;
    glfwGetWindowSize(window_, &windowWidth, &windowHeight);
    glfwGetFramebufferSize(window_, &width, &height);
    return {float(x) * float(width) / float(std::max(windowWidth, 1)),
            float(y) * float(height) / float(std::max(windowHeight, 1))};
}
