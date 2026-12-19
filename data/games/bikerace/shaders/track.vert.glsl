#version 450
layout(location = 0) in vec2 in_pos;
layout(location = 1) in vec3 in_color;
layout(location = 2) in vec2 in_uv;
layout(binding = 0) uniform TrackView { vec4 visible; } view;
layout(location = 0) out vec3 color;
layout(location = 1) out vec2 uv;
void main() {
  float x = 2.0 * (in_pos.x - view.visible.x) / view.visible.z - 1.0;
  // FrameTee's positive-height Vulkan viewport maps NDC -1 to the top edge.
  // The game coordinates passed here are already y-down (`to_view`), so keep
  // their direction instead of applying an OpenGL-style vertical flip.
  float y = 2.0 * (in_pos.y - view.visible.y) / view.visible.w - 1.0;
  gl_Position = vec4(x, y, 0.0, 1.0);
  color = in_color;
  uv = in_uv;
}
