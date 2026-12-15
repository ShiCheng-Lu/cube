#pragma once

#include "render/vulkan.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <string_view>
#include <vector>

/**
 * @brief a TrueType/OpenType font turned into a signed distance field atlas
 * (printable ASCII), for Renderer::Overlay::text: crisp at any size and when
 * turned onto a panel. Give the atlas to Renderer::setFont.
 */
class Font {
public:
    /// reads `file` (.ttf or .otf); throws if it can't
    explicit Font(const std::filesystem::path& file);

    uint32_t atlasWidth() const { return atlasWidth_; }
    uint32_t atlasHeight() const { return atlasHeight_; }
    const std::vector<uint8_t>& atlas() const { return atlas_; }

    /// appends `text` as quads in the z = 0 plane, laid out like stroke-text's
    /// addText: centered on `center`, capitals `height` tall, shrunk if needed
    /// to fit `maxWidth`; y is up. Characters the font lacks show as '?'.
    void addText(std::vector<Renderer::TextVertex>& out, std::string_view text, glm::vec2 center, float height,
                 float maxWidth, glm::vec3 color) const;

    /// width of `text` with capitals 1 tall
    float width(std::string_view text) const;

private:
    static constexpr char kFirst = ' ';
    static constexpr char kLast = '~';
    static constexpr size_t kCount = size_t(kLast - kFirst + 1);

    // In units of the capital height, y up from the baseline
    struct Glyph {
        glm::vec2 min{0.0f}, max{0.0f};       // the quad, padding included
        glm::vec2 uvMin{0.0f}, uvMax{0.0f};
        float advance = 0.0f;
    };
    static size_t index(char c);

    std::array<Glyph, kCount> glyphs_{};
    std::vector<float> kerning_;   // kCount x kCount: added between a pair
    uint32_t atlasWidth_ = 0;
    uint32_t atlasHeight_ = 0;
    std::vector<uint8_t> atlas_;
};
