// Tintide Pigment River Shader (D3D11 vs_5_0 / ps_5_0)
// Hot-reloaded in ~0.1s on save.
// Coordinate contract: uv.x in [0, 1] left->right, uv.y = 0 at screen bottom edge, uv.y = 1 at taskbar top edge.
// Output contract: strict premultiplied alpha float4(col * alpha, alpha).

cbuffer RiverConstants : register(b0) {
    float u_maxTide;
    float u_time;
    float u_attached;
    float u_shoreline;

    float u_mouseX;
    float u_mouseE;
    float u_inProgress;
    float u_prevSeed;

    float u_currSeed;
    float u_lightTheme;
    float u_enableTrayClamp;
    float u_taskbarWidthLogical;

    float3 u_prevWin;
    float u_taskbarHeightLogical;

    float3 u_prevMid;
    float u_outProgress;

    float3 u_nextWin;
    float u_outStartStrength;

    float3 u_nextMid;
    float u_outUseLiveMask;

    float3 u_wpDeep;
    float u_pad3;

    float3 u_wpBlue;
    float u_pad4;

    float3 u_wpSkyMist;
    float u_pad5;

    float3 u_wpLavender;
    float u_pad6;

    float3 u_wpPeach;
    float u_pad7;
};

// 64 x 1 RGBA8 height & pigment field:
// R = localTide, G = localWinIn (with gentle downstream slope spread),
// B = localAttach (flush maximized/snapped only), A = localWinOutMask (exit spatial mask)
Texture2D<float4> u_tideTex : register(t0);
SamplerState u_tideSampler : register(s0);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

// Tunable tray readability constants (logical pixels & Rec.709 relative luminance)
static const float kTrayFullWidthLogical  = 210.0f; // Full clamp coverage from right edge
static const float kTrayFadeEndLogical    = 380.0f; // Soft borderless fade-out end from right edge
static const float kTrayWhiteTextMaxLuma  = 0.44f;  // Ceiling for white taskbar text (dark system theme)
static const float kTrayBlackTextMinLuma  = 0.66f;  // Floor for dark taskbar text (light system theme)
static const float kTraySoftKnee          = 0.16f;  // C1-continuous soft-knee transition width

VSOut VSMain(uint vid : SV_VertexID) {
    VSOut o;
    // Clockwise full-screen triangle in screen space (+Y down): (-1,-1) -> (-1,+3) -> (+3,-1)
    float2 ndc;
    ndc.x = (vid == 2) ? 3.0f : -1.0f;
    ndc.y = (vid == 1) ? 3.0f : -1.0f;
    o.pos = float4(ndc, 0.0f, 1.0f);
    // NDC y = -1 (bottom of screen) -> uv.y = 0.0; NDC y = +1 (top of taskbar) -> uv.y = 1.0
    o.uv = ndc * 0.5f + 0.5f;
    return o;
}

float SafeSmoothstep(float e0, float e1, float x) {
    return smoothstep(e0, max(e0 + 1e-4f, e1), x);
}

float SoftMin(float a, float b, float k) {
    float h = saturate(0.5f + 0.5f * (b - a) / max(1e-4f, k));
    return lerp(b, a, h) - k * h * (1.0f - h);
}

float SoftMax(float a, float b, float k) {
    return -SoftMin(-a, -b, k);
}

float Hash21(float2 p) {
    return frac(sin(dot(p, float2(127.1f, 311.7f))) * 43758.5453f);
}

float ValueNoise(float2 p) {
    float2 i = floor(p);
    float2 f = frac(p);
    f = f * f * (3.0f - 2.0f * f);
    return lerp(
        lerp(Hash21(i), Hash21(i + float2(1.0f, 0.0f)), f.x),
        lerp(Hash21(i + float2(0.0f, 1.0f)), Hash21(i + float2(1.0f, 1.0f)), f.x),
        f.y
    );
}

float StreamInWeight(float progress, float startT, float endT) {
    return SafeSmoothstep(startT, endT, progress);
}

float StreamOutWeight(
    float outBaseIn,
    float outProgress,
    float inStart,
    float inEnd,
    float outStart,
    float outEnd
) {
    float startW = StreamInWeight(outBaseIn, inStart, inEnd);
    float fadeOut = 1.0f - SafeSmoothstep(outStart, outEnd, outProgress);
    return startW * fadeOut;
}

