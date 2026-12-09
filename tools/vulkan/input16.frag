#version 450
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
layout(input_attachment_index=0,set=0,binding=0) uniform subpassInput source_color;
layout(location=0) out vec4 color;
void main() {
    // Deliberately color-only FP16; no coordinate/depth/derivative quantization.
    f16vec4 c = f16vec4(subpassLoad(source_color));
    color = vec4(c * f16vec4(float16_t(0.5)) + c * f16vec4(float16_t(0.5)));
}
