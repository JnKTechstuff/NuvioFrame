#version 450

layout(set = 0, binding = 0) uniform sampler2D modelTexture;
layout(location = 0) in vec2 texcoord;
layout(location = 0) out vec4 outColor;

layout(push_constant) uniform ControllerPush {
    mat4 modelViewProjection;
    vec4 baseColor;
} pc;

void main() {
    outColor = texture(modelTexture, texcoord) * pc.baseColor;
    // SteamVR's supplied controller atlas is almost black. Lift its unlit
    // texture enough to remain distinguishable against the cinema backdrop.
    outColor.rgb = max(outColor.rgb, vec3(0.16) * pc.baseColor.rgb);
    if (outColor.a < 0.01) discard;
}
