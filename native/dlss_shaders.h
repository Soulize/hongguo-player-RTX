#pragma once
// HDR proxy / net-delta transfer follows Resolve-DLSS5's MIT ColorPipeline.
// See third_party/resolve-dlss5-LICENSE.txt. All passes stay on the GPU.
inline constexpr char kHgDlssShaders[] = R"hlsl(
Texture2D<float4> Source : register(t0);
Texture2D<float4> Previous : register(t1);
Texture2D<float4> Enhanced : register(t2);
SamplerState LinearClamp : register(s0);
RWTexture2D<float4> Target : register(u0);
RWTexture2D<float2> Motion : register(u1);
RWTexture2D<float> Depth : register(u2);
cbuffer Configuration : register(b0) { uint Width; uint Height; uint HasHistory; float PeakNits; };

float3 PqDecode(float3 v) {
    float3 p = pow(saturate(v), 32.0 / 2523.0);
    return 10000 * pow(max(p - 3424.0 / 4096.0, 0) /
        max(2413.0 / 128.0 - 2392.0 / 128.0 * p, 1e-6), 16384.0 / 2610.0);
}
float3 PqEncode(float3 nits) {
    float3 p = pow(clamp(nits / 10000, 0, 1), 2610.0 / 16384.0);
    return pow((3424.0 / 4096.0 + 2413.0 / 128.0 * p) /
        (1 + 2392.0 / 128.0 * p), 2523.0 / 32.0);
}
float3 To709(float3 c) {
    return mul(float3x3(1.660491,-.587641,-.072850,
        -.124550,1.132900,-.008349, -.018151,-.100579,1.118730), c);
}
float3 To2020(float3 c) {
    return mul(float3x3(.627404,.329283,.043313,
        .069097,.919540,.011362, .016391,.088013,.895595), c);
}
float3 AsinhPositive(float3 v) { return log(v + sqrt(v*v+1)); }
float ProxyRange() {
    float v = PeakNits / 203;
    return log(v + sqrt(v*v + 1));
}
float3 DecodeProxy(float3 v) {
    float3 x = saturate(v) / .94 * ProxyRange();
    return (exp(x) - exp(-x)) * .5;
}
[numthreads(8,8,1)]
void ProxyHdr(uint3 id : SV_DispatchThreadID) {
    if (id.x >= Width || id.y >= Height) return;
    float3 c = max(To709(PqDecode(Source[id.xy].rgb)) / 203, 0);
    Target[id.xy] = float4(saturate(.94 * AsinhPositive(c) / ProxyRange()), 1);
}
[numthreads(8,8,1)]
void CompositeHdr(uint3 id : SV_DispatchThreadID) {
    if (id.x >= Width || id.y >= Height) return;
    uint w, h;
    Source.GetDimensions(w,h);
    float2 uv = (float2(id.xy)+.5) / float2(Width,Height);
    float4 original = w == Width && h == Height ? Source[id.xy] : Source.SampleLevel(LinearClamp, uv, 0);
    float3 baseline = w == Width && h == Height ? Previous[id.xy].rgb : Previous.SampleLevel(LinearClamp, uv, 0).rgb;
    float3 enhanced = Enhanced[id.xy].rgb;
    if (all(abs(baseline - enhanced) < 0.000001)) { Target[id.xy] = original; return; }
    float3 correction = To2020(DecodeProxy(enhanced) - DecodeProxy(baseline)) * 203;
    Target[id.xy] = float4(PqEncode(PqDecode(original.rgb) + correction), original.a);
}
float Luma(int2 p, bool previous) {
    p = clamp(p, int2(0,0), int2(Width-1,Height-1));
    float3 c = previous ? Previous.Load(int3(p,0)).rgb : Source.Load(int3(p,0)).rgb;
    return dot(c, float3(.2126,.7152,.0722));
}
// Backward pixel motion from decoded frame history, one vector per 8x8 tile.
// A flat depth plane avoids inventing geometric depth for ordinary video.
[numthreads(8,8,1)]
void Guidance(uint3 id : SV_DispatchThreadID) {
    int2 origin = int2(id.xy) * 8;
    if (origin.x >= Width || origin.y >= Height) return;
    int2 center = origin + 4, best = 0;
    float score = 1e20;
    if (HasHistory) {
        [loop] for (int dy=-8;dy<=8;dy+=4) [loop] for (int dx=-8;dx<=8;dx+=4) {
            float error = 0;
            [unroll] for (int y=-3;y<=3;y+=3) [unroll] for (int x=-3;x<=3;x+=3) {
                int2 p = center + int2(x,y);
                error += abs(Luma(p,false) - Luma(p+int2(dx,dy),true));
            }
            error += .0005 * (dx*dx + dy*dy);
            if (error < score) { score = error; best = int2(dx,dy); }
        }
    }
    if (score > 2.5) best = 0;
    [unroll] for (int y=0;y<8;++y) [unroll] for (int x=0;x<8;++x) {
        int2 p = origin + int2(x,y);
        if (p.x < Width && p.y < Height) { Motion[p] = float2(best); Depth[p] = 1; }
    }
}
)hlsl";
