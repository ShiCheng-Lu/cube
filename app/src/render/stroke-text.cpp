#include "render/stroke-text.hpp"

#include <algorithm>

namespace {

// Glyphs on a 4 x 6 grid, y up. Each is space-separated strokes; a stroke is a
// polyline of points written as two digits "xy".
const char* glyph(char c) {
    switch (c) {
    case 'A': return "0004264440 0343";
    case 'B': return "00063645443303 3342413000";
    case 'C': return "46060040";
    case 'D': return "00062644422000";
    case 'E': return "46060040 0333";
    case 'F': return "460600 0333";
    case 'G': return "460600404323";
    case 'H': return "0006 4046 0343";
    case 'I': return "0646 2620 0040";
    case 'J': return "46400002";
    case 'K': return "0006 460340";
    case 'L': return "060040";
    case 'M': return "0006234640";
    case 'N': return "00064046";
    case 'O': return "0006464000";
    case 'P': return "0006464303";
    case 'Q': return "0006464000 2240";
    case 'R': return "000646430340";
    case 'S': return "460603434000";
    case 'T': return "0646 2620";
    case 'U': return "06004046";
    case 'V': return "062046";
    case 'W': return "0610243046";
    case 'X': return "0046 0640";
    case 'Y': return "062346 2320";
    case 'Z': return "06460040";
    case '0': return "0006464000 0046";
    case '1': return "152620 0040";
    case '2': return "064643030040";
    case '3': return "06464000 0343";
    case '4': return "060343 4640";
    case '5': return "460603434000";
    case '6': return "460600404303";
    case '7': return "064620";
    case '8': return "0006464000 0343";
    case '9': return "430306464000";
    case '-': return "1333";
    default: return "";
    }
}

// Lowercase and punctuation, on a grid two lower: y 2 is the baseline, 6 the
// top of lowercase, 8 that of capitals, 0 the bottom of descenders
const char* lowGlyph(char c) {
    switch (c) {
    case 'a': return "064642020444";
    case 'b': return "0802424606";
    case 'c': return "46060242";
    case 'd': return "4842020646";
    case 'e': return "044446060242";
    case 'f': return "482822 1636";
    case 'g': return "420206464000";
    case 'h': return "0802 064642";
    case 'i': return "152522 1232 2728";
    case 'j': return "15252000 2728";
    case 'k': return "0802 460442";
    case 'l': return "182822 1232";
    case 'm': return "02064642 2622";
    case 'n': return "02064642";
    case 'o': return "0206464202";
    case 'p': return "0006464202";
    case 'q': return "4046060242";
    case 'r': return "0206 042646";
    case 's': return "460604444202";
    case 't': return "282242 1636";
    case 'u': return "06024246";
    case 'v': return "062246";
    case 'w': return "0612243246";
    case 'x': return "0642 0246";
    case 'y': return "060444 464000";
    case 'z': return "06460242";
    case '!': return "2825 2223";
    case '@': return "4202084844242646";
    case '#': return "1218 3238 0444 0646";
    case '$': return "480805454202 2921";
    case '%': return "4802 0718 3243";
    case '^': return "052845";
    case '&': return "4226180828041222";
    case '*': return "2327 0347 0743";
    case '(': return "38272332";
    case ')': return "18272312";
    case '_': return "0141";
    case '+': return "2327 0545";
    case '=': return "0444 0646";
    case '[': return "38181232";
    case ']': return "18383212";
    case '{': return "38282615242232";
    case '}': return "18282635242212";
    case ';': return "2526 2311";
    case ':': return "2526 2223";
    case '\'': return "2826";
    case '"': return "1816 3836";
    case ',': return "2311";
    case '.': return "2223";
    case '<': return "371533";
    case '>': return "173513";
    case '/': return "0248";
    case '?': return "070848462624 2223";
    case '\\': return "0842";
    case '|': return "2921";
    case '`': return "1827";
    case '~': return "05163546";
    default: return nullptr;
    }
}

constexpr float kAdvance = 6.0f;   // glyph width 4 plus a gap of 2, in grid units
constexpr int kPasses = 9;         // copies per axis to thicken each line

} // namespace

bool hasGlyph(char c) {
    return c == ' ' || lowGlyph(c) || *glyph(c);
}

void addThickLine(std::vector<Renderer::LineVertex>& lines, glm::vec2 a, glm::vec2 b, float thickness,
                  glm::vec3 color) {
    for (int i = 0; i < kPasses; ++i) {
        for (int j = 0; j < kPasses; ++j) {
            glm::vec2 offset = (glm::vec2(i, j) / float(kPasses - 1) - 0.5f) * thickness;
            lines.push_back({glm::vec3(a + offset, 0.0f), color});
            lines.push_back({glm::vec3(b + offset, 0.0f), color});
        }
    }
}

void addText(std::vector<Renderer::LineVertex>& lines, std::string_view text, glm::vec2 center, float height,
             float maxWidth, glm::vec3 color) {
    if (text.empty()) return;
    float gridWidth = float(text.size()) * kAdvance - 2.0f;
    float unit = std::min(height / 6.0f, maxWidth / gridWidth);
    glm::vec2 origin = center - glm::vec2(gridWidth, 6.0f) * unit * 0.5f;
    float thickness = 0.7f * unit;

    for (size_t i = 0; i < text.size(); ++i) {
        glm::vec2 base = origin + glm::vec2(float(i) * kAdvance * unit, 0.0f);
        const char* g = lowGlyph(text[i]);
        float shift = 2.0f;   // its grid's y 2 is the baseline
        if (!g) {
            g = glyph(text[i]);
            shift = 0.0f;
        }
        std::vector<glm::vec2> stroke;
        auto flush = [&] {
            for (size_t p = 0; p + 1 < stroke.size(); ++p) {
                addThickLine(lines, stroke[p], stroke[p + 1], thickness, color);
            }
            stroke.clear();
        };
        for (const char* c = g; *c; ++c) {
            if (*c == ' ') {
                flush();
            } else if (c[1]) {
                stroke.push_back(base + glm::vec2(float(c[0] - '0'), float(c[1] - '0') - shift) * unit);
                ++c;
            }
        }
        flush();
    }
}
