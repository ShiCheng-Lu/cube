#version 450

// Per-display pass: vertices are already skinned into world space (skin.comp)

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec3 inColor;

// clip: planes in clip space; a point is drawn only on their positive side
// (all zero: everywhere). They limit a view to what's seen through one panel.
layout(push_constant) uniform Push {
    mat4 viewProj;
    vec4 clip[4];
};

out float gl_ClipDistance[4];

layout(location = 0) out vec3 outNormal;
layout(location = 1) out vec3 outColor;

void main() {
    outNormal = inNormal;
    outColor = inColor;
    gl_Position = viewProj * vec4(inPosition, 1.0);
    for (int i = 0; i < 4; ++i) gl_ClipDistance[i] = dot(clip[i], gl_Position);
}
