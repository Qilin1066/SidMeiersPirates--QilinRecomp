#version 450

layout(location = 0) in vec4 diffuse;
layout(location = 1) in vec2 uv0;
layout(location = 2) in vec2 uv1;
layout(location = 0) out vec4 target;
layout(set = 0, binding = 0) uniform sampler2D texture0;
layout(set = 0, binding = 1) uniform sampler2D texture1;
layout(push_constant) uniform Combiner {
    uint modulateStage0Rgb;
    uint modulateStage0Alpha;
    uint stage1Rgb;
    uint stage1Alpha;
} operations;

void main() {
    vec4 texel0 = textureLod(texture0, uv0, 0.0);
    vec4 current = vec4(
        operations.modulateStage0Rgb == 0 ? texel0.rgb : texel0.rgb * diffuse.rgb,
        operations.modulateStage0Alpha == 0 ? texel0.a : texel0.a * diffuse.a
    );
    vec4 texel1 = textureLod(texture1, uv1, 0.0);
    // Stage 1 can keep the prior result (0), select the texel (1), or modulate the two (2).
    target = vec4(
        operations.stage1Rgb == 0 ? current.rgb : (operations.stage1Rgb == 1 ? texel1.rgb : texel1.rgb * current.rgb),
        operations.stage1Alpha == 0 ? current.a : (operations.stage1Alpha == 1 ? texel1.a : texel1.a * current.a)
    );
}
