#include "sensors/window_classifier.hpp"

#include <algorithm>
#include <cmath>

namespace tintide::sensors {

namespace {

constexpr std::size_t kMaxClassifiedDips = 16;
constexpr double kVelocityIdleHoldSec = 0.045;
constexpr double kVelocityZeroCutoffSec = 0.180;
constexpr float kVelocityDecayTauSec = 0.045f;
constexpr float kVelocityEmaTauSec = 0.035f;

constexpr float kSnapMergeGapNorm = 0.015f;
constexpr float kSnapScreenEdgeTolNorm = 0.015f;

struct NormSpan {
    float left = 0.0f;
    float right = 0.0f;
};

float Clamp01(float v) noexcept {
    return std::clamp(v, 0.0f, 1.0f);
}

} // namespace

const char* UserNotificationStateName(UserNotificationState state) noexcept {
    switch (state) {
        case UserNotificationState::NotPresent: return "QUNS_NOT_PRESENT(1)";
        case UserNotificationState::Busy: return "QUNS_BUSY(2)";
        case UserNotificationState::RunningD3DFullScreen: return "QUNS_RUNNING_D3D_FULL_SCREEN(3)";
        case UserNotificationState::PresentationMode: return "QUNS_PRESENTATION_MODE(4)";
        case UserNotificationState::AcceptsNotifications: return "QUNS_ACCEPTS_NOTIFICATIONS(5)";
        case UserNotificationState::QuietTime: return "QUNS_QUIET_TIME(6)";
        case UserNotificationState::App: return "QUNS_APP(7)";
        case UserNotificationState::Unknown:
        default:
            return "QUNS_UNKNOWN(0)";
    }
}

bool ShouldSuppressForUserNotification(
    UserNotificationState state,
    bool foregroundIsRealAppWindow
) noexcept {
    switch (state) {
        case UserNotificationState::NotPresent:
            return true;
        case UserNotificationState::RunningD3DFullScreen:
            return foregroundIsRealAppWindow;
        case UserNotificationState::Busy:
        case UserNotificationState::PresentationMode:
        case UserNotificationState::AcceptsNotifications:
        case UserNotificationState::QuietTime:
        case UserNotificationState::App:
        case UserNotificationState::Unknown:
        default:
            return false;
    }
}

void WindowVelocityTracker::Clear() noexcept {
    entries_.clear();
}

void WindowVelocityTracker::Observe(
    std::uint64_t id,
    float leftNorm,
    float rightNorm,
    float bottomLogicalPx,
    double nowSec,
    float& outVxNormalized,
    float& outVyLogicalPx
) {
    const float centerX = 0.5f * (leftNorm + rightNorm);
    const auto it = entries_.find(id);
    if (it == entries_.end()) {
        entries_.emplace(
            id,
            TrackEntry{
                centerX,
                bottomLogicalPx,
                nowSec,
                nowSec,
                0.0f,
                0.0f
            }
        );
        outVxNormalized = 0.0f;
        outVyLogicalPx = 0.0f;
        return;
    }

    TrackEntry& entry = it->second;
    const double dt = nowSec - entry.lastSampleSec;
    if (dt <= 1e-4) {
        outVxNormalized = entry.vxNormalized;
        outVyLogicalPx = entry.vyLogicalPx;
        return;
    }

    const float dx = centerX - entry.centerXNorm;
    const float dy = bottomLogicalPx - entry.bottomLogicalPx;
    const bool moved = (std::abs(dx) > 1e-5f) || (std::abs(dy) > 0.05f);

    if (moved) {
        // Ignore teleports / monitor jumps or long gaps rather than creating huge spikes.
        if (dt > 0.25 || std::abs(dx) > 0.45f || std::abs(dy) > 400.0f) {
            entry.vxNormalized = 0.0f;
            entry.vyLogicalPx = 0.0f;
        } else {
            const float fDt = static_cast<float>(dt);
            const float instVx = std::clamp(dx / fDt, -4.0f, 4.0f);
            const float instVy = std::clamp(dy / fDt, -2000.0f, 2000.0f);
            const float alpha = std::clamp(1.0f - std::exp(-fDt / kVelocityEmaTauSec), 0.25f, 0.78f);
            entry.vxNormalized += (instVx - entry.vxNormalized) * alpha;
            entry.vyLogicalPx += (instVy - entry.vyLogicalPx) * alpha;
        }
        entry.lastMovedSec = nowSec;
    } else {
        const double idleSec = nowSec - entry.lastMovedSec;
        if (idleSec >= kVelocityZeroCutoffSec) {
            entry.vxNormalized = 0.0f;
            entry.vyLogicalPx = 0.0f;
        } else if (idleSec > kVelocityIdleHoldSec) {
            const float decay = std::exp(-static_cast<float>(dt) / kVelocityDecayTauSec);
            entry.vxNormalized *= decay;
            entry.vyLogicalPx *= decay;
            if (std::abs(entry.vxNormalized) < 0.002f) {
                entry.vxNormalized = 0.0f;
            }
            if (std::abs(entry.vyLogicalPx) < 0.5f) {
                entry.vyLogicalPx = 0.0f;
            }
        }
    }

    entry.centerXNorm = centerX;
    entry.bottomLogicalPx = bottomLogicalPx;
    entry.lastSampleSec = nowSec;

    outVxNormalized = entry.vxNormalized;
    outVyLogicalPx = entry.vyLogicalPx;
}

void WindowVelocityTracker::PruneExcept(const std::vector<std::uint64_t>& activeIds) {
    for (auto it = entries_.begin(); it != entries_.end();) {
        const bool keep = std::find(activeIds.begin(), activeIds.end(), it->first) != activeIds.end();
        if (!keep) {
            it = entries_.erase(it);
        } else {
            ++it;
        }
    }
}

bool WindowVelocityTracker::HasActiveVelocity() const noexcept {
    for (const auto& [id, entry] : entries_) {
        (void)id;
        if (std::abs(entry.vxNormalized) > 0.004f || std::abs(entry.vyLogicalPx) > 1.0f) {
            return true;
        }
    }
    return false;
}

DesktopClassification EvaluateDesktopWindows(
    const std::vector<ObservedWindow>& zOrderedWindows,
    const TaskbarGeometry& geom,
    WindowVelocityTracker& velocityTracker,
    double nowSec,
    bool userNotificationFullscreen,
    const WindowClassifierOptions& options
) {
    DesktopClassification result{};
    result.isSuppressed = userNotificationFullscreen;

    const std::int32_t tbWidth = std::max<std::int32_t>(1, geom.taskbarRect.Width());
    const std::int32_t tbHeight = std::max<std::int32_t>(1, geom.taskbarRect.Height());
    const std::int32_t workWidth = std::max<std::int32_t>(1, geom.workAreaRect.Width());
    const std::int32_t workHeight = std::max<std::int32_t>(1, geom.workAreaRect.Height());
    const float dpiScale = std::max(0.5f, geom.dpiScale);
    const float tbLogicalH = static_cast<float>(tbHeight) / dpiScale;

    std::vector<NormSpan> snappedSpans;
    std::vector<PigmentTargetWindow> maximizedTargets;
    std::vector<PigmentTargetWindow> snappedTargets;
    std::vector<PigmentTargetWindow> dippedTargets;
    std::vector<std::uint64_t> activeDipIds;

    bool seenVisibleNormalWindow = false;

    for (const ObservedWindow& win : zOrderedWindows) {
        // Stop at the desktop shell layer (Progman / WorkerW hosting SHELLDLL_DefView).
        // Anything below this layer is hidden behind Show Desktop (Win+D) or is a wallpaper host.
        if (win.isDesktopShell) {
            break;
        }
        if (!win.bounds.IsValid()) {
            continue;
        }

        // Ignore windows vertically outside the primary monitor
        if (win.bounds.bottom <= geom.monitorRect.top || win.bounds.top >= geom.monitorRect.bottom) {
            continue;
        }

        // 1. Borderless fullscreen / F11 video covering the entire monitor (including taskbar area).
        // Only suppress when unoccluded on the primary monitor (top of Z-order) or actively foreground;
        // if occluded behind normal windows on the primary monitor (e.g. Alt+Tab to split windows),
        // fall through so it acts as a background maximized window rather than freezing the taskbar.
        const bool coversEntireMonitor =
            win.bounds.left <= geom.monitorRect.left + 2 &&
            win.bounds.top <= geom.monitorRect.top + 2 &&
            win.bounds.right >= geom.monitorRect.right - 2 &&
            win.bounds.bottom >= geom.monitorRect.bottom - 2;
        if (coversEntireMonitor) {
            if (!seenVisibleNormalWindow || win.isForeground) {
                result.isSuppressed = true;
                if (result.fullscreenCoverWindowId == 0) {
                    result.fullscreenCoverWindowId = win.id;
                }
                break;
            }
        }

        // Horizontal intersection with the primary taskbar
        const std::int32_t clipLeft = std::max(win.bounds.left, geom.taskbarRect.left);
        const std::int32_t clipRight = std::min(win.bounds.right, geom.taskbarRect.right);
        if (clipRight <= clipLeft) {
            continue;
        }

        const float leftNorm = Clamp01(
            static_cast<float>(clipLeft - geom.taskbarRect.left) / static_cast<float>(tbWidth)
        );
        const float rightNorm = Clamp01(
            static_cast<float>(clipRight - geom.taskbarRect.left) / static_cast<float>(tbWidth)
        );
        const float spanNorm = rightNorm - leftNorm;
        if (spanNorm <= 0.005f) {
            continue;
        }

        // Guard against maximized windows on an adjacent monitor (horizontal or vertical)
        // whose invisible resize border bleeds a few pixels onto this monitor.
        const std::int32_t vClipTop = std::max(win.bounds.top, geom.workAreaRect.top);
        const std::int32_t vClipBottom = std::min(win.bounds.bottom, geom.workAreaRect.bottom);
        const float vSpanNorm = (vClipBottom > vClipTop)
            ? static_cast<float>(vClipBottom - vClipTop) / static_cast<float>(workHeight)
            : 0.0f;
        const bool isMaximizedOnThisMonitor = win.isMaximized && spanNorm >= 0.85f && vSpanNorm >= 0.70f;
        if (win.isMaximized && !isMaximizedOnThisMonitor) {
            continue;
        }

        seenVisibleNormalWindow = true;

        // 2. Maximized window (standard IsZoomed or borderless full-work-area maximized)
        const bool coversFullWorkArea =
            !win.isBeingMovedOrSized &&
            win.bounds.left <= geom.workAreaRect.left + 8 &&
            win.bounds.right >= geom.workAreaRect.right - 8 &&
            win.bounds.top <= geom.workAreaRect.top + 8 &&
            win.bounds.bottom >= geom.taskbarRect.top - 4;
        if (isMaximizedOnThisMonitor || coversFullWorkArea) {
            result.hasMaximizedWindow = true;
            if (result.primaryMaximizedWindowId == 0) {
                result.primaryMaximizedWindowId = win.id;
            }
            maximizedTargets.push_back(PigmentTargetWindow{
                win.id,
                win.bounds,
                leftNorm,
                rightNorm,
                false,
                false,
                true,
                win.isForeground
            });
            // A maximized window covers the entire work area; everything behind it in Z-order
            // is fully occluded and cannot contribute snapped panes or background pigment.
            break;
        }

        // 3. Snap-fit localized full tide (Win+Left, Win+Right, vertical column, or bottom quadrant snap)
        // Must NOT be actively dragged so a floating window crossing y == taskbarTop does not jump abruptly.
        const bool flushWithTaskbarTop =
            !win.isBeingMovedOrSized &&
            win.bounds.bottom >= geom.taskbarRect.top - 4 &&
            win.bounds.bottom <= geom.taskbarRect.top + 2;
        if (flushWithTaskbarTop) {
            const bool tallEnough = win.bounds.Height() >= static_cast<std::int32_t>(static_cast<float>(workHeight) * 0.30f);
            const bool touchesTop = win.bounds.top <= geom.workAreaRect.top + 10;
            const bool touchesSide =
                (win.bounds.left <= geom.workAreaRect.left + 10) ||
                (win.bounds.right >= geom.workAreaRect.right - 10);
            const bool wideEnough = win.bounds.Width() >= static_cast<std::int32_t>(static_cast<float>(workWidth) * 0.22f);

            if (tallEnough && (touchesTop || (touchesSide && wideEnough))) {
                if (options.enableSnapTide) {
                    snappedSpans.push_back(NormSpan{leftNorm, rightNorm});
                    snappedTargets.push_back(PigmentTargetWindow{
                        win.id,
                        win.bounds,
                        leftNorm,
                        rightNorm,
                        false,
                        true,
                        false,
                        win.isForeground
                    });
                }
                // Always skip the dipped-window branch for snapped windows so disabling snap tide
                // never misclassifies a flush-snapped window (+1~2px tolerance) as a dipped window.
                continue;
            }
        }

        // 4. Non-maximized window dipped into the taskbar region
        if (!options.enableWindowDipTide) {
            continue;
        }
        const bool triggerAtBottom = (options.dipTriggerMode == WindowDipTriggerMode::TaskbarBottom);
        const std::int32_t triggerEdgeY = triggerAtBottom ? geom.taskbarRect.bottom : geom.taskbarRect.top;
        if (win.bounds.bottom > triggerEdgeY && win.bounds.top < geom.taskbarRect.bottom) {
            const float penPhysical = static_cast<float>(win.bounds.bottom - triggerEdgeY);
            const float penLogical = penPhysical / dpiScale;
            const float bottomLogical = static_cast<float>(win.bounds.bottom) / dpiScale;

            float vxNorm = 0.0f;
            float vyLogical = 0.0f;
            velocityTracker.Observe(win.id, leftNorm, rightNorm, bottomLogical, nowSec, vxNorm, vyLogical);
            activeDipIds.push_back(win.id);

            if (result.dippedWindows.size() < kMaxClassifiedDips) {
                DippedWindow dip{};
                dip.left = leftNorm;
                dip.right = rightNorm;
                dip.penetrationPx = penLogical;
                dip.taskbarHeightPx = tbLogicalH;
                dip.vxNormalized = vxNorm;
                dip.vyPixels = vyLogical;
                dip.isSnapped = false;
                dip.triggerAtTaskbarBottom = triggerAtBottom;
                result.dippedWindows.push_back(dip);
                dippedTargets.push_back(PigmentTargetWindow{
                    win.id,
                    win.bounds,
                    leftNorm,
                    rightNorm,
                    true,
                    false,
                    false,
                    win.isForeground
                });
            }
        }
    }

    velocityTracker.PruneExcept(activeDipIds);
    result.hasActiveVelocity = velocityTracker.HasActiveVelocity();

    // Merge overlapping or tightly adjacent snapped intervals (tolerant of Win11 Snap Layout divider gap).
    if (!snappedSpans.empty()) {
        std::sort(snappedSpans.begin(), snappedSpans.end(), [](const NormSpan& a, const NormSpan& b) {
            return a.left < b.left;
        });

        std::vector<NormSpan> merged;
        merged.push_back(snappedSpans.front());
        for (std::size_t i = 1; i < snappedSpans.size(); ++i) {
            NormSpan& back = merged.back();
            if (snappedSpans[i].left <= back.right + kSnapMergeGapNorm) {
                back.right = std::max(back.right, snappedSpans[i].right);
            } else {
                merged.push_back(snappedSpans[i]);
            }
        }

        for (const NormSpan& span : merged) {
            if (span.left <= kSnapScreenEdgeTolNorm && span.right >= 1.0f - kSnapScreenEdgeTolNorm) {
                result.hasMaximizedWindow = true;
                break;
            }
        }

        if (!result.hasMaximizedWindow) {
            result.snappedSpanCount = merged.size();
            for (const NormSpan& span : merged) {
                if (result.dippedWindows.size() >= kMaxClassifiedDips) {
                    break;
                }
                DippedWindow snapped{};
                snapped.left = (span.left <= kSnapScreenEdgeTolNorm) ? 0.0f : span.left;
                snapped.right = (span.right >= 1.0f - kSnapScreenEdgeTolNorm) ? 1.0f : span.right;
                snapped.penetrationPx = tbLogicalH; // Full-depth local tide (penTarget == 1.0)
                snapped.taskbarHeightPx = tbLogicalH;
                snapped.vxNormalized = 0.0f;
                snapped.vyPixels = 0.0f;
                snapped.isSnapped = true;
                result.dippedWindows.push_back(snapped);
            }
        }
    }

    if (result.hasMaximizedWindow) {
        result.dippedWindows.clear();
        result.snappedSpanCount = 0;
    }

    // Dual-slot-ready pigment source selection (Step 2A-1 reads primaryPigmentTarget;
    // Step 2A-2 enables secondaryPigmentTarget + splitBoundaryX for cross-braided split-screen).
    auto pickActiveOrTop = [](const std::vector<PigmentTargetWindow>& list) -> PigmentTargetWindow {
        for (const auto& t : list) {
            if (t.isForeground) {
                return t;
            }
        }
        return list.front();
    };

    // Detect clean side-by-side dual snapped windows (Win11 Left + Right split screen)
    // by keeping highest-Z non-overlapping snapped windows sorted left-to-right.
    std::vector<PigmentTargetWindow> visibleSnapped;
    for (const auto& candidate : snappedTargets) {
        bool occludedByHigher = false;
        for (const auto& kept : visibleSnapped) {
            const float overlap = std::min(candidate.rightNorm, kept.rightNorm) -
                                  std::max(candidate.leftNorm, kept.leftNorm);
            const float candSpan = std::max(0.01f, candidate.rightNorm - candidate.leftNorm);
            if (overlap > candSpan * 0.45f) {
                occludedByHigher = true;
                break;
            }
        }
        if (!occludedByHigher) {
            visibleSnapped.push_back(candidate);
        }
    }

    if (visibleSnapped.size() >= 2) {
        // Side-by-side split screen (takes priority over any occluded background maximized window):
        // sort leftmost & rightmost visible snapped panes.
        auto leftRight = visibleSnapped;
        std::sort(leftRight.begin(), leftRight.end(), [](const PigmentTargetWindow& a, const PigmentTargetWindow& b) {
            return a.leftNorm < b.leftNorm;
        });
        const PigmentTargetWindow& leftPane = leftRight.front();
        const PigmentTargetWindow& rightPane = leftRight.back();
        if (leftPane.id != rightPane.id && leftPane.rightNorm <= rightPane.leftNorm + 0.08f) {
            // Fixed spatial slot binding (Step 2A-2): left pane always owns primary slot and right pane
            // owns secondary slot so clicking focus between split windows never swaps slots or triggers false swaps.
            result.hasDualSplit = true;
            result.splitBoundaryX = std::clamp(0.5f * (leftPane.rightNorm + rightPane.leftNorm), 0.15f, 0.85f);
            result.primaryPigmentTarget = leftPane;
            result.secondaryPigmentTarget = rightPane;
        } else {
            result.primaryPigmentTarget = pickActiveOrTop(visibleSnapped);
        }
    } else if (visibleSnapped.size() == 1 && !maximizedTargets.empty()) {
        // Single foreground side-snapped window above a background maximized window:
        // pair the foreground snapped pane with the topmost exposed background maximized window
        // using fixed spatial left/right slots.
        const PigmentTargetWindow& snapPane = visibleSnapped.front();
        const PigmentTargetWindow& bgMax = maximizedTargets.front();
        const bool touchesLeft = snapPane.leftNorm <= kSnapScreenEdgeTolNorm;
        const bool touchesRight = snapPane.rightNorm >= 1.0f - kSnapScreenEdgeTolNorm;
        if (touchesLeft && !touchesRight) {
            result.hasDualSplit = true;
            result.splitBoundaryX = std::clamp(snapPane.rightNorm, 0.15f, 0.85f);
            result.primaryPigmentTarget = snapPane;
            result.secondaryPigmentTarget = bgMax;
        } else if (touchesRight && !touchesLeft) {
            result.hasDualSplit = true;
            result.splitBoundaryX = std::clamp(snapPane.leftNorm, 0.15f, 0.85f);
            result.primaryPigmentTarget = bgMax;
            result.secondaryPigmentTarget = snapPane;
        } else if (touchesLeft && touchesRight) {
            result.primaryPigmentTarget = snapPane;
        } else {
            result.primaryPigmentTarget = snapPane.isForeground ? snapPane : bgMax;
        }
    } else if (!maximizedTargets.empty()) {
        // True maximized window covers the entire work area with no foreground snapped panes; topmost maximized wins.
        result.primaryPigmentTarget = maximizedTargets.front();
    } else if (!dippedTargets.empty() || !visibleSnapped.empty()) {
        // Unified rule: foreground dipped/snapped window takes priority; otherwise topmost Z-order.
        bool pickedForeground = false;
        for (const auto& d : dippedTargets) {
            if (d.isForeground) {
                result.primaryPigmentTarget = d;
                pickedForeground = true;
                break;
            }
        }
        if (!pickedForeground) {
            for (const auto& s : visibleSnapped) {
                if (s.isForeground) {
                    result.primaryPigmentTarget = s;
                    pickedForeground = true;
                    break;
                }
            }
        }
        if (!pickedForeground) {
            if (!visibleSnapped.empty()) {
                result.primaryPigmentTarget = visibleSnapped.front();
            } else {
                result.primaryPigmentTarget = dippedTargets.front();
            }
        }
    }

    return result;
}

void ClassificationStabilizer::Reset() noexcept {
    hasPublished_ = false;
    published_ = DesktopClassification{};
    lastMaximizedEnterSec_ = -1e9;
    pendingDrop_ = false;
    pendingDropSinceSec_ = 0.0;
}

StabilizedClassification ClassificationStabilizer::Update(
    const DesktopClassification& raw,
    double nowSec,
    bool isDragging
) {
    StabilizedClassification out{};

    if (!hasPublished_) {
        hasPublished_ = true;
        published_ = raw;
        if (raw.hasMaximizedWindow && !raw.isSuppressed) {
            lastMaximizedEnterSec_ = nowSec;
        }
        out.shouldPublish = true;
        out.published = published_;
        return out;
    }

    const bool wasPublishedMaximized = published_.hasMaximizedWindow && !published_.isSuppressed;
    const bool isRawMaximized = raw.hasMaximizedWindow && !raw.isSuppressed;
    const bool isRawPureDesktop = !raw.hasMaximizedWindow && !raw.isSuppressed && raw.dippedWindows.empty();
    const bool withinPostMaxWindow = (nowSec - lastMaximizedEnterSec_) < kPostMaximizeGlitchWindowSec;

    if (wasPublishedMaximized && isRawPureDesktop && !isDragging && withinPostMaxWindow) {
        if (!pendingDrop_) {
            pendingDrop_ = true;
            pendingDropSinceSec_ = nowSec;
            out.shouldPublish = false;
            out.needsConfirmTimer = true;
            out.confirmDelayMs = kConfirmTimerMs;
            out.pendingDropStarted = true;
            out.published = published_;
            return out;
        }

        const double pendingElapsed = nowSec - pendingDropSinceSec_;
        if (pendingElapsed < kPendingDropConfirmSec) {
            const double remainingMs = std::max(5.0, (kPendingDropConfirmSec - pendingElapsed) * 1000.0 + 3.0);
            out.shouldPublish = false;
            out.needsConfirmTimer = true;
            out.confirmDelayMs = static_cast<std::uint32_t>(std::ceil(remainingMs));
            out.published = published_;
            return out;
        }

        // Confirmed real exit from Maximized -> Desktop after hold window.
        pendingDrop_ = false;
        published_ = raw;
        out.shouldPublish = true;
        out.published = published_;
        return out;
    }

    if (pendingDrop_) {
        if (isRawMaximized) {
            out.glitchAbsorbed = true;
        }
        pendingDrop_ = false;
    }

    if (!wasPublishedMaximized && isRawMaximized) {
        lastMaximizedEnterSec_ = nowSec;
    }

    published_ = raw;
    out.shouldPublish = true;
    out.published = published_;
    return out;
}

} // namespace tintide::sensors
