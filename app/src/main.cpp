#include "render/fbx-loader.hpp"
#include "render/font.hpp"
#include "render/render.hpp"
#include "render/stroke-text.hpp"
#include "render/vulkan.hpp"
#include "display/window-display.hpp"
#include "input/touchscreen.hpp"
#include "net/wifi-qr.hpp"
#include "net/wifi.hpp"
#include "ui/keyboard.hpp"
#include "ui/pull-down-menu.hpp"
#ifdef CUBE_KMS
#include "display/kms-display.hpp"
#endif
#ifdef CUBE_CAMERA
#include "camera/camera.hpp"
#include "camera/qr-scanner.hpp"
#endif
#ifdef CUBE_FACE_DETECTION
#include "tracking/eye-geometry.hpp"
#include "tracking/face-detector.hpp"
#include "tracking/face-follower.hpp"
#endif
#if defined(CUBE_CAMERA) && defined(CUBE_FACE_DETECTION)
#include "tracking/eye-tracker.hpp"
#endif

#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

volatile std::sig_atomic_t quit = 0;

/// what the eye sees at one moment
struct Scene {
    ProjectionMatrices faces;   // through each display
    glm::mat4 assembled;        // of the whole cube, for the overview
};

// Where the eye is when the camera isn't following one: looking at the corner
// the three displays share from this far away (in cube units, 97 mm), halfway between
// the side panels (azimuth 0 is straight out from the +x panel, 90 from the -z
// one) and this far above the horizontal. The cube's diagonal, where all
// three panels look the same size, is 35.3 degrees up. Right-dragging the
// desktop window moves it, staying where all three panels are visible.
constexpr float kEyeAzimuth = glm::radians(45.0f);
constexpr float kEyeElevation = glm::radians(60.0f);
constexpr float kEyeDistance = 2.5f;
constexpr float kEyeLimit = glm::radians(5.0f);   // keep this far from grazing a panel

glm::vec3 eyeAt(float azimuth, float elevation) {
    return kEyeDistance * glm::vec3(std::cos(elevation) * std::cos(azimuth), std::sin(elevation),
                                    -std::cos(elevation) * std::sin(azimuth));
}

/// A tracked eye kept in front of all three panels (+x, +y and -z of the
/// shared corner), so none is seen from behind
[[maybe_unused]] glm::vec3 inFrontOfPanels(glm::vec3 eye) {
    constexpr float kMargin = 0.2f;
    return {glm::max(eye.x, kMargin), glm::max(eye.y, kMargin), glm::min(eye.z, -kMargin)};
}

Scene sceneFrom(glm::vec3 eye) {
    // What the eye sees of the whole cube: a plain perspective aimed at
    // its center, wide enough to fit the cube's bounding sphere
    glm::vec3 cubeCenter(-0.5f, -0.5f, 0.5f);
    float fov = 2.2f * std::asin(glm::min(0.866f / glm::length(eye - cubeCenter), 0.9f));
    float far = glm::length(eye) + 3.0f;   // past the cube's far corner
    return {projections(eye, far),
            glm::perspective(fov, 1.0f, 0.05f, far) * glm::lookAt(eye, cubeCenter, glm::vec3(0.0f, 1.0f, 0.0f))};
}

/// what one screen shows: a face of the cube, or the overview. Seen from
/// outside, +x is the left panel, -z the right one and +y the top.
enum class Show { FaceX, FaceY, FaceZ, Overview };

const char* showName(Show show) {
    switch (show) {
    case Show::FaceX: return "LEFT";
    case Show::FaceY: return "TOP";
    case Show::FaceZ: return "RIGHT";
    default: return "OVERVIEW";
    }
}

/// the outline color of each face: +x red, +y green, -z blue
glm::vec3 showColor(Show show) {
    switch (show) {
    case Show::FaceX: return {1.0f, 0.3f, 0.3f};
    case Show::FaceY: return {0.3f, 1.0f, 0.3f};
    case Show::FaceZ: return {0.3f, 0.5f, 1.0f};
    default: return {0.9f, 0.9f, 0.9f};
    }
}

/// Where the overview's tiles go: [0] the assembled view top-left, then the
/// unfolded cube: [1] +x and [2] -z side by side, [3] +y on top of -z (the edge they share)
std::array<glm::ivec4, 4> overviewTiles(glm::uvec2 size) {
    glm::ivec2 area(size);
    int tile = glm::min(area.x / 2, area.y / 2);
    glm::ivec2 o = (area - 2 * tile) / 2;
    return {glm::ivec4(o.x, o.y, tile, tile), glm::ivec4(o.x, o.y + tile, tile, tile),
            glm::ivec4(o.x + tile, o.y + tile, tile, tile), glm::ivec4(o.x + tile, o.y, tile, tile)};
}

/// which way, on a panel's screen, is the corner all three panels share
/// (-1 or 1 on each axis; y up)
glm::vec2 sharedCornerDirection(Show show) {
    PanelCorners panels = panelCorners();
    const std::array<glm::vec3, 4>& corners = show == Show::FaceX ? panels.x
                                            : show == Show::FaceY ? panels.y
                                                                  : panels.z;
    // lower-left, lower-right, upper-right, upper-left; the shared corner is the origin
    const std::array<glm::vec2, 4> directions{glm::vec2(-1, -1), glm::vec2(1, -1), glm::vec2(1, 1), glm::vec2(-1, 1)};
    size_t nearest = 0;
    for (size_t i = 1; i < corners.size(); ++i) {
        if (glm::length(corners[i]) < glm::length(corners[nearest])) nearest = i;
    }
    return directions[nearest];
}

/// --identify: a label drawn with lines on its own 60 x 60 patch of the z = 0
/// plane (patches 100 apart), returning the projection that fills a screen with
/// it: a border, the face's name, the screen's name, and for a face an arrow to
/// the corner the three panels share
glm::mat4 addLabel(std::vector<Renderer::LineVertex>& lines, int index, Show show, const std::string& screen) {
    float x0 = float(index) * 100.0f;
    glm::vec2 center(x0 + 30.0f, 30.0f);
    glm::vec3 color = showColor(show);
    glm::vec3 grey(0.7f);

    std::array<glm::vec2, 4> border{glm::vec2(x0 + 1, 1), glm::vec2(x0 + 59, 1), glm::vec2(x0 + 59, 59),
                                    glm::vec2(x0 + 1, 59)};
    for (size_t i = 0; i < border.size(); ++i) addThickLine(lines, border[i], border[(i + 1) % 4], 0.8f, color);

    addText(lines, showName(show), center, 10.0f, 46.0f, color);

    float subtitleY = 12.0f;
    if (show != Show::Overview) {
        glm::vec2 direction = sharedCornerDirection(show);
        glm::vec2 unit = glm::normalize(direction);
        glm::vec2 tail = center + unit * 16.0f;
        glm::vec2 tip = center + unit * 37.0f;
        glm::vec2 side(-unit.y, unit.x);
        addThickLine(lines, tail, tip, 1.5f, color);
        addThickLine(lines, tip, tip - unit * 7.0f + side * 5.0f, 1.5f, color);
        addThickLine(lines, tip, tip - unit * 7.0f - side * 5.0f, 1.5f, color);
        if (direction.y < 0) subtitleY = 48.0f;   // keep clear of the arrow
    }
    addText(lines, screen, {center.x, subtitleY}, 4.0f, 30.0f, grey);

    return glm::ortho(x0, x0 + 60.0f, 0.0f, 60.0f, -1.0f, 1.0f);
}

// How the cube's screens are wired and mounted: which connector shows which
// face, and which panels are mounted turned. Faces not listed here go to the
// other square screens; --top/--left/--right and --rotate override these.
const std::array<const char*, 3> kDefaultFaces{
    "HDMI-A-1",   // LEFT  (+x)
    nullptr,      // TOP   (+y): whichever square screen is left over
    "HDMI-A-2",   // RIGHT (-z)
};
// degrees counter-clockwise
const std::array<std::pair<const char*, int>, 2> kDefaultRotations{{
    {"HDMI-A-2", 270},   // RIGHT
    {"DSI-2", 180},      // TOP
}};

// The TOP panel's touchscreen (mipi-driver/touch-jadard-jd9365tx.c) and the
// screen it's laid over. Its points are the panel's own pixels, as the screen
// scans out, before any turn the picture is given.
constexpr const char* kTouchDevice = "JD9365TX touchscreen";
constexpr const char* kTouchScreen = "DSI-2";
constexpr float kTouchRing = 40.0f;   // radius in pixels of the ring drawn around each touch
constexpr float kPanelPixels = 720.0f; // the TOP panel's size, for touches in the desktop window

/// turns a picture `degrees` counter-clockwise (0, 90, 180 or 270) around
/// the middle of its view, applied after the view's projection
glm::mat4 clipRotation(int degrees) {
    glm::mat4 r(1.0f);
    switch (degrees) {
    case 90: r[0] = {0, 1, 0, 0}; r[1] = {-1, 0, 0, 0}; break;
    case 180: r[0] = {-1, 0, 0, 0}; r[1] = {0, -1, 0, 0}; break;
    case 270: r[0] = {0, -1, 0, 0}; r[1] = {1, 0, 0, 0}; break;
    default: break;
    }
    return r;
}

