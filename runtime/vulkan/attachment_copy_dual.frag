#version 450
layout(input_attachment_index=0, set=3, binding=0) uniform subpassInput source_color;
layout(location=0) out vec4 scene_color;
layout(location=1) out vec4 snapshot_color;
void main() {
    vec4 color = subpassLoad(source_color);
    scene_color = color;
    snapshot_color = color;
}
