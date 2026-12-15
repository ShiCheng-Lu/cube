#version 450

// Overlay text: quads cut from the font's signed distance field atlas

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec2 inUv;
layout(location = 2) in vec3 inColor;

// same as line.vert
layout(push_constant) uniform Push {
    mat4 viewProj;
    vec4 clip[4];
};

out float gl_ClipDistance[4];

layout(location = 0) out vec2 outUv;
layout(location = 1) out vec3 outColor;

void main() {
    outUv = inUv;
    outColor = inColor;
    gl_Position = viewProj * vec4(inPosition, 1.0);
    for (int i = 0; i < 4; ++i) gl_ClipDistance[i] = dot(clip[i], gl_Position);
}