/// The desktop window: [0] the assembled view, big, on the left; then the
/// three panels stacked on its right, as the cube's screens show them: LEFT
/// ([1], +x) at the top, TOP ([3], +y), RIGHT ([2], -z) at the bottom. The
/// same order of meaning as overviewTiles.
std::array<glm::ivec4, 4> windowTiles(glm::uvec2 size) {
    int big = std::min(int(size.y), int(size.x) * 3 / 4);
    int tile = big / 3;
    return {glm::ivec4(0, 0, big, big), glm::ivec4(big, 0, tile, tile), glm::ivec4(big, 2 * tile, tile, tile),
            glm::ivec4(big, tile, tile, tile)};
}

/// how the cube's panel for `face` is mounted turned (kDefaultRotations), so
/// the desktop window can show each panel as its screen does
int mountedTurn(Show face) {
    const char* screen = face == Show::FaceY ? kTouchScreen : kDefaultFaces[size_t(face)];
    for (const auto& [name, degrees] : kDefaultRotations) {
        if (screen && std::strcmp(name, screen) == 0) return degrees;
    }
    return 0;
}

/// From the TOP panel's own pixels (as its touchscreen and scanout have them,
/// z = 0) to world space, on its glass: what the panel shows at a pixel is
/// what's at that point in the assembled view. The third column is the
/// panel's normal, so the matrix inverts (world to pixels, z = height above
/// the glass in pixels).
glm::mat4 topPanelToWorld(glm::vec2 panelSize) {
    std::array<glm::vec3, 4> c = panelCorners().y;   // lower left, lower right, upper right, upper left
    glm::vec3 right = (c[1] - c[0]) * 0.5f;   // per unit of the picture's clip x
    glm::vec3 up = (c[3] - c[0]) * 0.5f;
    glm::mat4 pictureToWorld(1.0f);
    pictureToWorld[0] = glm::vec4(right, 0.0f);
    pictureToWorld[1] = glm::vec4(up, 0.0f);
    pictureToWorld[2] = glm::vec4(glm::normalize(glm::cross(right, up)) * (2.0f * glm::length(right) / panelSize.x), 0.0f);
    pictureToWorld[3] = glm::vec4((c[1] + c[3]) * 0.5f, 1.0f);
    // pixels (y down) -> the screen's clip space -> the picture's, before the mounting turn
    glm::mat4 pixelsToClip = glm::translate(glm::mat4(1.0f), glm::vec3(-1.0f, 1.0f, 0.0f)) *
                             glm::scale(glm::mat4(1.0f), glm::vec3(2.0f / panelSize.x, -2.0f / panelSize.y, 1.0f));
    return pictureToWorld * glm::inverse(clipRotation(mountedTurn(Show::FaceY))) * pixelsToClip;
}

/// Planes through `eye` and each edge of a panel's picture, facing in: a view
/// limited by them shows only what's seen through that panel (for
/// Renderer::View::clip)
std::array<glm::vec4, 4> throughPanel(glm::vec3 eye, const std::array<glm::vec3, 4>& corners) {
    glm::vec3 center = (corners[0] + corners[1] + corners[2] + corners[3]) * 0.25f;
    std::array<glm::vec4, 4> planes;
    for (size_t i = 0; i < corners.size(); ++i) {
        glm::vec3 normal = glm::normalize(glm::cross(corners[i] - eye, corners[(i + 1) % corners.size()] - eye));
        if (glm::dot(normal, center - eye) < 0.0f) normal = -normal;
        planes[i] = glm::vec4(normal, -glm::dot(normal, eye));
    }
    return planes;
}

/// a ring of lines around `center`, for showing where a touch is
void addRing(std::vector<Renderer::LineVertex>& lines, glm::vec2 center, float radius, glm::vec3 color) {
    constexpr int kSegments = 40;
    for (int s = 0; s < kSegments; ++s) {
        float a0 = glm::two_pi<float>() * float(s) / kSegments;
        float a1 = glm::two_pi<float>() * float(s + 1) / kSegments;
        addThickLine(lines, center + radius * glm::vec2(std::cos(a0), std::sin(a0)),
                     center + radius * glm::vec2(std::cos(a1), std::sin(a1)), 3.0f, color);
    }
}

/// `text` as it is, but '?' for anything the stroke font can't draw (e.g. UTF-8)
std::string printable(const std::string& text) {
    std::string out;
    for (char c : text) out += hasGlyph(c) ? c : '?';
    return out;
}

