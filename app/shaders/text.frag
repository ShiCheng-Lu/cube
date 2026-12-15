#version 450

// The atlas holds each glyph's distance to its outline: 0.5 on the outline,
// more inside. Smoothed over about a screen pixel, whatever the text's size.

layout(set = 0, binding = 0) uniform sampler2D atlas;

layout(location = 0) in vec2 inUv;
layout(location = 1) in vec3 inColor;
layout(location = 0) out vec4 outColor;

void main() {
    float distance = texture(atlas, inUv).r;
    float width = max(fwidth(distance) * 0.7, 1e-4);
    float alpha = smoothstep(0.5 - width, 0.5 + width, distance);
    if (alpha <= 0.0) discard;
    outColor = vec4(inColor, alpha);
}
