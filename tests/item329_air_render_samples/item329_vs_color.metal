#include <metal_stdlib>
using namespace metal;

struct Item329ColorVarying {
    float4 position [[position]];
    float4 color;
};

vertex Item329ColorVarying item329_vs_color(const device float4 *verts [[buffer(1)]],
                                            uint vid [[vertex_id]]) {
    Item329ColorVarying out;
    out.position = verts[vid];
    out.color = float4(1.0f, 0.5f, 0.25f, 1.0f);
    return out;
}
