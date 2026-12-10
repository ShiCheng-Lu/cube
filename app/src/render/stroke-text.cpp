#include "render/stroke-text.hpp"

#include <algorithm>
#include <cctype>

namespace {

// Glyphs on a 4 x 6 grid, y up. Each is space-separated strokes; a stroke is a
// polyline of points written as two digits "xy".
const char* glyph(char c) {
    switch (std::toupper(static_cast<unsigned char>(c))) {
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

constexpr float kAdvance = 6.0f;   // glyph width 4 plus a gap of 2, in grid units
constexpr int kPasses = 9;         // copies per axis to thicken each line

} // namespace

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
        const char* g = glyph(text[i]);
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
                stroke.push_back(base + glm::vec2(float(c[0] - '0'), float(c[1] - '0')) * unit);
                ++c;
            }
        }
        flush();
    }
}
