#include "ui/pull-down-menu.hpp"

#include "render/font.hpp"
#include "render/stroke-text.hpp"

#include <algorithm>
#include <cmath>

namespace {

constexpr float kGrabZone = 320.0f;    // how far from the far corner a pull can start (px, along up)
constexpr float kTapSlop = 14.0f;      // movement before a press becomes a drag (px)
constexpr float kFlick = 600.0f;       // finger speed that opens/closes regardless of position (px/s)
constexpr float kSnapRate = 14.0f;     // how fast it settles, 1/s
constexpr double kConfirmFor = 3.0;    // s

constexpr float kRowHeight = 70.0f;
constexpr float kRowGap = 12.0f;
constexpr float kMaxItemWidth = 440.0f;
constexpr float kSideMargin = 26.0f;   // between an item and the diamond's sides
constexpr float kTextHeight = 26.0f;
constexpr float kTopItem = 295.0f;     // the top of the first item, open (px above the centre, for
                                       // 720 px): the diamond is too narrow above it. 7 rows fit below.

const glm::vec3 kSheet(0.07f, 0.08f, 0.11f);
const glm::vec3 kSheetEdge(0.45f, 0.55f, 0.75f);
const glm::vec3 kItem(0.17f, 0.19f, 0.25f);
const glm::vec3 kItemPressed(0.30f, 0.35f, 0.47f);
const glm::vec3 kItemSelected(0.16f, 0.30f, 0.36f);
const glm::vec3 kField(0.03f, 0.04f, 0.05f);
const glm::vec3 kLabelText(0.62f, 0.68f, 0.78f);
const glm::vec3 kConfirm(0.62f, 0.12f, 0.10f);
const glm::vec3 kText(0.92f, 0.94f, 0.97f);
const glm::vec3 kOutline(0.2f, 1.0f, 0.35f);

void addQuad(std::vector<Renderer::LineVertex>& triangles, const std::array<glm::vec2, 4>& corners,
             glm::vec3 color) {
    for (int i : {0, 1, 2, 0, 2, 3}) triangles.push_back({glm::vec3(corners[size_t(i)], 0.0f), color});
}

} // namespace

PullDownMenu::PullDownMenu(glm::vec2 panelSize)
    : size_(panelSize),
      center_(panelSize * 0.5f),
      right_(glm::normalize(glm::vec2(-1.0f, -1.0f))),
      up_(glm::normalize(glm::vec2(-1.0f, 1.0f))) {
    top_ = glm::dot(glm::vec2(0.0f, panelSize.y) - center_, up_);
    openEdge_ = -top_;   // open, it covers the whole panel
    edge_ = target_ = top_;
}

void PullDownMenu::setTurn(int degrees) {
    if (visible()) return;
    // counter-clockwise as seen, in pixels (y down)
    auto turn = [&](glm::vec2 v) {
        switch (((degrees % 360) + 360) % 360) {
        case 90: return glm::vec2(v.y, -v.x);
        case 180: return -v;
        case 270: return glm::vec2(-v.y, v.x);
        default: return v;
        }
    };
    right_ = turn(glm::normalize(glm::vec2(-1.0f, -1.0f)));
    up_ = turn(glm::normalize(glm::vec2(-1.0f, 1.0f)));
}

bool PullDownMenu::visible() const {
    return edge_ < top_ - 0.5f || (finger_.has_value() && dragging_);
}

glm::vec2 PullDownMenu::toMenu(glm::vec2 panel) const {
    glm::vec2 d = panel - center_;
    return {glm::dot(d, right_), glm::dot(d, up_)};
}

glm::vec2 PullDownMenu::toPanel(glm::vec2 menu) const {
    return center_ + menu.x * right_ + menu.y * up_;
}

std::vector<glm::vec4> PullDownMenu::itemRects(const std::vector<Item>& items) const {
    // Item 0 at the top, the rest below it; they slide with the edge, sitting
    // from kTopItem down when it's fully open. Items placed by hand slide too.
    std::vector<glm::vec4> rects(items.size());
    float scale = size_.x / 720.0f;
    float slide = edge_ - openEdge_;
    float y = slide + kTopItem * scale;
    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i].rect) {
            rects[i] = *items[i].rect * scale + glm::vec4(0.0f, slide, 0.0f, slide);
            continue;
        }
        float y1 = y, y0 = y - kRowHeight;
        // The diamond's half-width at height v is top_ - |v|; the narrower end decides
        float halfAvailable = top_ - std::max(std::abs(y0), std::abs(y1)) - kSideMargin;
        float half = std::clamp(halfAvailable, 60.0f, kMaxItemWidth * 0.5f);
        rects[i] = glm::vec4(-half, y0, half, y1);
        y = y0 - kRowGap;
    }
    return rects;
}

