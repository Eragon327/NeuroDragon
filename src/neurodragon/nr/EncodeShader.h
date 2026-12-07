#pragma once

namespace neurodragon::nr {

// One shader, several jobs (docs/D §6.16). Modes 0/1 are the early encode
// experiments and stay for A/B; modes 3/4 are Theo's Render Pipeline's actual
// contract (src/FrameGen/SourceDLSSGNeuralResolveShader.h in TRP, MIT):
//   mode 3  = TRP encode: Colour / WhitePoint, RGB shoulder bound, then sRGB.
//   mode 4  = TRP "Ratio" resolve: rebase the network's *result* onto the original's
//             luminance (ratio = by<ay ? by/ay : (by-ay+ny)/ny), transfer chroma in
//             OkLab, then blend by TransferStrength / ColourStrength and clamp to
//             base * MaxRatio. Highlights come from the original, never from the
//             network, so nothing is flattened.
//   10 / 13 = the same two encodes for a feature extent smaller than the render size.
//   6       = mode 4 when the network ran at that smaller extent.
//   30      = adaptive exposure (see below). The bounded-gain composite (modes 2/5)
//             was removed with the gain path: the ratio resolve is the only one.
constexpr char const* kEncodeHlsl = R"hlsl(
Texture2D<float4> baseTex  : register(t0); // original linear HDR colour
Texture2D<float4> inputTex : register(t1); // what the network was fed (encoded)
Texture2D<float4> nrTex    : register(t2); // the network's result (encoded)
Texture2D<float>   exposureTex : register(t3); // 1x1 white point (adaptive exposure)
RWTexture2D<float4> target     : register(u0);
RWTexture2D<float>  exposureUav : register(u1); // the same 1x1 texture in the exposure pass
groupshared float   ExposureSum[64];
cbuffer Params : register(b0) {
    uint  width;
    uint  height;
    uint  mode;
    float whitePoint;
    float transferStrength;
    float colourStrength;
    float maxRatio;
    uint  flags;   // bit 0 = split comparison (docs/L 1.6)
    float splitX;  // first pixel of the composited (right) half
    float srcW;    // encode: colour source size (render size)
    float srcH;
    float lowW;    // composite: feature extent (the low-resolution result)
    float lowH;
    float broad;   // ratio resolve: scale of the wide part of NR's change (1 = keep)
    float detail;  // ratio resolve: scale of its local contrast (1 = keep)
    float spare4;
};
float3 Luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
float LumaF(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
// White point the encode and the ratio resolve normalise against. flags bit 1 selects
// the 1x1 texture the exposure pass maintains (docs/L 3.2); otherwise the constant is
// used. In the exposure pass itself bit 1 means "reset (snap), do not smooth".
float White() {
    return (flags & 2u) != 0u ? max(exposureTex.Load(int3(0, 0, 0)), 0.0001) : max(whitePoint, 0.0001);
}
float3 ToSRGB(float3 c) {
    c = saturate(c);
    return lerp(c * 12.92, 1.055 * pow(max(c, 0.0), 0.416666657) - 0.055, step(0.0031308, c));
}
float3 ToLinear(float3 c) {
    c = saturate(c);
    return lerp(c * 0.0773993805, pow((c + 0.0549999997) * 0.947867334, 2.40000010), step(0.0404499993, c));
}
// Same shoulder TRP uses: bounds the brightest channel with one RGB scale so
// saturated highlights cannot exceed one channel-by-channel after ToSRGB.
float3 Shoulder(float3 c) {
    float peak = max(c.r, max(c.g, c.b));
    if (peak > 0.75) {
        c *= (0.75 + 0.25 * (1.0 - exp2(-5.77078009 * (peak - 0.75)))) / peak;
    }
    return c;
}
float3 ToLab(float3 c) {
    float3 lms = float3(dot(c, float3(0.412221462, 0.536332548, 0.0514459945)),
                        dot(c, float3(0.211903498, 0.680699527, 0.107396960)),
                        dot(c, float3(0.0883024633, 0.281718850, 0.629978716)));
    lms = sign(lms) * pow(abs(lms), 0.333333343);
    return float3(dot(lms, float3(0.210454255, 0.793617785, -0.00407204684)),
                  dot(lms, float3(1.97799850, -2.42859221, 0.450593710)),
                  dot(lms, float3(0.0259040371, 0.782771766, -0.808675766)));
}
float3 FromLab(float3 c) {
    float3 lms = float3(dot(c, float3(1, 0.396337777, 0.215803757)),
                        dot(c, float3(1, -0.105561346, -0.0638541728)),
                        dot(c, float3(1, -0.0894841775, -1.29148555)));
    lms = lms * lms * lms;
    return float3(dot(lms, float3(4.07674170, -3.30771160, 0.230969936)),
                  dot(lms, float3(-1.26843798, 2.60975742, -0.341319382)),
                  dot(lms, float3(-0.00419608643, -0.703418612, 1.70761466)));
}
float3 GamutClip(float3 c) {
    float3 wide = float3(dot(c, float3(0.613097012, 0.339522988, 0.0473789982)),
                         dot(c, float3(0.0701939985, 0.916354001, 0.0134520000)),
                         dot(c, float3(0.0206160005, 0.109569997, 0.869814992)));
    wide = max(wide, 0);
    return float3(dot(wide, float3(1.70505095, -0.621792018, -0.0832590014)),
                  dot(wide, float3(-0.130255997, 1.14080501, -0.0105480002)),
                  dot(wide, float3(-0.0240030009, -0.128968999, 1.15297198)));
}
// NR's model has a content-dependent colour response (including a cast on grey shading).
// Where the original is near neutral, keep the result's chroma on the original's own
// hue axis instead of letting the model rotate it, and release the guard as the
// original carries chroma of its own (OkLab 0.02-0.08). Lightness is kept. Ported
// from TRP's resolve shader (SourceDLSSGNeuralResolveShader.h, MIT) - this is a
// quality guard, not a taste knob, so it has no switch.
float3 HueGuard(float3 original, float3 result) {
    float3 o = ToLab(max(original, 0.0));
    float3 r = ToLab(max(result, 0.0));
    float  chroma = length(o.yz);
    float  keep   = 1.0 - smoothstep(0.02, 0.08, chroma);
    if (keep <= 0.0) {
        return result;
    }
    float2 axis = chroma > 0.000001 ? o.yz / chroma : float2(0.0, 0.0);
    r.yz = lerp(r.yz, axis * max(dot(r.yz, axis), 0.0), keep);
    return GamutClip(FromLab(r));
}
// Bilinear tap without a sampler. Used by the scaled-input modes (docs/L 2.1): the
// low-resolution image lives in the top-left `size` region of a render-sized
// allocation, so the coordinate is clamped inside that region - filtering across the
// unused corner would read untouched memory.
float3 Bilinear(Texture2D<float4> tex, float2 uv, float2 size) {
    float2 p  = uv * size - 0.5;
    int2   i0 = int2(floor(p));
    float2 f  = p - float2(i0);
    int2   hi = int2(size) - 1;
    float3 c00 = max(tex.Load(int3(clamp(i0 + int2(0, 0), int2(0, 0), hi), 0)).rgb, 0.0);
    float3 c10 = max(tex.Load(int3(clamp(i0 + int2(1, 0), int2(0, 0), hi), 0)).rgb, 0.0);
    float3 c01 = max(tex.Load(int3(clamp(i0 + int2(0, 1), int2(0, 0), hi), 0)).rgb, 0.0);
    float3 c11 = max(tex.Load(int3(clamp(i0 + int2(1, 1), int2(0, 0), hi), 0)).rgb, 0.0);
    return lerp(lerp(c00, c10, f.x), lerp(c01, c11, f.x), f.y);
}
// NR's change in stops (log2 of the network's luma over its input's luma) at any
// position of the result grid. Used to estimate the wide part of the change for the
// broad/detail split; the per-pixel value in the resolve stays exact texel reads.
float DeltaAt(float2 uv, float2 size) {
    float3 a = ToLinear(Bilinear(inputTex, uv, size));
    float3 n = ToLinear(Bilinear(nrTex, uv, size));
    float  ay = max(LumaF(a), 0.0) + 0.001953125;
    float  ny = max(LumaF(n), 0.0) + 0.001953125;
    return log2(ny / ay);
}
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    // No early return before the exposure block: it synchronises the thread group, so
    // every thread must reach the barrier (fxc rejects a varying return, X4026).
    bool  inside = id.x < width && id.y < height;
    uint2 p      = min(id.xy, uint2(width, height) - 1u);
    if (mode == 30) {
        // Adaptive exposure (docs/L 3.2), ported from TRP: the geometric mean of the
        // scene's luminance maps to mid-grey, smoothed in log space (~1 s to settle)
        // and written as the white point into a 1x1 texture. One 8x8 group covers a
        // 64x64 sampling grid: every thread averages an 8x8 block, then the group sums
        // to a single value (4096 samples). width/height are 8 here; srcW/srcH is the
        // scene extent, whitePoint carries the EV bias, transferStrength the rate.
        uint index = id.y * 8u + id.x;
        float      sum   = 0.0;
        [unroll] for (uint y = 0; y < 8; ++y) {
            [unroll] for (uint x = 0; x < 8; ++x) {
                float2 cell =
                    float2(float((index % 8u) * 8u + x), float((index / 8u) * 8u + y)) + 0.5;
                uint2 q =
                    min(uint2(cell * float2(srcW, srcH) / 64.0), uint2(srcW, srcH) - 1u);
                float3 c = max(baseTex.Load(int3(q, 0)).rgb, 0.0);
                sum += log2(max(LumaF(c), 0.0001));
            }
        }
        ExposureSum[index] = sum;
        GroupMemoryBarrierWithGroupSync();
        [unroll] for (uint s = 32; s > 0; s >>= 1) {
            if (index < s) {
                ExposureSum[index] += ExposureSum[index + s];
            }
            GroupMemoryBarrierWithGroupSync();
        }
        if (index == 0) {
            float target = ExposureSum[0] / 4096.0 - log2(0.18) - whitePoint;
            float previous = exposureUav[uint2(0, 0)];
            bool usable = previous > 0.0 && isfinite(previous) && ((flags & 2u) == 0u);
            float current = usable ? lerp(log2(previous), target, saturate(transferStrength)) : target;
            exposureUav[uint2(0, 0)] = exp2(clamp(current, -5.0, 2.0));
        }
        return;
    }
    // Dispatch extent: the encode pass runs at the feature size, the composite at the
    // render size (it writes the whole picture). `uv` is the normalised position, used
    // by both scaled modes to sample their source at the right place.
    float2 uv    = (float2(p) + 0.5) / max(float2(width, height), float2(1.0, 1.0));
    float3 baseC = max(baseTex.Load(int3(p, 0)).rgb, 0.0);
    bool   lowRes = (mode == 6);
    float3 outC;
    if (mode == 10) {
        // Scaled encode, Reinhard: downsample in linear light first (a plain
        // pixel-drop would alias the HDR highlights the network was trained on).
        float3 c = Bilinear(baseTex, uv, float2(srcW, srcH));
        c = c / (1.0 + c);
        outC = pow(c, 1.0 / 2.2);
    } else if (mode == 13) {
        // Scaled encode, TRP: downsample in linear light, then the producer's contract.
        float3 c = Bilinear(baseTex, uv, float2(srcW, srcH));
        outC = ToSRGB(Shoulder(c / White()));
    } else if (mode == 0) {
        float3 c = baseC;
        c = c / (1.0 + c);
        c = pow(c, 1.0 / 2.2);
        outC = c;
    } else if (mode == 1) {
        float3 c = baseC;
        c = pow(saturate(c), 2.2);
        c = c / max(1.0 - c, 1.0 / 255.0);
        outC = c;
    } else if (mode == 3) {
        // TRP encode: the producer's linear RGB normalised by its white point.
        float3 c = baseC;
        outC = ToSRGB(Shoulder(c / White()));
    } else {
        // TRP Ratio resolve (1:1, or from the low-resolution result when scaled).
        float3 original = baseC;
        float3 a = lowRes ? Bilinear(inputTex, uv, float2(lowW, lowH)) : inputTex.Load(int3(p, 0)).rgb; // what the network saw
        float3 n = lowRes ? Bilinear(nrTex, uv, float2(lowW, lowH)) : nrTex.Load(int3(p, 0)).rgb;       // what it produced
        if (transferStrength == 0.0) {
            outC = original;
        } else {
            a = ToLinear(a);
            n = ToLinear(n);
            float  white = White();
            float3 base  = original / white;
            float3 result = base;
            float  by = LumaF(base), ny = LumaF(n), ay = LumaF(a);
            if (ny > 0.00001) {
                float ratio = by < ay ? by / max(ay, 0.000001) : (max(by - ay, 0.0) + ny) / ny;
                float3 scaled = ToLab(n * ratio);
                float3 normal = ToLab(n);
                float  chroma = length(normal.yz);
                scaled.yz = normal.yz * (chroma == 0.0 ? 1.0 : length(scaled.yz) / chroma);
                result = lerp(base, GamutClip(FromLab(scaled)), transferStrength);
            }
            float lumaRatio = max((LumaF(result) + 0.001953125) / (max(by, 0.0) + 0.001953125), 0.0);
            result = max(lerp(base * lumaRatio, result, colourStrength), 0.0);
            if (broad != 1.0 || detail != 1.0) {
                // TRP's broad/detail split, in stops: the wide part of the change is
                // estimated with four wide taps of the same result grid (radius ~1/12
                // of the image), so it needs no extra pass or texture. 1 / 1 is a no-op.
                float2 sampleSize = lowRes ? float2(lowW, lowH) : float2(width, height);
                float  delta      = log2((max(ny, 0.0) + 0.001953125) / (max(ay, 0.0) + 0.001953125));
                float2 stepUV     = float2(1.0 / 24.0, 1.0 / 24.0);
                float  broadDelta = 0.2 * (delta + DeltaAt(uv + float2(stepUV.x, 0.0), sampleSize)
                                           + DeltaAt(uv - float2(stepUV.x, 0.0), sampleSize)
                                           + DeltaAt(uv + float2(0.0, stepUV.y), sampleSize)
                                           + DeltaAt(uv - float2(0.0, stepUV.y), sampleSize));
                float  tone = (broad - 1.0) * broadDelta + (detail - 1.0) * (delta - broadDelta);
                result *= exp2(clamp(tone, -4.0, 4.0));
            }
            // Near-neutral originals must not pick up the model's colour bias; an
            // unchanged pixel skips the round trip so a no-op model stays exact.
            if (any(result != base)) {
                result = HueGuard(base, result);
            }
            float resultY = LumaF(result), maxY = max(by, 0.0) * maxRatio;
            if (resultY > maxY) {
                result *= maxY / max(resultY, 0.0000000001);
            }
            outC = min(result * white, 65504.0);
        }
    }
    if (any(outC != outC) || any(isinf(outC))) outC = 0.0;
    if ((flags & 1u) != 0u) {
        // Split comparison: keep the engine's original colour on the left, show the
        // composite on the right, and mark the boundary with a dark 2px seam. The
        // seam is a fraction of the original rather than a fixed colour: base is
        // linear HDR, so any absolute colour would be shifted by the tone map.
        if (float(p.x) < splitX) outC = baseC;
        if (abs(float(p.x) - splitX) < 1.0) outC = baseC * 0.02;
    }
    if (inside) {
        target[p] = float4(outC, 1.0);
    }
}
)hlsl";

} // namespace neurodragon::nr
