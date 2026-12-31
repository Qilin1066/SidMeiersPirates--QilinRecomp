#version 450

layout(location = 0) in vec4 clipPosition;
layout(location = 1) in vec4 vertexDiffuse;
layout(location = 2) in vec2 vertexUv0;
layout(location = 3) in vec2 vertexUv1;
layout(location = 0) out vec4 diffuse;
layout(location = 1) out vec2 uv0;
layout(location = 2) out vec2 uv1;

void main() {
    gl_Position = clipPosition;
    diffuse = vertexDiffuse;
    uv0 = vertexUv0;
    uv1 = vertexUv1;
}
