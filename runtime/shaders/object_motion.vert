#version 450
// The motion of what moves by itself, for the temporal passes (runtime/vk_object_motion.c): one of the scene's meshes drawn
// again, placed as the game's own vertex shaders place it, with this frame's matrices and with last frame's.
// The matrices take object space straight to the world, three rows each: one for a rigid mesh, or the bones a vertex names
// with their weights.
layout(location = 0) in vec3 pos;
layout(location = 1) in uvec4 bone;
layout(location = 2) in vec4 weight;
layout(std430, binding = 0) readonly buffer Rows {
    vec4 r[];   // 0-3 this frame's view-projection, 4-7 last frame's, 8 width, height, near, far, 9 jitter x, y, then the matrices
};
layout(push_constant) uniform P {
    uint now, before;   // the mesh's first row in this frame's and last frame's matrices
    uint rows;          // rows there
    uint bones;         // bones per vertex; 0: a rigid mesh
};
layout(location = 0) out vec3 prev;   // last frame's clip x, y, w
layout(location = 1) out float dist;  // this frame's clip w: the distance along the view

vec3 place(uint at) {
    vec4 p = vec4(pos, 1.0);
    if (bones == 0) return vec3(dot(r[at], p), dot(r[at + 1], p), dot(r[at + 2], p));
    vec3 s = vec3(0.0);
    for (uint i = 0; i < min(bones, 4u); i++) {   // bounded whatever the constants hold: a runaway loop resets the driver
        uint m = at + min(bone[i] * 3, rows - 3);
        s += vec3(dot(r[m], p), dot(r[m + 1], p), dot(r[m + 2], p)) * (bones == 1 ? 1.0 : weight[i]);
    }
    return s;
}

void main() {
    vec4 a = vec4(place(now), 1.0), b = vec4(place(before), 1.0);
    vec4 c = vec4(dot(r[0], a), dot(r[1], a), dot(r[2], a), dot(r[3], a));
    prev = vec3(dot(r[4], b), dot(r[5], b), dot(r[7], b));
    dist = c.w;
    gl_Position = vec4(c.xy, (c.z + c.w) * 0.5, c.w);   // the game's clip z runs from -w to w
}
