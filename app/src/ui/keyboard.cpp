#include "ui/keyboard.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace {

// Rows from the top, in the menu's frame (pixels of a 720 px panel, from its
// centre, y up), as the diamond allows: its half-width at height y is
// 509 - |y|, so rows near the middle are widest.
constexpr float kDiamond = 509.0f;   // the centre to a corner
constexpr float kMargin = 20.0f;     // from the diamond's sides
constexpr float kKeyHeight = 54.0f;
constexpr float kRowPitch = 60.0f;
constexpr float kKeyGap = 6.0f;
constexpr float kMaxPitch = 72.0f;   // a key's width plus a gap
constexpr float kFirstRowTop = 166.0f;
constexpr float kKeyText = 24.0f;

/// the widest a row reaching from y0 to y1 can be
float available(float y0, float y1) {
    return 2.0f * (kDiamond - std::max(std::abs(y0), std::abs(y1)) - kMargin);
}

struct Key {
    std::string label;
    float units = 1.0f;   // its width in key widths
    std::function<void()> action;
    bool lit = false;
};

} // namespace

void Keyboard::reset(std::string text, size_t maxLength) {
    maxLength_ = maxLength;
    text_ = std::move(text);
    if (text_.size() > maxLength_) text_.resize(maxLength_);
    shift_ = false;
    symbols_ = false;
    masked_ = false;
    typedAt_ = {};
}

void Keyboard::type(char c) {
    if (text_.size() >= maxLength_) return;
    if (shift_ && std::isalpha(static_cast<unsigned char>(c))) {
        c = char(std::toupper(static_cast<unsigned char>(c)));
        shift_ = false;
    }
    text_ += c;
    typedAt_ = std::chrono::steady_clock::now();
}

void Keyboard::addItems(std::vector<PullDownMenu::Item>& items, std::vector<Action>& actions,
                        const std::string& title, const std::string& cancelLabel, Action cancel,
                        const std::string& doneLabel, Action done, size_t minLength) {
    auto place = [&](PullDownMenu::Item item, glm::vec4 rect, Action action) {
        item.rect = rect;
        items.push_back(std::move(item));
        actions.push_back(action ? std::move(action) : Action([] {}));
    };

    // The title, and what's typed so far (its end, if it's long), with a cursor
    {
        PullDownMenu::Item label;
        label.label = title;
        label.style = PullDownMenu::Item::Style::Label;
        label.textHeight = 20.0f;
        float y0 = 236.0f, y1 = 272.0f;
        float half = available(y0, y1) * 0.5f;
        place(label, {-half, y0, half, y1}, nullptr);

        constexpr size_t kShown = 20;
        constexpr auto kReveal = std::chrono::milliseconds(1200);
        std::string typed = text_;
        if (masked_ && !typed.empty()) {
            bool reveal = std::chrono::steady_clock::now() - typedAt_ < kReveal;
            std::fill(typed.begin(), typed.end() - (reveal ? 1 : 0), '*');
        }
        std::string shown = typed.size() > kShown ? "..." + typed.substr(typed.size() - kShown + 3) : typed;
        PullDownMenu::Item field;
        field.label = shown + "_";
        field.style = PullDownMenu::Item::Style::Field;
        field.textHeight = 22.0f;
        y0 = 176.0f;
        y1 = 228.0f;
        half = std::min(available(y0, y1), 500.0f) * 0.5f;
        place(field, {-half, y0, half, y1}, nullptr);
    }

    // The keys, row by row
    auto letter = [&](char c) {
        char shown = shift_ ? char(std::toupper(static_cast<unsigned char>(c))) : c;
        return Key{std::string(1, shown), 1.0f, [this, c] { type(c); }};
    };
    auto character = [&](char c) { return Key{std::string(1, c), 1.0f, [this, c] { type(c); }}; };
    auto keysOf = [&](const char* chars, bool letters) {
        std::vector<Key> row;
        for (const char* c = chars; *c; ++c) row.push_back(letters ? letter(*c) : character(*c));
        return row;
    };
    Key del{"DEL", 1.5f, [this] {
                if (!text_.empty()) text_.pop_back();
            }};
    Key space{"space", 1.0f, [this] { type(' '); }};

    std::vector<std::vector<Key>> rows;
    rows.push_back(keysOf("1234567890", false));
    if (!symbols_) {
        rows.push_back(keysOf("qwertyuiop", true));
        rows.push_back(keysOf("asdfghjkl", true));
        std::vector<Key> third{Key{"SHIFT", 1.5f, [this] { shift_ = !shift_; }, shift_}};
        for (Key& k : keysOf("zxcvbnm", true)) third.push_back(std::move(k));
        third.push_back(del);
        rows.push_back(std::move(third));
        space.units = 7.5f;
        rows.push_back({Key{"?123", 2.5f, [this] { symbols_ = true; }}, space});
    } else {
        rows.push_back(keysOf("!@#$%^&*()", false));
        rows.push_back(keysOf("-_=+[]{}\\|", false));
        std::vector<Key> third = keysOf(";:'\",.<>/?", false);
        third.push_back(del);
        rows.push_back(std::move(third));
        space.units = 5.5f;
        rows.push_back({Key{"abc", 2.5f, [this] { symbols_ = false; }}, character('`'), character('~'), space});
    }

    float top = kFirstRowTop;
    for (const std::vector<Key>& row : rows) {
        float y1 = top, y0 = top - kKeyHeight;
        float units = 0.0f;
        for (const Key& k : row) units += k.units;
        float pitch = std::min(available(y0, y1) / units, kMaxPitch);
        float x = -pitch * units * 0.5f;
        for (const Key& k : row) {
            PullDownMenu::Item key;
            key.label = k.label;
            key.selected = k.lit;
            key.textHeight = kKeyText;
            float width = pitch * k.units;
            place(key, {x + kKeyGap * 0.5f, y0, x + width - kKeyGap * 0.5f, y1}, k.action);
            x += width;
        }
        top -= kRowPitch;
    }

    // The two buttons
    float y1 = top - 8.0f, y0 = y1 - 56.0f;
    float half = available(y0, y1) * 0.5f;
    float gap = 8.0f;
    PullDownMenu::Item cancelItem;
    cancelItem.label = cancelLabel;
    place(cancelItem, {-half, y0, -gap, y1}, std::move(cancel));
    PullDownMenu::Item doneItem;
    doneItem.label = doneLabel;
    bool ready = text_.size() >= minLength;
    doneItem.style = ready ? PullDownMenu::Item::Style::Button : PullDownMenu::Item::Style::Field;
    place(doneItem, {gap, y0, half, y1}, ready ? std::move(done) : nullptr);
}
