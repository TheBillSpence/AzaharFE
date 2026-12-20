// SPDX-License-Identifier: GPL-3.0-or-later
#include <metal_stdlib>
using namespace metal;

struct Screen { float4 src; float4 dst; };
struct Vertex { float4 position [[position]]; float2 uv; };

vertex Vertex az_screen(uint i [[vertex_id]], constant Screen& screen [[buffer(0)]]) {
    float2 t = float2(float(i & 1u), float(i >> 1));
    float2 xy = mix(screen.dst.xy, screen.dst.zw, t);
    Vertex result;
    result.position = float4(xy.x * 2.0f - 1.0f, 1.0f - xy.y * 2.0f, 0.0f, 1.0f);
    result.uv = mix(screen.src.xy, screen.src.zw, t);
    return result;
}

constexpr sampler sample_screen(coord::normalized, address::clamp_to_edge, filter::linear);

fragment half4 az_copy(Vertex v [[stage_in]], texture2d<half> current [[texture(0)]]) {
    return half4(current.sample(sample_screen, v.uv).rgb, 1.0h);
}

fragment half4 az_midpoint(Vertex v [[stage_in]], texture2d<half> current [[texture(0)]],
                           texture2d<half> previous [[texture(1)]]) {
    half3 a = previous.sample(sample_screen, v.uv).rgb;
    half3 b = current.sample(sample_screen, v.uv).rgb;
    // Reduce double edges on cuts or fast movement. The touch screen
    // always uses az_copy, even on intermediate presentations.
    half3 d = abs(a - b);
    half history = 0.5h * (1.0h - smoothstep(0.12h, 0.40h, max(max(d.r, d.g), d.b)));
    return half4(mix(b, a, history), 1.0h);
}