// Surface-coupled braided pigment filament:
// Gently follows the local water surface contour (surfNorm, surfaceFollow) so streams bend smoothly
// down localized window/snap slopes instead of being flat-clipped, while converging width & amplitude
// gracefully in shallow water.
float LongStream(
    float2 uv,
    float tFlow,
    float tDrift,
    float startA,
    float endB,
    float baseY,
    float ampY,
    float waveFreq,
    float wavePhase,
    float maxHalfW,
    float flowRate,
    float layerLift,
    float widthScale,
    float surfNorm,
    float surfaceFollow
) {
    if (widthScale <= 0.004f || layerLift <= 0.004f) {
        return 0.0f;
    }

    float shift = 0.042f * sin(tDrift + wavePhase);
    float A = startA + shift;
    float B = endB + shift;

    float s = (uv.x - A) / max(0.2f, B - A);
    if (s <= 0.0f || s >= 1.0f) {
        return 0.0f;
    }

    float taperIn  = SafeSmoothstep(0.0f, 0.26f, s);
    float taperOut = 1.0f - SafeSmoothstep(0.74f, 1.0f, s);
    float taper = taperIn * taperOut;

    float md = abs(uv.x - u_mouseX);
    float stir = exp(-md * md * 20.0f) * u_mouseE * 0.045f * sin(uv.x * 8.0f - tFlow + wavePhase);

    float xRad = uv.x * 6.28318f;
    float undul = 0.66f * sin(xRad * waveFreq - tFlow * flowRate + wavePhase)
                + 0.34f * sin(xRad * (waveFreq * 1.63f) - tFlow * flowRate * 0.65f + wavePhase * 2.1f);

    float surfScale = lerp(1.0f, surfNorm, surfaceFollow);
    float ampScale = lerp(0.54f, 1.0f, surfNorm);
    float widthSurfScale = lerp(0.56f, 1.0f, surfNorm);

    float cy = baseY * surfScale + ampY * ampScale * undul + stir;

    float innerFlow = 0.78f + 0.22f * ValueNoise(float2(uv.x * 5.6f - tFlow * flowRate * 0.65f, uv.y * 2.2f + wavePhase));
    float widthMod  = 0.72f + 0.28f * sin(xRad * (waveFreq * 0.85f) - tFlow * flowRate * 0.9f + wavePhase + 1.2f);

    float halfW = maxHalfW * taper * widthMod * widthSurfScale * (0.28f + 0.72f * layerLift) * widthScale;
    if (halfW <= 0.002f) {
        return 0.0f;
    }

    float dist = abs(uv.y - cy);
    float feather = halfW * 0.92f + 0.024f;
    float bodyEdge0 = max(0.0f, halfW - feather * 0.52f);
    float bodyEdge1 = max(bodyEdge0 + 0.001f, halfW + feather);
    float body = 1.0f - SafeSmoothstep(bodyEdge0, bodyEdge1, dist);

    float haloRadius = halfW + feather * 0.48f;
    float halo = exp(-(dist * dist) / max(0.001f, haloRadius * haloRadius * 1.25f));

    return saturate(
        lerp(body, halo, 0.58f) *
        innerFlow *
        taper *
        SafeSmoothstep(0.0f, 0.22f, layerLift) *
        SafeSmoothstep(0.0f, 0.20f, widthScale)
    );
}

