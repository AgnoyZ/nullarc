#include <metal_stdlib>
using namespace metal;

struct Item329ColorVarying {
    float4 position [[position]];
    float4 color;
};

fragment float4 item329_ps_interp(Item329ColorVarying in [[stage_in]]) {
    return in.color;
}
