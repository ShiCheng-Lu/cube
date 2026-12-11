#pragma once

#include "render/vulkan.hpp"

#include <string_view>
#include <vector>

/**
 * @brief append `text` as line segments in the z = 0 plane, for the renderer's
 * line overlay: a simple stroke font (A-Z, 0-9, '-', space), lines thickened
 * by drawing them several times slightly offset.
 *
 * The text is centered on `center`, `height` tall (capitals), shrunk if needed
 * to fit `maxWidth`. y is up.
 */
void addText(std::vector<Renderer::LineVertex>& lines, std::string_view text, glm::vec2 center, float height,
             float maxWidth, glm::vec3 color);

/// append one line from `a` to `b` in the z = 0 plane, `thickness` wide
void addThickLine(std::vector<Renderer::LineVertex>& lines, glm::vec2 a, glm::vec2 b, float thickness,
                  glm::vec3 color);