float3 ApplyTrayLuminanceProtection(float3 col, float x) {
    if (u_enableTrayClamp < 0.5f) {
        return col;
    }

    float tbWidth = max(320.0f, u_taskbarWidthLogical);
    float distFromRight = (1.0f - x) * tbWidth;

    float fullSpan = min(kTrayFullWidthLogical, tbWidth * 0.22f);
    float fadeSpan = max(fullSpan + 40.0f, min(kTrayFadeEndLogical, tbWidth * 0.36f));
    float trayMask = 1.0f - SafeSmoothstep(fullSpan, fadeSpan, distFromRight);
    if (trayMask <= 0.001f) {
        return col;
    }

    const float3 kLumaWeights = float3(0.2126f, 0.7152f, 0.0722f);
    float luma = dot(col, kLumaWeights);
    float3 adjusted = col;

    if (u_lightTheme < 0.5f) {
        // White taskbar text mode: smoothly compress highlights below kTrayWhiteTextMaxLuma.
        float targetLuma = SoftMin(luma, kTrayWhiteTextMaxLuma, kTraySoftKnee);
        float compress = saturate((luma - targetLuma) / max(luma, 1e-4f));

        float3 scaled = col * (targetLuma / max(luma, 1e-4f));
        float3 wpDarkTone = lerp(u_wpDeep, u_wpBlue, 0.35f);
        float wpDarkLuma = max(1e-4f, dot(wpDarkTone, kLumaWeights));
        float3 wpMatched = saturate(wpDarkTone * (targetLuma / wpDarkLuma));

        float maxC = max(col.r, max(col.g, col.b));
        float minC = min(col.r, min(col.g, col.b));
        float chroma = maxC - minC;
        float achromatic = 1.0f - SafeSmoothstep(0.06f, 0.28f, chroma);

        adjusted = lerp(scaled, wpMatched, compress * (0.18f + 0.24f * achromatic));
    } else {
        // Dark taskbar text mode: smoothly lift shadows above kTrayBlackTextMinLuma with a soft mist tint.
        float targetLuma = SoftMax(luma, kTrayBlackTextMinLuma, kTraySoftKnee);
        float3 lightMist = lerp(float3(0.95f, 0.97f, 0.99f), u_wpSkyMist, 0.22f);
        float lightMistLuma = max(0.80f, dot(lightMist, kLumaWeights));
        float lift = saturate((targetLuma - luma) / max(1e-4f, lightMistLuma - luma));
        adjusted = lerp(col, lightMist, lift);
    }

    return lerp(col, adjusted, trayMask);
}

