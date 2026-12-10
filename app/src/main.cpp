#include "render/fbx-loader.hpp"
#include "render/render.hpp"
#include "render/vulkan.hpp"
#include "video_out/window-display.hpp"
#ifdef CUBE_KMS
#include "video_out/kms-display.hpp"
#endif

#include <glm/gtc/matrix_transform.hpp>

#include <array>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {

volatile std::sig_atomic_t quit = 0;

/// what the eye sees at one moment
struct Scene {
    ProjectionMatrices faces;   // through each display
    glm::mat4 assembled;        // of the whole cube, for the overview
};

Scene sceneAt(double time) {
    // Until the camera tracks a real eye, sway a fake one around the
    // corner the three displays share (staying where all three are visible)
    float angle = glm::radians(45.0f) + glm::radians(30.0f) * std::sin(float(time) * 0.5f);
    float height = 1.2f + 0.6f * std::sin(float(time) * 0.31f);
    glm::vec3 eye = 2.5f * glm::normalize(glm::vec3(std::cos(angle), height, -std::sin(angle)));

    // What the eye sees of the whole cube: a plain perspective aimed at
    // its center, wide enough to fit the cube's bounding sphere
    glm::vec3 cubeCenter(-0.5f, -0.5f, 0.5f);
    float fov = 2.2f * std::asin(glm::min(0.866f / glm::length(eye - cubeCenter), 0.9f));
    return {projections(eye, 20.0f),
            glm::perspective(fov, 1.0f, 0.05f, 20.0f) * glm::lookAt(eye, cubeCenter, glm::vec3(0.0f, 1.0f, 0.0f))};
}

/// Top-left: the assembled view with the panels outlined. The rest is the
/// unfolded cube: +x and -z side by side, +y on top of -z (the edge they share)
void addOverview(std::vector<Renderer::View>& views, const Scene& scene, const glm::mat4& model,
                 glm::uvec2 size, uint32_t target) {
    glm::ivec2 area(size);
    int tile = glm::min(area.x / 2, area.y / 2);
    glm::ivec2 origin = (area - 2 * tile) / 2;
    views.push_back({scene.assembled, model, {origin.x, origin.y, tile, tile}, true, target});
    views.push_back({scene.faces.x, model, {origin.x, origin.y + tile, tile, tile}, false, target});
    views.push_back({scene.faces.z, model, {origin.x + tile, origin.y + tile, tile, tile}, false, target});
    views.push_back({scene.faces.y, model, {origin.x + tile, origin.y, tile, tile}, false, target});
}

/// what one screen shows: a face of the cube, or the overview
enum class Show { FaceX, FaceY, FaceZ, Overview };

const char* showName(Show show) {
    switch (show) {
    case Show::FaceX: return "+x face";
    case Show::FaceY: return "+y face";
    case Show::FaceZ: return "-z face";
    default: return "overview";
    }
}

void usage(const char* program) {
    std::fprintf(stderr,
                 "usage: %s [--window | --kms] <model.fbx> [animation index]\n"
                 "  --window  draw in a desktop window (the default with a desktop)\n"
                 "  --kms     draw straight onto the screens, no desktop needed (the default without one)\n",
                 program);
}

} // namespace

