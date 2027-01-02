#version 450
// The Phase Bike's body (draw_phase_body): a grid whose fork and swingarm follow the wheels.
layout(location = 0) in vec2 in_pos;    // in the body's own frame, at rest
layout(location = 1) in vec3 in_weight; // how far it follows the front wheel (x) and the rear (y)
layout(location = 2) in vec2 in_uv;
layout(binding = 0) uniform PhaseBody {
  vec4 visible;
  vec4 place;  // the body's centre in the view, then the cosine and sine of its angle
  vec4 travel; // the front wheel's move from rest (xy), then the rear's (zw)
  vec4 tint;
} body;
layout(location = 0) out vec4 color;
layout(location = 1) out vec2 uv;
void main() {
  vec2 p = in_pos + in_weight.x * body.travel.xy + in_weight.y * body.travel.zw;
  // the game's y is up, the view's down
  vec2 at = body.place.xy + vec2(body.place.z * p.x - body.place.w * p.y, -(body.place.w * p.x + body.place.z * p.y));
  gl_Position = vec4(2.0 * (at - body.visible.xy) / body.visible.zw - 1.0, 0.0, 1.0);
  color = body.tint;
  uv = in_uv;
}
