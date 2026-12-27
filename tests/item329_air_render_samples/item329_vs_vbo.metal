#include <metal_stdlib>
using namespace metal;

vertex float4 item329_vs_vbo(const device float4 *verts [[buffer(1)]],
                             uint vid [[vertex_id]]) {
    return verts[vid];
}
