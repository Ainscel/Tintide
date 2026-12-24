#include "sensors/palette_extractor.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <numeric>
#include <vector>

namespace tintide::sensors {

namespace {

constexpr float kPi = 3.14159265359f;
constexpr float kTwoPi = 6.28318530718f;

constexpr float kSecondaryShareMin = 0.15f;
constexpr float kAccentShareMin = 0.10f;
constexpr float kWindowSecondaryShareMin = 0.14f;

float Clamp01(float v) noexcept {
    if (!std::isfinite(v)) {
        return 0.0f;
    }
    return std::clamp(v, 0.0f, 1.0f);
}

float SrgbChannelToLinear(float c) noexcept {
    const float x = Clamp01(c);
    if (x <= 0.04045f) {
        return x / 12.92f;
    }
    return std::pow((x + 0.055f) / 1.055f, 2.4f);
}

float LinearChannelToSrgb(float c) noexcept {
    const float x = Clamp01(c);
    if (x <= 0.0031308f) {
        return 12.92f * x;
    }
    return 1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f;
}

bool OklabToLinearRgbRaw(const OklabColor& lab, float& r, float& g, float& b) noexcept {
    const float l_ = lab.L + 0.3963377774f * lab.a + 0.2158037573f * lab.b;
    const float m_ = lab.L - 0.1055613458f * lab.a - 0.0638541728f * lab.b;
    const float s_ = lab.L - 0.0894841775f * lab.a - 1.2914855480f * lab.b;

    const float l = l_ * l_ * l_;
    const float m = m_ * m_ * m_;
    const float s = s_ * s_ * s_;

    r = +4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s;
    g = -1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s;
    b = -0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s;

    return (r >= -1e-4f && r <= 1.0001f &&
            g >= -1e-4f && g <= 1.0001f &&
            b >= -1e-4f && b <= 1.0001f);
}

float LabDist(const OklabColor& x, const OklabColor& y) noexcept {
    const float dL = x.L - y.L;
    const float da = x.a - y.a;
    const float db = x.b - y.b;
    return std::sqrt(dL * dL + da * da + db * db);
}

OklabColor LerpLab(const OklabColor& x, const OklabColor& y, float t) noexcept {
    const float w = Clamp01(t);
    return OklabColor{
        x.L + (y.L - x.L) * w,
        x.a + (y.a - x.a) * w,
        x.b + (y.b - x.b) * w
    };
}

OklabColor FromLch(float L, float C, float hueRad) noexcept {
    const float safeC = std::max(0.0f, C);
    return OklabColor{
        Clamp01(L),
        safeC * std::cos(hueRad),
        safeC * std::sin(hueRad)
    };
}

OklabColor SoftClampChroma(const OklabColor& lab, float maxChroma) noexcept {
    const float c = OklabChroma(lab);
    if (c <= maxChroma || c <= 1e-6f) {
        return lab;
    }
    // Smooth knee compression slightly above maxChroma for natural saturation roll-off
    const float excess = c - maxChroma;
    const float targetC = maxChroma + (excess / (1.0f + excess * 12.0f)) * 0.15f;
    const float scale = std::min(1.0f, targetC / c);
    return OklabColor{lab.L, lab.a * scale, lab.b * scale};
}

struct LabSample {
    OklabColor lab{};
    float weight = 0.0f;
};

struct ColorCluster {
    OklabColor center{};
    float weight = 0.0f;
    float share = 0.0f;
};

struct BucketAcc {
    float weight = 0.0f;
    double sumL = 0.0;
    double sumA = 0.0;
    double sumB = 0.0;
};

std::vector<ColorCluster> ClusterLabSamples(
    const std::vector<LabSample>& samples,
    std::size_t maxClusters = 6,
    float mergeRadius = 0.105f
) {
    if (samples.empty()) {
        return {};
    }

    // 6 achromatic lightness buckets + 12 hue x 3 lightness x 2 chroma = 78 deterministic buckets
    constexpr std::size_t kAchromaticBins = 6;
    constexpr std::size_t kHueBins = 12;
    constexpr std::size_t kLightBins = 3;
    constexpr std::size_t kChromaBins = 2;
    constexpr std::size_t kTotalBuckets = kAchromaticBins + kHueBins * kLightBins * kChromaBins;

    std::array<BucketAcc, kTotalBuckets> buckets{};
    double totalWeight = 0.0;

    for (const auto& s : samples) {
        if (s.weight <= 0.0f) {
            continue;
        }
        totalWeight += static_cast<double>(s.weight);
        const float c = OklabChroma(s.lab);
        std::size_t idx = 0;
        if (c < 0.032f) {
            const int lBin = std::clamp(static_cast<int>(s.lab.L * static_cast<float>(kAchromaticBins)), 0, static_cast<int>(kAchromaticBins) - 1);
            idx = static_cast<std::size_t>(lBin);
        } else {
            float hue = std::atan2(s.lab.b, s.lab.a);
            if (hue < 0.0f) {
                hue += kTwoPi;
            }
            const int hBin = std::clamp(static_cast<int>((hue / kTwoPi) * static_cast<float>(kHueBins)), 0, static_cast<int>(kHueBins) - 1);
            const int lBin = std::clamp(static_cast<int>(s.lab.L * static_cast<float>(kLightBins)), 0, static_cast<int>(kLightBins) - 1);
            const int cBin = (c >= 0.11f) ? 1 : 0;
            idx = kAchromaticBins + static_cast<std::size_t>((hBin * static_cast<int>(kLightBins) + lBin) * static_cast<int>(kChromaBins) + cBin);
        }

        buckets[idx].weight += s.weight;
        buckets[idx].sumL += static_cast<double>(s.lab.L) * static_cast<double>(s.weight);
        buckets[idx].sumA += static_cast<double>(s.lab.a) * static_cast<double>(s.weight);
        buckets[idx].sumB += static_cast<double>(s.lab.b) * static_cast<double>(s.weight);
    }

    if (totalWeight <= 1e-6) {
        return {};
    }

    std::vector<ColorCluster> rawBuckets;
    rawBuckets.reserve(kTotalBuckets);
    for (const auto& b : buckets) {
        if (b.weight > 0.0f) {
            ColorCluster cc{};
            cc.center = OklabColor{
                static_cast<float>(b.sumL / static_cast<double>(b.weight)),
                static_cast<float>(b.sumA / static_cast<double>(b.weight)),
                static_cast<float>(b.sumB / static_cast<double>(b.weight))
            };
            cc.weight = b.weight;
            cc.share = static_cast<float>(static_cast<double>(b.weight) / totalWeight);
            rawBuckets.push_back(cc);
        }
    }

    std::sort(rawBuckets.begin(), rawBuckets.end(), [](const ColorCluster& x, const ColorCluster& y) {
        return x.weight > y.weight;
    });

    // Greedy seed selection & merge into up to maxClusters distinct OKLab clusters
    std::vector<ColorCluster> clusters;
    clusters.reserve(maxClusters);

    for (const auto& rb : rawBuckets) {
        std::size_t bestIdx = clusters.size();
        float bestDist = 1e9f;
        for (std::size_t i = 0; i < clusters.size(); ++i) {
            const float d = LabDist(rb.center, clusters[i].center);
            if (d < bestDist) {
                bestDist = d;
                bestIdx = i;
            }
        }

        const bool mergeable = (bestIdx < clusters.size()) &&
                               (bestDist < mergeRadius || clusters.size() >= maxClusters);
        if (mergeable) {
            ColorCluster& target = clusters[bestIdx];
            const float newW = target.weight + rb.weight;
            const float t = rb.weight / std::max(newW, 1e-6f);
            target.center = LerpLab(target.center, rb.center, t);
            target.weight = newW;
        } else {
            clusters.push_back(rb);
        }
    }

    // Two fast weighted Lloyd refinement passes for sharp, quantization-free centroids
    const std::size_t k = clusters.size();
    std::vector<BucketAcc> acc(k);
    for (int iter = 0; iter < 2; ++iter) {
        for (auto& a : acc) {
            a = BucketAcc{};
        }
        for (const auto& s : samples) {
            if (s.weight <= 0.0f) {
                continue;
            }
            std::size_t bestIdx = 0;
            float bestDistSq = 1e9f;
            for (std::size_t i = 0; i < k; ++i) {
                const float dL = s.lab.L - clusters[i].center.L;
                const float da = s.lab.a - clusters[i].center.a;
                const float db = s.lab.b - clusters[i].center.b;
                const float dSq = dL * dL + da * da + db * db;
                if (dSq < bestDistSq) {
                    bestDistSq = dSq;
                    bestIdx = i;
                }
            }
            acc[bestIdx].weight += s.weight;
            acc[bestIdx].sumL += static_cast<double>(s.lab.L) * static_cast<double>(s.weight);
            acc[bestIdx].sumA += static_cast<double>(s.lab.a) * static_cast<double>(s.weight);
            acc[bestIdx].sumB += static_cast<double>(s.lab.b) * static_cast<double>(s.weight);
        }
        for (std::size_t i = 0; i < k; ++i) {
            if (acc[i].weight > 0.0f) {
                clusters[i].center = OklabColor{
                    static_cast<float>(acc[i].sumL / static_cast<double>(acc[i].weight)),
                    static_cast<float>(acc[i].sumA / static_cast<double>(acc[i].weight)),
                    static_cast<float>(acc[i].sumB / static_cast<double>(acc[i].weight))
                };
                clusters[i].weight = acc[i].weight;
            } else {
                clusters[i].weight = 0.0f;
            }
        }
    }

    clusters.erase(
        std::remove_if(clusters.begin(), clusters.end(), [](const ColorCluster& c) {
            return c.weight <= 1e-6f;
        }),
        clusters.end()
    );

    for (auto& c : clusters) {
        c.share = static_cast<float>(static_cast<double>(c.weight) / totalWeight);
    }

    std::sort(clusters.begin(), clusters.end(), [](const ColorCluster& x, const ColorCluster& y) {
        return x.weight > y.weight;
    });

    return clusters;
}

OklabColor WeightedQuantileBand(
    const std::vector<LabSample>& sortedByL,
    float qLow,
    float qHigh,
    const OklabColor& fallback
) noexcept {
    if (sortedByL.empty()) {
        return fallback;
    }
    double totalW = 0.0;
    for (const auto& s : sortedByL) {
        totalW += static_cast<double>(s.weight);
    }
    if (totalW <= 1e-6) {
        return fallback;
    }

    const double loW = totalW * static_cast<double>(Clamp01(qLow));
    const double hiW = totalW * static_cast<double>(Clamp01(qHigh));
    double cumW = 0.0;
    double bandW = 0.0;
    double sumL = 0.0;
    double sumA = 0.0;
    double sumB = 0.0;

    for (const auto& s : sortedByL) {
        const double nextW = cumW + static_cast<double>(s.weight);
        if (nextW >= loW && cumW <= hiW) {
            bandW += static_cast<double>(s.weight);
            sumL += static_cast<double>(s.lab.L) * static_cast<double>(s.weight);
            sumA += static_cast<double>(s.lab.a) * static_cast<double>(s.weight);
            sumB += static_cast<double>(s.lab.b) * static_cast<double>(s.weight);
        }
        cumW = nextW;
    }

    if (bandW <= 1e-6) {
        return fallback;
    }
    return OklabColor{
        static_cast<float>(sumL / bandW),
        static_cast<float>(sumA / bandW),
        static_cast<float>(sumB / bandW)
    };
}

float PaletteDeltaE(const WindowPalette& a, const WindowPalette& b) noexcept {
    const float dWin = OklabDistance(a.winRgb, b.winRgb);
    const float dMid = OklabDistance(a.midRgb, b.midRgb);
    return std::max(dWin, 0.45f * dMid);
}

// Robust per-row representative OKLab color via component-wise median (immune to narrow sidebars/scrollbars).
OklabColor ComputeRowMedianOklab(const std::vector<SamplePixel>& rowPixels) {
    std::vector<float> ls;
    std::vector<float> as;
    std::vector<float> bs;
    ls.reserve(rowPixels.size());
    as.reserve(rowPixels.size());
    bs.reserve(rowPixels.size());

    for (const auto& p : rowPixels) {
        if (p.weight > 0.0f && std::isfinite(p.weight)) {
            const OklabColor lab = SrgbToOklab(RgbColor{p.r, p.g, p.b});
            ls.push_back(lab.L);
            as.push_back(lab.a);
            bs.push_back(lab.b);
        }
    }
    if (ls.empty()) {
        return OklabColor{};
    }
    const std::size_t mid = ls.size() / 2u;
    std::nth_element(ls.begin(), ls.begin() + static_cast<std::ptrdiff_t>(mid), ls.end());
    std::nth_element(as.begin(), as.begin() + static_cast<std::ptrdiff_t>(mid), as.end());
    std::nth_element(bs.begin(), bs.begin() + static_cast<std::ptrdiff_t>(mid), bs.end());
    return OklabColor{ls[mid], as[mid], bs[mid]};
}

OklabColor ExtractDominantOklab(const std::vector<SamplePixel>& pixels, const OklabColor& fallback) {
    std::vector<LabSample> samples;
    samples.reserve(pixels.size());
    for (const auto& p : pixels) {
        if (p.weight > 0.0f && std::isfinite(p.weight)) {
            samples.push_back(LabSample{SrgbToOklab(RgbColor{p.r, p.g, p.b}), p.weight});
        }
    }
    if (samples.empty()) {
        return fallback;
    }
    const auto clusters = ClusterLabSamples(samples);
    if (clusters.empty()) {
        return fallback;
    }
    return clusters[0].center;
}

} // namespace

OklabColor SrgbToOklab(const RgbColor& srgb) noexcept {
    const float r = SrgbChannelToLinear(srgb.r);
    const float g = SrgbChannelToLinear(srgb.g);
    const float b = SrgbChannelToLinear(srgb.b);

    const float l = 0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b;
    const float m = 0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b;
    const float s = 0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b;

    const float l_ = std::cbrt(std::max(0.0f, l));
    const float m_ = std::cbrt(std::max(0.0f, m));
    const float s_ = std::cbrt(std::max(0.0f, s));

    return OklabColor{
        0.2104542553f * l_ + 0.7936177850f * m_ - 0.0040720468f * s_,
        1.9779984951f * l_ - 2.4285922050f * m_ + 0.4505937099f * s_,
        0.0259040371f * l_ + 0.7827717662f * m_ - 0.8086757660f * s_
    };
}

RgbColor OklabToSrgb(const OklabColor& lab) noexcept {
    OklabColor safeLab{Clamp01(lab.L), lab.a, lab.b};
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;

    if (!OklabToLinearRgbRaw(safeLab, r, g, b)) {
        // Hue-preserving gamut projection via binary search on chroma scale
        float lo = 0.0f;
        float hi = 1.0f;
        for (int i = 0; i < 10; ++i) {
            const float mid = 0.5f * (lo + hi);
            OklabColor test{safeLab.L, safeLab.a * mid, safeLab.b * mid};
            float tr = 0.0f;
            float tg = 0.0f;
            float tb = 0.0f;
            if (OklabToLinearRgbRaw(test, tr, tg, tb)) {
                lo = mid;
            } else {
                hi = mid;
            }
        }
        safeLab.a *= lo;
        safeLab.b *= lo;
        OklabToLinearRgbRaw(safeLab, r, g, b);
    }

    return RgbColor{
        LinearChannelToSrgb(r),
        LinearChannelToSrgb(g),
        LinearChannelToSrgb(b)
    };
}

float OklabDistance(const RgbColor& a, const RgbColor& b) noexcept {
    return LabDist(SrgbToOklab(a), SrgbToOklab(b));
}

float OklabChroma(const OklabColor& lab) noexcept {
    return std::hypot(lab.a, lab.b);
}

WallpaperPalette BuildWallpaperPaletteFromClusters(
    const std::vector<LabSample>& samples,
    const ColorCluster& c1,
    bool hasC2,
    const ColorCluster& c2,
    bool hasC3,
    const ColorCluster& c3,
    bool focalChromaBoost
) {
    // Collect pixels belonging to dominant family C1 to measure real dark/mid/light range
    std::vector<LabSample> c1Samples;
    c1Samples.reserve(samples.size());
    for (const auto& s : samples) {
        if (LabDist(s.lab, c1.center) <= 0.16f) {
            c1Samples.push_back(s);
        }
    }
    if (c1Samples.empty()) {
        c1Samples.push_back(LabSample{c1.center, c1.weight});
    }
    std::sort(c1Samples.begin(), c1Samples.end(), [](const LabSample& x, const LabSample& y) {
        return x.lab.L < y.lab.L;
    });

    const OklabColor rawDeep = WeightedQuantileBand(c1Samples, 0.05f, 0.30f, c1.center);
    const OklabColor rawBlue = WeightedQuantileBand(c1Samples, 0.35f, 0.65f, c1.center);
    const OklabColor rawSky = WeightedQuantileBand(c1Samples, 0.72f, 0.95f, c1.center);

    const float c1Chroma = OklabChroma(c1.center);
    const float c1Hue = (c1Chroma > 1e-4f) ? std::atan2(c1.center.b, c1.center.a) : 4.25f; // gentle cool-blue default hue if pure gray

    const float blueMaxChroma = focalChromaBoost ? 0.165f : 0.150f;
    const float deepMaxChroma = focalChromaBoost ? 0.145f : 0.135f;
    const float skyMaxChroma = focalChromaBoost ? 0.135f : 0.125f;
    const float lavMaxChroma = focalChromaBoost ? 0.155f : 0.145f;
    const float peachMaxChroma = focalChromaBoost ? 0.160f : 0.150f;

    // 1. Dominant family: deep / blue / skyMist (anchors ~65% of river presence)
    OklabColor blueLab = SoftClampChroma(rawBlue, blueMaxChroma);
    blueLab.L = std::clamp(blueLab.L, 0.32f, 0.76f);

    OklabColor deepLab = SoftClampChroma(rawDeep, deepMaxChroma);
    const float maxDeepL = blueLab.L - 0.08f;
    const float targetDeepL = std::min(deepLab.L, blueLab.L - 0.11f);
    deepLab.L = std::clamp(targetDeepL, 0.20f, std::max(0.20f, maxDeepL));

    OklabColor skyLab = SoftClampChroma(rawSky, skyMaxChroma);
    const float minSkyL = blueLab.L + 0.11f;
    const float targetSkyL = std::max(skyLab.L, blueLab.L + 0.15f);
    skyLab.L = std::clamp(targetSkyL, std::min(0.89f, minSkyL), 0.89f);
    // Keep skyMist slightly airier than base bed
    skyLab = SoftClampChroma(skyLab, std::min(skyMaxChroma, std::max(0.035f, OklabChroma(blueLab) * 0.92f)));

    // 2. Secondary weave: lavender (~25% presence)
    OklabColor lavLab{};
    if (hasC2) {
        lavLab = LerpLab(c2.center, c1.center, 0.15f);
        lavLab = SoftClampChroma(lavLab, lavMaxChroma);
        lavLab.L = std::clamp(lavLab.L, 0.34f, 0.80f);
    } else {
        const float shiftChroma = (c1Chroma < 0.018f)
            ? std::min(0.015f, c1Chroma)
            : std::clamp(c1Chroma * 0.88f, 0.03f, 0.130f);
        lavLab = FromLch(
            std::clamp(blueLab.L + 0.05f, 0.34f, 0.78f),
            shiftChroma,
            c1Hue + 0.40f
        );
    }

    // 3. Accent filament: peach (~10% presence)
    OklabColor peachLab{};
    if (hasC3) {
        peachLab = LerpLab(c3.center, c1.center, 0.10f);
        peachLab = SoftClampChroma(peachLab, peachMaxChroma);
        peachLab.L = std::clamp(peachLab.L, 0.48f, 0.87f);
    } else if (hasC2) {
        const float c2Chroma = OklabChroma(c2.center);
        const float c2Hue = (c2Chroma > 1e-4f) ? std::atan2(c2.center.b, c2.center.a) : c1Hue;
        peachLab = FromLch(
            std::clamp(c2.center.L + 0.14f, 0.56f, 0.88f),
            std::clamp(c2Chroma * 0.92f, 0.0f, 0.140f),
            c2Hue
        );
    } else {
        const float accentChroma = (c1Chroma < 0.018f)
            ? std::min(0.018f, c1Chroma)
            : std::clamp(c1Chroma * 0.82f, 0.03f, 0.130f);
        peachLab = FromLch(
            std::clamp(blueLab.L + 0.18f, 0.58f, 0.88f),
            accentChroma,
            c1Hue - 0.45f
        );
    }

    return WallpaperPalette{
        OklabToSrgb(deepLab),
        OklabToSrgb(blueLab),
        OklabToSrgb(skyLab),
        OklabToSrgb(lavLab),
        OklabToSrgb(peachLab)
    };
}

WallpaperPalette ExtractWallpaperPalette(
    const std::vector<SamplePixel>& pixels,
    WallpaperSampleMode mode
) {
    if (pixels.empty()) {
        return WallpaperPalette{};
    }

    std::vector<LabSample> samples;
    samples.reserve(pixels.size());
    double totalWeight = 0.0;
    for (const auto& p : pixels) {
        if (p.weight > 0.0f && std::isfinite(p.weight)) {
            samples.push_back(LabSample{SrgbToOklab(RgbColor{p.r, p.g, p.b}), p.weight});
            totalWeight += static_cast<double>(p.weight);
        }
    }
    if (samples.empty() || totalWeight <= 1e-6) {
        return WallpaperPalette{};
    }

    if (mode == WallpaperSampleMode::Focal) {
        // 1. 72-bin (5 deg/bin) OKLCh chromatic hue histogram with +-15 deg neighborhood smoothing
        constexpr std::size_t kHueHistBins = 72;
        std::array<double, kHueHistBins> huePop{};
        double totalChromaticWeight = 0.0;
        double chromaticRawWeight = 0.0;

        for (const auto& s : samples) {
            const float c = OklabChroma(s.lab);
            if (c < 0.030f || s.lab.L < 0.14f || s.lab.L > 0.94f) {
                continue;
            }
            float hue = std::atan2(s.lab.b, s.lab.a);
            if (hue < 0.0f) {
                hue += kTwoPi;
            }
            const std::size_t hBin = static_cast<std::size_t>(
                std::clamp(static_cast<int>((hue / kTwoPi) * static_cast<float>(kHueHistBins)), 0, static_cast<int>(kHueHistBins) - 1)
            );
            const double chromaWeight = static_cast<double>(s.weight) * (0.35 + 0.65 * std::min(1.0, static_cast<double>(c) / 0.14));
            huePop[hBin] += chromaWeight;
            totalChromaticWeight += chromaWeight;
            chromaticRawWeight += static_cast<double>(s.weight);
        }

        // Only run focal scoring when the wallpaper actually contains meaningful chromatic content (>= 3% area)
        if (totalChromaticWeight > 1e-6 && (chromaticRawWeight / totalWeight) >= 0.03) {
            std::array<float, kHueHistBins> excitedHueProp{};
            constexpr std::array<double, 4> kKernel = {1.0, 0.80, 0.55, 0.30}; // 0, +-5, +-10, +-15 deg
            for (std::size_t i = 0; i < kHueHistBins; ++i) {
                double acc = huePop[i] * kKernel[0];
                for (std::size_t d = 1; d < kKernel.size(); ++d) {
                    const std::size_t left = (i + kHueHistBins - d) % kHueHistBins;
                    const std::size_t right = (i + d) % kHueHistBins;
                    acc += (huePop[left] + huePop[right]) * kKernel[d];
                }
                excitedHueProp[i] = static_cast<float>(std::clamp(acc / totalChromaticWeight, 0.0, 1.0));
            }

            // Finer clustering (up to 10 clusters, smaller merge radius) so vivid focal subjects aren't swallowed by muted backgrounds
            const std::vector<ColorCluster> focalClusters = ClusterLabSamples(samples, 10, 0.085f);
            struct ScoredCluster {
                std::size_t idx = 0;
                float score = 0.0f;
            };
            std::vector<ScoredCluster> scored;
            scored.reserve(focalClusters.size());

            for (std::size_t i = 0; i < focalClusters.size(); ++i) {
                const auto& cc = focalClusters[i];
                const float c = OklabChroma(cc.center);
                if (cc.share < 0.012f || c < 0.025f || cc.center.L < 0.12f || cc.center.L > 0.96f) {
                    continue;
                }
                float hue = std::atan2(cc.center.b, cc.center.a);
                if (hue < 0.0f) {
                    hue += kTwoPi;
                }
                const std::size_t hBin = static_cast<std::size_t>(
                    std::clamp(static_cast<int>((hue / kTwoPi) * static_cast<float>(kHueHistBins)), 0, static_cast<int>(kHueHistBins) - 1)
                );

                const float chromaNorm = std::clamp((c - 0.025f) / 0.145f, 0.0f, 1.0f);
                const float lightnessBell = 1.0f - std::clamp(std::abs(cc.center.L - 0.56f) / 0.48f, 0.0f, 1.0f);
                const float areaFactor = std::min(1.0f, std::sqrt(cc.share / 0.18f));
                const float hueExcite = excitedHueProp[hBin];

                const float score =
                    (0.45f * chromaNorm + 0.35f * hueExcite + 0.20f * areaFactor) *
                    (0.55f + 0.45f * lightnessBell) *
                    (0.40f + 0.60f * areaFactor);
                scored.push_back(ScoredCluster{i, score});
            }

            if (!scored.empty()) {
                std::sort(scored.begin(), scored.end(), [](const ScoredCluster& a, const ScoredCluster& b) {
                    return a.score > b.score;
                });

                const ColorCluster& c1 = focalClusters[scored[0].idx];
                bool hasC2 = false;
                ColorCluster c2{};
                std::size_t c2Pos = 0;
                for (std::size_t k = 1; k < scored.size(); ++k) {
                    const auto& cand = focalClusters[scored[k].idx];
                    if (cand.share >= 0.030f && LabDist(c1.center, cand.center) >= 0.11f) {
                        hasC2 = true;
                        c2 = cand;
                        c2Pos = k;
                        break;
                    }
                }

                bool hasC3 = false;
                ColorCluster c3{};
                if (hasC2) {
                    for (std::size_t k = c2Pos + 1; k < scored.size(); ++k) {
                        const auto& cand = focalClusters[scored[k].idx];
                        if (cand.share >= 0.025f &&
                            LabDist(c1.center, cand.center) >= 0.11f &&
                            LabDist(c2.center, cand.center) >= 0.10f) {
                            hasC3 = true;
                            c3 = cand;
                            break;
                        }
                    }
                }

                return BuildWallpaperPaletteFromClusters(samples, c1, hasC2, c2, hasC3, c3, true);
            }
        }
        // Monochrome / ultra-muted wallpaper: fall through cleanly to standard area-dominant extraction.
    }

    const std::vector<ColorCluster> clusters = ClusterLabSamples(samples);
    if (clusters.empty()) {
        return WallpaperPalette{};
    }

    // 60-30-10 Dominant-Family selection: at most 1..3 real significant clusters
    const ColorCluster& c1 = clusters[0];
    bool hasC2 = false;
    ColorCluster c2{};
    std::size_t c2Idx = 0;

    for (std::size_t i = 1; i < clusters.size(); ++i) {
        if (clusters[i].share >= kSecondaryShareMin && LabDist(c1.center, clusters[i].center) >= 0.10f) {
            hasC2 = true;
            c2 = clusters[i];
            c2Idx = i;
            break;
        }
    }

    bool hasC3 = false;
    ColorCluster c3{};
    if (hasC2) {
        for (std::size_t i = c2Idx + 1; i < clusters.size(); ++i) {
            if (clusters[i].share >= kAccentShareMin &&
                LabDist(c1.center, clusters[i].center) >= 0.11f &&
                LabDist(c2.center, clusters[i].center) >= 0.10f) {
                hasC3 = true;
                c3 = clusters[i];
                break;
            }
        }
    }

    return BuildWallpaperPaletteFromClusters(samples, c1, hasC2, c2, hasC3, c3, false);
}

WindowPalette ExtractWindowPalette(
    const std::vector<SamplePixel>& pixels,
    const WallpaperPalette& currentWallpaper
) {
    if (pixels.empty()) {
        return MakeWallpaperFallbackWindowPalette(currentWallpaper);
    }

    std::vector<LabSample> samples;
    samples.reserve(pixels.size());
    for (const auto& p : pixels) {
        if (p.weight > 0.0f && std::isfinite(p.weight)) {
            samples.push_back(LabSample{SrgbToOklab(RgbColor{p.r, p.g, p.b}), p.weight});
        }
    }
    if (samples.empty()) {
        return MakeWallpaperFallbackWindowPalette(currentWallpaper);
    }

    const std::vector<ColorCluster> clusters = ClusterLabSamples(samples);
    if (clusters.empty()) {
        return MakeWallpaperFallbackWindowPalette(currentWallpaper);
    }

    // 1. winRgb: high fidelity to dominant bottom edge / dipped slice for seamless top-edge melting.
    // Only apply a gentle extreme-neon chroma ceiling; never artificially shift lightness.
    const OklabColor winLab = SoftClampChroma(clusters[0].center, 0.24f);

    // 2. midRgb: compute wallpaper-harmonized bridge baseline, and smoothly blend in secondary cluster
    // across share [0.14, 0.26] so tiny 1% area jitter never causes binary midRgb snapping.
    const OklabColor wpAnchor = (winLab.L >= 0.55f)
        ? SrgbToOklab(currentWallpaper.skyMist)
        : SrgbToOklab(currentWallpaper.blue);

    OklabColor bridgeMid = LerpLab(winLab, wpAnchor, 0.28f);
    if (winLab.L < 0.32f) {
        bridgeMid.L = std::clamp(std::max(bridgeMid.L, winLab.L + 0.13f), 0.25f, 0.52f);
    } else if (winLab.L > 0.86f) {
        bridgeMid.L = std::clamp(std::min(bridgeMid.L, winLab.L - 0.07f), 0.72f, 0.91f);
    } else {
        bridgeMid.L = std::clamp(bridgeMid.L + (0.58f - bridgeMid.L) * 0.15f, 0.26f, 0.88f);
    }
    bridgeMid = SoftClampChroma(bridgeMid, 0.165f);

    OklabColor midLab = bridgeMid;
    for (std::size_t i = 1; i < clusters.size(); ++i) {
        if (clusters[i].share >= kWindowSecondaryShareMin &&
            LabDist(winLab, clusters[i].center) >= 0.065f) {
            OklabColor secMid = LerpLab(clusters[i].center, winLab, 0.18f);
            secMid = SoftClampChroma(secMid, 0.175f);
            secMid.L = std::clamp(secMid.L, 0.22f, 0.90f);

            const float blend = Clamp01((clusters[i].share - kWindowSecondaryShareMin) / 0.12f);
            midLab = LerpLab(bridgeMid, secMid, blend);
            break;
        }
    }

    return WindowPalette{
        OklabToSrgb(winLab),
        OklabToSrgb(midLab)
    };
}

AdaptiveWindowExtractionResult ExtractWindowPaletteAdaptive(
    const std::vector<WindowStripRow>& rowsFromBottom,
    const WallpaperPalette& currentWallpaper,
    WindowSampleMode mode,
    int borderStartPx,
    int maxBorderScanPx
) {
    AdaptiveWindowExtractionResult result{};
    const int safeStartPx = std::clamp(borderStartPx, 0, 4);
    const int safeMaxScanPx = std::clamp(maxBorderScanPx, 2, 32);

    // Filter rows at or above borderStartPx and sort bottom-up (ascending distFromBottomPx).
    std::vector<const WindowStripRow*> validRows;
    validRows.reserve(rowsFromBottom.size());
    for (const auto& row : rowsFromBottom) {
        if (row.distFromBottomPx >= safeStartPx && !row.pixels.empty()) {
            validRows.push_back(&row);
        }
    }
    if (validRows.empty()) {
        result.palette = MakeWallpaperFallbackWindowPalette(currentWallpaper);
        return result;
    }

    std::sort(validRows.begin(), validRows.end(), [](const WindowStripRow* a, const WindowStripRow* b) {
        return a->distFromBottomPx < b->distFromBottomPx;
    });

    std::vector<OklabColor> rowMedians;
    rowMedians.reserve(validRows.size());
    for (const auto* row : validRows) {
        rowMedians.push_back(ComputeRowMedianOklab(row->pixels));
    }

    // Scan upward from the bottom anchor row up to (safeStartPx + safeMaxScanPx) to detect
    // where a uniform bottom frame/border abruptly transitions into real window content.
    constexpr float kBorderRowContinuityEps = 0.055f;
    constexpr float kBorderSharpJumpEps = 0.095f;

    const OklabColor anchorLab = rowMedians.front();
    const int scanCeilingDist = validRows.front()->distFromBottomPx + safeMaxScanPx;

    std::size_t contentStartIdx = validRows.size();
    int divergeStreak = 0;
    std::size_t divergeFirstIdx = 0;

    for (std::size_t i = 1; i < validRows.size(); ++i) {
        if (validRows[i]->distFromBottomPx > scanCeilingDist) {
            break;
        }
        const float d = LabDist(rowMedians[i], anchorLab);
        if (d <= kBorderRowContinuityEps) {
            divergeStreak = 0;
            continue;
        }
        if (d >= kBorderSharpJumpEps) {
            contentStartIdx = (divergeStreak > 0) ? divergeFirstIdx : i;
            break;
        }
        if (divergeStreak == 0) {
            divergeFirstIdx = i;
        }
        ++divergeStreak;
        if (divergeStreak >= 2) {
            contentStartIdx = divergeFirstIdx;
            break;
        }
    }

    const bool hasDistinctBorder = (contentStartIdx > 0 && contentStartIdx < validRows.size());
    if (!hasDistinctBorder) {
        // Uniform borderless bottom (or thick status bar >= maxBorderScanPx): extract cleanly across all rows.
        std::vector<SamplePixel> allPixels;
        for (const auto* row : validRows) {
            allPixels.insert(allPixels.end(), row->pixels.begin(), row->pixels.end());
        }
        result.palette = ExtractWindowPalette(allPixels, currentWallpaper);
        result.detectedDistinctBorder = false;
        result.detectedBorderHeightPx = 0;
        result.contentStartDistPx = validRows.front()->distFromBottomPx;
        return result;
    }

    result.detectedDistinctBorder = true;
    result.contentStartDistPx = validRows[contentStartIdx]->distFromBottomPx;
    result.detectedBorderHeightPx = std::max(
        1,
        result.contentStartDistPx - validRows.front()->distFromBottomPx
    );

    std::vector<SamplePixel> borderPixels;
    for (std::size_t i = 0; i < contentStartIdx; ++i) {
        borderPixels.insert(borderPixels.end(), validRows[i]->pixels.begin(), validRows[i]->pixels.end());
    }

    if (mode == WindowSampleMode::EdgeOnly) {
        result.palette = ExtractWindowPalette(borderPixels, currentWallpaper);
        return result;
    }

    // Hybrid mode: winRgb melts seamlessly with the pure adjacent border;
    // midRgb brings the pure post-border content color into the mid/lower river streams.
    const std::size_t contentPixelStartIdx =
        (contentStartIdx + 1 < validRows.size() && (validRows.size() - contentStartIdx) >= 5)
            ? (contentStartIdx + 1) // skip 1px anti-aliased seam row when plenty of content rows exist
            : contentStartIdx;

    std::vector<SamplePixel> contentPixels;
    for (std::size_t i = contentPixelStartIdx; i < validRows.size(); ++i) {
        contentPixels.insert(contentPixels.end(), validRows[i]->pixels.begin(), validRows[i]->pixels.end());
    }

    const OklabColor borderWinLab = SoftClampChroma(ExtractDominantOklab(borderPixels, anchorLab), 0.24f);
    OklabColor contentLab = ExtractDominantOklab(contentPixels, borderWinLab);
    contentLab = SoftClampChroma(contentLab, 0.19f);
    contentLab.L = std::clamp(contentLab.L, 0.22f, 0.90f);

    result.palette = WindowPalette{
        OklabToSrgb(borderWinLab),
        OklabToSrgb(contentLab)
    };
    return result;
}

DebounceProfile ResolveDebounceProfile(int level) noexcept {
    static constexpr std::array<DebounceProfile, 11> kProfiles = {{
        // 0: zero debounce (immediate 1-sample response)
        {0.010f, 0.012f, 0.045f, 1, 200, 100},
        // 1: ultra-light deadzone, 1-sample commit
        {0.018f, 0.028f, 0.048f, 1, 240, 110},
        // 2: very light 2-sample confirm
        {0.024f, 0.038f, 0.048f, 2, 270, 120},
        // 3: light-balanced
        {0.030f, 0.047f, 0.050f, 2, 310, 140},
        // 4: default balanced (~0.25-0.5s same-window response)
        {0.035f, 0.055f, 0.050f, 2, 350, 160},
        // 5: moderate
        {0.042f, 0.066f, 0.050f, 2, 400, 195},
        // 6: calm
        {0.048f, 0.078f, 0.050f, 2, 450, 230},
        // 7: steady (3 consecutive confirmations)
        {0.055f, 0.090f, 0.052f, 3, 500, 265},
        // 8: strong
        {0.062f, 0.102f, 0.052f, 3, 550, 300},
        // 9: very strong (4 consecutive confirmations)
        {0.068f, 0.114f, 0.055f, 4, 600, 340},
        // 10: heavy debounce
        {0.075f, 0.125f, 0.055f, 4, 650, 380}
    }};
    const int clamped = std::clamp(level, 0, 10);
    return kProfiles[static_cast<std::size_t>(clamped)];
}

WindowPalette MakeWallpaperFallbackWindowPalette(const WallpaperPalette& currentWallpaper) noexcept {
    const OklabColor blueLab = SrgbToOklab(currentWallpaper.blue);
    const OklabColor skyLab = SrgbToOklab(currentWallpaper.skyMist);
    const OklabColor lavLab = SrgbToOklab(currentWallpaper.lavender);

    OklabColor winLab = LerpLab(skyLab, blueLab, 0.35f);
    winLab = SoftClampChroma(winLab, 0.09f);
    winLab.L = std::clamp(winLab.L, 0.38f, 0.82f);

    OklabColor midLab = LerpLab(lavLab, blueLab, 0.45f);
    midLab = SoftClampChroma(midLab, 0.10f);
    midLab.L = std::clamp(midLab.L, 0.32f, 0.76f);

    return WindowPalette{
        OklabToSrgb(winLab),
        OklabToSrgb(midLab)
    };
}

void WindowPaletteDebouncer::Reset() noexcept {
    hasCommitted_ = false;
    committedWindowId_ = 0;
    committedPalette_ = WindowPalette{};
    hasPending_ = false;
    pendingWindowId_ = 0;
    pendingPalette_ = WindowPalette{};
    pendingStableCount_ = 0;
}

void WindowPaletteDebouncer::SetLevel(int level) noexcept {
    const int clamped = std::clamp(level, 0, 10);
    level_ = clamped;
    profile_ = ResolveDebounceProfile(clamped);
    if (profile_.requiredStableSamples <= 1) {
        hasPending_ = false;
        pendingStableCount_ = 0;
    }
}

void WindowPaletteDebouncer::ForceCommit(std::uint64_t windowId, const WindowPalette& palette) noexcept {
    hasCommitted_ = true;
    committedWindowId_ = windowId;
    committedPalette_ = palette;
    hasPending_ = false;
    pendingWindowId_ = 0;
    pendingStableCount_ = 0;
}

DebounceOutcome WindowPaletteDebouncer::Observe(
    std::uint64_t windowId,
    const WindowPalette& candidate,
    bool agileCommit
) noexcept {
    DebounceOutcome out{};

    if (!hasCommitted_) {
        ForceCommit(windowId, candidate);
        out.shouldCommit = true;
        out.committedPalette = candidate;
        out.deltaE = 1.0f;
        return out;
    }

    const float delta = PaletteDeltaE(candidate, committedPalette_);
    out.deltaE = delta;

    // Cross-HWND transition or deliberate dipped-window drag (or level 0): agile 1-sample commit
    if (windowId != committedWindowId_ || agileCommit) {
        hasPending_ = false;
        pendingStableCount_ = 0;
        committedWindowId_ = windowId;
        if (delta >= profile_.crossWindowThreshold) {
            committedPalette_ = candidate;
            out.shouldCommit = true;
            out.committedPalette = candidate;
        } else {
            out.committedPalette = committedPalette_;
        }
        return out;
    }

    // Same-HWND transition: parameterized by debounce level [0..10]
    if (delta < profile_.sameWindowThreshold) {
        hasPending_ = false;
        pendingStableCount_ = 0;
        out.committedPalette = committedPalette_;
        return out;
    }

    if (profile_.requiredStableSamples <= 1) {
        ForceCommit(windowId, candidate);
        out.shouldCommit = true;
        out.committedPalette = candidate;
        return out;
    }

    if (hasPending_ &&
        pendingWindowId_ == windowId &&
        PaletteDeltaE(candidate, pendingPalette_) <= profile_.pendingConsistencyEps) {
        ++pendingStableCount_;
        pendingPalette_ = candidate;
    } else {
        hasPending_ = true;
        pendingWindowId_ = windowId;
        pendingPalette_ = candidate;
        pendingStableCount_ = 1;
    }

    if (pendingStableCount_ >= profile_.requiredStableSamples) {
        ForceCommit(windowId, candidate);
        out.shouldCommit = true;
        out.committedPalette = candidate;
    } else {
        out.committedPalette = committedPalette_;
    }

    return out;
}

namespace {

std::int64_t IntersectRectArea(const SampleRectI& a, const SampleRectI& b) noexcept {
    if (!a.IsValid() || !b.IsValid()) {
        return 0;
    }
    const std::int32_t l = std::max(a.left, b.left);
    const std::int32_t t = std::max(a.top, b.top);
    const std::int32_t r = std::min(a.right, b.right);
    const std::int32_t bt = std::min(a.bottom, b.bottom);
    if (r <= l || bt <= t) {
        return 0;
    }
    return static_cast<std::int64_t>(r - l) * static_cast<std::int64_t>(bt - t);
}

} // namespace

float ComputeFocalSpatialWeight(float normX, float normY) noexcept {
    const float dx = 2.0f * Clamp01(normX) - 1.0f;
    const float dy = 2.0f * Clamp01(normY) - 1.0f;
    const float r2 = dx * dx + dy * dy;
    return 0.72f + 0.68f * std::exp(-1.15f * r2);
}

WallpaperRoiPx ComputeDynamicWallpaperRoi(
    std::uint32_t frameW,
    std::uint32_t frameH,
    const SampleRectI& captureRootRect,
    const SampleRectI& monitorRect,
    const SampleRectI& taskbarRect,
    WallpaperSampleMode mode
) noexcept {
    WallpaperRoiPx roi{};
    if (frameW == 0u || frameH == 0u || !captureRootRect.IsValid() || !monitorRect.IsValid() || !taskbarRect.IsValid()) {
        return roi;
    }

    const bool fullMonitor = (mode != WallpaperSampleMode::Taskbar);
    const std::int32_t sampleLeft = fullMonitor ? monitorRect.left : taskbarRect.left;
    const std::int32_t sampleRight = fullMonitor ? monitorRect.right : taskbarRect.right;
    const std::int32_t sampleTop = fullMonitor ? monitorRect.top : taskbarRect.top;
    const std::int32_t sampleBottom = fullMonitor ? monitorRect.bottom : taskbarRect.bottom;

    const std::int32_t interLeft = std::max(sampleLeft, captureRootRect.left);
    const std::int32_t interRight = std::min(sampleRight, captureRootRect.right);
    const std::int32_t interTop = std::max(sampleTop, captureRootRect.top);
    const std::int32_t interBottom = std::min(sampleBottom, captureRootRect.bottom);
    if (interRight <= interLeft || interBottom <= interTop) {
        return roi;
    }

    const double scaleX = static_cast<double>(frameW) / static_cast<double>(captureRootRect.Width());
    const double scaleY = static_cast<double>(frameH) / static_cast<double>(captureRootRect.Height());

    const int maxX = static_cast<int>(frameW) - 1;
    const int maxY = static_cast<int>(frameH) - 1;
    const int left = std::clamp(
        static_cast<int>(std::floor(static_cast<double>(interLeft - captureRootRect.left) * scaleX)),
        0,
        maxX
    );
    const int right = std::clamp(
        static_cast<int>(std::ceil(static_cast<double>(interRight - captureRootRect.left) * scaleX)),
        left + 1,
        static_cast<int>(frameW)
    );
    const int top = std::clamp(
        static_cast<int>(std::floor(static_cast<double>(interTop - captureRootRect.top) * scaleY)),
        0,
        maxY
    );
    const int bottom = std::clamp(
        static_cast<int>(std::ceil(static_cast<double>(interBottom - captureRootRect.top) * scaleY)),
        top + 1,
        static_cast<int>(frameH)
    );

    roi.left = static_cast<std::uint32_t>(left);
    roi.right = static_cast<std::uint32_t>(right);
    roi.top = static_cast<std::uint32_t>(top);
    roi.bottom = static_cast<std::uint32_t>(bottom);
    roi.taskbarSplitY = roi.top;
    roi.useSplitWeighting = false;
    roi.valid = true;
    return roi;
}

WallpaperRoiPx ComputeStaticWallpaperCropRoi(
    std::uint32_t imgW,
    std::uint32_t imgH,
    const SampleRectI& monitorRect,
    const SampleRectI& taskbarRect,
    const SampleRectI& virtualDesktopRect,
    bool isFillMode,
    bool isSpanMode,
    WallpaperSampleMode mode
) noexcept {
    WallpaperRoiPx roi{};
    if (imgW == 0u || imgH == 0u || !monitorRect.IsValid() || !taskbarRect.IsValid()) {
        return roi;
    }

    const SampleRectI refRect = (isSpanMode && virtualDesktopRect.IsValid()) ? virtualDesktopRect : monitorRect;
    const double refW = static_cast<double>(std::max<std::int32_t>(1, refRect.Width()));
    const double refH = static_cast<double>(std::max<std::int32_t>(1, refRect.Height()));

    double cropX0 = 0.0;
    double cropY0 = 0.0;
    double cropW = static_cast<double>(imgW);
    double cropH = static_cast<double>(imgH);
    if (isFillMode || isSpanMode) {
        const double imgAspect = static_cast<double>(imgW) / static_cast<double>(imgH);
        const double refAspect = refW / refH;
        if (imgAspect > refAspect) {
            cropW = static_cast<double>(imgH) * refAspect;
            cropX0 = 0.5 * (static_cast<double>(imgW) - cropW);
        } else if (imgAspect < refAspect) {
            cropH = static_cast<double>(imgW) / refAspect;
            cropY0 = 0.5 * (static_cast<double>(imgH) - cropH);
        }
    }

    const bool fullMonitor = (mode != WallpaperSampleMode::Taskbar);
    const SampleRectI targetRect = fullMonitor ? monitorRect : taskbarRect;

    const double x0Norm = std::clamp(static_cast<double>(targetRect.left - refRect.left) / refW, 0.0, 1.0);
    const double x1Norm = std::clamp(static_cast<double>(targetRect.right - refRect.left) / refW, x0Norm, 1.0);
    const double y0Norm = std::clamp(static_cast<double>(targetRect.top - refRect.top) / refH, 0.0, 1.0);
    const double y1Norm = std::clamp(static_cast<double>(targetRect.bottom - refRect.top) / refH, y0Norm, 1.0);

    const int maxX = static_cast<int>(imgW) - 1;
    const int maxY = static_cast<int>(imgH) - 1;
    const int left = std::clamp(static_cast<int>(std::floor(cropX0 + x0Norm * cropW)), 0, maxX);
    const int right = std::clamp(static_cast<int>(std::ceil(cropX0 + x1Norm * cropW)), left + 1, static_cast<int>(imgW));
    const int top = std::clamp(static_cast<int>(std::floor(cropY0 + y0Norm * cropH)), 0, maxY);
    const int bottom = std::clamp(static_cast<int>(std::ceil(cropY0 + y1Norm * cropH)), top + 1, static_cast<int>(imgH));

    roi.left = static_cast<std::uint32_t>(left);
    roi.right = static_cast<std::uint32_t>(right);
    roi.top = static_cast<std::uint32_t>(top);
    roi.bottom = static_cast<std::uint32_t>(bottom);
    roi.taskbarSplitY = roi.top;
    roi.useSplitWeighting = false;
    roi.valid = true;
    return roi;
}

bool DoesWindowCoverMonitorWallpaper(
    const SampleRectI& windowRect,
    const SampleRectI& monitorRect,
    const SampleRectI& taskbarRect
) noexcept {
    if (!windowRect.IsValid() || !monitorRect.IsValid()) {
        return false;
    }
    const std::int64_t monArea =
        static_cast<std::int64_t>(monitorRect.Width()) * static_cast<std::int64_t>(monitorRect.Height());
    if (monArea > 0 && IntersectRectArea(windowRect, monitorRect) * 2 >= monArea) {
        return true;
    }
    if (taskbarRect.IsValid()) {
        const std::int64_t tbArea =
            static_cast<std::int64_t>(taskbarRect.Width()) * static_cast<std::int64_t>(taskbarRect.Height());
        if (tbArea > 0 && IntersectRectArea(windowRect, taskbarRect) * 2 >= tbArea) {
            return true;
        }
    }
    return false;
}

} // namespace tintide::sensors
