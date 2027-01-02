#version 450
layout(binding = 1) uniform sampler2D art;
layout(location = 0) in vec4 color;
layout(location = 1) in vec2 uv;
layout(location = 0) out vec4 out_color;
void main() {
  vec4 texel = texture(art, uv) * color;
  out_color = vec4(texel.rgb * texel.a, texel.a); // premultiplied, as the renderer blends
}
