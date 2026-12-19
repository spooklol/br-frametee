#version 450
layout(binding = 1) uniform sampler2D game_atlas;
layout(location = 0) in vec3 color;
layout(location = 1) in vec2 uv;
layout(location = 0) out vec4 out_color;
void main() {
  vec4 texel = texture(game_atlas, uv) * vec4(color, 1.0);
  // The renderer's alpha blend uses premultiplied color. Match the normal
  // atlas shader so the track edge's transparent pixels keep the right color.
  out_color = vec4(texel.rgb * texel.a, texel.a);
}
