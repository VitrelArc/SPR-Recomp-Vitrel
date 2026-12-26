#version 450
// The motion vector of a mesh of object_motion.vert, where the mesh is what the scene shows: last frame's position minus
// this one, in render pixels, y down, as frame_motion.comp writes it for everything that stands still.
layout(std430, binding = 0) readonly buffer Rows { vec4 r[]; };
layout(binding = 1) uniform sampler2D depth;
layout(location = 0) in vec3 prev;
layout(location = 1) in float dist;
layout(location = 0) out vec2 motion;

void main() {
    vec4 v = r[8];   // width, height, near, far
    float z = texelFetch(depth, ivec2(gl_FragCoord.xy), 0).r * 2.0 - 1.0;
    float seen = 2.0 * v.z * v.w / (v.w + v.z - z * (v.w - v.z));
    // Another surface, or a hole the game's fragment shader cut. The same samples were drawn, so little slack is needed.
    if (abs(seen - dist) > 0.01 + 0.002 * dist || prev.z <= 1e-6) discard;
    vec2 n = prev.xy / prev.z;
    motion = vec2((n.x + 1.0) * 0.5 * v.x, (1.0 - n.y) * 0.5 * v.y) - (gl_FragCoord.xy - r[9].xy);   // without the jitter
}
