// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// CompositeGeometry.hpp - stream arithmetic for a composite of two units.
//
// Two units of one product (issue #280: daisy-chained Mbox Pro) stream as one
// device. The primary unit's streams come first in each direction, the
// secondary unit's follow: host channels 1..N belong to the primary, N+1.. to
// the secondary. The host side already runs several streams per direction
// (multi-stream DICE, e.g. Venice F32); these helpers only translate between
// the composite view and each unit's own view. Pure functions, no I/O.

#pragma once

#include "../AudioTypes.hpp"
#include "../../Runtime/ResolvedAudioConfiguration.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ASFW::Audio::Composite {

/// Stream counts of the primary unit, which decide where the secondary's
/// streams start in the composite view.
struct PrimaryStreamCounts final {
    uint32_t playback{0};
    uint32_t capture{0};
};

[[nodiscard]] inline PrimaryStreamCounts CountsOf(const AudioStreamRuntimeCaps& caps) noexcept {
    return {.playback = caps.hostToDeviceStreamCount, .capture = caps.deviceToHostStreamCount};
}

namespace detail {

inline void SetPlayback(AudioDuplexChannels& c, uint32_t i, uint8_t channel) noexcept {
    if (i == 0) {
        c.hostToDeviceIsoChannel = channel;
    }
    c.playbackIsoChannels[i % kMaxAudioStreamsPerDirection] = channel;
}

inline void SetCapture(AudioDuplexChannels& c, uint32_t i, uint8_t channel) noexcept {
    if (i == 0) {
        c.deviceToHostIsoChannel = channel;
    }
    c.captureIsoChannels[i % kMaxAudioStreamsPerDirection] = channel;
}

} // namespace detail

/// The composite caps: the primary's streams, then the secondary's. nullopt
/// when the sum does not fit the per-direction stream limit. The rate is the
/// primary's: idle units may sit at different rates (an Mbox Pro powers up at
/// its standalone rate), and starting the composite configures both to the
/// requested one. Their stream layout is the same at every rate this build
/// streams (up to 96 kHz).
[[nodiscard]] inline std::optional<AudioStreamRuntimeCaps>
MergeCaps(const AudioStreamRuntimeCaps& primary, const AudioStreamRuntimeCaps& secondary) noexcept {
    const uint32_t playbackStreams = primary.hostToDeviceStreamCount + secondary.hostToDeviceStreamCount;
    const uint32_t captureStreams = primary.deviceToHostStreamCount + secondary.deviceToHostStreamCount;
    if (playbackStreams > kMaxAudioStreamsPerDirection ||
        captureStreams > kMaxAudioStreamsPerDirection) {
        return std::nullopt;
    }

    AudioStreamRuntimeCaps merged = primary;
    merged.hostInputPcmChannels = primary.hostInputPcmChannels + secondary.hostInputPcmChannels;
    merged.hostOutputPcmChannels = primary.hostOutputPcmChannels + secondary.hostOutputPcmChannels;
    merged.deviceToHostAm824Slots = primary.deviceToHostAm824Slots + secondary.deviceToHostAm824Slots;
    merged.hostToDeviceAm824Slots = primary.hostToDeviceAm824Slots + secondary.hostToDeviceAm824Slots;
    merged.deviceToHostPcmChunks = primary.deviceToHostPcmChunks + secondary.deviceToHostPcmChunks;
    merged.hostToDevicePcmChunks = primary.hostToDevicePcmChunks + secondary.hostToDevicePcmChunks;
    // A rate is usable only if both units support it.
    merged.deviceRateMask = primary.deviceRateMask & secondary.deviceRateMask;
    merged.hostToDeviceStreamCount = playbackStreams;
    merged.deviceToHostStreamCount = captureStreams;
    for (uint32_t i = 0; i < secondary.hostToDeviceStreamCount; ++i) {
        merged.hostToDeviceStreams[primary.hostToDeviceStreamCount + i] = secondary.hostToDeviceStreams[i];
    }
    for (uint32_t i = 0; i < secondary.deviceToHostStreamCount; ++i) {
        merged.deviceToHostStreams[primary.deviceToHostStreamCount + i] = secondary.deviceToHostStreams[i];
    }
    return merged;
}

