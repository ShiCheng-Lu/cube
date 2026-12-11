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
    glfwSetMouseButtonCallback(window_, [](GLFWwindow* window, int button, int action, int) {
        static_cast<WindowDisplay*>(glfwGetWindowUserPointer(window))->onButton(button, action);
    });
    glfwSetCursorPosCallback(window_, [](GLFWwindow* window, double x, double y) {
        static_cast<WindowDisplay*>(glfwGetWindowUserPointer(window))->onCursor(x, y);
    });
}

void WindowDisplay::onButton(int button, int action) {
    if (button != GLFW_MOUSE_BUTTON_LEFT) return;
    if (action == GLFW_PRESS) {
        pressed_ = true;
        pressedAt_ = cursor_;
        dragged_ = glm::vec2(0.0f);
        travelled_ = 0.0f;
    } else if (action == GLFW_RELEASE && pressed_) {
        pressed_ = false;
        if (travelled_ < 4.0f) clicks_++;
    }
}

void WindowDisplay::onCursor(double x, double y) {
    // Cursor positions are in screen coordinates; on high-DPI screens the
    // framebuffer (what views are laid out in) has more pixels
    int windowWidth = 1, windowHeight = 1, fbWidth = 1, fbHeight = 1;
    glfwGetWindowSize(window_, &windowWidth, &windowHeight);
    glfwGetFramebufferSize(window_, &fbWidth, &fbHeight);
    glm::vec2 scale(float(fbWidth) / float(std::max(windowWidth, 1)), float(fbHeight) / float(std::max(windowHeight, 1)));
    glm::vec2 position = glm::vec2(float(x), float(y)) * scale;

    if (pressed_) {
        dragged_ += position - cursor_;
        travelled_ += glm::length(position - cursor_);
    }
    cursor_ = position;
}

glm::vec2 WindowDisplay::takeDrag(glm::ivec4 region) {
    glm::vec2 drag = dragged_;
    dragged_ = glm::vec2(0.0f);
    bool inside = pressedAt_.x >= float(region.x) && pressedAt_.x < float(region.x + region.z) &&
                  pressedAt_.y >= float(region.y) && pressedAt_.y < float(region.y + region.w);
    return inside && travelled_ >= 4.0f ? drag : glm::vec2(0.0f);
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

int WindowDisplay::takeClicks() {
    int clicks = clicks_;
    clicks_ = 0;
    return clicks;
}
