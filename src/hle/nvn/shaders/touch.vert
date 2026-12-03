#version 450
// Touch controls drawn on the GPU (settings touch_gpu): one quad per draw, a triangle strip of 4 vertices.
// pos: the quad's corners in normalized device coordinates (x0, y0, x1, y1); uv: its part of the atlas.
layout(push_constant) uniform Quad {
    vec4 pos;
    vec4 uv;
    float alpha;
} q;
layout(location = 0) out vec2 v_uv;
void main() {
    vec2 t = vec2(float(gl_VertexIndex & 1), float((gl_VertexIndex >> 1) & 1));
    gl_Position = vec4(mix(q.pos.xy, q.pos.zw, t), 0.0, 1.0);
    v_uv = mix(q.uv.xy, q.uv.zw, t);
}
