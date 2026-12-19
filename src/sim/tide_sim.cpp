#include "sim/tide_sim.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace tintide::sim {

namespace {

float Clamp01(float value) noexcept {
    return std::clamp(value, 0.0f, 1.0f);
}

float Smoothstep(float e0, float e1, float x) noexcept {
    if (e1 <= e0) {
        return (x >= e1) ? 1.0f : 0.0f;
    }
    const float t = Clamp01((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}

} // namespace

TideSim::TideSim(std::uint32_t seed) noexcept
    : rngState_(seed == 0u ? 0x54696E74u : seed) {
    Reset();
}

void TideSim::Reset() noexcept {
    tideH_.fill(0.0f);
    tideV_.fill(0.0f);
    tideNextH_.fill(0.0f);
    tideNextV_.fill(0.0f);
    simTime_ = 0.0f;
    attached_ = 0.0f;
    shorelineSmooth_ = 1.0f;
    swellCenter_ = 0.28f;
    swellPhase_ = 0.5f;
    drainCenter_ = 0.70f;
    drainPhase_ = 2.0f;
    surgeAge_ = 10.0f;
    calmElapsed_ = 0.0f;
    wasMaximized_ = false;
}

float TideSim::NextRandomUnit() noexcept {
    // Deterministic xorshift32 for reproducible unit tests.
    std::uint32_t x = rngState_;
    x ^= x << 13u;
    x ^= x >> 17u;
    x ^= x << 5u;
    rngState_ = x;
    return static_cast<float>(x & 0x00FFFFFFu) / static_cast<float>(0x01000000u);
}

float TideSim::SampleTideAt(float normalizedX) const noexcept {
    const float maxIdx = static_cast<float>(kTideSampleCount - 1);
    const float f = std::clamp(normalizedX * maxIdx, 0.0f, maxIdx);
    const std::size_t i0 = static_cast<std::size_t>(f);
    const std::size_t i1 = std::min(kTideSampleCount - 1, i0 + 1);
    const float t = f - static_cast<float>(i0);
    return tideH_[i0] * (1.0f - t) + tideH_[i1] * t;
}

TideStats TideSim::Step(
    float dt,
    const DesktopSnapshot& snapshot,
    const AppConfig& config,
    RenderFrame& outFrame
) noexcept {
    const float clampedDt = std::clamp(dt, 0.0f, 0.05f);
    const float laziness = std::clamp(config.laziness, 0.4f, 1.6f);
    const float flowSpeed = std::clamp(config.flowSpeed, 0.1f, 1.0f);

    if (snapshot.hasMaximizedWindow != wasMaximized_) {
        surgeAge_ = 0.0f;
        if (snapshot.hasMaximizedWindow) {
            swellCenter_ = std::fmod(swellCenter_ + 0.31f + NextRandomUnit() * 0.38f, 1.0f);
            swellPhase_ = NextRandomUnit() * 6.2831853f;
        } else {
            drainCenter_ = std::fmod(swellCenter_ + 0.35f + NextRandomUnit() * 0.35f, 1.0f);
            drainPhase_ = NextRandomUnit() * 6.2831853f;
        }
        wasMaximized_ = snapshot.hasMaximizedWindow;
    }

    surgeAge_ += clampedDt;

    // Step 0A scaffold: clean baseline 1D integration (full v3 multi-window & bow-wave physics land in Step 1A).
    const float targetAll = snapshot.hasMaximizedWindow ? 1.0f : 0.0f;
    float sumH = 0.0f;
    float maxH = 0.0f;
    float sumAbsV = 0.0f;

    for (std::size_t i = 0; i < kTideSampleCount; ++i) {
        const float h = tideH_[i];
        const float v = tideV_[i];
        const float omega = ((targetAll > h) ? 2.05f : 1.62f) / laziness;
        const float accel = (targetAll - h) * omega * omega - 2.05f * omega * v;
        float nv = v + accel * clampedDt;
        float nh = h + nv * clampedDt;
        if (!std::isfinite(nh)) {
            nh = targetAll;
        }
        if (!std::isfinite(nv)) {
            nv = 0.0f;
        }
        if (nh <= 0.0f) {
            nh = 0.0f;
            if (nv < 0.0f) {
                nv = 0.0f;
            }
        }
        if (nh >= 1.0f) {
            nh = 1.0f;
            if (nv > 0.0f) {
                nv = 0.0f;
            }
        }
        tideH_[i] = nh;
        tideV_[i] = nv;

        sumH += nh;
        maxH = std::max(maxH, nh);
        sumAbsV += std::abs(nv);

        const auto byteR = static_cast<std::uint8_t>(std::lround(Clamp01(nh) * 255.0f));
        const float fullFactor = Smoothstep(0.82f, 0.98f, nh) * (snapshot.hasMaximizedWindow ? 1.0f : 0.0f);
        const auto byteG = static_cast<std::uint8_t>(std::lround(Clamp01(fullFactor) * 255.0f));
        const std::size_t idx = i * 4;
        outFrame.tideTexBytes[idx + 0] = byteR;
        outFrame.tideTexBytes[idx + 1] = byteG;
        outFrame.tideTexBytes[idx + 2] = 0;
        outFrame.tideTexBytes[idx + 3] = 255;
    }

    const float avgH = sumH / static_cast<float>(kTideSampleCount);
    const float avgV = sumAbsV / static_cast<float>(kTideSampleCount);

    const float motionBoost = 1.0f + avgV * 1.45f;
    simTime_ += clampedDt * (flowSpeed * 1.45f) * motionBoost;

    const float targetAttach = snapshot.hasMaximizedWindow ? 1.0f : 0.0f;
    const float attachRate = snapshot.hasMaximizedWindow ? 4.5f : 9.0f;
    attached_ += (targetAttach - attached_) * std::min(1.0f, clampedDt * attachRate);

    const float targetShore = config.enableShoreline ? 1.0f : 0.0f;
    shorelineSmooth_ += (targetShore - shorelineSmooth_) * std::min(1.0f, clampedDt * 6.0f);

    outFrame.maxTide = maxH;
    outFrame.avgTide = avgH;
    outFrame.avgVelocity = avgV;
    outFrame.simTime = simTime_;
    outFrame.attached = attached_;
    outFrame.shorelineSmooth = shorelineSmooth_;
    outFrame.mouseX = snapshot.mouseX;
    outFrame.mouseEnergy = 0.0f; // Deferred beyond Stage 1
    outFrame.systemUsesLightTheme = snapshot.systemUsesLightTheme;

    if (snapshot.isSuppressed || (!config.enableShoreline && maxH < 0.001f && shorelineSmooth_ < 0.001f)) {
        outFrame.targetFpsTier = FrameRateTier::Sleep0Fps;
        calmElapsed_ = 0.0f;
    } else if (avgV > 0.015f || outFrame.swapT < 0.999f) {
        outFrame.targetFpsTier = FrameRateTier::Active60Fps;
        calmElapsed_ = 0.0f;
    } else {
        calmElapsed_ += clampedDt;
        outFrame.targetFpsTier = (calmElapsed_ >= 1.0f) ? FrameRateTier::Calm30Fps : FrameRateTier::Active60Fps;
    }

    return TideStats{
        avgH,
        maxH,
        avgV,
        false
    };
}

} // namespace tintide::sim
