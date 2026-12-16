#pragma once

#include "render/vulkan.hpp"

class Font;

#include <glm/glm.hpp>

#include <array>
#include <optional>
#include <string>
#include <vector>

/**
 * @brief a menu pulled down over a square touch panel that's viewed along its
 * diagonal, as the cube's TOP panel is: the viewer sees it as a diamond, with
 * the corner the three panels share nearest them.
 *
 * Everything is in the panel's own pixels (x right, y down, as touches and
 * scanout have them). The viewer's "up" runs from the panel's centre toward
 * its bottom-left corner (0, h), the far corner; their "right" toward (0, 0).
 * Dragging from that far corner toward (w, 0) pulls the menu down: its lower
 * edge follows the finger, and on release it snaps open (past halfway, or
 * flicked) or closed. Drawn level for the viewer, so its edges run across the
 * panel's diagonal.
 *
 * Open, it fills the panel. A tap on an item picks it (leaving the menu open,
 * unless the item needed confirming), and dragging it back up closes it. Items marked `confirm` need a second tap within
 * 3 s, showing `confirmLabel` in between.
 */
class PullDownMenu {
public:
    struct Item {
        enum class Style {
            Button,   // tapped to pick it
            Label,    // text only, not tappable
            Field,    // text in a sunken box (typed text), not tappable
            Picture,  // the overlay picture (Renderer::setPicture) fit in its rect, not tappable
        };

        std::string label;          // in the stroke font (printable ASCII)
        bool confirm = false;
        std::string confirmLabel;
        bool selected = false;      // the one in use (or a key held on), shown lit
        Style style = Style::Button;
        // Where it goes, (x0, y0, x1, y1) from the panel's centre, x to the
        // viewer's right and y up, in pixels of a 720 px panel, when the menu
        // is fully open. None: stacked under the ones before it.
        std::optional<glm::vec4> rect;
        float textHeight = 0.0f;    // of capitals; 0 for the usual
        // Picture: its size (for its shape), and shapes outlined over it, by
        // their corners 0..1 across it (y down)
        glm::vec2 pictureSize{0.0f};
        std::vector<std::array<glm::vec2, 4>> outlines;

        Item() = default;
        explicit Item(std::string text, bool lit = false) : label(std::move(text)), selected(lit) {}
        /// one that needs a second tap, showing `ask` in between
        static Item confirmed(std::string text, std::string ask) {
            Item item(std::move(text));
            item.confirm = true;
            item.confirmLabel = std::move(ask);
            return item;
        }
    };

    struct Touch {
        int id;
        glm::vec2 at;   // panel pixels
    };

    explicit PullDownMenu(glm::vec2 panelSize);

    /// Takes this frame's touches; returns the index of an item picked
    std::optional<size_t> update(const std::vector<Touch>& touches, const std::vector<Item>& items, double now);

    /// what the menu draws, in panel pixels, for a Renderer::Overlay
    struct Drawing {
        std::vector<Renderer::LineVertex> triangles, lines;
        std::vector<Renderer::TextVertex> text;      // with a font (else its words are lines)
        std::vector<Renderer::TextVertex> picture;   // Picture items
        void clear() {
            triangles.clear();
            lines.clear();
            text.clear();
            picture.clear();
        }
    };

    /// Appends the menu's shapes to `out`; nothing while it's closed
    void draw(const std::vector<Item>& items, Drawing& out) const;

    /// the font to write with (it must outlive the menu); null: the stroke font
    void setFont(const Font* font) { font_ = font; }

    /// the panel's picture turned `degrees` counter-clockwise (a multiple of
    /// 90) from how the menu was laid out, so it turns with it (pulled from
    /// the corner across from the one the panels share). Only while it's closed.
    void setTurn(int degrees);

    bool visible() const;
    /// slides it shut
    void close();

private:
    const Font* font_ = nullptr;
    glm::vec2 size_;
    glm::vec2 center_;
    glm::vec2 right_;   // the viewer's right and up, in panel pixels
    glm::vec2 up_;
    float top_;         // the far corner, along `up_` from the centre
    float openEdge_;    // where the menu's lower edge rests when open: the near corner, so it fills the panel

    float edge_;        // the menu's lower edge now, along `up_` (top_ = closed)
    float target_;      // where it's heading when not held
    double lastTime_ = 0.0;

    // The finger being followed, if any
    std::optional<int> finger_;
    bool dragging_ = false;
    bool onMenu_ = false;            // went down on the menu (else below it)
    float grab_ = 0.0f;              // edge minus finger, along up_
    glm::vec2 downAt_{0.0f};
    float lastV_ = 0.0f;
    double lastFingerTime_ = 0.0;
    float velocity_ = 0.0f;          // of the finger along up_, pixels per second
    std::optional<size_t> pressed_;  // item under a finger that hasn't moved

    std::optional<size_t> confirming_;
    double confirmUntil_ = 0.0;

    glm::vec2 toMenu(glm::vec2 panel) const;   // -> (along right_, along up_) from the centre
    glm::vec2 toPanel(glm::vec2 menu) const;
    /// item rectangles in menu coordinates (x0, y0, x1, y1), for the edge where it is now
    std::vector<glm::vec4> itemRects(const std::vector<Item>& items) const;
    /// the tappable item at a point in menu coordinates
    std::optional<size_t> itemAt(glm::vec2 menu, const std::vector<Item>& items) const;
};
