#version 450
layout(push_constant) uniform PushConstants { vec2 viewport_size; } pc;
layout(location = 0) in vec2 in_pos;
layout(location = 1) in vec4 in_color;
layout(location = 0) out vec4 frag_color;
void main() {
    gl_Position = vec4((in_pos / pc.viewport_size) * 2.0 - 1.0, 0.0, 1.0);
    frag_color = in_color;
}