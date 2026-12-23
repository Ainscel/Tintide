// Tintide Pigment River Shader (D3D11 vs_5_0 / ps_5_0)
// Hot-reloaded in ~0.1s on save.
// Coordinate contract: uv.x in [0, 1] left->right, uv.y = 0 at screen bottom edge, uv.y = 1 at taskbar top edge.
// Output contract: strict premultiplied alpha float4(col * alpha, alpha).

static const int kMaxPigmentLayers = 8;

struct PigmentLayerCB {
    float3 winRgb;
    float  inProgress;

    float3 midRgb;
    float  outProgress;

    float  seed;
    float  mode;           // 0=Inactive, 1=ActiveRise, 2=ActiveSwap, 3=OutSwap, 4=OutExit
    float  enteredViaSwap; // 0.0 or 1.0
    float  pad;
};

cbuffer RiverConstants : register(b0) {
    float u_maxTide;
    float u_time;
    float u_attached;
    float u_shoreline;

    float u_mouseX;
    float u_mouseE;
    float u_lightTheme;
    float u_enableTrayClamp;

    float u_taskbarWidthLogical;
    float u_taskbarHeightLogical;
    float u_dualSplitWeight;
    float u_splitBoundaryX;

    float u_dualSplitDive;
    float u_padSplit1;
    float u_padSplit2;
    float u_padSplit3;

    float3 u_wpDeep;
    float  u_windowColorScale;

    float3 u_wpBlue;
    float  u_streamSharpness;

    float3 u_wpSkyMist;
    float  u_slopeFlowFollow;

    float3 u_wpLavender;
    float  u_shorelineMinPx;

    float3 u_wpPeach;
    float  u_shorelineMaxPx;

    PigmentLayerCB u_primaryLayers[kMaxPigmentLayers];
    PigmentLayerCB u_secondaryLayers[kMaxPigmentLayers];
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

struct EvaluatedLayer {
    float  wLow;
    float  wMid;
    float  wMain;
    float  wSeam;
    float  driftX;
    float  endLowX;
    float  endMidX;
    float  endMainX;
    float  follow;
    float3 winRgb;
    float3 midRgb;
    float3 midUpperRgb;
    float  seed;
};

// Tunable tray readability constants (logical pixels & Rec.709 relative luminance)
static const float kTrayFullWidthLogical  = 145.0f; // Core tray + clock coverage from right edge
static const float kTrayFadeEndLogical    = 245.0f; // Soft borderless fade-out end from right edge
static const float kTrayWhiteTextMaxLuma  = 0.68f;  // Center-band ceiling for white taskbar text (dark system theme)
static const float kTrayBlackTextMinLuma  = 0.52f;  // Center-band floor for dark taskbar text (light system theme)
static const float kTraySoftKnee          = 0.07f;  // Tight C1-continuous soft-knee so normal tones stay untouched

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

// Evaluates a single concurrent pigment stream layer with strict C0 continuity across
// ActiveRise -> OutSwap/OutExit and ActiveSwap -> OutSwap/OutExit handoffs at outProgress == 0.
EvaluatedLayer EvalPigmentLayer(
    PigmentLayerCB L,
    float x,
    float localWinIn,
    float tideOutMask,
    float activeFollow,
    float riseStartX,
    float swapStartX,
    float seamStartX,
    float seamFeather,
    float weightMul,
    bool alwaysIncludeLiveMaskInOut
) {
    EvaluatedLayer ev;
    ev.wLow = 0.0f;
    ev.wMid = 0.0f;
    ev.wMain = 0.0f;
    ev.wSeam = 0.0f;
    ev.driftX = 0.0f;
    ev.endLowX = 1.38f;
    ev.endMidX = 1.38f;
    ev.endMainX = 1.38f;
    ev.follow = activeFollow;
    ev.winRgb = L.winRgb;
    ev.midRgb = L.midRgb;
    ev.midUpperRgb = lerp(L.midRgb, L.winRgb, 0.52f);
    ev.seed = L.seed;

    if (L.mode >= 0.5f && weightMul > 0.002f) {
        if (L.mode < 1.5f) {
            // Mode 1: ActiveRise (from pure desktop or dipped small window)
            float localIn = min(L.inProgress, localWinIn);
            ev.wLow  = StreamInWeight(localIn, 0.00f, 0.50f) * weightMul;
            ev.wMid  = StreamInWeight(localIn, 0.22f, 0.76f) * weightMul;
            ev.wMain = StreamInWeight(localIn, 0.44f, 0.94f) * weightMul;
            ev.wSeam = StreamInWeight(localIn, 0.68f, 1.00f) * weightMul;

            ev.endLowX  = lerp(riseStartX, 1.38f, StreamInWeight(L.inProgress, 0.00f, 0.50f));
            ev.endMidX  = lerp(riseStartX, 1.38f, StreamInWeight(L.inProgress, 0.22f, 0.76f));
            ev.endMainX = lerp(riseStartX, 1.38f, StreamInWeight(L.inProgress, 0.44f, 0.94f));
        } else if (L.mode < 2.5f) {
            // Mode 2: ActiveSwap (live A->B window color switch arriving from the left)
            float inLowF  = SafeSmoothstep(0.00f, 0.56f, L.inProgress);
            float inMidF  = SafeSmoothstep(0.06f, 0.64f, L.inProgress);
            float inMainF = SafeSmoothstep(0.10f, 0.70f, L.inProgress);

            ev.wLow  = StreamInWeight(localWinIn, 0.00f, 0.50f) * inLowF  * weightMul;
            ev.wMid  = StreamInWeight(localWinIn, 0.22f, 0.76f) * inMidF  * weightMul;
            ev.wMain = StreamInWeight(localWinIn, 0.44f, 0.94f) * inMainF * weightMul;

            float seamFront = lerp(seamStartX, 1.22f, SafeSmoothstep(0.08f, 0.92f, L.inProgress));
            float seamInCov = 1.0f - SafeSmoothstep(seamFront - seamFeather, seamFront + seamFeather, x);
            ev.wSeam = StreamInWeight(localWinIn, 0.68f, 1.00f) * seamInCov * weightMul;

            ev.endLowX  = lerp(swapStartX, 1.38f, inLowF);
            ev.endMidX  = lerp(swapStartX, 1.38f, inMidF);
            ev.endMainX = lerp(swapStartX, 1.38f, inMainF);
        } else if (L.mode < 3.5f) {
            // Mode 3: OutSwap (outgoing window color gliding smoothly right during live swap)
            float outMask = max(localWinIn, tideOutMask);
            float outDrift = SafeSmoothstep(0.18f, 1.00f, L.outProgress) * 0.52f;
            float outLowF  = 1.0f - SafeSmoothstep(0.28f, 0.90f, L.outProgress);
            float outMidF  = 1.0f - SafeSmoothstep(0.34f, 0.95f, L.outProgress);
            float outMainF = 1.0f - SafeSmoothstep(0.38f, 1.00f, L.outProgress);

            float outBack = lerp(seamStartX, 1.22f, SafeSmoothstep(0.08f, 0.92f, L.outProgress));
            float seamOutRem = SafeSmoothstep(outBack - seamFeather, outBack + seamFeather, x);

            if (L.enteredViaSwap > 0.5f) {
                float peakLowF  = SafeSmoothstep(0.00f, 0.56f, L.inProgress);
                float peakMidF  = SafeSmoothstep(0.06f, 0.64f, L.inProgress);
                float peakMainF = SafeSmoothstep(0.10f, 0.70f, L.inProgress);

                ev.wLow  = StreamInWeight(outMask, 0.00f, 0.50f) * peakLowF  * outLowF  * weightMul;
                ev.wMid  = StreamInWeight(outMask, 0.22f, 0.76f) * peakMidF  * outMidF  * weightMul;
                ev.wMain = StreamInWeight(outMask, 0.44f, 0.94f) * peakMainF * outMainF * weightMul;

                float reachedFront = lerp(seamStartX, 1.22f, SafeSmoothstep(0.08f, 0.92f, L.inProgress)) + outDrift * 1.15f;
                float seamInCov = 1.0f - SafeSmoothstep(reachedFront - seamFeather, reachedFront + seamFeather, x);
                ev.wSeam = StreamInWeight(outMask, 0.68f, 1.00f) * seamInCov * seamOutRem * weightMul;

                ev.endLowX  = lerp(swapStartX, 1.38f, peakLowF)  + outDrift * 0.18f;
                ev.endMidX  = lerp(swapStartX, 1.38f, peakMidF)  + outDrift * 0.18f;
                ev.endMainX = lerp(swapStartX, 1.38f, peakMainF) + outDrift * 0.18f;
            } else {
                float outBaseIn = min(L.inProgress, outMask);
                ev.wLow  = StreamInWeight(outBaseIn, 0.00f, 0.50f) * outLowF  * weightMul;
                ev.wMid  = StreamInWeight(outBaseIn, 0.22f, 0.76f) * outMidF  * weightMul;
                ev.wMain = StreamInWeight(outBaseIn, 0.44f, 0.94f) * outMainF * weightMul;
                ev.wSeam = StreamInWeight(outBaseIn, 0.68f, 1.00f) * seamOutRem * weightMul;

                ev.endLowX  = lerp(riseStartX, 1.38f, StreamInWeight(L.inProgress, 0.00f, 0.50f)) + outDrift * 0.18f;
                ev.endMidX  = lerp(riseStartX, 1.38f, StreamInWeight(L.inProgress, 0.22f, 0.76f)) + outDrift * 0.18f;
                ev.endMainX = lerp(riseStartX, 1.38f, StreamInWeight(L.inProgress, 0.44f, 0.94f)) + outDrift * 0.18f;
            }
            ev.driftX = outDrift;
        } else {
            // Mode 4: OutExit (rapid top-down rightward wash-out decoupled from falling tide)
            float outMask = alwaysIncludeLiveMaskInOut ? max(localWinIn, tideOutMask) : tideOutMask;
            float outDrift = L.outProgress * 0.54f;
            float fadeLow  = 1.0f - SafeSmoothstep(0.24f, 0.96f, L.outProgress);
            float fadeMid  = 1.0f - SafeSmoothstep(0.12f, 0.78f, L.outProgress);
            float fadeMain = 1.0f - SafeSmoothstep(0.00f, 0.58f, L.outProgress);
            float fadeSeam = 1.0f - SafeSmoothstep(0.00f, 0.22f, L.outProgress);

            if (L.enteredViaSwap > 0.5f) {
                float peakLowF  = SafeSmoothstep(0.00f, 0.56f, L.inProgress);
                float peakMidF  = SafeSmoothstep(0.06f, 0.64f, L.inProgress);
                float peakMainF = SafeSmoothstep(0.10f, 0.70f, L.inProgress);

                ev.wLow  = StreamInWeight(outMask, 0.00f, 0.50f) * peakLowF  * fadeLow  * weightMul;
                ev.wMid  = StreamInWeight(outMask, 0.22f, 0.76f) * peakMidF  * fadeMid  * weightMul;
                ev.wMain = StreamInWeight(outMask, 0.44f, 0.94f) * peakMainF * fadeMain * weightMul;

                float reachedFront = lerp(seamStartX, 1.22f, SafeSmoothstep(0.08f, 0.92f, L.inProgress)) + outDrift * 0.50f;
                float seamInCov = 1.0f - SafeSmoothstep(reachedFront - seamFeather, reachedFront + seamFeather, x);
                ev.wSeam = StreamInWeight(outMask, 0.68f, 1.00f) * seamInCov * fadeSeam * weightMul;

                ev.endLowX  = lerp(swapStartX, 1.38f, peakLowF)  + outDrift * 0.18f;
                ev.endMidX  = lerp(swapStartX, 1.38f, peakMidF)  + outDrift * 0.18f;
                ev.endMainX = lerp(swapStartX, 1.38f, peakMainF) + outDrift * 0.18f;
            } else {
                float outBaseIn = min(L.inProgress, outMask);
                ev.wLow  = StreamInWeight(outBaseIn, 0.00f, 0.50f) * fadeLow  * weightMul;
                ev.wMid  = StreamInWeight(outBaseIn, 0.22f, 0.76f) * fadeMid  * weightMul;
                ev.wMain = StreamInWeight(outBaseIn, 0.44f, 0.94f) * fadeMain * weightMul;
                ev.wSeam = StreamInWeight(outBaseIn, 0.68f, 1.00f) * fadeSeam * weightMul;

                ev.endLowX  = lerp(riseStartX, 1.38f, StreamInWeight(L.inProgress, 0.00f, 0.50f)) + outDrift * 0.18f;
                ev.endMidX  = lerp(riseStartX, 1.38f, StreamInWeight(L.inProgress, 0.22f, 0.76f)) + outDrift * 0.18f;
                ev.endMainX = lerp(riseStartX, 1.38f, StreamInWeight(L.inProgress, 0.44f, 0.94f)) + outDrift * 0.18f;
            }
            ev.driftX = outDrift;
            ev.follow = lerp(activeFollow, 0.14f, SafeSmoothstep(0.0f, 0.25f, L.outProgress));
        }
    }

    return ev;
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
    float result = 0.0f;
    if (widthScale > 0.004f && layerLift > 0.004f) {
        float shift = 0.042f * sin(tDrift + wavePhase);
        float A = startA + shift;
        float B = endB + shift;

        float s = (uv.x - A) / max(0.18f, B - A);
        if (s > 0.0f && s < 1.0f) {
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
            if (halfW > 0.0015f) {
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

                result = saturate(
                    lerp(body, halo, haloMix) *
                    innerFlow *
                    taper *
                    SafeSmoothstep(0.0f, 0.30f, layerLift) *
                    SafeSmoothstep(0.0f, 0.20f, widthScale)
                );
            }
        }
    }
    return result;
}

float EvalTrayReadabilityMask(float x, float y) {
    if (u_enableTrayClamp < 0.5f) {
        return 0.0f;
    }
    float tbWidth = max(320.0f, u_taskbarWidthLogical);
    float distFromRight = (1.0f - x) * tbWidth;

    float fullSpan = min(kTrayFullWidthLogical, tbWidth * 0.15f);
    float fadeSpan = max(fullSpan + 48.0f, min(kTrayFadeEndLogical, tbWidth * 0.25f));
    float hMask = 1.0f - SafeSmoothstep(fullSpan, fadeSpan, distFromRight);
    // Vertical center-weighted bell curve: full protection along the middle icon/clock band (y in [0.40, 0.62]),
    // tapering smoothly to 0 toward both the bottom shoreline (y <= 0.10) and top window seam (y >= 0.92).
    float bottomRise = SafeSmoothstep(0.10f, 0.40f, y);
    float topFall    = 1.0f - SafeSmoothstep(0.62f, 0.92f, y);
    return hMask * bottomRise * topFall;
}

// Returns how strongly a pigment color conflicts with the taskbar tray text polarity (0 = harmonious, 1 = high conflict).
float EvalTrayPigmentConflict(float3 rgb) {
    const float3 kLumaWeights = float3(0.2126f, 0.7152f, 0.0722f);
    float luma = dot(rgb, kLumaWeights);
    if (u_lightTheme < 0.5f) {
        return SafeSmoothstep(0.66f, 0.94f, luma);
    }
    return SafeSmoothstep(0.36f, 0.08f, luma);
}

float3 ApplyTrayLuminanceProtection(float3 col, float trayMask) {
    float3 outputCol = col;
    if (trayMask > 0.001f) {
        const float3 kLumaWeights = float3(0.2126f, 0.7152f, 0.0722f);
        float luma = dot(col, kLumaWeights);
        float3 adjusted = col;

        if (u_lightTheme < 0.5f) {
            // White taskbar text mode: full gentle protection in center band, zero darkening at top/bottom edges.
            float targetLuma = SoftMin(luma, kTrayWhiteTextMaxLuma, kTraySoftKnee);
            float rawCompress = saturate((luma - targetLuma) / max(luma, 1e-4f));
            float gentleLuma = lerp(luma, targetLuma, 0.72f);

            float3 scaled = col * (gentleLuma / max(luma, 1e-4f));
            float scaledLuma = dot(scaled, kLumaWeights);
            float3 chromaPreserved = saturate(lerp(float3(scaledLuma, scaledLuma, scaledLuma), scaled, 1.0f + rawCompress * 0.28f));

            float3 wpDarkTone = lerp(u_wpDeep, u_wpBlue, 0.55f);
            float wpDarkLuma = max(1e-4f, dot(wpDarkTone, kLumaWeights));
            float3 wpMatched = saturate(wpDarkTone * (gentleLuma / wpDarkLuma));

            adjusted = lerp(chromaPreserved, wpMatched, rawCompress * 0.10f);
        } else {
            // Dark taskbar text mode: full gentle shadow lift in center band, zero wash-out at top/bottom edges.
            float targetLuma = SoftMax(luma, kTrayBlackTextMinLuma, kTraySoftKnee);
            float gentleLuma = lerp(luma, targetLuma, 0.72f);
            float3 lightMist = lerp(float3(0.95f, 0.97f, 0.99f), u_wpSkyMist, 0.28f);
            float lightMistLuma = max(0.80f, dot(lightMist, kLumaWeights));
            float lift = saturate((gentleLuma - luma) / max(1e-4f, lightMistLuma - luma));
            adjusted = lerp(col, lightMist, lift);
        }

        outputCol = lerp(col, adjusted, trayMask);
    }
    return outputCol;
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
    float tideOutMask = tideSample.a;

    // 1. Configurable flowing micro-river along the bottom edge (default 0 ~ 5px)
    float w1 = 0.5f + 0.5f * sin(x * 5.4f - tFlow * 0.78f);
    float w2 = 0.5f + 0.5f * sin(x * 11.2f - tFlow * 0.52f + 1.8f);
    float w3 = 0.5f + 0.5f * sin(x * 2.6f - tFlow * 0.28f + 3.4f);
    float shoreRaw = saturate(0.54f * w1 + 0.28f * w2 + 0.18f * w3);
    float shoreShape = (shoreRaw > 1e-5f) ? pow(shoreRaw, 1.35f) : 0.0f;
    float tbH = max(24.0f, u_taskbarHeightLogical);
    float shoreMinPx = clamp(u_shorelineMinPx, 0.0f, tbH * 0.5f);
    float shoreMaxPx = clamp(max(shoreMinPx, u_shorelineMaxPx), shoreMinPx, tbH * 0.5f);
    float shorePx = lerp(shoreMinPx, shoreMaxPx, shoreShape);
    float shoreH = clamp(shorePx / tbH, 0.0f, 0.50f) * u_shoreline;

    float freeWave = 0.068f * sin(x * 5.2f - tFlow * 0.85f) + 0.038f * sin(x * 8.4f - tFlow * 0.55f + 1.1f);
    float attachHere = max(u_attached, localAttach * 0.92f);

    float tideSurfDetached = shoreH + localTide * (1.06f - shoreH) + freeWave * SafeSmoothstep(0.02f, 0.22f, localTide);
    float tideSurfAttached = shoreH + localTide * (1.20f - shoreH);
    float surfaceY = lerp(tideSurfDetached, tideSurfAttached, attachHere);

    // Effective visible water column top for stream compression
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

    // Dispersed vertical thinning thresholds
    float liftWinMain  = SafeSmoothstep(0.16f, 0.52f, localTide); // #1 (baseY=0.88) Tier 3: top window guard
    float liftWpSky    = SafeSmoothstep(0.04f, 0.34f, localTide); // #2 (baseY=0.78) Tier 4: top wallpaper guard
    float liftWinMid   = SafeSmoothstep(0.50f, 0.86f, localTide); // #3 (baseY=0.68) Tier 1: thins out first
    float liftWpWeaveL = SafeSmoothstep(0.28f, 0.64f, localTide); // #4 (baseY=0.62) Tier 2: thins out second
    float liftWpWeaveR = SafeSmoothstep(0.48f, 0.84f, localTide); // #5 (baseY=0.56) Tier 1: thins out first
    float liftWinLow   = SafeSmoothstep(0.24f, 0.60f, localTide); // #6 (baseY=0.46) Tier 2: thins out second
    float liftWpWarm   = SafeSmoothstep(0.44f, 0.80f, localTide); // #7 (baseY=0.36) Tier 1: thins out first
    float liftWpBase1  = max(u_shoreline * 0.48f * SafeSmoothstep(0.015f, 0.09f, shoreH), SafeSmoothstep(0.00f, 0.24f, localTide)); // #8 (baseY=0.22) Tier 4
    float liftWpBase2  = max(u_shoreline * 0.36f * SafeSmoothstep(0.020f, 0.10f, shoreH), SafeSmoothstep(0.12f, 0.44f, localTide)); // #9 (baseY=0.13) Tier 3

    float activeFollow = clamp(u_slopeFlowFollow, 0.20f, 1.0f);
    float winScale = clamp(u_windowColorScale, 0.25f, 1.875f);
    float winWidthScale = pow(winScale, 0.45f);
    float winAlphaScale = pow(winScale, 0.70f);
    float winSeamScale = (winScale < 1.0f)
        ? lerp(0.50f, 1.0f, saturate((winScale - 0.25f) / 0.75f))
        : lerp(1.0f, 1.22f, saturate((winScale - 1.0f) / 0.875f));

    // Dual split-screen choreography (Scheme A: long downstream dive-carry across splitX)
    // Time-reversal-symmetric spatial exponential curve:
    // - Enter split (diveT: 0 -> 1): enters at normal flow speed from off-screen right and slows down as it nears splitX
    // - Exit  split (diveT: 1 -> 0): starts slowest at splitX and smoothly accelerates back to normal flow speed toward the right edge
    float dw = saturate(u_dualSplitWeight);
    float splitX = clamp(u_splitBoundaryX, 0.15f, 0.85f);
    float diveT = saturate(u_dualSplitDive);
    float diveEase = (1.0f - exp(-3.0f * diveT)) / (1.0f - exp(-3.0f));
    float diveEaseSq = diveEase * diveEase;
    float diveX = lerp(1.30f, splitX, diveEase);
    float diveSpanLeft  = lerp(0.28f, 0.09f, diveEaseSq);
    float diveSpanRight = lerp(0.32f, 0.14f, diveEaseSq);
    float crossDive = SafeSmoothstep(diveX - diveSpanLeft, diveX + diveSpanRight, x);
    float crossRise = SafeSmoothstep(splitX - 0.06f, splitX + 0.10f, x);

    float leftLowBaseY  = lerp(0.46f, 0.26f, crossDive);
    float leftMidBaseY  = lerp(0.68f, 0.36f, crossDive);
    float leftMainBaseY = lerp(0.88f, 0.52f, crossDive);

    float leftLowWidthMul  = lerp(1.0f, 0.66f, crossDive) * lerp(1.0f, 1.0f - 0.45f * SafeSmoothstep(splitX + 0.30f, 1.04f, x), crossDive);
    float leftMidWidthMul  = lerp(1.0f, 0.64f, crossDive) * lerp(1.0f, 1.0f - 0.55f * SafeSmoothstep(splitX + 0.24f, 1.02f, x), crossDive);
    float leftMainWidthMul = lerp(1.0f, 0.76f, crossDive) * lerp(1.0f, 1.0f - 0.42f * SafeSmoothstep(splitX + 0.28f, 1.04f, x), crossDive);

    // Pre-evaluate all concurrent primary layers (oldest -> newest)
    EvaluatedLayer pLayers[kMaxPigmentLayers];
    int k = 0;
    [unroll]
    for (k = 0; k < kMaxPigmentLayers; ++k) {
        pLayers[k] = EvalPigmentLayer(
            u_primaryLayers[k],
            x,
            localWinIn,
            tideOutMask,
            activeFollow,
            0.55f,
            0.32f,
            -0.22f,
            0.22f,
            1.0f,
            false
        );
    }

    // Right-side tray readability spatial mask (computed once for fluid pigment thinning + gentle safety backstop)
    float trayMask = EvalTrayReadabilityMask(x, y);

    // Layer 0: Wallpaper bottom bed + bottom micro-river internal shimmer
    float bedCurrent = ValueNoise(float2(x * 3.8f - tFlow * 0.26f, y * 1.6f));
    float3 col = lerp(u_wpDeep, u_wpBlue, saturate(0.42f + 0.36f * bedCurrent + 0.22f * y));

    float shoreFlowA = SafeSmoothstep(0.25f, 0.85f, sin(x * 7.8f - tFlow * 0.95f + y * 5.0f) * 0.5f + 0.5f);
    float shoreFlowB = SafeSmoothstep(0.45f, 0.92f, sin(x * 4.2f - tFlow * 0.62f + 2.3f) * 0.5f + 0.5f);
    float nearBottom = (1.0f - SafeSmoothstep(0.0f, max(0.16f, shoreH * 1.35f), y)) * u_shoreline * (1.0f - localTide * 0.75f);
    col = lerp(col, u_wpSkyMist, shoreFlowA * 0.52f * nearBottom);
    col = lerp(col, u_wpPeach, shoreFlowB * 0.34f * nearBottom);

    // Layers 1-3: Core lower wallpaper streams
    float wpBase1 = LongStream(uv, tFlow, tDrift, -0.38f, 1.38f, 0.22f, 0.13f, 0.62f, 0.5f, 0.17f, 0.56f, liftWpBase1, 1.0f, waterTop, activeFollow);
    col = lerp(col, u_wpSkyMist, wpBase1 * 0.74f);

    float wpBase2 = LongStream(uv, tFlow, tDrift, -0.42f, 1.42f, 0.13f, 0.10f, 0.50f, 2.8f, 0.15f, 0.46f, liftWpBase2, 1.0f, waterTop, activeFollow);
    col = lerp(col, u_wpLavender, wpBase2 * 0.62f);

    float wpWarm = LongStream(uv, tFlow, tDrift, -0.18f, 1.44f, 0.36f, 0.16f, 0.58f, 4.4f, 0.14f, 0.54f, liftWpWarm, 1.0f, waterTop, activeFollow);
    col = lerp(col, u_wpPeach, wpWarm * 0.56f);

    // Layer 4: Primary window stream #1 (vanguard braided deep into lower-mid water)
    [unroll]
    for (k = 0; k < kMaxPigmentLayers; ++k) {
        float w = pLayers[k].wLow * leftLowWidthMul;
        if (w > 0.004f) {
            float s = LongStream(uv, tFlow, tDrift, -0.34f + pLayers[k].driftX * 0.78f, pLayers[k].endLowX, leftLowBaseY, 0.18f, 0.72f, 1.4f + pLayers[k].seed, 0.13f * winWidthScale, 0.64f, liftWinLow, w, waterTop, pLayers[k].follow);
            col = lerp(col, pLayers[k].midRgb, saturate(s * 0.68f * winAlphaScale * saturate(w)));
        }
    }

    // Layers 5-6: Mid-upper wallpaper interlacing streams (drawn OVER wLow for true braiding)
    float wpWeaveL = LongStream(uv, tFlow, tDrift, -0.36f, 1.02f, 0.62f, 0.17f, 0.68f, 3.5f, 0.13f, 0.60f, liftWpWeaveL, 1.0f, waterTop, activeFollow);
    col = lerp(col, u_wpSkyMist, wpWeaveL * 0.66f);

    float3 wpWeaveRCol = lerp(u_wpLavender, u_wpPeach, 0.35f);
    float wpWeaveR = LongStream(uv, tFlow, tDrift, 0.22f, 1.42f, 0.56f, 0.16f, 0.64f, 0.9f, 0.12f, 0.58f, liftWpWeaveR, 1.0f, waterTop, activeFollow);
    col = lerp(col, wpWeaveRCol, wpWeaveR * 0.58f);

    // Layer 7: Primary window stream #2 (mid-upper ribbon)
    [unroll]
    for (k = 0; k < kMaxPigmentLayers; ++k) {
        float w = pLayers[k].wMid * leftMidWidthMul;
        if (w > 0.004f) {
            float s = LongStream(uv, tFlow, tDrift, -0.32f + pLayers[k].driftX * 0.92f, pLayers[k].endMidX, leftMidBaseY, 0.17f, 0.66f, 2.7f + pLayers[k].seed, 0.13f * winWidthScale, 0.68f, liftWinMid, w, waterTop, pLayers[k].follow);
            col = lerp(col, pLayers[k].midUpperRgb, saturate(s * 0.74f * winAlphaScale * saturate(w)));
        }
    }

    // Layer 8: Slender high-altitude wallpaper guard ribbon
    float wpSkyRibbon = LongStream(uv, tFlow, tDrift, -0.28f, 1.34f, 0.78f, 0.13f, 0.78f, 5.2f, 0.10f, 0.62f, liftWpSky, 1.0f, waterTop, activeFollow);
    col = lerp(col, u_wpSkyMist, wpSkyRibbon * 0.56f);

    // Layer 9A: Primary window stream #3 (top anchor on left/single; dives smoothly past splitX)
    [unroll]
    for (k = 0; k < kMaxPigmentLayers; ++k) {
        float w = pLayers[k].wMain * leftMainWidthMul;
        if (w > 0.004f) {
            float s = LongStream(uv, tFlow, tDrift, -0.35f + pLayers[k].driftX, pLayers[k].endMainX, leftMainBaseY, 0.11f, 0.58f, 4.1f + pLayers[k].seed, 0.15f * winWidthScale, 0.64f, liftWinMain, w, waterTop, pLayers[k].follow);
            float trayThin = 1.0f - 0.24f * trayMask * EvalTrayPigmentConflict(pLayers[k].winRgb);
            col = lerp(col, pLayers[k].winRgb, saturate(s * 0.86f * winAlphaScale * saturate(w) * trayThin));
        }
    }

    // Layer 9B: Secondary (right split pane) ascending streams crossing OVER diving left streams at splitX
    float3 rightSeamCol = float3(0.0f, 0.0f, 0.0f);
    float  rightSeamWeightSum = 0.0f;
    if (dw > 0.002f) {
        EvaluatedLayer sLayers[kMaxPigmentLayers];
        float secRiseStartX = min(0.95f, splitX + 0.28f);
        float secSwapStartX = min(0.92f, splitX + 0.22f);
        [unroll]
        for (k = 0; k < kMaxPigmentLayers; ++k) {
            sLayers[k] = EvalPigmentLayer(
                u_secondaryLayers[k],
                x,
                localWinIn,
                tideOutMask,
                activeFollow,
                secRiseStartX,
                secSwapStartX,
                splitX - 0.18f,
                0.18f,
                dw,
                true
            );
        }

        float rightMidBaseY  = lerp(0.42f, 0.68f, crossRise);
        float rightMainBaseY = lerp(0.54f, 0.88f, crossRise);

        [unroll]
        for (k = 0; k < kMaxPigmentLayers; ++k) {
            float wL = sLayers[k].wLow;
            if (wL > 0.004f) {
                float sL = LongStream(uv, tFlow, tDrift, splitX + 0.00f + sLayers[k].driftX * 0.78f, sLayers[k].endLowX, 0.46f, 0.17f, 0.74f, 1.9f + sLayers[k].seed, 0.12f * winWidthScale, 0.64f, liftWinLow, wL, waterTop, sLayers[k].follow);
                col = lerp(col, sLayers[k].midRgb, saturate(sL * 0.68f * winAlphaScale * saturate(wL)));
            }
        }
        [unroll]
        for (k = 0; k < kMaxPigmentLayers; ++k) {
            float wM = sLayers[k].wMid;
            if (wM > 0.004f) {
                float sM = LongStream(uv, tFlow, tDrift, splitX - 0.05f + sLayers[k].driftX * 0.92f, sLayers[k].endMidX, rightMidBaseY, 0.16f, 0.68f, 3.2f + sLayers[k].seed, 0.13f * winWidthScale, 0.68f, liftWinMid, wM, waterTop, sLayers[k].follow);
                float trayThinM = 1.0f - 0.18f * trayMask * EvalTrayPigmentConflict(sLayers[k].midUpperRgb);
                col = lerp(col, sLayers[k].midUpperRgb, saturate(sM * 0.74f * winAlphaScale * saturate(wM) * trayThinM));
            }
        }
        [unroll]
        for (k = 0; k < kMaxPigmentLayers; ++k) {
            float wT = sLayers[k].wMain;
            if (wT > 0.004f) {
                float sT = LongStream(uv, tFlow, tDrift, splitX - 0.08f + sLayers[k].driftX, sLayers[k].endMainX, rightMainBaseY, 0.11f, 0.60f, 4.7f + sLayers[k].seed, 0.15f * winWidthScale, 0.64f, liftWinMain, wT, waterTop, sLayers[k].follow);
                float trayThinT = 1.0f - 0.24f * trayMask * EvalTrayPigmentConflict(sLayers[k].winRgb);
                col = lerp(col, sLayers[k].winRgb, saturate(sT * 0.86f * winAlphaScale * saturate(wT) * trayThinT));
            }
        }

        [unroll]
        for (k = 0; k < kMaxPigmentLayers; ++k) {
            float sw = saturate(sLayers[k].wSeam);
            if (sw > 0.002f) {
                float nextSum = rightSeamWeightSum + sw;
                rightSeamCol = lerp(rightSeamCol, sLayers[k].winRgb, sw / max(nextSum, 1e-4f));
                rightSeamWeightSum = nextSum;
            }
        }
    }

    // Layer 10: Independent top seam melt across all concurrent layers (C0-continuous on rapid mid-swap)
    float3 leftSeamCol = float3(0.0f, 0.0f, 0.0f);
    float  leftSeamWeightSum = 0.0f;
    [unroll]
    for (k = 0; k < kMaxPigmentLayers; ++k) {
        float sw = saturate(pLayers[k].wSeam);
        if (sw > 0.002f) {
            float nextSum = leftSeamWeightSum + sw;
            leftSeamCol = lerp(leftSeamCol, pLayers[k].winRgb, sw / max(nextSum, 1e-4f));
            leftSeamWeightSum = nextSum;
        }
    }

    if ((leftSeamWeightSum > 0.004f || rightSeamWeightSum > 0.004f) && attachHere > 0.004f) {
        float seamHalf = lerp(0.14f, 0.028f, diveEaseSq);
        float sideR = SafeSmoothstep(diveX - seamHalf, diveX + seamHalf, x) * dw;
        float rightShare = sideR * SafeSmoothstep(0.0f, 0.25f, rightSeamWeightSum);
        float3 seamWinCol = lerp(leftSeamCol, rightSeamCol, rightShare);
        float seamStrength = lerp(
            saturate(leftSeamWeightSum),
            max(saturate(rightSeamWeightSum), saturate(leftSeamWeightSum) * (1.0f - sideR)),
            sideR
        );
        float seamMelt = SafeSmoothstep(0.87f, 1.0f, y) * liftWinMain * attachHere * saturate(seamStrength);
        float traySeamThin = 1.0f - 0.26f * trayMask * EvalTrayPigmentConflict(seamWinCol);
        col = lerp(col, seamWinCol, saturate(seamMelt * 0.62f * winSeamScale * traySeamThin));
    }

    // Right-side system tray readability protection (fluid pigment thinning + gentle hue-preserving backstop)
    col = ApplyTrayLuminanceProtection(col, trayMask);

    // Presence: allow 0~5px micro-river to fade naturally to 0 in its deepest troughs
    float shorePresence = u_shoreline * SafeSmoothstep(0.008f, 0.045f, shoreH) * 0.94f;
    float riverPresence = max(shorePresence, SafeSmoothstep(0.0f, 0.18f, localTide));
    float alpha = saturate(surfaceMask * riverPresence);

    return float4(saturate(col) * alpha, alpha);
}
