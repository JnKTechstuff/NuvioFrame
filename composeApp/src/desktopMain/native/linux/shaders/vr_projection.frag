#version 450

layout(set = 0, binding = 0) uniform sampler2D videoImage;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 outColor;

layout(push_constant) uniform ProjectionParams {
    vec4 fovTan;
    vec4 headOrientation;
    vec4 controllerAim;
    float contentYaw;
    int projectionType;
    int stereoLayout;
    int eyeIndex;
    int outputSrgb;
} params;

vec3 srgbToLinear(vec3 encoded) {
    vec3 linearPart = encoded / 12.92;
    vec3 curvedPart = pow((encoded + 0.055) / 1.055, vec3(2.4));
    return mix(curvedPart, linearPart, lessThanEqual(encoded, vec3(0.04045)));
}

void main() {
    float tx = mix(params.fovTan.x, params.fovTan.y, uv.x);
    float ty = mix(params.fovTan.z, params.fovTan.w, uv.y);
    vec3 ray = normalize(vec3(tx, ty, -1.0));
    vec3 q = params.headOrientation.xyz;
    ray += 2.0 * cross(q, cross(q, ray) + params.headOrientation.w * ray);

    float cy = cos(params.contentYaw);
    float sy = sin(params.contentYaw);
    ray = vec3(cy * ray.x + sy * ray.z, ray.y,
               -sy * ray.x + cy * ray.z);

    vec2 sampleUv;
    if (params.projectionType == 4) {
        // libmpv's Vulkan target uses image-origin UVs (top row is V=0).
        sampleUv = vec2(uv.x, 1.0 - uv.y);
    } else if (params.projectionType == 3) {
        float theta = acos(clamp(-ray.z, -1.0, 1.0));
        float radius = theta / 1.57079632679;
        if (radius > 1.0) {
            outColor = vec4(0.0, 0.0, 0.0, 1.0);
            return;
        }
        float azimuth = atan(ray.y, ray.x);
        sampleUv = vec2(0.5 + radius * cos(azimuth) * 0.5,
                        0.5 - radius * sin(azimuth) * 0.5);
    } else {
        float longitude = atan(ray.x, -ray.z);
        float latitude = asin(clamp(ray.y, -1.0, 1.0));
        if (params.projectionType == 1 && abs(longitude) > 1.57079632679) {
            outColor = vec4(0.0, 0.0, 0.0, 1.0);
            return;
        }
        float span = params.projectionType == 1 ? 3.14159265359 : 6.28318530718;
        sampleUv = vec2(longitude / span + 0.5,
                        0.5 - latitude / 3.14159265359);
    }

    if (params.projectionType != 4 &&
        (params.stereoLayout == 1 || params.stereoLayout == 2)) {
        float leftEye = params.stereoLayout == 1 ? 0.0 : 1.0;
        float eyeStart = (float(params.eyeIndex) == leftEye) ? 0.0 : 0.5;
        sampleUv.x = eyeStart + sampleUv.x * 0.5;
    } else if (params.projectionType != 4 &&
               (params.stereoLayout == 3 || params.stereoLayout == 4)) {
        float leftEyeTop = params.stereoLayout == 3 ? 0.0 : 1.0;
        float eyeStart = (float(params.eyeIndex) == leftEyeTop) ? 0.0 : 0.5;
        sampleUv.y = eyeStart + sampleUv.y * 0.5;
    }

    if (sampleUv.x < 0.0 || sampleUv.x > 1.0 ||
        sampleUv.y < 0.0 || sampleUv.y > 1.0) {
        outColor = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    vec4 color = texture(videoImage, sampleUv);
    if (params.projectionType == 4 && params.controllerAim.w > 0.5) {
        vec2 cursorDelta = vec2(uv.x - params.controllerAim.x,
                                uv.y - (1.0 - params.controllerAim.y));
        cursorDelta.y *= max(params.controllerAim.z, 0.1);
        if ((abs(cursorDelta.x) < 0.006 && abs(cursorDelta.y) < 0.0015) ||
            (abs(cursorDelta.x) < 0.0015 && abs(cursorDelta.y) < 0.006)) {
            color = vec4(0.15, 0.95, 0.75, 1.0);
        }
    }
    vec3 aimRay = vec3(cy * params.controllerAim.x + sy * params.controllerAim.z,
                       params.controllerAim.y,
                       -sy * params.controllerAim.x + cy * params.controllerAim.z);
    if (params.projectionType != 4 && params.controllerAim.w > 0.5 &&
        dot(ray, normalize(aimRay)) > 0.99975) {
        color = vec4(0.15, 0.95, 0.75, 1.0);
    }
    if (params.outputSrgb != 0) color.rgb = srgbToLinear(color.rgb);
    outColor = color;
}
