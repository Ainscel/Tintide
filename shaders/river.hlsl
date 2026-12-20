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
    float u_dualSplitWeight;

    float3 u_wpBlue;
    float u_splitBoundaryX;

    float3 u_wpSkyMist;
    float u_secInProgress;

    float3 u_wpLavender;
    float u_secOutProgress;

    float3 u_wpPeach;
    float u_secOutStartStrength;

    float3 u_secPrevWin;
    float u_secOutUseLiveMask;

    float3 u_secPrevMid;
    float u_secPrevSeed;

    float3 u_secNextWin;
    float u_secCurrSeed;

    float3 u_secNextMid;
    float u_windowColorScale;

    float u_streamSharpness;
    float u_slopeFlowFollow;
    float u_pad1;
    float u_pad2;
};

// 64 x 1 RGBA8 height & pigment field:
// R = localTide, G = localWinIn (with symmetric slope spread),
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

// Water-column compressed braided pigment filament with dispersed thin-out behavior:
// 1. Maps stream center (baseY) & undulation tightly inside the local water column [0, waterTop]
//    so upper streams compress & bend along localized slopes rather than getting flat-clipped.
// 2. When layerLift drops, narrows width down into a slender filament first before feathering out.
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
    float waterTop,
    float surfaceFollow
) {
    if (widthScale <= 0.004f || layerLift <= 0.004f) {
        return 0.0f;
    }

    float shift = 0.042f * sin(tDrift + wavePhase);
    float A = startA + shift;
    float B = endB + shift;

    float s = (uv.x - A) / max(0.18f, B - A);
    if (s <= 0.0f || s >= 1.0f) {
        return 0.0f;
    }

    float taperIn  = SafeSmoothstep(0.0f, 0.24f, s);
    float taperOut = 1.0f - SafeSmoothstep(0.76f, 1.0f, s);
    float taper = taperIn * taperOut;

    float md = abs(uv.x - u_mouseX);
    float stir = exp(-md * md * 20.0f) * u_mouseE * 0.045f * sin(uv.x * 8.0f - tFlow + wavePhase);

    float xRad = uv.x * 6.28318f;
    float undul = 0.66f * sin(xRad * waveFreq - tFlow * flowRate + wavePhase)
                + 0.34f * sin(xRad * (waveFreq * 1.63f) - tFlow * flowRate * 0.65f + wavePhase * 2.1f);

    float surfScale = lerp(1.0f, waterTop, surfaceFollow);
    float ampScale = lerp(0.18f, 1.0f, surfScale);
    float widthSurfScale = lerp(0.30f, 1.0f, pow(saturate(surfScale), 0.72f));

    float cy = baseY * surfScale + ampY * ampScale * undul + stir;

    float innerFlow = 0.78f + 0.22f * ValueNoise(float2(uv.x * 5.6f - tFlow * flowRate * 0.65f, uv.y * 2.2f + wavePhase));
    float widthMod  = 0.72f + 0.28f * sin(xRad * (waveFreq * 0.85f) - tFlow * flowRate * 0.9f + wavePhase + 1.2f);

    // Narrow filament width super-linearly before fading opacity so thinning streams dissolve gracefully.
    float thinFactor = pow(saturate(layerLift), 1.35f);
    float halfW = maxHalfW * taper * widthMod * widthSurfScale * (0.08f + 0.92f * thinFactor) * widthScale;
    if (halfW <= 0.0015f) {
        return 0.0f;
    }

    float dist = abs(uv.y - cy);
    float sharp = saturate(u_streamSharpness);
    float featherMul = (sharp < 0.5f)
        ? lerp(1.70f, 1.00f, sharp * 2.0f)
        : lerp(1.00f, 0.38f, (sharp - 0.5f) * 2.0f);
    float haloMix = (sharp < 0.5f)
        ? lerp(0.84f, 0.56f, sharp * 2.0f)
        : lerp(0.56f, 0.22f, (sharp - 0.5f) * 2.0f);

    float feather = (halfW * 0.90f + 0.018f * surfScale * (0.35f + 0.65f * thinFactor)) * featherMul;
    float bodyEdge0 = max(0.0f, halfW - feather * 0.52f);
    float bodyEdge1 = max(bodyEdge0 + 0.001f, halfW + feather);
    float body = 1.0f - SafeSmoothstep(bodyEdge0, bodyEdge1, dist);

    float haloRadius = halfW + feather * 0.46f;
    float halo = exp(-(dist * dist) / max(0.0004f, haloRadius * haloRadius * 1.25f));

    return saturate(
        lerp(body, halo, haloMix) *
        innerFlow *
        taper *
        SafeSmoothstep(0.0f, 0.30f, layerLift) *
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

    // Effective visible water column top for stream compression:
    // keeps upper streams comfortably tucked inside the visible water body on detached slopes.
    float waterTop = clamp(
        surfaceY - 0.06f * (1.0f - attachHere) * SafeSmoothstep(0.08f, 0.35f, localTide),
        0.08f,
        1.0f
    );

    float motionFeather = lerp(0.28f, 0.18f, attachHere);
    float featherSpan = lerp(0.038f, motionFeather, SafeSmoothstep(0.01f, 0.20f, localTide));
    float sLow = max(0.0f, surfaceY - featherSpan);
    float sHigh = max(sLow + 0.024f, surfaceY + lerp(0.024f, 0.050f, SafeSmoothstep(0.01f, 0.18f, localTide)));
    float surfaceMask = 1.0f - SafeSmoothstep(sLow, sHigh, y);

    // Soften top edge when detached (leaving fullscreen or floating small window dipped into taskbar)
    float topFadeStart = clamp(0.62f + freeWave * 0.62f, 0.48f, 0.78f);
    float detachTopFade = 1.0f - SafeSmoothstep(topFadeStart, 0.99f, y);
    surfaceMask *= lerp(detachTopFade, 1.0f, attachHere);

    // Dispersed vertical thinning thresholds (Step 2A-2):
    // Instead of stripping streams monotonically from top to bottom, middle/off-center tiers thin out first
    // while top & bottom guard streams stay compressed along the entire water contour.
    float liftWinMain  = SafeSmoothstep(0.16f, 0.52f, localTide); // #1 (baseY=0.88) Tier 3: top window guard
    float liftWpSky    = SafeSmoothstep(0.04f, 0.34f, localTide); // #2 (baseY=0.78) Tier 4: top wallpaper guard
    float liftWinMid   = SafeSmoothstep(0.50f, 0.86f, localTide); // #3 (baseY=0.68) Tier 1: thins out first
    float liftWpWeaveL = SafeSmoothstep(0.28f, 0.64f, localTide); // #4 (baseY=0.62) Tier 2: thins out second
    float liftWpWeaveR = SafeSmoothstep(0.48f, 0.84f, localTide); // #5 (baseY=0.56) Tier 1: thins out first
    float liftWinLow   = SafeSmoothstep(0.24f, 0.60f, localTide); // #6 (baseY=0.46) Tier 2: thins out second
    float liftWpWarm   = SafeSmoothstep(0.44f, 0.80f, localTide); // #7 (baseY=0.36) Tier 1: thins out first
    float liftWpBase1  = max(u_shoreline * 0.48f * SafeSmoothstep(0.015f, 0.09f, shoreH), SafeSmoothstep(0.00f, 0.24f, localTide)); // #8 (baseY=0.22) Tier 4: bottom core
    float liftWpBase2  = max(u_shoreline * 0.36f * SafeSmoothstep(0.020f, 0.10f, shoreH), SafeSmoothstep(0.12f, 0.44f, localTide)); // #9 (baseY=0.13) Tier 3: lower accent

    // Staggered primary window-pigment inflow (bottom-up on desktop->window entry),
    // top-down rightward outflow (on window->desktop exit), and overlapping same-layer relay
    // on live A->B window swaps (u_outUseLiveMask > 0.5) so upper layers never expose a wallpaper gap.
    bool isSwap = (u_outUseLiveMask > 0.5f) && (u_outProgress < 0.999f) && (u_outStartStrength > 0.002f);
    float localIn = min(u_inProgress, localWinIn);
    float outBaseIn = min(u_outStartStrength, localWinOutMask);

    float inLowW, inMidW, inMainW, inSeamW;
    float outLowW, outMidW, outMainW, outSeamW;
    float outDriftX;
    float inLowEndX, inMidEndX, inMainEndX;
    float outLowEndX, outMidEndX, outMainEndX;

    if (isSwap) {
        // Overlapping same-direction relay: new streams arrive from the left before old streams fade right.
        float inLowF  = SafeSmoothstep(0.00f, 0.56f, u_inProgress);
        float inMidF  = SafeSmoothstep(0.06f, 0.64f, u_inProgress);
        float inMainF = SafeSmoothstep(0.10f, 0.70f, u_inProgress);

        float outLowF  = 1.0f - SafeSmoothstep(0.28f, 0.90f, u_outProgress);
        float outMidF  = 1.0f - SafeSmoothstep(0.34f, 0.95f, u_outProgress);
        float outMainF = 1.0f - SafeSmoothstep(0.38f, 1.00f, u_outProgress);

        inLowW  = StreamInWeight(localWinIn, 0.00f, 0.50f) * inLowF;
        inMidW  = StreamInWeight(localWinIn, 0.22f, 0.76f) * inMidF;
        inMainW = StreamInWeight(localWinIn, 0.44f, 0.94f) * inMainF;

        outLowW  = StreamInWeight(outBaseIn, 0.00f, 0.50f) * outLowF;
        outMidW  = StreamInWeight(outBaseIn, 0.22f, 0.76f) * outMidF;
        outMainW = StreamInWeight(outBaseIn, 0.44f, 0.94f) * outMainF;

        // Top seam melts continuously left-to-right (outSeamW + inSeamW == 1.0 when settled), zero wallpaper gap.
        float seamFront = lerp(-0.22f, 1.22f, SafeSmoothstep(0.08f, 0.92f, u_inProgress));
        float seamBlend = 1.0f - SafeSmoothstep(seamFront - 0.22f, seamFront + 0.22f, x);
        inSeamW  = StreamInWeight(localWinIn, 0.68f, 1.00f) * seamBlend;
        outSeamW = StreamInWeight(outBaseIn,  0.68f, 1.00f) * (1.0f - seamBlend);

        // Hold old left anchor briefly while new ribbons enter from the left, then glide right.
        outDriftX = SafeSmoothstep(0.18f, 1.00f, u_outProgress) * 0.52f;

        inLowEndX  = lerp(0.32f, 1.38f, inLowF);
        inMidEndX  = lerp(0.32f, 1.38f, inMidF);
        inMainEndX = lerp(0.32f, 1.38f, inMainF);

        outLowEndX  = lerp(0.55f, 1.38f, StreamInWeight(u_outStartStrength, 0.00f, 0.50f)) + outDriftX * 0.18f;
        outMidEndX  = lerp(0.55f, 1.38f, StreamInWeight(u_outStartStrength, 0.22f, 0.76f)) + outDriftX * 0.18f;
        outMainEndX = lerp(0.55f, 1.38f, StreamInWeight(u_outStartStrength, 0.44f, 0.94f)) + outDriftX * 0.18f;
    } else {
        inLowW  = StreamInWeight(localIn, 0.00f, 0.50f);
        inMidW  = StreamInWeight(localIn, 0.22f, 0.76f);
        inMainW = StreamInWeight(localIn, 0.44f, 0.94f);
        inSeamW = StreamInWeight(localIn, 0.68f, 1.00f);

        outLowW  = StreamOutWeight(outBaseIn, u_outProgress, 0.00f, 0.50f, 0.24f, 0.96f);
        outMidW  = StreamOutWeight(outBaseIn, u_outProgress, 0.22f, 0.76f, 0.12f, 0.78f);
        outMainW = StreamOutWeight(outBaseIn, u_outProgress, 0.44f, 0.94f, 0.00f, 0.58f);
        outSeamW = StreamOutWeight(outBaseIn, u_outProgress, 0.68f, 1.00f, 0.00f, 0.22f);

        outDriftX = u_outProgress * 0.54f;

        // Global right-end sweep driven by u_inProgress (never clips right-side shallowly dipped windows).
        inLowEndX  = lerp(0.55f, 1.38f, StreamInWeight(u_inProgress, 0.00f, 0.50f));
        inMidEndX  = lerp(0.55f, 1.38f, StreamInWeight(u_inProgress, 0.22f, 0.76f));
        inMainEndX = lerp(0.55f, 1.38f, StreamInWeight(u_inProgress, 0.44f, 0.94f));

        outLowEndX  = lerp(0.55f, 1.38f, StreamInWeight(u_outStartStrength, 0.00f, 0.50f)) + outDriftX * 0.18f;
        outMidEndX  = lerp(0.55f, 1.38f, StreamInWeight(u_outStartStrength, 0.22f, 0.76f)) + outDriftX * 0.18f;
        outMainEndX = lerp(0.55f, 1.38f, StreamInWeight(u_outStartStrength, 0.44f, 0.94f)) + outDriftX * 0.18f;
    }

    // Active streams compress inside the local water column according to u_slopeFlowFollow (default 0.96);
    // exit wash-out decouples smoothly from falling surface so leaving pigment never sinks with the wave.
    float activeFollow = clamp(u_slopeFlowFollow, 0.20f, 1.0f);
    float outFollow = (u_outUseLiveMask > 0.5f)
        ? activeFollow
        : lerp(activeFollow, 0.14f, SafeSmoothstep(0.0f, 0.25f, u_outProgress));

    float winScale = clamp(u_windowColorScale, 0.25f, 1.875f);
    float winWidthScale = pow(winScale, 0.45f);
    float winAlphaScale = pow(winScale, 0.70f);
    float winSeamScale = (winScale < 1.0f)
        ? lerp(0.50f, 1.0f, saturate((winScale - 0.25f) / 0.75f))
        : lerp(1.0f, 1.22f, saturate((winScale - 1.0f) / 0.875f));

    float3 prevMidUpper = lerp(u_prevMid, u_prevWin, 0.52f);
    float3 nextMidUpper = lerp(u_nextMid, u_nextWin, 0.52f);

    // Dual split-screen choreography (Step 2A-2, Scheme A: long downstream dive-carry across splitX)
    float dw = saturate(u_dualSplitWeight);
    float splitX = clamp(u_splitBoundaryX, 0.15f, 0.85f);
    float crossDive = SafeSmoothstep(splitX - 0.07f, splitX + 0.11f, x) * dw;
    float crossRise = SafeSmoothstep(splitX - 0.06f, splitX + 0.10f, x);

    float leftLowBaseY  = lerp(0.46f, 0.26f, crossDive);
    float leftMidBaseY  = lerp(0.68f, 0.36f, crossDive);
    float leftMainBaseY = lerp(0.88f, 0.52f, crossDive);

    float leftLowWidthMul  = lerp(1.0f, 0.66f, crossDive) * lerp(1.0f, 1.0f - 0.45f * SafeSmoothstep(splitX + 0.30f, 1.04f, x), dw);
    float leftMidWidthMul  = lerp(1.0f, 0.64f, crossDive) * lerp(1.0f, 1.0f - 0.55f * SafeSmoothstep(splitX + 0.24f, 1.02f, x), dw);
    float leftMainWidthMul = lerp(1.0f, 0.76f, crossDive) * lerp(1.0f, 1.0f - 0.42f * SafeSmoothstep(splitX + 0.28f, 1.04f, x), dw);

    // Secondary (right pane) inflow/outflow weights (active only when dw > 0.002)
    float secInLowW = 0.0f, secInMidW = 0.0f, secInMainW = 0.0f, secInSeamW = 0.0f;
    float secOutLowW = 0.0f, secOutMidW = 0.0f, secOutMainW = 0.0f, secOutSeamW = 0.0f;
    float secOutDriftX = 0.0f;
    float secOutFollow = activeFollow;
    float secInLowEndX = 1.38f, secInMidEndX = 1.38f, secInMainEndX = 1.38f;
    float secOutLowEndX = 1.38f, secOutMidEndX = 1.38f, secOutMainEndX = 1.38f;
    float3 secPrevMidUpper = lerp(u_secPrevMid, u_secPrevWin, 0.52f);
    float3 secNextMidUpper = lerp(u_secNextMid, u_secNextWin, 0.52f);

    if (dw > 0.002f) {
        // Use max(localWinIn, tideSample.a) so right-pane wash-out remains visible both when
        // exiting split into single-window/maximized (localWinIn > 0) and when draining to desktop (tideSample.a > 0).
        bool secIsSwap = (u_secOutUseLiveMask > 0.5f) && (u_secOutProgress < 0.999f) && (u_secOutStartStrength > 0.002f);
        float secWinOutMask = max(localWinIn, tideSample.a);
        float secLocalIn = min(u_secInProgress, localWinIn);
        float secOutBaseIn = min(u_secOutStartStrength, secWinOutMask);
        float secSweepStart = min(0.95f, splitX + 0.28f);

        if (secIsSwap) {
            float sInLowF  = SafeSmoothstep(0.00f, 0.56f, u_secInProgress);
            float sInMidF  = SafeSmoothstep(0.06f, 0.64f, u_secInProgress);
            float sInMainF = SafeSmoothstep(0.10f, 0.70f, u_secInProgress);

            float sOutLowF  = 1.0f - SafeSmoothstep(0.28f, 0.90f, u_secOutProgress);
            float sOutMidF  = 1.0f - SafeSmoothstep(0.34f, 0.95f, u_secOutProgress);
            float sOutMainF = 1.0f - SafeSmoothstep(0.38f, 1.00f, u_secOutProgress);

            secInLowW  = StreamInWeight(localWinIn, 0.00f, 0.50f) * sInLowF * dw;
            secInMidW  = StreamInWeight(localWinIn, 0.22f, 0.76f) * sInMidF * dw;
            secInMainW = StreamInWeight(localWinIn, 0.44f, 0.94f) * sInMainF * dw;

            secOutLowW  = StreamInWeight(secOutBaseIn, 0.00f, 0.50f) * sOutLowF * dw;
            secOutMidW  = StreamInWeight(secOutBaseIn, 0.22f, 0.76f) * sOutMidF * dw;
            secOutMainW = StreamInWeight(secOutBaseIn, 0.44f, 0.94f) * sOutMainF * dw;

            float secSeamFront = lerp(splitX - 0.18f, 1.22f, SafeSmoothstep(0.08f, 0.92f, u_secInProgress));
            float secSeamBlend = 1.0f - SafeSmoothstep(secSeamFront - 0.18f, secSeamFront + 0.18f, x);
            secInSeamW  = StreamInWeight(localWinIn, 0.68f, 1.00f) * secSeamBlend * dw;
            secOutSeamW = StreamInWeight(secOutBaseIn, 0.68f, 1.00f) * (1.0f - secSeamBlend) * dw;

            secOutDriftX = SafeSmoothstep(0.18f, 1.00f, u_secOutProgress) * 0.52f;

            float secSwapStart = min(0.92f, splitX + 0.22f);
            secInLowEndX  = lerp(secSwapStart, 1.38f, sInLowF);
            secInMidEndX  = lerp(secSwapStart, 1.38f, sInMidF);
            secInMainEndX = lerp(secSwapStart, 1.38f, sInMainF);

            secOutLowEndX  = lerp(secSweepStart, 1.38f, StreamInWeight(u_secOutStartStrength, 0.00f, 0.50f)) + secOutDriftX * 0.18f;
            secOutMidEndX  = lerp(secSweepStart, 1.38f, StreamInWeight(u_secOutStartStrength, 0.22f, 0.76f)) + secOutDriftX * 0.18f;
            secOutMainEndX = lerp(secSweepStart, 1.38f, StreamInWeight(u_secOutStartStrength, 0.44f, 0.94f)) + secOutDriftX * 0.18f;
        } else {
            secInLowW  = StreamInWeight(secLocalIn, 0.00f, 0.50f) * dw;
            secInMidW  = StreamInWeight(secLocalIn, 0.22f, 0.76f) * dw;
            secInMainW = StreamInWeight(secLocalIn, 0.44f, 0.94f) * dw;
            secInSeamW = StreamInWeight(secLocalIn, 0.68f, 1.00f) * dw;

            secOutLowW  = StreamOutWeight(secOutBaseIn, u_secOutProgress, 0.00f, 0.50f, 0.24f, 0.96f) * dw;
            secOutMidW  = StreamOutWeight(secOutBaseIn, u_secOutProgress, 0.22f, 0.76f, 0.12f, 0.78f) * dw;
            secOutMainW = StreamOutWeight(secOutBaseIn, u_secOutProgress, 0.44f, 0.94f, 0.00f, 0.58f) * dw;
            secOutSeamW = StreamOutWeight(secOutBaseIn, u_secOutProgress, 0.68f, 1.00f, 0.00f, 0.22f) * dw;

            secOutDriftX = u_secOutProgress * 0.54f;

            secInLowEndX  = lerp(secSweepStart, 1.38f, StreamInWeight(u_secInProgress, 0.00f, 0.50f));
            secInMidEndX  = lerp(secSweepStart, 1.38f, StreamInWeight(u_secInProgress, 0.22f, 0.76f));
            secInMainEndX = lerp(secSweepStart, 1.38f, StreamInWeight(u_secInProgress, 0.44f, 0.94f));

            secOutLowEndX  = lerp(secSweepStart, 1.38f, StreamInWeight(u_secOutStartStrength, 0.00f, 0.50f)) + secOutDriftX * 0.18f;
            secOutMidEndX  = lerp(secSweepStart, 1.38f, StreamInWeight(u_secOutStartStrength, 0.22f, 0.76f)) + secOutDriftX * 0.18f;
            secOutMainEndX = lerp(secSweepStart, 1.38f, StreamInWeight(u_secOutStartStrength, 0.44f, 0.94f)) + secOutDriftX * 0.18f;
        }

        secOutFollow = (u_secOutUseLiveMask > 0.5f)
            ? activeFollow
            : lerp(activeFollow, 0.14f, SafeSmoothstep(0.0f, 0.25f, u_secOutProgress));
    }

    // Layer 0: Wallpaper bottom bed + bottom micro-river internal shimmer
    float bedCurrent = ValueNoise(float2(x * 3.8f - tFlow * 0.26f, y * 1.6f));
    float3 col = lerp(u_wpDeep, u_wpBlue, saturate(0.42f + 0.36f * bedCurrent + 0.22f * y));

    float shoreFlowA = SafeSmoothstep(0.25f, 0.85f, sin(x * 7.8f - tFlow * 0.95f + y * 5.0f) * 0.5f + 0.5f);
    float shoreFlowB = SafeSmoothstep(0.45f, 0.92f, sin(x * 4.2f - tFlow * 0.62f + 2.3f) * 0.5f + 0.5f);
    float nearBottom = (1.0f - SafeSmoothstep(0.0f, 0.16f, y)) * u_shoreline * (1.0f - localTide * 0.75f);
    col = lerp(col, u_wpSkyMist, shoreFlowA * 0.52f * nearBottom);
    col = lerp(col, u_wpPeach, shoreFlowB * 0.34f * nearBottom);

    // Layers 1-3: Core lower wallpaper streams (persist down into shallow slopes & micro-river)
    float wpBase1 = LongStream(uv, tFlow, tDrift, -0.38f, 1.38f, 0.22f, 0.13f, 0.62f, 0.5f, 0.17f, 0.56f, liftWpBase1, 1.0f, waterTop, activeFollow);
    col = lerp(col, u_wpSkyMist, wpBase1 * 0.74f);

    float wpBase2 = LongStream(uv, tFlow, tDrift, -0.42f, 1.42f, 0.13f, 0.10f, 0.50f, 2.8f, 0.15f, 0.46f, liftWpBase2, 1.0f, waterTop, activeFollow);
    col = lerp(col, u_wpLavender, wpBase2 * 0.62f);

    float wpWarm = LongStream(uv, tFlow, tDrift, -0.18f, 1.44f, 0.36f, 0.16f, 0.58f, 4.4f, 0.14f, 0.54f, liftWpWarm, 1.0f, waterTop, activeFollow);
    col = lerp(col, u_wpPeach, wpWarm * 0.56f);

    // Layer 4: Primary window stream #1 (vanguard braided deep into lower-mid water; dips slightly past splitX)
    float outLowWLeft = outLowW * leftLowWidthMul;
    float inLowWLeft  = inLowW * leftLowWidthMul;
    if (outLowWLeft > 0.004f) {
        float wLowOld = LongStream(uv, tFlow, tDrift, -0.34f + outDriftX * 0.78f, outLowEndX, leftLowBaseY, 0.18f, 0.72f, 1.4f + u_prevSeed, 0.13f * winWidthScale, 0.64f, liftWinLow, outLowWLeft, waterTop, outFollow);
        col = lerp(col, u_prevMid, saturate(wLowOld * 0.68f * winAlphaScale * saturate(outLowWLeft)));
    }
    if (inLowWLeft > 0.004f) {
        float wLowNew = LongStream(uv, tFlow, tDrift, -0.34f, inLowEndX, leftLowBaseY, 0.18f, 0.72f, 1.4f + u_currSeed, 0.13f * winWidthScale, 0.64f, liftWinLow, inLowWLeft, waterTop, activeFollow);
        col = lerp(col, u_nextMid, saturate(wLowNew * 0.68f * winAlphaScale * saturate(inLowWLeft)));
    }

    // Layers 5-6: Mid-upper wallpaper interlacing streams (drawn OVER wLow for true braiding across Left/Mid/Right)
    float wpWeaveL = LongStream(uv, tFlow, tDrift, -0.36f, 1.02f, 0.62f, 0.17f, 0.68f, 3.5f, 0.13f, 0.60f, liftWpWeaveL, 1.0f, waterTop, activeFollow);
    col = lerp(col, u_wpSkyMist, wpWeaveL * 0.66f);

    float3 wpWeaveRCol = lerp(u_wpLavender, u_wpPeach, 0.35f);
    float wpWeaveR = LongStream(uv, tFlow, tDrift, 0.22f, 1.42f, 0.56f, 0.16f, 0.64f, 0.9f, 0.12f, 0.58f, liftWpWeaveR, 1.0f, waterTop, activeFollow);
    col = lerp(col, wpWeaveRCol, wpWeaveR * 0.58f);

    // Layer 7: Primary window stream #2 (mid-upper ribbon; dives into lower-mid right half when dual-split)
    float outMidWLeft = outMidW * leftMidWidthMul;
    float inMidWLeft  = inMidW * leftMidWidthMul;
    if (outMidWLeft > 0.004f) {
        float wMidOld = LongStream(uv, tFlow, tDrift, -0.32f + outDriftX * 0.92f, outMidEndX, leftMidBaseY, 0.17f, 0.66f, 2.7f + u_prevSeed, 0.13f * winWidthScale, 0.68f, liftWinMid, outMidWLeft, waterTop, outFollow);
        col = lerp(col, prevMidUpper, saturate(wMidOld * 0.74f * winAlphaScale * saturate(outMidWLeft)));
    }
    if (inMidWLeft > 0.004f) {
        float wMidNew = LongStream(uv, tFlow, tDrift, -0.32f, inMidEndX, leftMidBaseY, 0.17f, 0.66f, 2.7f + u_currSeed, 0.13f * winWidthScale, 0.68f, liftWinMid, inMidWLeft, waterTop, activeFollow);
        col = lerp(col, nextMidUpper, saturate(wMidNew * 0.74f * winAlphaScale * saturate(inMidWLeft)));
    }

    // Layer 8: Slender high-altitude wallpaper guard ribbon (stays compressed right under crest on pure-wallpaper waves)
    float wpSkyRibbon = LongStream(uv, tFlow, tDrift, -0.28f, 1.34f, 0.78f, 0.13f, 0.78f, 5.2f, 0.10f, 0.62f, liftWpSky, 1.0f, waterTop, activeFollow);
    col = lerp(col, u_wpSkyMist, wpSkyRibbon * 0.56f);

    // Layer 9A: Primary window stream #3 (top anchor on left/single; dives smoothly to y=0.52 past splitX and carries long)
    float outMainWLeft = outMainW * leftMainWidthMul;
    float inMainWLeft  = inMainW * leftMainWidthMul;
    if (outMainWLeft > 0.004f) {
        float wMainOld = LongStream(uv, tFlow, tDrift, -0.35f + outDriftX, outMainEndX, leftMainBaseY, 0.11f, 0.58f, 4.1f + u_prevSeed, 0.15f * winWidthScale, 0.64f, liftWinMain, outMainWLeft, waterTop, outFollow);
        col = lerp(col, u_prevWin, saturate(wMainOld * 0.86f * winAlphaScale * saturate(outMainWLeft)));
    }
    if (inMainWLeft > 0.004f) {
        float wMainNew = LongStream(uv, tFlow, tDrift, -0.35f, inMainEndX, leftMainBaseY, 0.11f, 0.58f, 4.1f + u_currSeed, 0.15f * winWidthScale, 0.64f, liftWinMain, inMainWLeft, waterTop, activeFollow);
        col = lerp(col, u_nextWin, saturate(wMainNew * 0.86f * winAlphaScale * saturate(inMainWLeft)));
    }

    // Layer 9B: Secondary (right split pane) ascending streams crossing OVER diving left streams at splitX
    if (dw > 0.002f) {
        float rightMidBaseY  = lerp(0.42f, 0.68f, crossRise);
        float rightMainBaseY = lerp(0.54f, 0.88f, crossRise);

        if (secOutLowW > 0.004f) {
            float rLowOld = LongStream(uv, tFlow, tDrift, splitX + 0.00f + secOutDriftX * 0.78f, secOutLowEndX, 0.46f, 0.17f, 0.74f, 1.9f + u_secPrevSeed, 0.12f * winWidthScale, 0.64f, liftWinLow, secOutLowW, waterTop, secOutFollow);
            col = lerp(col, u_secPrevMid, saturate(rLowOld * 0.68f * winAlphaScale * saturate(secOutLowW)));
        }
        if (secInLowW > 0.004f) {
            float rLowNew = LongStream(uv, tFlow, tDrift, splitX + 0.00f, secInLowEndX, 0.46f, 0.17f, 0.74f, 1.9f + u_secCurrSeed, 0.12f * winWidthScale, 0.64f, liftWinLow, secInLowW, waterTop, activeFollow);
            col = lerp(col, u_secNextMid, saturate(rLowNew * 0.68f * winAlphaScale * saturate(secInLowW)));
        }

        if (secOutMidW > 0.004f) {
            float rMidOld = LongStream(uv, tFlow, tDrift, splitX - 0.05f + secOutDriftX * 0.92f, secOutMidEndX, rightMidBaseY, 0.16f, 0.68f, 3.2f + u_secPrevSeed, 0.13f * winWidthScale, 0.68f, liftWinMid, secOutMidW, waterTop, secOutFollow);
            col = lerp(col, secPrevMidUpper, saturate(rMidOld * 0.74f * winAlphaScale * saturate(secOutMidW)));
        }
        if (secInMidW > 0.004f) {
            float rMidNew = LongStream(uv, tFlow, tDrift, splitX - 0.05f, secInMidEndX, rightMidBaseY, 0.16f, 0.68f, 3.2f + u_secCurrSeed, 0.13f * winWidthScale, 0.68f, liftWinMid, secInMidW, waterTop, activeFollow);
            col = lerp(col, secNextMidUpper, saturate(rMidNew * 0.74f * winAlphaScale * saturate(secInMidW)));
        }

        if (secOutMainW > 0.004f) {
            float rMainOld = LongStream(uv, tFlow, tDrift, splitX - 0.08f + secOutDriftX, secOutMainEndX, rightMainBaseY, 0.11f, 0.60f, 4.7f + u_secPrevSeed, 0.15f * winWidthScale, 0.64f, liftWinMain, secOutMainW, waterTop, secOutFollow);
            col = lerp(col, u_secPrevWin, saturate(rMainOld * 0.86f * winAlphaScale * saturate(secOutMainW)));
        }
        if (secInMainW > 0.004f) {
            float rMainNew = LongStream(uv, tFlow, tDrift, splitX - 0.08f, secInMainEndX, rightMainBaseY, 0.11f, 0.60f, 4.7f + u_secCurrSeed, 0.15f * winWidthScale, 0.64f, liftWinMain, secInMainW, waterTop, activeFollow);
            col = lerp(col, u_secNextWin, saturate(rMainNew * 0.86f * winAlphaScale * saturate(secInMainW)));
        }
    }

    // Layer 10: Independent top seam melt with active window bottom edge(s)
    float leftSeamWeightSum = outSeamW + inSeamW;
    float rightSeamWeightSum = secOutSeamW + secInSeamW;
    if ((leftSeamWeightSum > 0.004f || rightSeamWeightSum > 0.004f) && attachHere > 0.004f) {
        float3 leftSeamCol = (u_prevWin * outSeamW + u_nextWin * inSeamW) / max(leftSeamWeightSum, 1e-4f);
        float3 rightSeamCol = (u_secPrevWin * secOutSeamW + u_secNextWin * secInSeamW) / max(rightSeamWeightSum, 1e-4f);
        float sideR = SafeSmoothstep(splitX - 0.022f, splitX + 0.022f, x) * dw;
        float rightShare = sideR * SafeSmoothstep(0.0f, 0.25f, rightSeamWeightSum);
        float3 seamWinCol = lerp(leftSeamCol, rightSeamCol, rightShare);
        float seamStrength = lerp(
            saturate(leftSeamWeightSum),
            max(saturate(rightSeamWeightSum), saturate(leftSeamWeightSum) * (1.0f - sideR)),
            sideR
        );
        float seamMelt = SafeSmoothstep(0.87f, 1.0f, y) * liftWinMain * attachHere * saturate(seamStrength);
        col = lerp(col, seamWinCol, saturate(seamMelt * 0.62f * winSeamScale));
    }

    // Right-side system tray readability protection (uniform soft-knee clamp/floor)
    col = ApplyTrayLuminanceProtection(col, x);

    // Presence: allow 0~5px micro-river to fade naturally to 0 in its deepest troughs
    float shorePresence = u_shoreline * SafeSmoothstep(0.008f, 0.045f, shoreH) * 0.94f;
    float riverPresence = max(shorePresence, SafeSmoothstep(0.0f, 0.18f, localTide));
    float alpha = saturate(surfaceMask * riverPresence);

    return float4(saturate(col) * alpha, alpha);
}