std::optional<size_t> PullDownMenu::itemAt(glm::vec2 menu, const std::vector<Item>& items) const {
    std::vector<glm::vec4> rects = itemRects(items);
    for (size_t i = 0; i < rects.size(); ++i) {
        if (items[i].style != Item::Style::Button) continue;
        const glm::vec4& r = rects[i];
        if (menu.x >= r.x && menu.x <= r.z && menu.y >= r.y && menu.y <= r.w) return i;
    }
    return std::nullopt;
}

void PullDownMenu::close() {
    target_ = top_;
    confirming_.reset();
}

std::optional<size_t> PullDownMenu::update(const std::vector<Touch>& touches, const std::vector<Item>& items,
                                           double now) {
    float dt = lastTime_ > 0.0 ? float(std::min(now - lastTime_, 0.1)) : 0.0f;
    lastTime_ = now;
    if (confirming_ && now > confirmUntil_) confirming_.reset();

    std::optional<size_t> picked;
    const Touch* held = nullptr;
    if (finger_) {
        for (const Touch& t : touches) {
            if (t.id == *finger_) held = &t;
        }
    }

    if (finger_ && held) {
        // Still down: follow it
        glm::vec2 m = toMenu(held->at);
        if (!dragging_ && glm::length(held->at - downAt_) > kTapSlop) {
            dragging_ = true;
            pressed_.reset();
        }
        if (dt > 0.0f) {
            float v = (m.y - lastV_) / float(std::max(now - lastFingerTime_, 1e-3));
            velocity_ = glm::mix(velocity_, v, 0.5f);
        }
        lastV_ = m.y;
        lastFingerTime_ = now;
        if (dragging_ && (onMenu_ || edge_ >= top_ - 0.5f)) {
            edge_ = std::clamp(m.y + grab_, openEdge_ - 30.0f, top_);
            target_ = edge_;
        }
    } else if (finger_) {
        // Lifted
        if (dragging_) {
            bool open;
            if (velocity_ < -kFlick) {
                open = true;              // flicked down
            } else if (velocity_ > kFlick) {
                open = false;             // flicked up
            } else {
                open = edge_ < (top_ + openEdge_) * 0.5f;
            }
            target_ = open ? openEdge_ : top_;
            if (!open) confirming_.reset();
        } else if (onMenu_ && pressed_ && *pressed_ < items.size()) {   // (the items may have changed)
            const Item& item = items[*pressed_];
            if (item.confirm && confirming_ != pressed_) {
                confirming_ = pressed_;
                confirmUntil_ = now + kConfirmFor;
            } else {
                // Stays open, so stepping through models or animations is a
                // tap each; a confirmed item is final, so the menu goes
                picked = pressed_;
                confirming_.reset();
                if (item.confirm) close();
            }
        } else if (!onMenu_ && edge_ < top_ - 0.5f) {
            close();   // a tap below the menu
        }
        finger_.reset();
        dragging_ = false;
        pressed_.reset();
    } else {
        // Nothing followed: a new finger may start something
        for (const Touch& t : touches) {
            glm::vec2 m = toMenu(t.at);
            bool closed = edge_ >= top_ - 0.5f && target_ >= top_ - 0.5f;
            if (closed && m.y < top_ - kGrabZone) continue;   // only the far corner opens it
            finger_ = t.id;
            downAt_ = t.at;
            onMenu_ = !closed && m.y >= edge_;
            grab_ = closed ? top_ - m.y : edge_ - m.y;
            if (closed) grab_ = std::min(grab_, 40.0f);   // the edge starts just above the finger
            lastV_ = m.y;
            lastFingerTime_ = now;
            velocity_ = 0.0f;
            dragging_ = false;
            pressed_ = onMenu_ ? itemAt(m, items) : std::nullopt;
            break;
        }
    }

    // Settle toward the target when not held
    if (!(finger_ && dragging_)) {
        edge_ += (target_ - edge_) * (1.0f - std::exp(-kSnapRate * dt));
        if (std::abs(target_ - edge_) < 0.5f) edge_ = target_;
    }
    return picked;
}

