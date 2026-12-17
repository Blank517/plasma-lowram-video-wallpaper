#version 440

layout(location = 0) in vec2 vTexCoord;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    float qt_Opacity;
    float yOffset;
    float yScale;
    float uvOffset;
    float uvScale;
} ubuf;

layout(binding = 1) uniform sampler2D yTex;
layout(binding = 2) uniform sampler2D uvTex;

void main() {
    float y = (texture(yTex, vTexCoord).r - ubuf.yOffset) * ubuf.yScale;
    vec2 uv = (texture(uvTex, vTexCoord).rg - vec2(ubuf.uvOffset)) * ubuf.uvScale;

    float r = y + 1.5748 * uv.y;
    float g = y - 0.187324 * uv.x - 0.468124 * uv.y;
    float b = y + 1.8556 * uv.x;

    fragColor = vec4(clamp(vec3(r, g, b), 0.0, 1.0), 1.0) * ubuf.qt_Opacity;
}
