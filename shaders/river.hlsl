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
    float u_swapT;
    float u_prevSeed;

    float u_currSeed;
    float u_lightTheme;
    float u_enableTrayClamp;
    float u_taskbarWidthLogical;

    float3 u_prevWin;
    float u_taskbarHeightLogical;

    float3 u_prevMid;
    float u_pad0;

    float3 u_nextWin;
    float u_pad1;

    float3 u_nextMid;
    float u_pad2;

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
    float widthScale
) {
    if (widthScale <= 0.005f || layerLift <= 0.005f) {
        return 0.0f;
    }

    float shift = 0.045f * sin(tDrift + wavePhase);
    float A = startA + shift;
    float B = endB + shift;

    float s = (uv.x - A) / max(0.2f, B - A);
    if (s <= 0.0f || s >= 1.0f) {
        return 0.0f;
    }

    float taperIn  = SafeSmoothstep(0.0f, 0.28f, s);
    float taperOut = 1.0f - SafeSmoothstep(0.72f, 1.0f, s);
    float taper = taperIn * taperOut;

    float md = abs(uv.x - u_mouseX);
    float stir = exp(-md * md * 20.0f) * u_mouseE * 0.045f * sin(uv.x * 8.0f - tFlow + wavePhase);

    float xRad = uv.x * 6.28318f;
    float undul = 0.68f * sin(xRad * waveFreq - tFlow * flowRate + wavePhase)
                + 0.32f * sin(xRad * (waveFreq * 1.61f) - tFlow * flowRate * 0.65f + wavePhase * 2.1f);

    float yRiseOffset = (1.0f - layerLift) * 0.30f;
    float cy = (baseY - yRiseOffset) + ampY * undul + stir;

    float innerFlow = 0.78f + 0.22f * ValueNoise(float2(uv.x * 5.2f - tFlow * flowRate * 0.65f, uv.y * 2.0f + wavePhase));
    float widthMod  = 0.72f + 0.28f * sin(xRad * (waveFreq * 0.85f) - tFlow * flowRate * 0.9f + wavePhase + 1.2f);

    float halfW = maxHalfW * taper * widthMod * (0.25f + 0.75f * layerLift) * widthScale;
    if (halfW <= 0.002f) {
        return 0.0f;
    }

    float dist = abs(uv.y - cy);
    float feather = halfW * 1.15f + 0.032f;
    float bodyEdge0 = max(0.0f, halfW - feather * 0.55f);
    float bodyEdge1 = max(bodyEdge0 + 0.001f, halfW + feather);
    float body = 1.0f - SafeSmoothstep(bodyEdge0, bodyEdge1, dist);

    float haloRadius = halfW + feather * 0.5f;
    float halo = exp(-(dist * dist) / max(0.001f, haloRadius * haloRadius * 1.4f));

    return saturate(
        lerp(body, halo, 0.68f) *
        innerFlow *
        taper *
        SafeSmoothstep(0.0f, 0.25f, layerLift) *
        SafeSmoothstep(0.0f, 0.22f, widthScale)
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
        // Blend a gentle wallpaper-harmonized deep tone on near-achromatic highlights to avoid flat grey.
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

    // 1D fluid heightfield (full-width tide + localized window-dip tide + bow wave)
    // R = localTide, G = localFull (deep-dip/snap/max height bloom), B = localAttach (flush-bottom max/snap only)
    float4 tideSample = u_tideTex.Sample(u_tideSampler, float2(x, 0.5f));
    float localTide = tideSample.r;
    float localFull = tideSample.g;
    float localAttach = tideSample.b;

    // 1. 0 ~ 5px flowing micro-river along the bottom edge (scaled gently by logical taskbar height)
    float w1 = 0.5f + 0.5f * sin(x * 5.4f - tFlow * 0.78f);
    float w2 = 0.5f + 0.5f * sin(x * 11.2f - tFlow * 0.52f + 1.8f);
    float w3 = 0.5f + 0.5f * sin(x * 2.6f - tFlow * 0.28f + 3.4f);
    float shoreRaw = saturate(0.54f * w1 + 0.28f * w2 + 0.18f * w3);
    float shoreShape = (shoreRaw > 1e-5f) ? pow(shoreRaw, 1.35f) : 0.0f;
    float shorePeakNorm = clamp(5.3f / max(24.0f, u_taskbarHeightLogical), 0.06f, 0.20f);
    float shoreH = (shorePeakNorm * shoreShape) * u_shoreline;

    float liftBase = max(u_shoreline * 0.45f * SafeSmoothstep(0.02f, 0.10f, shoreH), SafeSmoothstep(0.00f, 0.56f, localTide));
    float liftMid  = SafeSmoothstep(0.14f, 0.78f, localTide);
    float liftTop  = SafeSmoothstep(0.32f, 0.92f, localTide) * (0.30f + 0.70f * max(u_attached, localFull));

    float freeWave = 0.068f * sin(x * 5.2f - tFlow * 0.85f) + 0.038f * sin(x * 8.4f - tFlow * 0.55f + 1.1f);
    // Only hard-attach to y = 1.0 when a maximized or snapped window's bottom edge rests flush on the
    // taskbar top edge. Floating small windows dipped across the taskbar keep a soft feathered top edge.
    float attachHere = max(u_attached, localAttach * 0.92f);

    float tideSurfDetached = shoreH + localTide * (1.06f - shoreH) + freeWave * SafeSmoothstep(0.02f, 0.22f, localTide);
    float tideSurfAttached = shoreH + localTide * (1.20f - shoreH);
    float surfaceY = lerp(tideSurfDetached, tideSurfAttached, attachHere);

    float motionFeather = lerp(0.28f, 0.18f, attachHere);
    float featherSpan = lerp(0.038f, motionFeather, SafeSmoothstep(0.01f, 0.20f, localTide));
    float sLow = max(0.0f, surfaceY - featherSpan);
    float sHigh = max(sLow + 0.024f, surfaceY + lerp(0.024f, 0.050f, SafeSmoothstep(0.01f, 0.18f, localTide)));
    float surfaceMask = 1.0f - SafeSmoothstep(sLow, sHigh, y);

    // Soften top edge when detached (leaving fullscreen or floating small window dipped into taskbar)
    float topFadeStart = clamp(0.62f + freeWave * 0.62f, 0.48f, 0.78f);
    float detachTopFade = 1.0f - SafeSmoothstep(topFadeStart, 0.99f, y);
    surfaceMask *= lerp(detachTopFade, 1.0f, attachHere);

    // Wallpaper bottom bed
    float bedCurrent = ValueNoise(float2(x * 3.8f - tFlow * 0.26f, y * 1.6f));
    float3 col = lerp(u_wpDeep, u_wpBlue, saturate(0.42f + 0.36f * bedCurrent + 0.22f * y));

    // Visible internal flow ribbons even inside the 0~5px bottom micro-river
    float shoreFlowA = SafeSmoothstep(0.25f, 0.85f, sin(x * 7.8f - tFlow * 0.95f + y * 5.0f) * 0.5f + 0.5f);
    float shoreFlowB = SafeSmoothstep(0.45f, 0.92f, sin(x * 4.2f - tFlow * 0.62f + 2.3f) * 0.5f + 0.5f);
    float nearBottom = (1.0f - SafeSmoothstep(0.0f, 0.16f, y)) * u_shoreline * (1.0f - localTide * 0.75f);
    col = lerp(col, u_wpSkyMist, shoreFlowA * 0.52f * nearBottom);
    col = lerp(col, u_wpPeach, shoreFlowB * 0.34f * nearBottom);

    // Base wallpaper long streams (all wallpaper ribbons stay beneath window-reactive streams
    // so color handoff at u_swapT 1 -> 0 never flips wallpaper blue on top of outgoing streams)
    float c1 = LongStream(uv, tFlow, tDrift, -0.35f, 1.35f, 0.30f, 0.16f, 0.62f, 0.5f, 0.24f, 0.58f, liftBase, 1.0f);
    col = lerp(col, u_wpSkyMist, c1 * 0.80f);

    float c2 = LongStream(uv, tFlow, tDrift, -0.40f, 1.40f, 0.18f, 0.13f, 0.50f, 2.8f, 0.21f, 0.46f, liftBase, 1.0f);
    col = lerp(col, u_wpLavender, c2 * 0.64f);

    float hWarm = LongStream(uv, tFlow, tDrift, 0.28f, 1.45f, 0.34f, 0.16f, 0.58f, 4.4f, 0.18f, 0.54f, liftMid, 1.0f);
    col = lerp(col, u_wpPeach, hWarm * 0.56f);

    float hBlueHigh = LongStream(uv, tFlow, tDrift, -0.35f, 0.86f, 0.72f, 0.17f, 0.68f, 3.5f, 0.16f, 0.60f, liftMid, 1.0f);
    col = lerp(col, u_wpSkyMist, hBlueHigh * 0.72f);

    // Window-reactive streams: outgoing (thinning & washing right) + incoming (emerging & widening).
    // Exact C0 continuity: *Old at u_swapT == 0 matches *New at u_swapT == 1 in shape, phase, flowRate & Z-order.
    float oldActive = 1.0f - SafeSmoothstep(0.04f, 0.90f, u_swapT);
    float newActive = SafeSmoothstep(0.06f, 0.94f, u_swapT);
    float oldDriftX = u_swapT * 0.52f;

    if (oldActive > 0.005f) {
        float c3Old = LongStream(uv, tFlow, tDrift, -0.32f + oldDriftX, 1.38f + oldDriftX * 0.15f, 0.58f, 0.17f, 0.70f, 1.6f + u_prevSeed, 0.21f, 0.66f, liftMid, oldActive);
        col = lerp(col, u_prevMid, c3Old * 0.82f * oldActive);

        float wMainOld = LongStream(uv, tFlow, tDrift, -0.35f + oldDriftX * 0.85f, 1.38f + oldDriftX * 0.15f, 0.88f, 0.13f, 0.58f, 2.2f + u_prevSeed, 0.22f, 0.64f, liftTop, oldActive);
        col = lerp(col, u_prevWin, wMainOld * 0.92f * oldActive);

        float wSubOld = LongStream(uv, tFlow, tDrift, 0.08f + oldDriftX * 0.65f, 1.42f + oldDriftX * 0.15f, 0.68f, 0.15f, 0.76f, 5.1f + u_prevSeed, 0.14f, 0.72f, liftTop, oldActive);
        col = lerp(col, u_prevWin, wSubOld * 0.76f * SafeSmoothstep(0.22f, 0.62f, y) * oldActive);
    }

    if (newActive > 0.005f) {
        float newEndX = lerp(0.95f, 1.38f, SafeSmoothstep(0.0f, 0.75f, u_swapT));
        float c3New = LongStream(uv, tFlow, tDrift, -0.32f, newEndX, 0.58f, 0.17f, 0.70f, 1.6f + u_currSeed, 0.21f, 0.66f, liftMid, newActive);
        col = lerp(col, u_nextMid, c3New * 0.82f * newActive);

        float wMainNew = LongStream(uv, tFlow, tDrift, -0.35f, newEndX, 0.88f, 0.13f, 0.58f, 2.2f + u_currSeed, 0.22f, 0.64f, liftTop, newActive);
        col = lerp(col, u_nextWin, wMainNew * 0.92f * newActive);

        float wSubNew = LongStream(uv, tFlow, tDrift, 0.08f, 1.42f, 0.68f, 0.15f, 0.76f, 5.1f + u_currSeed, 0.14f, 0.72f, liftTop, newActive);
        col = lerp(col, u_nextWin, wSubNew * 0.76f * SafeSmoothstep(0.22f, 0.62f, y) * newActive);
    }

    // Top seam melt with active window bottom edge (fullscreen or dipped-full zone)
    float3 seamWinCol = lerp(u_prevWin, u_nextWin, SafeSmoothstep(0.05f, 0.82f, u_swapT));
    float seamMelt = SafeSmoothstep(0.86f, 1.0f, y) * liftTop * attachHere;
    col = lerp(col, seamWinCol, seamMelt * 0.68f);

    // Right-side system tray readability protection (uniform soft-knee clamp/floor)
    col = ApplyTrayLuminanceProtection(col, x);

    // Presence: allow 0~5px micro-river to fade naturally to 0 in its deepest troughs
    float shorePresence = u_shoreline * SafeSmoothstep(0.008f, 0.045f, shoreH) * 0.94f;
    float riverPresence = max(shorePresence, SafeSmoothstep(0.0f, 0.18f, localTide));
    float alpha = saturate(surfaceMask * riverPresence);

    return float4(saturate(col) * alpha, alpha);
}
