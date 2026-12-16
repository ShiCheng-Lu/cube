#version 450

// An overlay picture (e.g. the camera's), tinted by the vertex color

layout(set = 0, binding = 0) uniform sampler2D picture;

layout(location = 0) in vec2 inUv;
layout(location = 1) in vec3 inColor;
layout(location = 0) out vec4 outColor;

void main() {
    outColor = vec4(texture(picture, inUv).rgb * inColor, 1.0);
}