int main(int argc, char** argv) {
    std::optional<bool> kmsFlag;
    std::vector<const char*> args;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--kms") == 0) {
            kmsFlag = true;
        } else if (std::strcmp(argv[i], "--window") == 0) {
            kmsFlag = false;
        } else if (argv[i][0] == '-' && argv[i][1] == '-') {
            usage(argv[0]);
            return 1;
        } else {
            args.push_back(argv[i]);
        }
    }
    if (args.empty()) {
        usage(argv[0]);
        return 1;
    }

    // Without a desktop (no X11 / Wayland) draw straight onto the screens
    bool kms = kmsFlag.value_or(!std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY"));
#ifndef CUBE_KMS
    if (kms) {
        if (kmsFlag) {
            std::fprintf(stderr, "error: built without KMS support (install libdrm-dev and rebuild)\n");
            return 1;
        }
        kms = false;
    }
#endif

    std::signal(SIGINT, [](int) { quit = 1; });
    std::signal(SIGTERM, [](int) { quit = 1; });

    try {
        AnimatedModel model = AnimatedModel::load(args[0]);

        std::vector<std::string> animations = model.animationNames();
        size_t animation = args.size() > 1 ? std::strtoul(args[1], nullptr, 10) : 0;
        model.selectAnimation(animation);

        std::printf("%s: %zu vertices, %zu triangles, %zu bones\n", args[0],
                    model.vertices().size(), model.indices().size() / 3, model.boneCount());
        for (size_t i = 0; i < animations.size(); ++i) {
            std::printf("  %c animation %zu: %s\n", i == animation ? '*' : ' ', i, animations[i].c_str());
        }
        if (animations.empty()) std::printf("  no animations, showing the bind pose\n");

        std::filesystem::path shaderDir = std::filesystem::path(argv[0]).parent_path() / "shaders";

        // Outline each display: +x red, +y green, -z blue
        std::vector<Renderer::LineVertex> outlines;
        PanelCorners panels = panelCorners();
        auto outline = [&](const std::array<glm::vec3, 4>& corners, glm::vec3 color) {
            for (size_t i = 0; i < corners.size(); ++i) {
                outlines.push_back({corners[i], color});
                outlines.push_back({corners[(i + 1) % corners.size()], color});
            }
        };
        outline(panels.x, {1.0f, 0.3f, 0.3f});
        outline(panels.y, {0.3f, 1.0f, 0.3f});
        outline(panels.z, {0.3f, 0.5f, 1.0f});

        // Declared before the renderer, which draws into them, so they outlive it
        std::optional<WindowDisplay> window;
#ifdef CUBE_KMS
        std::vector<std::unique_ptr<KmsDisplay>> screens;
#endif
        std::vector<Show> shows;   // per screen
        std::unique_ptr<Renderer> renderer;

        if (kms) {
#ifdef CUBE_KMS
            screens = KmsDisplay::openAll();
            if (screens.empty()) throw std::runtime_error("no connected screens found in /dev/dri");

            // Square screens are the cube's panels and get a face each, in the
            // order found; anything else (a monitor) gets the overview
            std::vector<ScanoutTarget*> targets;
            int nextFace = 0;
            for (const auto& screen : screens) {
                glm::uvec2 size = screen->size();
                Show show = size.x == size.y && nextFace < 3 ? Show(nextFace++) : Show::Overview;
                shows.push_back(show);
                targets.push_back(screen.get());
                std::printf("%s: %ux%u @ %.1f Hz, %s\n", screen->name().c_str(), size.x, size.y,
                            screen->refreshRate(), showName(show));
            }
            renderer = std::make_unique<Renderer>(targets, model, outlines, shaderDir);
            std::printf("Ctrl+C to quit\n");
#endif
        } else {
            window.emplace(720, 720, "cube");
            shows.push_back(Show::Overview);
            renderer = std::make_unique<Renderer>(window->handle(), model, outlines, shaderDir);
            std::printf("click the window to pause / resume\n");
        }

        // Fit the model inside the cube (0, 0, 0)..(-1, -1, 1), standing on its
        // floor and turned from facing +z (the usual FBX front) to facing the
        // corner the displays share, where the viewer is
        glm::vec3 extent = model.boundsMax - model.boundsMin;
        float scale = 0.9f / glm::max(glm::max(extent.x, extent.y), glm::max(extent.z, 1e-6f));
        glm::vec3 center = (model.boundsMin + model.boundsMax) * 0.5f;
        glm::mat4 modelToCube =
            glm::translate(glm::mat4(1.0f), glm::vec3(-0.5f, -1.0f, 0.5f)) *
            glm::rotate(glm::mat4(1.0f), glm::radians(135.0f), glm::vec3(0.0f, 1.0f, 0.0f)) *
            glm::scale(glm::mat4(1.0f), glm::vec3(scale)) *
            glm::translate(glm::mat4(1.0f), -glm::vec3(center.x, model.boundsMin.y, center.z));

        // Scene time stops while paused (animation and the fake eye both freeze)
        using Clock = std::chrono::steady_clock;
        std::vector<glm::mat4> bones;
        std::vector<Renderer::View> views;
        bool paused = false;
        double time = 0.0;
        Clock::time_point last = Clock::now();
        while (!quit && !(window && window->shouldClose())) {
            if (window) {
                window->pollEvents();
                if (window->takeClicks() % 2 == 1) {
                    paused = !paused;
                    std::printf("%s at t = %.2f s\n", paused ? "paused" : "resumed", time);
                }
            }
            Clock::time_point now = Clock::now();
            if (!paused) time += std::chrono::duration<double>(now - last).count();
            last = now;
            model.evaluate(time, bones);

            Scene scene = sceneAt(time);
            views.clear();
            for (uint32_t i = 0; i < shows.size(); ++i) {
                glm::uvec2 size = renderer->size(i);
                glm::ivec4 full(0, 0, int(size.x), int(size.y));
                switch (shows[i]) {
                case Show::FaceX: views.push_back({scene.faces.x, modelToCube, full, false, i}); break;
                case Show::FaceY: views.push_back({scene.faces.y, modelToCube, full, false, i}); break;
                case Show::FaceZ: views.push_back({scene.faces.z, modelToCube, full, false, i}); break;
                case Show::Overview: addOverview(views, scene, modelToCube, size, i); break;
                }
            }
            renderer->drawFrame(views, bones);
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
    return 0;
}
