#version 450
// The atlas holds premultiplied colours (Android bitmaps): blended with ONE, ONE_MINUS_SRC_ALPHA.
layout(push_constant) uniform Quad {
    vec4 pos;
    vec4 uv;
    float alpha;
} q;
layout(set = 0, binding = 0) uniform sampler2D atlas;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o;
void main() {
    o = texture(atlas, v_uv) * q.alpha;
}