void PullDownMenu::draw(const std::vector<Item>& items, Drawing& out) const {
    std::vector<Renderer::LineVertex>& triangles = out.triangles;
    std::vector<Renderer::LineVertex>& lines = out.lines;
    std::vector<Renderer::TextVertex>& text = out.text;
    // Nothing at all until it's pulled
    if (edge_ >= top_ - 0.5f) return;

    // The sheet: everything above the edge (clipped to the panel by the
    // screen, or by the overlay's clip planes where it's shown in 3D)
    float far = top_ + 10.0f;
    float wide = top_ + 10.0f;
    addQuad(triangles, {toPanel({-wide, edge_}), toPanel({wide, edge_}), toPanel({wide, far}), toPanel({-wide, far})},
            kSheet);
    addThickLine(lines, toPanel({-wide, edge_}), toPanel({wide, edge_}), 3.0f, kSheetEdge);
    // A grip in the middle of the edge
    addThickLine(lines, toPanel({-30.0f, edge_ + 10.0f}), toPanel({30.0f, edge_ + 10.0f}), 4.0f, kSheetEdge);

    std::vector<glm::vec4> rects = itemRects(items);
    for (size_t i = 0; i < items.size(); ++i) {
        const glm::vec4& r = rects[i];
        const Item& item = items[i];
        bool confirming = confirming_ == i;
        if (item.style == Item::Style::Picture) {
            addQuad(triangles, {toPanel({r.x, r.y}), toPanel({r.z, r.y}), toPanel({r.z, r.w}), toPanel({r.x, r.w})},
                    kField);
            if (item.pictureSize.x <= 0.0f || item.pictureSize.y <= 0.0f) continue;
            // As big as fits, its shape kept, centered
            glm::vec2 box(r.z - r.x, r.w - r.y);
            float scale = std::min(box.x / item.pictureSize.x, box.y / item.pictureSize.y);
            glm::vec2 half = item.pictureSize * scale * 0.5f;
            glm::vec2 mid((r.x + r.z) * 0.5f, (r.y + r.w) * 0.5f);
            // 0..1 across the picture (y down) -> panel pixels
            auto at = [&](glm::vec2 uv) { return toPanel(mid + glm::vec2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f) * half); };
            auto vertex = [&](glm::vec2 uv) { return Renderer::TextVertex{glm::vec3(at(uv), 0.0f), uv, glm::vec3(1.0f)}; };
            for (glm::vec2 uv : {glm::vec2(0, 0), glm::vec2(1, 0), glm::vec2(1, 1), glm::vec2(0, 0), glm::vec2(1, 1),
                                 glm::vec2(0, 1)}) {
                out.picture.push_back(vertex(uv));
            }
            for (const std::array<glm::vec2, 4>& corners : item.outlines) {
                for (size_t k = 0; k < corners.size(); ++k) {
                    addThickLine(lines, at(corners[k]), at(corners[(k + 1) % corners.size()]), 3.0f, kOutline);
                }
            }
            continue;
        }
        if (item.style != Item::Style::Label) {
            glm::vec3 fill = item.style == Item::Style::Field  ? kField
                             : confirming                      ? kConfirm
                             : pressed_ == i && !dragging_     ? kItemPressed
                             : item.selected                   ? kItemSelected
                                                               : kItem;
            addQuad(triangles, {toPanel({r.x, r.y}), toPanel({r.z, r.y}), toPanel({r.z, r.w}), toPanel({r.x, r.w})},
                    fill);
        }

        // Text is laid out level in menu coordinates, then turned onto the panel
        const std::string& label = confirming ? item.confirmLabel : item.label;
        float height = (item.textHeight > 0.0f ? item.textHeight : kTextHeight) * (size_.x / 720.0f);
        float inset = std::min(24.0f, (r.z - r.x) * 0.2f);   // keys are small
        glm::vec2 center((r.x + r.z) * 0.5f, (r.y + r.w) * 0.5f);
        glm::vec3 color = item.style == Item::Style::Label ? kLabelText : kText;
        if (font_) {
            size_t first = text.size();
            font_->addText(text, label, center, height, (r.z - r.x) - inset, color);
            for (size_t v = first; v < text.size(); ++v) {
                text[v].position = glm::vec3(toPanel(glm::vec2(text[v].position)), 0.0f);
            }
        } else {
            std::vector<Renderer::LineVertex> strokes;
            addText(strokes, label, center, height, (r.z - r.x) - inset, color);
            for (Renderer::LineVertex& v : strokes) {
                lines.push_back({glm::vec3(toPanel(glm::vec2(v.position)), 0.0f), v.color});
            }
        }
    }
}
