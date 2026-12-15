#include "render/font.hpp"

#define STB_TRUETYPE_IMPLEMENTATION
#include <stb_truetype.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace {

// The atlas draws capitals this many pixels tall, with this much room around
// each glyph for its distance field: text stays sharp far bigger than this
constexpr float kCapPixels = 40.0f;
constexpr int kPadding = 6;
constexpr uint32_t kAtlasWidth = 1024;

} // namespace

size_t Font::index(char c) {
    return c >= kFirst && c <= kLast ? size_t(c - kFirst) : size_t('?' - kFirst);
}

Font::Font(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) throw std::runtime_error("can't open " + file.string());
    std::vector<unsigned char> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    stbtt_fontinfo info;
    int offset = stbtt_GetFontOffsetForIndex(data.data(), 0);
    if (offset < 0 || !stbtt_InitFont(&info, data.data(), offset)) {
        throw std::runtime_error(file.string() + " isn't a font stb_truetype can read");
    }

    // Sizes are relative to the capital height: the top of H
    int x0, y0, x1, capUnits;
    if (!stbtt_GetCodepointBox(&info, 'H', &x0, &y0, &x1, &capUnits) || capUnits <= 0) {
        int ascent, descent, gap;
        stbtt_GetFontVMetrics(&info, &ascent, &descent, &gap);
        capUnits = std::max(1, ascent * 7 / 10);
    }
    float scale = kCapPixels / float(capUnits);   // font units -> atlas pixels
    float toCap = 1.0f / float(capUnits);         // font units -> capital heights

    // Each glyph's distance field, packed in rows
    struct Bitmap {
        unsigned char* pixels = nullptr;
        int width = 0, height = 0, xoff = 0, yoff = 0;
        uint32_t x = 0, y = 0;
    };
    std::array<Bitmap, kCount> bitmaps{};
    uint32_t x = 1, y = 1, rowHeight = 0;
    for (size_t i = 0; i < kCount; ++i) {
        int codepoint = int(kFirst) + int(i);
        Bitmap& b = bitmaps[i];
        // 128 on the outline, 128 / kPadding more (or less) per pixel inside (outside)
        b.pixels = stbtt_GetCodepointSDF(&info, scale, codepoint, kPadding, 128, 128.0f / kPadding, &b.width,
                                         &b.height, &b.xoff, &b.yoff);
        int advance, bearing;
        stbtt_GetCodepointHMetrics(&info, codepoint, &advance, &bearing);
        glyphs_[i].advance = float(advance) * toCap;
        if (!b.pixels) continue;   // nothing to draw: a space
        if (x + uint32_t(b.width) + 1 > kAtlasWidth) {
            x = 1;
            y += rowHeight + 1;
            rowHeight = 0;
        }
        b.x = x;
        b.y = y;
        x += uint32_t(b.width) + 1;
        rowHeight = std::max(rowHeight, uint32_t(b.height));
    }
    atlasWidth_ = kAtlasWidth;
    atlasHeight_ = y + rowHeight + 1;
    atlas_.assign(size_t(atlasWidth_) * atlasHeight_, 0);

    for (size_t i = 0; i < kCount; ++i) {
        Bitmap& b = bitmaps[i];
        if (!b.pixels) continue;
        for (int row = 0; row < b.height; ++row) {
            std::copy_n(b.pixels + size_t(row) * b.width, b.width,
                        atlas_.begin() + (size_t(b.y) + row) * atlasWidth_ + b.x);
        }
        stbtt_FreeSDF(b.pixels, nullptr);
        // Bitmaps are y down from their top-left corner, offset from the origin
        Glyph& g = glyphs_[i];
        g.min = glm::vec2(float(b.xoff), -float(b.yoff + b.height)) / kCapPixels;
        g.max = glm::vec2(float(b.xoff + b.width), -float(b.yoff)) / kCapPixels;
        g.uvMin = glm::vec2(float(b.x) / atlasWidth_, float(b.y + b.height) / atlasHeight_);
        g.uvMax = glm::vec2(float(b.x + b.width) / atlasWidth_, float(b.y) / atlasHeight_);
    }

    kerning_.assign(kCount * kCount, 0.0f);
    for (size_t a = 0; a < kCount; ++a) {
        for (size_t b = 0; b < kCount; ++b) {
            int kern = stbtt_GetCodepointKernAdvance(&info, int(kFirst) + int(a), int(kFirst) + int(b));
            kerning_[a * kCount + b] = float(kern) * toCap;
        }
    }
}

float Font::width(std::string_view text) const {
    float w = 0.0f;
    for (size_t i = 0; i < text.size(); ++i) {
        w += glyphs_[index(text[i])].advance;
        if (i + 1 < text.size()) w += kerning_[index(text[i]) * kCount + index(text[i + 1])];
    }
    return w;
}

void Font::addText(std::vector<Renderer::TextVertex>& out, std::string_view text, glm::vec2 center, float height,
                   float maxWidth, glm::vec3 color) const {
    if (text.empty()) return;
    float unit = height;
    float w = width(text);
    if (maxWidth > 0.0f && w * unit > maxWidth) unit = maxWidth / w;
    // Capitals centered on `center`, like the stroke font
    glm::vec2 pen = center - glm::vec2(w, 1.0f) * unit * 0.5f;
    for (size_t i = 0; i < text.size(); ++i) {
        const Glyph& g = glyphs_[index(text[i])];
        if (g.max.x > g.min.x) {
            glm::vec2 a = pen + g.min * unit;
            glm::vec2 b = pen + g.max * unit;
            Renderer::TextVertex v00{{a.x, a.y, 0.0f}, {g.uvMin.x, g.uvMin.y}, color};
            Renderer::TextVertex v10{{b.x, a.y, 0.0f}, {g.uvMax.x, g.uvMin.y}, color};
            Renderer::TextVertex v11{{b.x, b.y, 0.0f}, {g.uvMax.x, g.uvMax.y}, color};
            Renderer::TextVertex v01{{a.x, b.y, 0.0f}, {g.uvMin.x, g.uvMax.y}, color};
            out.insert(out.end(), {v00, v10, v11, v00, v11, v01});
        }
        pen.x += g.advance * unit;
        if (i + 1 < text.size()) pen.x += kerning_[index(text[i]) * kCount + index(text[i + 1])] * unit;
    }
}