/// The primary unit's share of composite channels: its streams, unchanged.
[[nodiscard]] inline AudioDuplexChannels PrimaryChannels(const AudioDuplexChannels& composite,
                                                         PrimaryStreamCounts counts) noexcept {
    AudioDuplexChannels out{};
    out.playbackStreamCount = counts.playback;
    out.captureStreamCount = counts.capture;
    for (uint32_t i = 0; i < counts.playback; ++i) {
        detail::SetPlayback(out, i, composite.PlaybackChannel(i));
    }
    for (uint32_t i = 0; i < counts.capture; ++i) {
        detail::SetCapture(out, i, composite.CaptureChannel(i));
    }
    return out;
}

/// The secondary unit's share: the streams after the primary's, renumbered
/// from 0 so the unit sees them as its own.
[[nodiscard]] inline AudioDuplexChannels SecondaryChannels(const AudioDuplexChannels& composite,
                                                           PrimaryStreamCounts counts) noexcept {
    AudioDuplexChannels out{};
    out.playbackStreamCount = composite.playbackStreamCount > counts.playback
                                  ? composite.playbackStreamCount - counts.playback : 0;
    out.captureStreamCount = composite.captureStreamCount > counts.capture
                                 ? composite.captureStreamCount - counts.capture : 0;
    for (uint32_t i = 0; i < out.playbackStreamCount; ++i) {
        detail::SetPlayback(out, i, composite.PlaybackChannel(counts.playback + i));
    }
    for (uint32_t i = 0; i < out.captureStreamCount; ++i) {
        detail::SetCapture(out, i, composite.CaptureChannel(counts.capture + i));
    }
    return out;
}

/// Inverse of the two splits.
[[nodiscard]] inline AudioDuplexChannels JoinChannels(const AudioDuplexChannels& primary,
                                                      const AudioDuplexChannels& secondary) noexcept {
    AudioDuplexChannels out{};
    out.playbackStreamCount = primary.playbackStreamCount + secondary.playbackStreamCount;
    out.captureStreamCount = primary.captureStreamCount + secondary.captureStreamCount;
    for (uint32_t i = 0; i < primary.playbackStreamCount; ++i) {
        detail::SetPlayback(out, i, primary.PlaybackChannel(i));
    }
    for (uint32_t i = 0; i < secondary.playbackStreamCount; ++i) {
        detail::SetPlayback(out, primary.playbackStreamCount + i, secondary.PlaybackChannel(i));
    }
    for (uint32_t i = 0; i < primary.captureStreamCount; ++i) {
        detail::SetCapture(out, i, primary.CaptureChannel(i));
    }
    for (uint32_t i = 0; i < secondary.captureStreamCount; ++i) {
        detail::SetCapture(out, primary.captureStreamCount + i, secondary.CaptureChannel(i));
    }
    return out;
}

/// Formations both units can run, streams concatenated. A rate one unit lacks
/// is dropped: the composite cannot stream it.
[[nodiscard]] inline std::vector<Runtime::RateFormation>
MergeFormations(const std::vector<Runtime::RateFormation>& primary,
                const std::vector<Runtime::RateFormation>& secondary) {
    std::vector<Runtime::RateFormation> merged;
    for (const auto& a : primary) {
        for (const auto& b : secondary) {
            if (b.sampleRateHz != a.sampleRateHz || b.mode != a.mode || b.packedPcm != a.packedPcm) {
                continue;
            }
            Runtime::RateFormation joined = a;
            joined.playback.insert(joined.playback.end(), b.playback.begin(), b.playback.end());
            joined.capture.insert(joined.capture.end(), b.capture.begin(), b.capture.end());
            joined.protocolSupported = a.protocolSupported && b.protocolSupported;
            joined.hardwareValidated = a.hardwareValidated && b.hardwareValidated;
            joined.layoutProvisional = a.layoutProvisional || b.layoutProvisional;
            merged.push_back(std::move(joined));
            break;
        }
    }
    return merged;
}

/// Channel labels: the primary's, then the secondary's, each tagged with its
/// unit so two "Analog 1" stay apart in a DAW.
inline void MergeLabels(const std::vector<std::string>& primary,
                        const std::vector<std::string>& secondary,
                        std::vector<std::string>& out) {
    out.clear();
    out.reserve(primary.size() + secondary.size());
    for (const auto& name : primary) {
        out.push_back(name.empty() ? name : "A " + name);
    }
    for (const auto& name : secondary) {
        out.push_back(name.empty() ? name : "B " + name);
    }
}

} // namespace ASFW::Audio::Composite