/// `text` in the menu's style: capitals, digits, '-' and spaces
std::string drawable(const std::string& text) {
    std::string out;
    for (char c : text) {
        char u = char(std::toupper(static_cast<unsigned char>(c)));
        bool ok = (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || u == '-';
        if (!ok) u = ' ';
        if (u == ' ' && (out.empty() || out.back() == ' ')) continue;
        out += u;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

#if defined(CUBE_KMS) && defined(CUBE_CAMERA)
/// --camera-preview: how a camera frame lands on a screen turned `degrees`
/// counter-clockwise. The middle of the camera's picture fills the screen,
/// cropped to the screen's shape. Points are in pixels, y down, on both.
struct PreviewTransform {
    glm::vec2 screen;
    glm::vec2 camera;
    int degrees;
    float scale;   // camera pixels per screen pixel

    PreviewTransform(glm::uvec2 screenSize, int turn, glm::uvec2 cameraSize)
        : screen(screenSize), camera(cameraSize), degrees(turn) {
        bool sideways = degrees == 90 || degrees == 270;
        glm::vec2 content = sideways ? glm::vec2(screen.y, screen.x) : screen;
        scale = glm::min(camera.x / content.x, camera.y / content.y);
    }

    glm::vec2 toCamera(glm::vec2 point) const {
        glm::vec2 p(point.x - screen.x * 0.5f, screen.y * 0.5f - point.y);   // from the middle, y up
        glm::vec2 s = rotate(p, (360 - degrees) % 360);
        return camera * 0.5f + glm::vec2(s.x, -s.y) * scale;
    }

    glm::vec2 toScreen(glm::vec2 point) const {
        glm::vec2 s = (point - camera * 0.5f) / scale;
        glm::vec2 p = rotate(glm::vec2(s.x, -s.y), degrees);
        return {p.x + screen.x * 0.5f, screen.y * 0.5f - p.y};
    }

    /// counter-clockwise, y up
    static glm::vec2 rotate(glm::vec2 p, int degrees) {
        switch (degrees) {
        case 90: return {-p.y, p.x};
        case 180: return -p;
        case 270: return {p.y, -p.x};
        default: return p;
        }
    }
};

/// for each pixel of a screen, where in a camera frame (byte offset) its color comes from
std::vector<uint32_t> previewMap(const PreviewTransform& transform, glm::uvec2 screen, glm::uvec2 camera,
                                 uint32_t stride) {
    std::vector<uint32_t> offsets(size_t(screen.x) * screen.y);
    size_t i = 0;
    for (uint32_t y = 0; y < screen.y; ++y) {
        for (uint32_t x = 0; x < screen.x; ++x) {
            glm::vec2 c = transform.toCamera({float(x) + 0.5f, float(y) + 0.5f});
            uint32_t cx = uint32_t(glm::clamp(c.x, 0.0f, float(camera.x - 1)));
            uint32_t cy = uint32_t(glm::clamp(c.y, 0.0f, float(camera.y - 1)));
            offsets[i++] = cy * stride + cx * 4;
        }
    }
    return offsets;
}

#ifdef CUBE_FACE_DETECTION
/// marks a face (found in the camera's picture) on a screen's copy of it: the
/// box green, the person's right eye red, their left eye blue
void drawFace(uint8_t* target, uint32_t pitch, glm::uvec2 size, const PreviewTransform& transform, const Face& face) {
    auto dot = [&](glm::vec2 cameraPoint, int radius, uint32_t color) {   // color 0xRRGGBB
        glm::ivec2 c(glm::floor(transform.toScreen(cameraPoint)));
        for (int y = glm::max(c.y - radius, 0); y <= glm::min(c.y + radius, int(size.y) - 1); ++y) {
            auto* row = reinterpret_cast<uint32_t*>(target + size_t(y) * pitch);
            for (int x = glm::max(c.x - radius, 0); x <= glm::min(c.x + radius, int(size.x) - 1); ++x) row[x] = color;
        }
    };
    const std::array<glm::vec2, 4> corners{face.min, glm::vec2(face.max.x, face.min.y), face.max,
                                           glm::vec2(face.min.x, face.max.y)};
    for (size_t e = 0; e < corners.size(); ++e) {
        glm::vec2 a = corners[e], b = corners[(e + 1) % corners.size()];
        int steps = int(glm::length(b - a) / transform.scale) + 1;   // one per screen pixel
        for (int step = 0; step <= steps; ++step) dot(glm::mix(a, b, float(step) / float(steps)), 1, 0x00ff00);
    }
    dot(face.keypoints[Face::RightEye], 4, 0xff0000);
    dot(face.keypoints[Face::LeftEye], 4, 0x0000ff);
}
#endif

/// --camera-preview: shows the camera's picture on every screen until Ctrl+C,
/// each turned by its screen's rotation, with the face found in it marked
void runCameraPreview(size_t cameraIndex, const std::vector<std::unique_ptr<KmsDisplay>>& screens,
                      const std::vector<int>& degrees, [[maybe_unused]] const std::filesystem::path& modelDir,
                      [[maybe_unused]] float cameraFov, [[maybe_unused]] float cameraRoll) {
#ifdef CUBE_FACE_DETECTION
    FaceFollower follower(modelDir / "blaze_face_short_range.tflite");
    EyeLocator locator(CameraMount{cameraFov, cameraRoll});
#endif
    // The OV5647's full view at 30+ fps: its 2x2 binned mode
    Camera camera(cameraIndex, {1296, 972});
    std::printf("Ctrl+C to quit\n");

    std::vector<PreviewTransform> transforms;
    std::vector<std::vector<uint32_t>> maps(screens.size());   // per screen, made for the frames' size
    glm::uvec2 mappedSize(0);
    uint32_t mappedStride = 0;

    using Clock = std::chrono::steady_clock;
    Clock::time_point reported = Clock::now();
    int frames = 0;
    uint64_t lastSequence = 0;
    uint64_t dropped = 0;
    [[maybe_unused]] int faceFrames = 0;
    [[maybe_unused]] std::array<int, 3> activity{};   // frames following, searching, waiting
    [[maybe_unused]] double detectSeconds = 0.0;
    while (!quit) {
        if (!camera.waitFrame(std::chrono::seconds(1))) {
            std::fprintf(stderr, "camera: no frame for 1 s\n");
            continue;
        }
        Camera::Frame frame = camera.frame();
        if (frame.size != mappedSize || frame.stride != mappedStride) {
            transforms.clear();
            for (size_t i = 0; i < screens.size(); ++i) {
                transforms.emplace_back(screens[i]->size(), degrees[i], frame.size);
                maps[i] = previewMap(transforms[i], screens[i]->size(), frame.size, frame.stride);
            }
            mappedSize = frame.size;
            mappedStride = frame.stride;
        }
        if (frames > 0 && frame.sequence > lastSequence + 1) dropped += frame.sequence - lastSequence - 1;
        lastSequence = frame.sequence;

#ifdef CUBE_FACE_DETECTION
        // One face, like MediaPipe's num_faces = 1, followed from frame to frame
        Clock::time_point detectStart = Clock::now();
        std::optional<Face> face = follower.find(frame.pixels, frame.size, frame.stride);
        detectSeconds += std::chrono::duration<double>(Clock::now() - detectStart).count();
        if (face) ++faceFrames;
        ++activity[size_t(follower.activity())];
#endif

        for (size_t i = 0; i < screens.size(); ++i) {
            KmsDisplay& screen = *screens[i];
            uint32_t index = screen.acquire();
            auto* target = static_cast<uint8_t*>(screen.mapBuffer(index));
            glm::uvec2 size = screen.size();
            const uint32_t* source = maps[i].data();
            for (uint32_t y = 0; y < size.y; ++y) {
                auto* row = reinterpret_cast<uint32_t*>(target + size_t(y) * screen.pitch());
                for (uint32_t x = 0; x < size.x; ++x) {
                    row[x] = *reinterpret_cast<const uint32_t*>(frame.pixels + *source++);
                }
            }
#ifdef CUBE_FACE_DETECTION
            if (face) drawFace(target, screen.pitch(), size, transforms[i], *face);
#endif
            screen.present(index);
        }

        ++frames;
        double elapsed = std::chrono::duration<double>(Clock::now() - reported).count();
        if (elapsed >= 5.0) {
            std::printf("camera: %.1f fps shown, %llu frames skipped\n", frames / elapsed,
                        static_cast<unsigned long long>(dropped));
#ifdef CUBE_FACE_DETECTION
            std::printf("face: in %d of %d frames, %.1f ms finding per frame (frames following %d, searching %d, "
                        "idle as nothing changed %d)",
                        faceFrames, frames, 1000.0 * detectSeconds / frames, activity[0], activity[1], activity[2]);
            activity = {};
            std::printf("\n");
            if (face) {
                // In mm from the shared corner, along the cube's axes: +x out of the
                // LEFT panel, +y out of the TOP one, -z out of the RIGHT one
                glm::vec3 eye = locator.locate(*face, glm::vec2(frame.size), frame.sensor, frame.crop) * 97.0f;
                std::printf("eye: (%.0f, %.0f, %.0f) mm from the corner, %.0f mm away (score %.2f)\n", eye.x, eye.y,
                            eye.z, glm::length(eye), face->score);
            }
            faceFrames = 0;
            detectSeconds = 0.0;
#endif
            reported = Clock::now();
            frames = 0;
            dropped = 0;
        }
    }
}
#endif

void usage(const char* program) {
    std::fprintf(stderr,
                 "usage: %s [options] [model.fbx] [animation index]\n"
                 "       %s --camera-preview [--camera <index>] [screen options]\n"
                 "  The menu offers every .fbx file in res/ (next to the program, or app/res);\n"
                 "  without a model the first of them is shown\n"
                 "  --window        draw in a desktop window (the default with a desktop)\n"
                 "  --kms           draw straight onto the screens, no desktop needed (the default without one)\n"
                 "  --identify      show on each screen which face it is, with an arrow to the corner\n"
                 "                  the three panels share (rotate each panel so they all meet there)\n"
                 "  --top <screen>, --left <screen>, --right <screen>\n"
                 "                  which screen (connector name, e.g. DSI-1, HDMI-A-1) shows which face;\n"
                 "                  other square screens get the faces left over\n"
                 "  --rotate <screen>=<degrees>\n"
                 "                  turn that screen's picture 90, 180 or 270 degrees counter-clockwise,\n"
                 "                  for a panel mounted that way (repeat for more screens)\n"
                 "  --camera-preview\n"
                 "                  show the camera's picture on every screen instead of the model,\n"
                 "                  to check the camera works (needs --kms); with face detection built\n"
                 "                  in, the face found is marked: box green, right eye red, left eye blue\n"
                 "  --camera <index>\n"
                 "                  which camera, in the order listed at start-up (default 0)\n"
                 "  --no-track      keep the eye still instead of following the viewer's with the camera\n"
                 "  --camera-fov <degrees>\n"
                 "                  the lens's field of view across the sensor's diagonal (default 160)\n"
                 "  --camera-roll <degrees>\n"
                 "                  the camera turned counter-clockwise (as it looks) from upright, top of\n"
                 "                  its picture toward the TOP panel (default 0)\n",
                 program, program);
}

} // namespace

int main(int argc, char** argv) {
    // A line at a time even when the output isn't a terminal (run as a
    // service, the journal gets each line as it's printed)
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::optional<bool> kmsFlag;
    bool identify = false;
    bool cameraPreview = false;
    size_t cameraIndex = 0;
    bool track = true;
    float cameraFov = 160.0f;
    float cameraRoll = 0.0f;
    std::array<std::string, 3> wanted;   // screen name per face, indexed by Show
    std::vector<std::pair<std::string, int>> rotateOptions;   // screen name, degrees
    std::vector<const char*> args;
    for (int i = 1; i < argc; ++i) {
        auto faceOption = [&](const char* option, Show face) {
            if (std::strcmp(argv[i], option) != 0) return false;
            if (i + 1 >= argc) throw std::invalid_argument(option);
            wanted[size_t(face)] = argv[++i];
            return true;
        };
        try {
            if (faceOption("--top", Show::FaceY) || faceOption("--left", Show::FaceX) ||
                faceOption("--right", Show::FaceZ)) {
                continue;
            }
        } catch (const std::invalid_argument& e) {
            std::fprintf(stderr, "%s needs a screen name\n", e.what());
            return 1;
        }
        if (std::strcmp(argv[i], "--rotate") == 0) {
            const char* value = i + 1 < argc ? argv[++i] : "";
            const char* equals = std::strchr(value, '=');
            int degrees = equals ? std::atoi(equals + 1) : -1;
            if (!equals || equals == value || (degrees != 0 && degrees != 90 && degrees != 180 && degrees != 270)) {
                std::fprintf(stderr, "--rotate needs <screen>=<0|90|180|270>, e.g. --rotate DSI-1=180\n");
                return 1;
            }
            rotateOptions.emplace_back(std::string(value, equals), degrees);
        } else if (std::strcmp(argv[i], "--kms") == 0) {
            kmsFlag = true;
        } else if (std::strcmp(argv[i], "--window") == 0) {
            kmsFlag = false;
        } else if (std::strcmp(argv[i], "--identify") == 0) {
            identify = true;
        } else if (std::strcmp(argv[i], "--camera-preview") == 0) {
            cameraPreview = true;
        } else if (std::strcmp(argv[i], "--camera") == 0) {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "--camera needs an index\n");
                return 1;
            }
            cameraIndex = std::strtoul(argv[++i], nullptr, 10);
        } else if (std::strcmp(argv[i], "--no-track") == 0) {
            track = false;
        } else if (std::strcmp(argv[i], "--camera-fov") == 0 || std::strcmp(argv[i], "--camera-roll") == 0) {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "%s needs degrees\n", argv[i]);
                return 1;
            }
            (std::strcmp(argv[i], "--camera-fov") == 0 ? cameraFov : cameraRoll) = std::strtof(argv[i + 1], nullptr);
            ++i;
        } else if (argv[i][0] == '-' && argv[i][1] == '-') {
            usage(argv[0]);
            return 1;
        } else {
            args.push_back(argv[i]);
        }
    }
    // The models the menu offers: every .fbx file in res/, next to the program
    // or, run from outputs/<config>, in the source tree's app/res
    std::vector<std::filesystem::path> modelFiles;
    {
        std::filesystem::path exeDir = std::filesystem::absolute(argv[0]).parent_path();
        for (const std::filesystem::path& resDir : {exeDir / "res", exeDir / ".." / ".." / "res"}) {
            std::error_code error;
            for (const auto& entry : std::filesystem::directory_iterator(resDir, error)) {
                std::string extension = entry.path().extension().string();
                for (char& c : extension) c = char(std::tolower(static_cast<unsigned char>(c)));
                if (extension == ".fbx" && entry.is_regular_file(error)) {
                    modelFiles.push_back(std::filesystem::weakly_canonical(entry.path(), error));
                }
            }
            if (!modelFiles.empty()) break;
        }
        std::sort(modelFiles.begin(), modelFiles.end());
    }
    // The menu's font: res/font.ttf (or .otf), else the first .ttf/.otf in res/;
    // without one it's drawn with the built-in stroke font
    std::optional<Font> font;
    {
        std::filesystem::path exeDir = std::filesystem::absolute(argv[0]).parent_path();
        for (const std::filesystem::path& resDir : {exeDir / "res", exeDir / ".." / ".." / "res"}) {
            std::error_code error;
            std::vector<std::filesystem::path> fonts;
            for (const auto& entry : std::filesystem::directory_iterator(resDir, error)) {
                std::string extension = entry.path().extension().string();
                for (char& c : extension) c = char(std::tolower(static_cast<unsigned char>(c)));
                if ((extension == ".ttf" || extension == ".otf") && entry.is_regular_file(error)) {
                    fonts.push_back(entry.path());
                }
            }
            if (fonts.empty()) continue;
            std::sort(fonts.begin(), fonts.end(), [](const auto& a, const auto& b) {
                bool aNamed = a.stem() == "font", bNamed = b.stem() == "font";
                return aNamed != bNamed ? aNamed : a < b;
            });
            try {
                font.emplace(fonts.front());
                std::printf("font: %s\n", fonts.front().filename().string().c_str());
            } catch (const std::exception& e) {
                std::fprintf(stderr, "font: %s; using the built-in one\n", e.what());
            }
            break;
        }
    }

    size_t modelIndex = 0;
    if (!args.empty()) {
        std::error_code error;
        std::filesystem::path given = std::filesystem::weakly_canonical(args[0], error);
        auto found = std::find(modelFiles.begin(), modelFiles.end(), given);
        if (found == modelFiles.end()) {
            modelFiles.insert(modelFiles.begin(), given);   // offered with the others
        } else {
            modelIndex = size_t(found - modelFiles.begin());
        }
    } else if (modelFiles.empty() && !cameraPreview) {
        std::fprintf(stderr, "no model given, and no .fbx files in res/\n");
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

    if (cameraPreview) {
#if !defined(CUBE_KMS) || !defined(CUBE_CAMERA)
        (void)cameraIndex;
        (void)cameraFov;
        (void)cameraRoll;
        std::fprintf(stderr, "error: --camera-preview needs KMS and camera support "
                             "(install libdrm-dev and libcamera-dev and rebuild)\n");
        return 1;
#else
        if (!kms) {
            std::fprintf(stderr, "error: --camera-preview draws only straight onto the screens (--kms)\n");
            return 1;
        }
#endif
    }

    std::signal(SIGINT, [](int) { quit = 1; });
    std::signal(SIGTERM, [](int) { quit = 1; });

    bool powerOff = false;   // the menu's SHUT DOWN, done once the screens are let go
    try {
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

        // The walls without a display, seen through the panels: the bottom,
        // back-left (z = 1) and back-right (x = -1). Their edges are the 9 cube
        // edges that don't touch the corner the displays share.
        std::vector<Renderer::LineVertex> walls;
        {
            const glm::vec3 color(0.45f);
            auto edge = [&](glm::vec3 a, glm::vec3 b) {
                walls.push_back({a, color});
                walls.push_back({b, color});
            };
            const glm::vec3 b00(0, -1, 0), b10(-1, -1, 0), b11(-1, -1, 1), b01(0, -1, 1);   // bottom corners
            edge(b00, b10);   // bottom
            edge(b10, b11);
            edge(b11, b01);
            edge(b01, b00);
            edge(b10, {-1, 0, 0});   // uprights
            edge(b11, {-1, 0, 1});
            edge(b01, {0, 0, 1});
            edge({-1, 0, 0}, {-1, 0, 1});   // tops of the back walls
            edge({-1, 0, 1}, {0, 0, 1});
        }

        // Declared before the renderer, which draws into them, so they outlive it
        std::optional<WindowDisplay> window;
#ifdef CUBE_KMS
        std::vector<std::unique_ptr<KmsDisplay>> screens;
#endif
        std::vector<Show> shows;            // per screen
        std::vector<std::string> names;     // per screen
        std::vector<ScanoutTarget*> targets;
        std::unique_ptr<Renderer> renderer;

        if (kms) {
#ifdef CUBE_KMS
            screens = KmsDisplay::openAll();
            if (screens.empty()) throw std::runtime_error("no connected screens found in /dev/dri");
            for (const auto& screen : screens) {
                names.push_back(screen->name());
                targets.push_back(screen.get());
            }

            // Faces go to the screens named by --top/--left/--right, then to the
            // other square screens (the cube's panels) in the order found;
            // anything else (a monitor) shows the overview
            shows.assign(screens.size(), Show::Overview);
            std::array<bool, 3> assigned{};
            for (size_t face = 0; face < wanted.size(); ++face) {
                // A default stands unless that face or that screen was given on the command line
                bool fromDefault = wanted[face].empty();
                std::string name = wanted[face];
                if (fromDefault && kDefaultFaces[face] &&
                    std::find(wanted.begin(), wanted.end(), kDefaultFaces[face]) == wanted.end()) {
                    name = kDefaultFaces[face];
                }
                if (name.empty()) continue;
                auto found = std::find(names.begin(), names.end(), name);
                if (found == names.end()) {
                    if (!fromDefault) std::fprintf(stderr, "no connected screen named %s\n", name.c_str());
                    continue;
                }
                shows[size_t(found - names.begin())] = Show(face);
                assigned[face] = true;
            }
            for (size_t i = 0; i < screens.size(); ++i) {
                glm::uvec2 size = screens[i]->size();
                if (shows[i] != Show::Overview || size.x != size.y) continue;
                for (size_t face = 0; face < assigned.size(); ++face) {
                    if (assigned[face]) continue;
                    shows[i] = Show(face);
                    assigned[face] = true;
                    break;
                }
            }
            for (size_t i = 0; i < screens.size(); ++i) {
                glm::uvec2 size = screens[i]->size();
                std::printf("%s: %ux%u @ %.1f Hz, %s\n", names[i].c_str(), size.x, size.y,
                            screens[i]->refreshRate(), showName(shows[i]));
            }
#endif
        } else {
            window.emplace(960, 720, "cube");
            shows.push_back(Show::Overview);
            names.push_back("WINDOW");
        }

        // The defaults first, so --rotate for the same screen replaces them
        std::vector<std::pair<std::string, int>> allRotations;
        for (const auto& [name, degrees] : kDefaultRotations) allRotations.emplace_back(name, degrees);
        allRotations.insert(allRotations.end(), rotateOptions.begin(), rotateOptions.end());

        std::vector<glm::mat4> rotations(shows.size(), glm::mat4(1.0f));   // per screen
        std::vector<int> turns(shows.size(), 0);                           // the same, in degrees
        for (size_t r = 0; r < allRotations.size(); ++r) {
            const auto& [name, degrees] = allRotations[r];
            auto found = std::find(names.begin(), names.end(), name);
            if (found == names.end()) {
                if (r >= kDefaultRotations.size()) {
                    std::fprintf(stderr, "--rotate: no connected screen named %s\n", name.c_str());
                }
                continue;
            }
            rotations[size_t(found - names.begin())] = clipRotation(degrees);
            turns[size_t(found - names.begin())] = degrees;
            std::printf("%s: turned %d degrees\n", name.c_str(), degrees);
        }

#if defined(CUBE_KMS) && defined(CUBE_CAMERA)
        if (cameraPreview) {
            runCameraPreview(cameraIndex, screens, turns, std::filesystem::path(argv[0]).parent_path() / "models",
                             cameraFov, cameraRoll);
            return 0;
        }
#endif

        std::string modelPath = modelFiles[modelIndex].string();
        AnimatedModel model = AnimatedModel::load(modelPath);

        std::vector<std::string> animations = model.animationNames();
        size_t animation = args.size() > 1 ? std::strtoul(args[1], nullptr, 10) : 0;
        model.selectAnimation(animation);

        std::printf("%s: %zu vertices, %zu triangles, %zu bones\n", modelPath.c_str(),
                    model.vertices().size(), model.indices().size() / 3, model.boneCount());
        for (size_t i = 0; i < animations.size(); ++i) {
            std::printf("  %c animation %zu: %s\n", i == animation ? '*' : ' ', i, animations[i].c_str());
        }
        if (animations.empty()) std::printf("  no animations, showing the bind pose\n");

        // --identify draws labels instead of the scene: one per face screen,
        // four (one per tile) on an overview
        std::vector<Renderer::LineVertex>& lines = outlines;
        std::vector<std::array<glm::mat4, 4>> labels(shows.size());
        if (identify) {
            lines.clear();
            int count = 0;
            for (size_t i = 0; i < shows.size(); ++i) {
                if (shows[i] == Show::Overview) {
                    labels[i] = {addLabel(lines, count, Show::Overview, names[i]),
                                 addLabel(lines, count + 1, Show::FaceX, names[i]),
                                 addLabel(lines, count + 2, Show::FaceZ, names[i]),
                                 addLabel(lines, count + 3, Show::FaceY, names[i])};
                    count += 4;
                } else {
                    labels[i][0] = addLabel(lines, count++, shows[i], names[i]);
                }
            }
        }

        // A frame drawn over each overview tile, so the panels are clearly
        // divided: a unit square far from the cube (at x = 1000, outside every
        // other view), filling the tile it's drawn in
        glm::mat4 tileFrame(1.0f);
        if (!identify) {
            const std::array<glm::vec2, 4> corners{glm::vec2(1000, 0), glm::vec2(1001, 0), glm::vec2(1001, 1),
                                                   glm::vec2(1000, 1)};
            for (size_t c = 0; c < corners.size(); ++c) {
                addThickLine(lines, corners[c], corners[(c + 1) % corners.size()], 0.012f, glm::vec3(0.6f));
            }
            tileFrame = glm::ortho(1000.0f, 1001.0f, 0.0f, 1.0f, -1.0f, 1.0f);
        }

        std::unique_ptr<Touchscreen> touchscreen;
        std::optional<uint32_t> touchTarget;   // the screen it's laid over
        if (kms) {
            auto found = std::find(names.begin(), names.end(), kTouchScreen);
            if (found != names.end()) {
                touchscreen = Touchscreen::open(kTouchDevice);
                touchTarget = uint32_t(found - names.begin());
                if (touchscreen) {
                    std::printf("%s: touch from %s\n", kTouchScreen, touchscreen->path().c_str());
                } else {
                    std::printf("%s: no touchscreen (no input device named \"%s\")\n", kTouchScreen, kTouchDevice);
                }
            }
        }
        std::set<int> touching;       // ids down last frame, to report touches starting and ending
        // Where the left button went down, while it's held: on the TOP tile, on
        // the TOP panel in the big view, or elsewhere (ignored)
        enum class MouseSource { None, Tile, BigView, Ignored };
        MouseSource mouseSource = MouseSource::None;
        glm::vec2 mouseAt(0.0f);   // the mouse's touch, in TOP panel pixels

        // Reading Wi-Fi QR codes for the menu, with the camera. Made before the
        // eye tracker, which may feed it frames, so it outlives the tracker.
#ifdef CUBE_CAMERA
        std::unique_ptr<QrScanner> qrScanner;
        if (!identify) qrScanner = std::make_unique<QrScanner>(cameraIndex);
#endif

        // Following the viewer's eyes with the camera, on the cube (not in a
        // desktop window: the PC has no camera on the cube)
#if defined(CUBE_CAMERA) && defined(CUBE_FACE_DETECTION)
        std::unique_ptr<EyeTracker> tracker;
        if (kms && track && !identify) {
            try {
                tracker = std::make_unique<EyeTracker>(
                    cameraIndex, std::filesystem::path(argv[0]).parent_path() / "models" / "blaze_face_short_range.tflite",
                    CameraMount{cameraFov, cameraRoll});
            } catch (const std::exception& e) {
                std::fprintf(stderr, "not following the viewer: %s\n", e.what());
            }
        }
#else
        (void)track;
        (void)cameraFov;
        (void)cameraRoll;
#endif
#if defined(CUBE_CAMERA) && defined(CUBE_FACE_DETECTION)
        // While the tracker has the camera, the QR scanner reads its frames
        if (tracker && qrScanner) {
            qrScanner->useOfferedFrames();
            tracker->setFrameListener([scanner = qrScanner.get()](const Camera::Frame& frame) { scanner->offer(frame); });
        }
#endif

        // The renderer keeps the model on the GPU, so changing the model makes a new one
        auto makeRenderer = [&] {
            renderer.reset();
            renderer = kms ? std::make_unique<Renderer>(targets, model, walls, lines, shaderDir)
                           : std::make_unique<Renderer>(window->handle(), model, walls, lines, shaderDir);
            if (font) renderer->setFont(font->atlasWidth(), font->atlasHeight(), font->atlas());
        };
        makeRenderer();
        if (kms) {
            std::printf("Ctrl+C to quit\n");
        } else if (!identify) {
            std::printf("right-drag to move the eye; left-click the TOP panel (in the big view or its tile) to touch it; V shows the scene underneath\n");
        }

        // Fit the model inside the cube (0, 0, 0)..(-1, -1, 1), standing on its
        // floor. It turns about the cube's vertical axis, so its footprint's
        // diagonal has to fit, not just its width.
        auto fit = [](const AnimatedModel& m) {
            glm::vec3 extent = m.boundsMax - m.boundsMin;
            float footprint = glm::length(glm::vec2(extent.x, extent.z));
            float scale = 0.9f / glm::max(glm::max(extent.y, footprint), 1e-6f);
            glm::vec3 center = (m.boundsMin + m.boundsMax) * 0.5f;
            return glm::scale(glm::mat4(1.0f), glm::vec3(scale)) *
                   glm::translate(glm::mat4(1.0f), -glm::vec3(center.x, m.boundsMin.y, center.z));
        };
        glm::mat4 fitted = fit(model);
        constexpr float kTurnSpeed = glm::radians(20.0f);   // per second: one turn in 18 s

        // The pull-down menu on the TOP panel: touched on the cube, clicked in the window
        std::optional<PullDownMenu> menu;
        if (!identify && (window || (touchscreen && touchTarget))) {
            menu.emplace(window ? glm::vec2(kPanelPixels) : glm::vec2(renderer->size(*touchTarget)));
            if (font) menu->setFont(&*font);
        }
        bool followViewer = true;                  // the menu's EYE TRACKING: off holds the eye still
        [[maybe_unused]] bool following = false;   // the camera sees the viewer
        std::optional<glm::vec3> heldEye;          // the last eye the camera saw

        // Its pages: the main one, then lists of the models and of the animations
        enum class Page { Main, Models, Animations, Wifi, WifiQr, WifiName, WifiPassword, WifiJoin, Screens };
        Page page = Page::Main;
        size_t pageStart = 0;            // first entry shown on a list page
        constexpr size_t kPerPage = 5;   // entries per list page, with MORE and BACK below them
        bool modelChanged = false;       // this frame was laid out for the old model
        auto loadModel = [&](size_t index) {
            try {
                AnimatedModel loaded = AnimatedModel::load(modelFiles[index].string());
                renderer.reset();   // let go of the old model's buffers before replacing it
                model = std::move(loaded);
                modelIndex = index;
                animation = 0;
                model.selectAnimation(animation);
                fitted = fit(model);
                std::printf("model %s\n", modelFiles[modelIndex].string().c_str());
            } catch (const std::exception& e) {
                std::fprintf(stderr, "can't load %s: %s\n", modelFiles[index].string().c_str(), e.what());
            }
            if (!renderer) makeRenderer();
            modelChanged = true;
        };
        // An animation's name without the armature in front ("Armature|idle" -> "IDLE")
        auto animationLabel = [&](size_t index) {
            std::string name = model.animationNames()[index];
            size_t bar = name.rfind('|');
            if (bar != std::string::npos && bar + 1 < name.size()) name = name.substr(bar + 1);
            return drawable(name);
        };
        // Wi-Fi: networks found, one picked to join, and the keyboard for its
        // password (or for the name of one that doesn't announce itself)
        Wifi wifi;
        std::string joinSsid;
        bool joinHidden = false;
        Keyboard keyboard;
        auto joinNetwork = [&](const std::string& ssid, const std::string& password) {
            std::printf("wifi: joining %s\n", ssid.c_str());
            wifi.connect(ssid, password, joinHidden);
            page = Page::WifiJoin;
        };
        // nmcli's complaint, short enough for one row
        auto wifiProblem = [&](const std::string& message) -> std::string {
            if (message.find("Secrets were required") != std::string::npos) return "Wrong password?";
            if (message.find("No network with SSID") != std::string::npos) return "Network not found";
            if (message.find("Not authorized") != std::string::npos ||
                message.find("Insufficient privileges") != std::string::npos) {
                return "Not allowed: needs the polkit rule";
            }
            return printable(message.size() > 40 ? message.substr(0, 37) + "..." : message);
        };

        [[maybe_unused]] bool qrNotWifi = false;   // the last QR code read wasn't a Wi-Fi one
#ifdef CUBE_CAMERA
        QrScanner::Preview qrPreview;   // what the camera sees, shown while scanning
#endif

        // SCREENS: which screen shows LEFT and RIGHT, and how each panel is
        // turned, changed while it runs (for this run only: each change prints
        // the options that make it stick)
        auto screenOf = [&](Show face) -> std::optional<size_t> {
            auto found = std::find(shows.begin(), shows.end(), face);
            if (found == shows.end()) return std::nullopt;
            return size_t(found - shows.begin());
        };
        auto printScreens = [&] {
            std::string options;
            for (Show face : {Show::FaceX, Show::FaceZ, Show::FaceY}) {
                if (auto i = screenOf(face)) {
                    std::string option = face == Show::FaceX ? "--left" : face == Show::FaceZ ? "--right" : "--top";
                    options += " " + option + " " + names[*i];
                }
            }
            for (Show face : {Show::FaceX, Show::FaceZ, Show::FaceY}) {
                if (auto i = screenOf(face)) options += " --rotate " + names[*i] + "=" + std::to_string(turns[*i]);
            }
            std::printf("screens:%s\n", options.c_str());
        };
        auto turnScreen = [&](Show face) {
            if (auto i = screenOf(face)) {
                turns[*i] = (turns[*i] + 90) % 360;
                rotations[*i] = clipRotation(turns[*i]);
                printScreens();
            }
        };
        // The panels stay where they are, so each keeps its turn: it goes with its face
        auto swapSides = [&] {
            std::optional<size_t> left = screenOf(Show::FaceX), right = screenOf(Show::FaceZ);
            if (left && right) {
                std::swap(shows[*left], shows[*right]);
                std::swap(turns[*left], turns[*right]);
                std::swap(rotations[*left], rotations[*right]);
            } else if (left) {
                shows[*left] = Show::FaceZ;
            } else if (right) {
                shows[*right] = Show::FaceX;
            }
            printScreens();
        };
        auto turnLabel = [&](Show face) {
            std::optional<size_t> i = screenOf(face);
            return "TURN " + std::string(showName(face)) + " (" + std::to_string(i ? turns[*i] : 0) + ")";
        };

        std::vector<std::function<void()>> actions;   // what each item does
        auto menuItems = [&] {
            std::vector<PullDownMenu::Item> items;
            actions.clear();
            auto add = [&](std::string label, std::function<void()> action, bool selected = false) {
                items.emplace_back(std::move(label), selected);
                actions.push_back(std::move(action));
            };
            auto addLabel = [&](std::string label, float textHeight = 20.0f) {
                PullDownMenu::Item item(std::move(label));
                item.style = PullDownMenu::Item::Style::Label;
                item.textHeight = textHeight;
                items.push_back(std::move(item));
                actions.push_back([] {});
            };
            // A page of `count` entries, `perPage` at a time, with MORE (when
            // there are more) and BACK
            auto list = [&](size_t count, size_t selected, auto label, auto pick, size_t perPage) {
                if (pageStart >= count) pageStart = 0;
                size_t end = std::min(pageStart + perPage, count);
                for (size_t i = pageStart; i < end; ++i) {
                    add(label(i), [=] { pick(i); }, i == selected);
                }
                if (count > perPage) {
                    add("MORE", [&, end, count] { pageStart = end < count ? end : 0; });
                }
                add("BACK", [&] { page = Page::Main; });
            };
            size_t animationCount = model.animationNames().size();
            switch (page) {
            case Page::Main:
                add(drawable("MODEL " + modelFiles[modelIndex].stem().string()), [&] {
                    page = Page::Models;
                    pageStart = modelIndex / kPerPage * kPerPage;
                });
                if (animationCount == 0) {
                    add("NO ANIMATIONS", [] {});
                } else {
                    add("ANIMATION " + animationLabel(animation), [&] {
                        page = Page::Animations;
                        pageStart = animation / kPerPage * kPerPage;
                    });
                }
                add("WI-FI", [&] {
                    page = Page::Wifi;
                    pageStart = 0;
                    wifi.scan(true);
                });
#if defined(CUBE_CAMERA) && defined(CUBE_FACE_DETECTION)
                if (tracker) {
                    add(followViewer ? "EYE TRACKING ON" : "EYE TRACKING OFF", [&] {
                        followViewer = !followViewer;
                        following = false;
                        std::printf("eye tracking %s\n", followViewer ? "on" : "off");
                    });
                }
#endif
                if (screenOf(Show::FaceX) || screenOf(Show::FaceZ)) add("SCREENS", [&] { page = Page::Screens; });
                add("CLOSE", [&] { menu->close(); });
                items.push_back(kms ? PullDownMenu::Item::confirmed("SHUT DOWN", "TAP AGAIN TO SHUT DOWN")
                                    : PullDownMenu::Item::confirmed("QUIT", "TAP AGAIN TO QUIT"));
                actions.push_back([&] {
                    powerOff = kms;
                    quit = 1;
                });
                break;
            case Page::Models:
                list(modelFiles.size(), modelIndex,
                     [&](size_t i) { return drawable(modelFiles[i].stem().string()); },
                     [&](size_t i) {
                         if (i != modelIndex) loadModel(i);
                         page = Page::Main;
                     },
                     kPerPage);
                break;
            case Page::Animations:
                list(animationCount, animation, animationLabel, [&](size_t i) {
                    animation = i;
                    model.selectAnimation(animation);
                    std::printf("animation %zu: %s\n", animation, model.animationNames()[animation].c_str());
                    page = Page::Main;
                }, kPerPage);
                break;
            case Page::Wifi: {
                // Networks around, strongest first; the one joined now lit
                std::vector<Wifi::Network> networks = wifi.networks();
                if (wifi.busy()) {
                    addLabel("Looking for networks...");
                } else if (!wifi.ok()) {
                    addLabel(wifiProblem(wifi.message()));
                } else {
                    add("SCAN AGAIN", [&] { wifi.scan(true); });
                }
                size_t perPage = 3;   // with the line above and MORE, OTHER NETWORK and BACK below, 7 rows
#ifdef CUBE_CAMERA
                if (qrScanner) {
                    add("SCAN QR CODE", [&] {
                        qrNotWifi = false;
                        page = Page::WifiQr;
                    });
                    perPage = 2;
                }
#endif
                size_t active = networks.size();
                for (size_t i = 0; i < networks.size(); ++i) {
                    if (networks[i].active) active = i;
                }
                list(networks.size(), active,
                     [&](size_t i) { return printable(networks[i].ssid) + (networks[i].secure ? "" : " (open)"); },
                     [&, networks](size_t i) {
                         joinSsid = networks[i].ssid;
                         joinHidden = false;
                         if (networks[i].secure) {
                             keyboard.reset();
                             page = Page::WifiPassword;
                         } else {
                             joinNetwork(joinSsid, "");
                         }
                     },
                     perPage);
                items.insert(items.end() - 1, PullDownMenu::Item("OTHER NETWORK"));
                actions.insert(actions.end() - 1, [&] {
                    keyboard.reset("", 32);
                    page = Page::WifiName;
                });
                break;
            }
            case Page::WifiQr: {
                // Laid out by hand around what the camera sees, which is as
                // big as the diamond allows. The camera sits at the corner the
                // three panels share.
                auto place = [&](PullDownMenu::Item item, glm::vec4 rect, std::function<void()> action = [] {}) {
                    item.rect = rect;
                    items.push_back(std::move(item));
                    actions.push_back(std::move(action));
                };
                PullDownMenu::Item title("Hold a Wi-Fi QR code up to the camera");
                title.style = PullDownMenu::Item::Style::Label;
                title.textHeight = 20.0f;
                place(title, {-190.0f, 245.0f, 190.0f, 285.0f});
#ifdef CUBE_CAMERA
                PullDownMenu::Item picture;
                picture.style = PullDownMenu::Item::Style::Picture;
                picture.pictureSize = glm::vec2(qrPreview.size);
                picture.outlines = qrPreview.codes;
                place(picture, {-240.0f, -125.0f, 240.0f, 235.0f});
#endif
                std::string status = "Looking...";
#ifdef CUBE_CAMERA
                if (qrScanner && !qrScanner->problem().empty()) {
                    status = "Camera: " + printable(qrScanner->problem());
                } else if (qrScanner && qrScanner->sawCode()) {
                    status = "Found a code, hold it steady";
                } else if (qrNotWifi) {
                    status = "That code isn't a Wi-Fi one";
                }
#endif
                PullDownMenu::Item statusLabel(status);
                statusLabel.style = PullDownMenu::Item::Style::Label;
                statusLabel.textHeight = 20.0f;
                place(statusLabel, {-280.0f, -185.0f, 280.0f, -135.0f});
                place(PullDownMenu::Item("BACK"), {-200.0f, -275.0f, 200.0f, -205.0f}, [&] { page = Page::Wifi; });
                break;
            }
            case Page::WifiName:
                keyboard.setMasked(false);
                keyboard.addItems(
                    items, actions, "Name of the network", "CANCEL", [&] { page = Page::Wifi; }, "NEXT",
                    [&] {
                        joinSsid = keyboard.text();
                        joinHidden = true;
                        keyboard.reset();
                        page = Page::WifiPassword;
                    },
                    1);
                break;
            case Page::WifiPassword:
                // WPA passwords are 8 to 63 characters; hidden but for the one just typed
                keyboard.setMasked(true);
                keyboard.addItems(
                    items, actions, "Password for " + printable(joinSsid), "CANCEL", [&] { page = Page::Wifi; },
                    "CONNECT", [&] { joinNetwork(joinSsid, keyboard.text()); }, 8);
                break;
            case Page::Screens: {
                std::string wiring;
                for (Show face : {Show::FaceX, Show::FaceZ}) {
                    std::optional<size_t> i = screenOf(face);
                    if (!wiring.empty()) wiring += "   ";
                    wiring += std::string(showName(face)) + " " + (i ? printable(names[*i]) : std::string("-"));
                }
                addLabel(wiring);
                add("SWAP LEFT AND RIGHT", swapSides);
                for (Show face : {Show::FaceX, Show::FaceZ, Show::FaceY}) {
                    if (screenOf(face)) add(turnLabel(face), [&, face] { turnScreen(face); });
                }
                add("BACK", [&] { page = Page::Main; });
                break;
            }
            case Page::WifiJoin:
                if (wifi.busy()) {
                    addLabel("Joining " + printable(joinSsid) + "...", 22.0f);
                } else if (wifi.ok()) {
                    addLabel("Joined " + printable(joinSsid), 22.0f);
                    add("DONE", [&] { page = Page::Main; });
                } else {
                    addLabel("Couldn't join " + printable(joinSsid), 22.0f);
                    addLabel(wifiProblem(wifi.message()));
                    add("TRY AGAIN", [&] { page = Page::WifiPassword; });
                    add("BACK", [&] {
                        page = Page::Wifi;
                        wifi.scan(true);
                    });
                }
                break;
            }
            return items;
        };
        PullDownMenu::Drawing menuDrawing;
        // On the SCREENS page each side panel says which face it is, like --identify
        std::vector<std::vector<Renderer::LineVertex>> screenLabels(shows.size());
        const std::vector<Renderer::LineVertex> labelBackground = [] {
            const glm::vec3 color(0.06f);
            return std::vector<Renderer::LineVertex>{{{0, 0, 0}, color},   {{60, 0, 0}, color}, {{60, 60, 0}, color},
                                                     {{0, 0, 0}, color},   {{60, 60, 0}, color}, {{0, 60, 0}, color}};
        }();

        // The big view shows the cube as it looks: only what's on the panels,
        // inside the outline of its body. V in the window shows the scene
        // underneath instead (the model, walls and panel outlines).
        bool realistic = true;
        std::vector<Renderer::LineVertex> bodyEdges;   // the cube's outside edges by the panels
        {
            const glm::vec3 color(0.28f);
            const glm::vec3 o(0, 0, 0), x(-1, 0, 0), y(0, -1, 0), z(0, 0, 1);
            for (auto [a, b] : std::array<std::pair<glm::vec3, glm::vec3>, 9>{{
                     {o, x}, {o, y}, {o, z},            // shared by two panels
                     {x, x + z}, {x + z, z},            // the top's far edges
                     {z, z + y}, {z + y, y},            // the left's
                     {y, y + x}, {y + x, x}}}) {        // the right's
                bodyEdges.push_back({a, color});
                bodyEdges.push_back({b, color});
            }
        }

        using Clock = std::chrono::steady_clock;
        std::vector<glm::mat4> bones;
        std::vector<Renderer::View> views;
        double time = 0.0;
        float eyeAzimuth = kEyeAzimuth;
        float eyeElevation = kEyeElevation;
        Clock::time_point start = Clock::now();
        Clock::time_point last = start;
        while (!quit && !(window && window->shouldClose())) {
            if (window) {
                window->pollEvents();
                // Dragging with the right button moves the eye: the scene follows
                // the mouse, so dragging right swings the eye left
                for (int key : window->takeKeyPresses()) {
                    if (key == 'V') {
                        realistic = !realistic;
                        std::printf("big view: %s\n", realistic ? "the cube as it looks" : "the scene underneath");
                    }
                }
                glm::vec2 drag = window->takeRightDrag();
                constexpr float kRadiansPerPixel = glm::radians(0.3f);
                eyeAzimuth = glm::clamp(eyeAzimuth - drag.x * kRadiansPerPixel, kEyeLimit,
                                        glm::radians(90.0f) - kEyeLimit);
                eyeElevation = glm::clamp(eyeElevation + drag.y * kRadiansPerPixel, kEyeLimit,
                                          glm::radians(90.0f) - kEyeLimit);
            }
            Clock::time_point now = Clock::now();
            time += std::chrono::duration<double>(now - last).count();
            last = now;
            double seconds = std::chrono::duration<double>(now - start).count();
            model.evaluate(time, bones);

            // Turned from facing +z (the usual FBX front) to facing the viewer at
            // the shared corner, then spinning
            glm::mat4 modelToCube =
                glm::translate(glm::mat4(1.0f), glm::vec3(-0.5f, -1.0f, 0.5f)) *
                glm::rotate(glm::mat4(1.0f), glm::radians(135.0f) + kTurnSpeed * float(time),
                            glm::vec3(0.0f, 1.0f, 0.0f)) *
                fitted;

            // The viewer's eye while the camera sees one, then where it was last
            // seen; the still one until then, or with tracking turned off
#if defined(CUBE_CAMERA) && defined(CUBE_FACE_DETECTION)
            std::optional<glm::vec3> tracked = tracker && followViewer ? tracker->eye() : std::nullopt;
            if (tracked) heldEye = inFrontOfPanels(*tracked);
            if (tracker && followViewer && tracked.has_value() != following) {
                following = tracked.has_value();
                std::printf(following ? "following the viewer\n" : "lost the viewer, holding the last eye position\n");
            }
#endif
            glm::vec3 eye = followViewer && heldEye ? *heldEye : eyeAt(eyeAzimuth, eyeElevation);
            Scene scene = sceneFrom(eye);
            std::vector<Renderer::Overlay> overlays;
            // In the window, each panel's tile is turned as its screen is on the cube
            auto mounted = [&](Show face) { return window ? clipRotation(mountedTurn(face)) : glm::mat4(1.0f); };
            views.clear();
            for (uint32_t i = 0; i < shows.size(); ++i) {
                glm::uvec2 size = renderer->size(i);
                glm::ivec4 full(0, 0, int(size.x), int(size.y));
                std::array<glm::ivec4, 4> tiles = window ? windowTiles(size) : overviewTiles(size);
                if (identify) {
                    if (shows[i] == Show::Overview) {
                        views.push_back({labels[i][0], modelToCube, tiles[0], true, i, false});
                        views.push_back({mounted(Show::FaceX) * labels[i][1], modelToCube, tiles[1], true, i, false});
                        views.push_back({mounted(Show::FaceZ) * labels[i][2], modelToCube, tiles[2], true, i, false});
                        views.push_back({mounted(Show::FaceY) * labels[i][3], modelToCube, tiles[3], true, i, false});
                    } else {
                        views.push_back({labels[i][0], modelToCube, full, true, i, false});
                    }
                    continue;
                }
                switch (shows[i]) {
                case Show::FaceX: views.push_back({scene.faces.x, modelToCube, full, false, i}); break;
                case Show::FaceY: views.push_back({scene.faces.y, modelToCube, full, false, i}); break;
                case Show::FaceZ: views.push_back({scene.faces.z, modelToCube, full, false, i}); break;
                case Show::Overview: {
                    if (realistic) {
                        // The eye sees each panel's picture as the scene behind its glass
                        PanelCorners panels = panelCorners();
                        for (const auto& corners : {panels.x, panels.y, panels.z}) {
                            Renderer::View view{scene.assembled, modelToCube, tiles[0], false, i};
                            view.clip = throughPanel(eye, corners);
                            views.push_back(view);
                        }
                        Renderer::Overlay body;
                        body.target = i;
                        body.rect = tiles[0];
                        body.toClip = rotations[i] * scene.assembled;
                        body.lines = bodyEdges;
                        overlays.push_back(body);
                    } else {
                        views.push_back({scene.assembled, modelToCube, tiles[0], true, i});
                    }
                    views.push_back({mounted(Show::FaceX) * scene.faces.x, modelToCube, tiles[1], false, i});
                    views.push_back({mounted(Show::FaceZ) * scene.faces.z, modelToCube, tiles[2], false, i});
                    views.push_back({mounted(Show::FaceY) * scene.faces.y, modelToCube, tiles[3], false, i});
                    for (const glm::ivec4& tile : tiles) views.push_back({tileFrame, modelToCube, tile, true, i, false});
                    break;
                }
                }
            }
            for (Renderer::View& view : views) view.viewProj = rotations[view.target] * view.viewProj;
            if (menu && page == Page::Screens && menu->visible()) {
                for (uint32_t i = 0; i < shows.size(); ++i) {
                    if (shows[i] != Show::FaceX && shows[i] != Show::FaceZ) continue;
                    screenLabels[i].clear();
                    glm::mat4 patch = addLabel(screenLabels[i], 0, shows[i], names[i]);
                    Renderer::Overlay label;
                    label.target = i;
                    label.toClip = rotations[i] * patch;   // turned like the panel's picture
                    label.triangles = labelBackground;
                    label.lines = screenLabels[i];
                    overlays.push_back(label);
                }
            }

            // Touches on the TOP panel, in its own pixels (not turned with the
            // picture): from its touchscreen on the cube, or from the left
            // mouse button pressed on its tile in the window
            std::vector<PullDownMenu::Touch> panelTouches;
            if (touchscreen && !touchscreen->poll()) {
                std::printf("touchscreen gone\n");
                touchscreen.reset();
            }
            if (touchscreen) {
                glm::vec2 size(renderer->size(*touchTarget));
                for (const Touchscreen::Touch& touch : touchscreen->touches()) {
                    panelTouches.push_back({touch.id, touch.point * (size - 1.0f)});
                }
            }
            // In the window the left button touches the TOP panel: pressed on its
            // tile, or on the panel in the big view (cast onto its glass)
            glm::ivec4 topTile(0), bigView(0);
            glm::mat4 bigViewProj = rotations[0] * scene.assembled;
            if (window && !identify) {
                std::array<glm::ivec4, 4> tiles = windowTiles(renderer->size(0));
                bigView = tiles[0];
                topTile = tiles[3];
                glm::vec2 cursor = window->cursor();
                auto inside = [](glm::vec2 at) {
                    return at.x >= 0.0f && at.y >= 0.0f && at.x < kPanelPixels && at.y < kPanelPixels;
                };
                std::optional<glm::vec2> onTile, onBig;
                glm::vec2 tileAt = (cursor - glm::vec2(topTile.x, topTile.y)) / float(topTile.z) * kPanelPixels;
                if (inside(tileAt)) onTile = tileAt;
                // The cursor's ray through the big view, in the panel's pixels: z
                // is the height above the glass, so the ray meets it at z = 0
                glm::vec2 inBig = (cursor - glm::vec2(bigView.x, bigView.y)) / glm::vec2(bigView.z, bigView.w);
                if (inBig.x >= 0.0f && inBig.y >= 0.0f && inBig.x < 1.0f && inBig.y < 1.0f) {
                    glm::vec2 ndc(inBig.x * 2.0f - 1.0f, 1.0f - inBig.y * 2.0f);
                    glm::mat4 clipToPanel = glm::inverse(bigViewProj * topPanelToWorld(glm::vec2(kPanelPixels)));
                    glm::vec4 a = clipToPanel * glm::vec4(ndc, 0.0f, 1.0f);
                    glm::vec4 b = clipToPanel * glm::vec4(ndc, 0.5f, 1.0f);
                    glm::vec3 pa = glm::vec3(a) / a.w, pb = glm::vec3(b) / b.w;
                    if (std::abs(pa.z - pb.z) > 1e-6f) {
                        glm::vec3 hit = glm::mix(pa, pb, pa.z / (pa.z - pb.z));
                        onBig = glm::vec2(hit);
                    }
                }
                if (!window->leftDown()) {
                    mouseSource = MouseSource::None;
                } else if (mouseSource == MouseSource::None) {
                    // Only a press on the panel touches; elsewhere it's ignored
                    if (onTile) {
                        mouseSource = MouseSource::Tile;
                    } else if (onBig && inside(*onBig)) {
                        mouseSource = MouseSource::BigView;
                    } else {
                        mouseSource = MouseSource::Ignored;
                    }
                }
                // Held, it follows the cursor (pinned to the panel's edge) on
                // whichever view it went down on
                std::optional<glm::vec2> at = mouseSource == MouseSource::Tile ? std::optional(tileAt)
                                              : mouseSource == MouseSource::BigView ? onBig : std::nullopt;
                if (at) mouseAt = glm::clamp(*at, glm::vec2(0.0f), glm::vec2(kPanelPixels - 1.0f));
                if (mouseSource == MouseSource::Tile || mouseSource == MouseSource::BigView) {
                    panelTouches.push_back({0, mouseAt});
                }
            }
            std::set<int> down;
            for (const PullDownMenu::Touch& touch : panelTouches) {
                down.insert(touch.id);
                if (!touching.count(touch.id)) std::printf("touch %d at %.0f, %.0f\n", touch.id, touch.at.x, touch.at.y);
            }
            for (int id : touching) {
                if (!down.count(id)) std::printf("touch %d lifted\n", id);
            }
            touching = std::move(down);

            if (menu) {
#ifdef CUBE_CAMERA
                // The camera reads QR codes only while their page is showing
                if (qrScanner) {
                    qrScanner->setActive(page == Page::WifiQr && menu->visible());
                    if (qrScanner->preview(qrPreview) && qrPreview.size.x > 0) {
                        renderer->setPicture(qrPreview.size.x, qrPreview.size.y, qrPreview.rgba);
                    }
                    if (std::optional<std::string> text = qrScanner->take()) {
                        if (std::optional<WifiQr> code = parseWifiQr(*text)) {
                            std::printf("wifi: QR code for %s\n", code->ssid.c_str());
                            joinSsid = code->ssid;
                            joinHidden = code->hidden;
                            keyboard.reset(code->password);   // for TRY AGAIN
                            joinNetwork(joinSsid, code->password);
                        } else {
                            qrNotWifi = true;
                        }
                    }
                }
#endif
                std::vector<PullDownMenu::Item> items = menuItems();
                if (std::optional<size_t> picked = menu->update(panelTouches, items, seconds)) {
                    actions[*picked]();
                    if (modelChanged) {
                        modelChanged = false;
                        continue;   // this frame was laid out for the old model
                    }
                    items = menuItems();
                }
                if (!menu->visible()) {
                    page = Page::Main;   // it opens on the main page
                    // laid out for the TOP panel turned as by default; turned as it is now
                    if (std::optional<size_t> top = screenOf(Show::FaceY); top && kms) {
                        menu->setTurn(turns[*top] - mountedTurn(Show::FaceY));
                    }
                }
                menuDrawing.clear();
                menu->draw(items, menuDrawing);
                for (const PullDownMenu::Touch& touch : panelTouches) {
                    addRing(menuDrawing.lines, touch.at, kTouchRing, glm::vec3(1.0f, 0.85f, 0.2f));
                }
                Renderer::Overlay overlay;
                overlay.target = window ? 0 : *touchTarget;
                overlay.triangles = menuDrawing.triangles;
                overlay.lines = menuDrawing.lines;
                overlay.text = menuDrawing.text;
                overlay.picture = menuDrawing.picture;
                if (window) {
                    overlay.rect = topTile;
                    overlay.space = glm::vec2(kPanelPixels);
                    overlays.push_back(overlay);
                    // and on the TOP panel's glass in the big view
                    overlay.rect = bigView;
                    overlay.toClip = bigViewProj * topPanelToWorld(glm::vec2(kPanelPixels));
                    // clipped to the panel, as its screen clips it
                    overlay.clip = {glm::vec4(1, 0, 0, 0), glm::vec4(0, 1, 0, 0),
                                    glm::vec4(-1, 0, 0, kPanelPixels), glm::vec4(0, -1, 0, kPanelPixels)};
                }
                overlays.push_back(overlay);
            }
            renderer->drawFrame(views, bones, overlays);
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }

    // After everything above has let go of the screens
    if (powerOff) {
        std::printf("shutting down\n");
        if (std::system("systemctl poweroff") != 0) {
            std::fprintf(stderr, "couldn't shut down: systemctl poweroff was refused (it works from the Pi's "
                                 "own console; over SSH it needs permission)\n");
            return 1;
        }
    }
    return 0;
}

