#version 450
layout(input_attachment_index=0, set=3, binding=0) uniform subpassInput source_color;
layout(location=0) out vec4 destination_color;
void main() {
    destination_color = subpassLoad(source_color);
}