float4 PSMain(VSOut i) : SV_Target {
    if (u_maxTide <= 0.001f && u_shoreline <= 0.001f) {
        return float4(0.0f, 0.0f, 0.0f, 0.0f);
    }

    float2 uv = float2(saturate(i.uv.x), saturate(i.uv.y));
    float x = uv.x;
    float y = uv.y;
    float tFlow = u_time;
    float tDrift = u_time * 0.07f;

    // 1D fluid height & window-pigment field
    float4 tideSample = u_tideTex.Sample(u_tideSampler, float2(x, 0.5f));
    float localTide = tideSample.r;
    float localWinIn = tideSample.g;
    float localAttach = tideSample.b;
    float localWinOutMask = (u_outUseLiveMask > 0.5f) ? max(localWinIn, tideSample.a) : tideSample.a;

    // 1. 0 ~ 5px flowing micro-river along the bottom edge
    float w1 = 0.5f + 0.5f * sin(x * 5.4f - tFlow * 0.78f);
    float w2 = 0.5f + 0.5f * sin(x * 11.2f - tFlow * 0.52f + 1.8f);
    float w3 = 0.5f + 0.5f * sin(x * 2.6f - tFlow * 0.28f + 3.4f);
    float shoreRaw = saturate(0.54f * w1 + 0.28f * w2 + 0.18f * w3);
    float shoreShape = (shoreRaw > 1e-5f) ? pow(shoreRaw, 1.35f) : 0.0f;
    float shorePeakNorm = clamp(5.3f / max(24.0f, u_taskbarHeightLogical), 0.06f, 0.20f);
    float shoreH = (shorePeakNorm * shoreShape) * u_shoreline;

    float freeWave = 0.068f * sin(x * 5.2f - tFlow * 0.85f) + 0.038f * sin(x * 8.4f - tFlow * 0.55f + 1.1f);
    float attachHere = max(u_attached, localAttach * 0.92f);

    float tideSurfDetached = shoreH + localTide * (1.06f - shoreH) + freeWave * SafeSmoothstep(0.02f, 0.22f, localTide);
    float tideSurfAttached = shoreH + localTide * (1.20f - shoreH);
    float surfaceY = lerp(tideSurfDetached, tideSurfAttached, attachHere);
    float surfNorm = clamp(surfaceY, 0.14f, 1.0f);

    float motionFeather = lerp(0.28f, 0.18f, attachHere);
    float featherSpan = lerp(0.038f, motionFeather, SafeSmoothstep(0.01f, 0.20f, localTide));
    float sLow = max(0.0f, surfaceY - featherSpan);
    float sHigh = max(sLow + 0.024f, surfaceY + lerp(0.024f, 0.050f, SafeSmoothstep(0.01f, 0.18f, localTide)));
    float surfaceMask = 1.0f - SafeSmoothstep(sLow, sHigh, y);

    // Soften top edge when detached (leaving fullscreen or floating small window dipped into taskbar)
    float topFadeStart = clamp(0.62f + freeWave * 0.62f, 0.48f, 0.78f);
    float detachTopFade = 1.0f - SafeSmoothstep(topFadeStart, 0.99f, y);
    surfaceMask *= lerp(detachTopFade, 1.0f, attachHere);

    // Progressive multi-layer tide survival thresholds (9 -> 7 -> 5 -> 3 streams as local water shallows)
    float liftWpBase1  = max(u_shoreline * 0.48f * SafeSmoothstep(0.015f, 0.09f, shoreH), SafeSmoothstep(0.00f, 0.24f, localTide));
    float liftWpBase2  = max(u_shoreline * 0.36f * SafeSmoothstep(0.020f, 0.10f, shoreH), SafeSmoothstep(0.00f, 0.32f, localTide));
    float liftWpWarm   = SafeSmoothstep(0.14f, 0.52f, localTide);
    float liftWinLow   = SafeSmoothstep(0.18f, 0.56f, localTide); // Slender window vanguard survives down slopes
    float liftWpWeaveL = SafeSmoothstep(0.24f, 0.68f, localTide);
    float liftWpWeaveR = SafeSmoothstep(0.32f, 0.76f, localTide);
    float liftWinMid   = SafeSmoothstep(0.34f, 0.78f, localTide);
    float liftWpSky    = SafeSmoothstep(0.48f, 0.88f, localTide);
    float liftWinMain  = SafeSmoothstep(0.46f, 0.88f, localTide);

    // Staggered window-pigment inflow (bottom-up: wLow -> wMid -> wMain -> seam)
    // and top-down rightward outflow (seam -> wMain -> wMid -> wLow), C0-continuous on any handoff.
    float localIn = min(u_inProgress, localWinIn);
    float outBaseIn = min(u_outStartStrength, localWinOutMask);

    float inLowW  = StreamInWeight(localIn, 0.00f, 0.50f);
    float inMidW  = StreamInWeight(localIn, 0.22f, 0.76f);
    float inMainW = StreamInWeight(localIn, 0.44f, 0.94f);
    float inSeamW = StreamInWeight(localIn, 0.68f, 1.00f);

    float outLowW  = StreamOutWeight(outBaseIn, u_outProgress, 0.00f, 0.50f, 0.24f, 0.96f);
    float outMidW  = StreamOutWeight(outBaseIn, u_outProgress, 0.22f, 0.76f, 0.12f, 0.78f);
    float outMainW = StreamOutWeight(outBaseIn, u_outProgress, 0.44f, 0.94f, 0.00f, 0.58f);
    float outSeamW = StreamOutWeight(outBaseIn, u_outProgress, 0.68f, 1.00f, 0.00f, 0.22f);

    float outDriftX = u_outProgress * 0.54f;
    // Smoothly decouple outgoing streams from falling surface so leaving-fullscreen pigment never sinks with the wave.
    const float kActiveFollow = 0.56f;
    float outFollow = lerp(kActiveFollow, 0.14f, SafeSmoothstep(0.0f, 0.25f, u_outProgress));

    // Global right-end sweep driven by u_inProgress (never clips right-side shallowly dipped windows).
    float inLowEndX  = lerp(0.55f, 1.38f, StreamInWeight(u_inProgress, 0.00f, 0.50f));
    float inMidEndX  = lerp(0.55f, 1.38f, StreamInWeight(u_inProgress, 0.22f, 0.76f));
    float inMainEndX = lerp(0.55f, 1.38f, StreamInWeight(u_inProgress, 0.44f, 0.94f));

    float outLowEndX  = lerp(0.55f, 1.38f, StreamInWeight(u_outStartStrength, 0.00f, 0.50f)) + outDriftX * 0.18f;
    float outMidEndX  = lerp(0.55f, 1.38f, StreamInWeight(u_outStartStrength, 0.22f, 0.76f)) + outDriftX * 0.18f;
    float outMainEndX = lerp(0.55f, 1.38f, StreamInWeight(u_outStartStrength, 0.44f, 0.94f)) + outDriftX * 0.18f;

    float3 prevMidUpper = lerp(u_prevMid, u_prevWin, 0.52f);
    float3 nextMidUpper = lerp(u_nextMid, u_nextWin, 0.52f);

    // Layer 0: Wallpaper bottom bed + bottom micro-river internal shimmer
    float bedCurrent = ValueNoise(float2(x * 3.8f - tFlow * 0.26f, y * 1.6f));
    float3 col = lerp(u_wpDeep, u_wpBlue, saturate(0.42f + 0.36f * bedCurrent + 0.22f * y));

    float shoreFlowA = SafeSmoothstep(0.25f, 0.85f, sin(x * 7.8f - tFlow * 0.95f + y * 5.0f) * 0.5f + 0.5f);
    float shoreFlowB = SafeSmoothstep(0.45f, 0.92f, sin(x * 4.2f - tFlow * 0.62f + 2.3f) * 0.5f + 0.5f);
    float nearBottom = (1.0f - SafeSmoothstep(0.0f, 0.16f, y)) * u_shoreline * (1.0f - localTide * 0.75f);
    col = lerp(col, u_wpSkyMist, shoreFlowA * 0.52f * nearBottom);
    col = lerp(col, u_wpPeach, shoreFlowB * 0.34f * nearBottom);

    // Layers 1-3: Core lower wallpaper streams (persist down into shallow slopes & micro-river)
    float wpBase1 = LongStream(uv, tFlow, tDrift, -0.38f, 1.38f, 0.22f, 0.13f, 0.62f, 0.5f, 0.17f, 0.56f, liftWpBase1, 1.0f, surfNorm, kActiveFollow);
    col = lerp(col, u_wpSkyMist, wpBase1 * 0.74f);

    float wpBase2 = LongStream(uv, tFlow, tDrift, -0.42f, 1.42f, 0.14f, 0.11f, 0.50f, 2.8f, 0.15f, 0.46f, liftWpBase2, 1.0f, surfNorm, kActiveFollow);
    col = lerp(col, u_wpLavender, wpBase2 * 0.62f);

    float wpWarm = LongStream(uv, tFlow, tDrift, -0.18f, 1.44f, 0.38f, 0.17f, 0.58f, 4.4f, 0.14f, 0.54f, liftWpWarm, 1.0f, surfNorm, kActiveFollow);
    col = lerp(col, u_wpPeach, wpWarm * 0.56f);

    // Layer 4: Window stream #1 (slender vanguard braided deep into lower-mid water; Old & New share exact Z-layer)
    if (outLowW > 0.004f) {
        float wLowOld = LongStream(uv, tFlow, tDrift, -0.34f + outDriftX * 0.78f, outLowEndX, 0.46f, 0.19f, 0.72f, 1.4f + u_prevSeed, 0.13f, 0.64f, liftWinLow, outLowW, surfNorm, outFollow);
        col = lerp(col, u_prevMid, wLowOld * 0.68f * outLowW);
    }
    if (inLowW > 0.004f) {
        float wLowNew = LongStream(uv, tFlow, tDrift, -0.34f, inLowEndX, 0.46f, 0.19f, 0.72f, 1.4f + u_currSeed, 0.13f, 0.64f, liftWinLow, inLowW, surfNorm, kActiveFollow);
        col = lerp(col, u_nextMid, wLowNew * 0.68f * inLowW);
    }

    // Layers 5-6: Mid-upper wallpaper interlacing streams (drawn OVER wLow for true braiding across Left/Mid/Right)
    float wpWeaveL = LongStream(uv, tFlow, tDrift, -0.36f, 1.02f, 0.66f, 0.18f, 0.68f, 3.5f, 0.13f, 0.60f, liftWpWeaveL, 1.0f, surfNorm, kActiveFollow);
    col = lerp(col, u_wpSkyMist, wpWeaveL * 0.66f);

    float3 wpWeaveRCol = lerp(u_wpLavender, u_wpPeach, 0.35f);
    float wpWeaveR = LongStream(uv, tFlow, tDrift, 0.22f, 1.42f, 0.60f, 0.17f, 0.64f, 0.9f, 0.12f, 0.58f, liftWpWeaveR, 1.0f, surfNorm, kActiveFollow);
    col = lerp(col, wpWeaveRCol, wpWeaveR * 0.58f);

    // Layer 7: Window stream #2 (mid-upper main ribbon; Old & New share exact Z-layer)
    if (outMidW > 0.004f) {
        float wMidOld = LongStream(uv, tFlow, tDrift, -0.32f + outDriftX * 0.92f, outMidEndX, 0.68f, 0.18f, 0.66f, 2.7f + u_prevSeed, 0.13f, 0.68f, liftWinMid, outMidW, surfNorm, outFollow);
        col = lerp(col, prevMidUpper, wMidOld * 0.74f * outMidW);
    }
    if (inMidW > 0.004f) {
        float wMidNew = LongStream(uv, tFlow, tDrift, -0.32f, inMidEndX, 0.68f, 0.18f, 0.66f, 2.7f + u_currSeed, 0.13f, 0.68f, liftWinMid, inMidW, surfNorm, kActiveFollow);
        col = lerp(col, nextMidUpper, wMidNew * 0.74f * inMidW);
    }

    // Layer 8: Slender high-altitude wallpaper ribbon (OVER wMid, UNDER wMain — breaks up dark top slab evenly across center & right)
    float wpSkyRibbon = LongStream(uv, tFlow, tDrift, -0.28f, 1.34f, 0.76f, 0.14f, 0.78f, 5.2f, 0.10f, 0.62f, liftWpSky, 1.0f, surfNorm, kActiveFollow);
    col = lerp(col, u_wpSkyMist, wpSkyRibbon * 0.54f);

    // Layer 9: Window stream #3 (top anchor ribbon; Old & New share exact Z-layer)
    if (outMainW > 0.004f) {
        float wMainOld = LongStream(uv, tFlow, tDrift, -0.35f + outDriftX, outMainEndX, 0.88f, 0.12f, 0.58f, 4.1f + u_prevSeed, 0.15f, 0.64f, liftWinMain, outMainW, surfNorm, outFollow);
        col = lerp(col, u_prevWin, wMainOld * 0.86f * outMainW);
    }
    if (inMainW > 0.004f) {
        float wMainNew = LongStream(uv, tFlow, tDrift, -0.35f, inMainEndX, 0.88f, 0.12f, 0.58f, 4.1f + u_currSeed, 0.15f, 0.64f, liftWinMain, inMainW, surfNorm, kActiveFollow);
        col = lerp(col, u_nextWin, wMainNew * 0.86f * inMainW);
    }

    // Layer 10: Top seam melt with active window bottom edge (seals last on enter, releases first on exit)
    float seamWeightSum = outSeamW + inSeamW;
    if (seamWeightSum > 0.004f && attachHere > 0.004f) {
        float3 seamWinCol = (u_prevWin * outSeamW + u_nextWin * inSeamW) / max(seamWeightSum, 1e-4f);
        float seamMelt = SafeSmoothstep(0.87f, 1.0f, y) * liftWinMain * attachHere * saturate(seamWeightSum);
        col = lerp(col, seamWinCol, seamMelt * 0.62f);
    }

    // Right-side system tray readability protection (uniform soft-knee clamp/floor)
    col = ApplyTrayLuminanceProtection(col, x);

    // Presence: allow 0~5px micro-river to fade naturally to 0 in its deepest troughs
    float shorePresence = u_shoreline * SafeSmoothstep(0.008f, 0.045f, shoreH) * 0.94f;
    float riverPresence = max(shorePresence, SafeSmoothstep(0.0f, 0.18f, localTide));
    float alpha = saturate(surfaceMask * riverPresence);

    return float4(saturate(col) * alpha, alpha);
}
