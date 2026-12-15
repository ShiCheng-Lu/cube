#pragma once

#include "ui/pull-down-menu.hpp"

#include <chrono>
#include <functional>
#include <string>
#include <vector>

/**
 * @brief an on-screen keyboard for a PullDownMenu page: a title, the text
 * typed so far, the keys, and two buttons under them (e.g. CANCEL and
 * CONNECT). It lays out within the diamond the TOP panel is seen as, keys
 * widest in its middle.
 *
 * Letters (one tap of SHIFT capitalizes the next) and, after ?123, digits and
 * punctuation: all of printable ASCII, enough for any Wi-Fi password.
 */
class Keyboard {
public:
    using Action = std::function<void()>;

    /// starts over with `text` typed, at most `maxLength` characters
    void reset(std::string text = "", size_t maxLength = 63);
    /// shows what's typed as *, but for the last character for a moment after it's typed
    void setMasked(bool masked) { masked_ = masked; }
    const std::string& text() const { return text_; }

    /// appends the page's items, and what tapping each does, for
    /// PullDownMenu::update. `cancel` and `done` are the two buttons; `done`
    /// is offered only once `minLength` characters are typed.
    void addItems(std::vector<PullDownMenu::Item>& items, std::vector<Action>& actions, const std::string& title,
                  const std::string& cancelLabel, Action cancel, const std::string& doneLabel, Action done,
                  size_t minLength = 0);

private:
    void type(char c);

    std::string text_;
    size_t maxLength_ = 63;
    bool shift_ = false;     // the next letter is a capital
    bool symbols_ = false;   // digits and punctuation instead of letters
    bool masked_ = false;
    std::chrono::steady_clock::time_point typedAt_{};   // when the last character was typed
};
