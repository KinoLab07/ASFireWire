// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// CompositeDeviceProtocol.cpp - see the header.

#include "CompositeDeviceProtocol.hpp"

#include "../../../Logging/Logging.hpp"

#include <utility>

namespace ASFW::Audio::Composite {

std::shared_ptr<CompositeDeviceProtocol>
CompositeDeviceProtocol::Create(std::shared_ptr<IDeviceProtocol> primary,
                                std::shared_ptr<IDeviceProtocol> secondary, uint64_t primaryGuid,
                                uint64_t secondaryGuid) {
    if (!primary || !secondary || !primary->AsFamilyDriver() || !secondary->AsFamilyDriver()) {
        return nullptr;
    }
    return std::make_shared<CompositeDeviceProtocol>(std::move(primary), std::move(secondary),
                                                     primaryGuid, secondaryGuid);
}

CompositeDeviceProtocol::CompositeDeviceProtocol(std::shared_ptr<IDeviceProtocol> primary,
                                                 std::shared_ptr<IDeviceProtocol> secondary,
                                                 uint64_t primaryGuid,
                                                 uint64_t secondaryGuid) noexcept
    : primary_(std::move(primary)),
      secondary_(std::move(secondary)),
      primaryFamily_(primary_->AsFamilyDriver()),
      secondaryFamily_(secondary_->AsFamilyDriver()),
      primaryGuid_(primaryGuid),
      secondaryGuid_(secondaryGuid) {}

// ---------------------------------------------------------------------------
// Geometry
// ---------------------------------------------------------------------------

PrimaryStreamCounts CompositeDeviceProtocol::Counts() const noexcept {
    const auto caps = primaryFamily_->RuntimeCaps();
    if (caps.has_value()) {
        return CountsOf(*caps);
    }
    // Before the first read the unit has not reported; DICE defaults to one
    // stream per direction, which is what an unread Mbox Pro carries.
    return {.playback = 1, .capture = 1};
}

AudioStreamRuntimeCaps CompositeDeviceProtocol::MergedOrPrimary(
    const AudioStreamRuntimeCaps& primary, const AudioStreamRuntimeCaps& secondary) const noexcept {
    if (auto merged = MergeCaps(primary, secondary)) {
        return *merged;
    }
    ASFW_LOG_WARNING(Audio,
                     "[Composite] primary=0x%016llx secondary=0x%016llx geometry does not merge "
                     "(streams out=%u+%u in=%u+%u rate=%u/%u); reporting the primary only",
                     primaryGuid_, secondaryGuid_, primary.hostToDeviceStreamCount,
                     secondary.hostToDeviceStreamCount, primary.deviceToHostStreamCount,
                     secondary.deviceToHostStreamCount, primary.sampleRateHz,
                     secondary.sampleRateHz);
    return primary;
}

bool CompositeDeviceProtocol::GetRuntimeAudioStreamCaps(AudioStreamRuntimeCaps& outCaps) const {
    AudioStreamRuntimeCaps primary{};
    AudioStreamRuntimeCaps secondary{};
    const bool hasPrimary = primary_->GetRuntimeAudioStreamCaps(primary);
    const bool hasSecondary = secondary_->GetRuntimeAudioStreamCaps(secondary);
    if (!hasPrimary || !hasSecondary) {
        ASFW_LOG(Audio, "[Composite] caps unavailable primary=%d secondary=%d (0x%016llx)",
                 hasPrimary, hasSecondary, primaryGuid_);
        return false;
    }
    const auto merged = MergeCaps(primary, secondary);
    if (!merged) {
        ASFW_LOG(Audio,
                 "[Composite] caps do not merge streams out=%u+%u in=%u+%u (0x%016llx)",
                 primary.hostToDeviceStreamCount, secondary.hostToDeviceStreamCount,
                 primary.deviceToHostStreamCount, secondary.deviceToHostStreamCount, primaryGuid_);
        return false;
    }
    outCaps = *merged;
    return true;
}

std::shared_ptr<const std::vector<Runtime::RateFormation>>
CompositeDeviceProtocol::RateFormations() const {
    const auto primary = primary_->RateFormations();
    const auto secondary = secondary_->RateFormations();
    if (!primary || !secondary) {
        return {};
    }
    return std::make_shared<const std::vector<Runtime::RateFormation>>(
        MergeFormations(*primary, *secondary));
}

void CompositeDeviceProtocol::ReadRateObservation(
    std::function<void(IOReturn, RateHardwareObservation)> callback) {
    auto self = std::static_pointer_cast<CompositeDeviceProtocol>(shared_from_this());
    primary_->ReadRateObservation(
        [self, callback = std::move(callback)](IOReturn status, RateHardwareObservation primary) mutable {
            if (status != kIOReturnSuccess) {
                callback(status, primary);
                return;
            }
            self->secondary_->ReadRateObservation(
                [self, primary, callback = std::move(callback)](IOReturn secondaryStatus,
                                                                RateHardwareObservation secondary) {
                    if (secondaryStatus != kIOReturnSuccess) {
                        callback(secondaryStatus, primary);
                        return;
                    }
                    RateHardwareObservation joined = primary;
                    joined.caps = self->MergedOrPrimary(primary.caps, secondary.caps);
                    joined.clockConfirmed = primary.clockConfirmed && secondary.clockConfirmed;
                    callback(kIOReturnSuccess, joined);
                });
        });
}

void CompositeDeviceProtocol::EnsureRuntimeStreamGeometry(std::function<void(IOReturn)> callback) {
    auto self = std::static_pointer_cast<CompositeDeviceProtocol>(shared_from_this());
    primary_->EnsureRuntimeStreamGeometry(
        [self, callback = std::move(callback)](IOReturn status) mutable {
            if (status != kIOReturnSuccess) {
                callback(status);
                return;
            }
            self->secondary_->EnsureRuntimeStreamGeometry(std::move(callback));
        });
}

bool CompositeDeviceProtocol::GetChannelLabels(std::vector<std::string>& inNames,
                                               std::vector<std::string>& outNames) const {
    std::vector<std::string> primaryIn;
    std::vector<std::string> primaryOut;
    std::vector<std::string> secondaryIn;
    std::vector<std::string> secondaryOut;
    if (!primary_->GetChannelLabels(primaryIn, primaryOut) ||
        !secondary_->GetChannelLabels(secondaryIn, secondaryOut)) {
        return false;
    }
    MergeLabels(primaryIn, secondaryIn, inNames);
    MergeLabels(primaryOut, secondaryOut, outNames);
    return true;
}

IOReturn CompositeDeviceProtocol::StopDuplex() {
    const IOReturn secondary = secondary_->StopDuplex();
    const IOReturn primary = primary_->StopDuplex();
    return primary != kIOReturnSuccess ? primary : secondary;
}

void CompositeDeviceProtocol::RebindNotifications(VoidCallback callback) {
    auto self = std::static_pointer_cast<CompositeDeviceProtocol>(shared_from_this());
    primary_->RebindNotifications([self, callback = std::move(callback)](IOReturn status) mutable {
        self->secondary_->RebindNotifications(
            [status, callback = std::move(callback)](IOReturn secondaryStatus) {
                callback(status != kIOReturnSuccess ? status : secondaryStatus);
            });
    });
}

// ---------------------------------------------------------------------------
// FamilyDriver: primary first, then secondary
// ---------------------------------------------------------------------------

IOReturn CompositeDeviceProtocol::LoadGeometry() {
    const IOReturn primary = primaryFamily_->LoadGeometry();
    const IOReturn secondary = secondaryFamily_->LoadGeometry();
    return primary != kIOReturnSuccess ? primary : secondary;
}

std::optional<AudioStreamRuntimeCaps> CompositeDeviceProtocol::RuntimeCaps() const {
    const auto primary = primaryFamily_->RuntimeCaps();
    const auto secondary = secondaryFamily_->RuntimeCaps();
    if (!primary || !secondary) {
        return std::nullopt;
    }
    return MergeCaps(*primary, *secondary);
}

std::expected<DuplexPrepareResult, IOReturn> CompositeDeviceProtocol::Configure(
    const AudioDuplexChannels& channels, const AudioClockConfig& clock) {
    const PrimaryStreamCounts counts = Counts();
    lastChannels_ = channels;
    lastClock_ = clock;
    const auto primary = primaryFamily_->Configure(PrimaryChannels(channels, counts), clock);
    if (!primary) {
        return std::unexpected(primary.error());
    }
    // The secondary may still follow the previous run's stream (ARX1), which
    // no longer exists: put it back on its internal clock before configuring.
    // Confirm moves it onto the stream again once both streams run.
    (void)secondary_->UseInternalClock();
    const auto secondary = secondaryFamily_->Configure(SecondaryChannels(channels, counts), clock);
    if (!secondary) {
        ASFW_LOG_ERROR(Audio, "[Composite] secondary 0x%016llx Configure failed kr=0x%08x",
                       secondaryGuid_, secondary.error());
        return std::unexpected(secondary.error());
    }
    DuplexPrepareResult joined = *primary;
    joined.channels = JoinChannels(primary->channels, secondary->channels);
    joined.runtimeCaps = MergedOrPrimary(primary->runtimeCaps, secondary->runtimeCaps);
    return joined;
}

std::expected<AudioDuplexChannels, IOReturn>
CompositeDeviceProtocol::AssignChannels(const AudioDuplexChannels& channels) {
    const PrimaryStreamCounts counts = Counts();
    lastChannels_ = channels;
    const auto primary = primaryFamily_->AssignChannels(PrimaryChannels(channels, counts));
    if (!primary) {
        return std::unexpected(primary.error());
    }
    const auto secondary = secondaryFamily_->AssignChannels(SecondaryChannels(channels, counts));
    if (!secondary) {
        ASFW_LOG_ERROR(Audio, "[Composite] secondary 0x%016llx AssignChannels failed kr=0x%08x",
                       secondaryGuid_, secondary.error());
        return std::unexpected(secondary.error());
    }
    return JoinChannels(*primary, *secondary);
}

std::optional<uint32_t> CompositeDeviceProtocol::PostEnableDelayMs() const noexcept {
    const auto primary = primaryFamily_->PostEnableDelayMs();
    const auto secondary = secondaryFamily_->PostEnableDelayMs();
    if (!primary) return secondary;
    if (!secondary) return primary;
    return *primary > *secondary ? *primary : *secondary;
}

std::expected<DuplexHealthResult, IOReturn> CompositeDeviceProtocol::ReadHealth(uint32_t timeoutMs) {
    const auto primary = primaryFamily_->ReadHealth(timeoutMs);
    if (!primary) {
        return primary;
    }
    const auto secondary = secondaryFamily_->ReadHealth(timeoutMs);
    if (!secondary) {
        return std::unexpected(secondary.error());
    }
    DuplexHealthResult joined = *primary;
    joined.sourceLocked = primary->sourceLocked && secondary->sourceLocked;
    joined.clockReferenceHealthy = primary->clockReferenceHealthy && secondary->clockReferenceHealthy;
    joined.runtimeCaps = MergedOrPrimary(primary->runtimeCaps, secondary->runtimeCaps);
    return joined;
}

std::expected<DuplexStageResult, IOReturn> CompositeDeviceProtocol::ArmDeviceRx() {
    const auto primary = primaryFamily_->ArmDeviceRx();
    if (!primary) {
        return primary;
    }
    const auto secondary = secondaryFamily_->ArmDeviceRx();
    if (!secondary) {
        ASFW_LOG_ERROR(Audio, "[Composite] secondary 0x%016llx ArmDeviceRx failed kr=0x%08x",
                       secondaryGuid_, secondary.error());
        return std::unexpected(secondary.error());
    }
    DuplexStageResult joined = *primary;
    joined.channels = JoinChannels(primary->channels, secondary->channels);
    // A stage that does not report geometry leaves hostOutputPcmChannels at 0,
    // which the session reads as "keep the caps you have".
    if (primary->runtimeCaps.hostOutputPcmChannels != 0 &&
        secondary->runtimeCaps.hostOutputPcmChannels != 0) {
        joined.runtimeCaps = MergedOrPrimary(primary->runtimeCaps, secondary->runtimeCaps);
    } else {
        joined.runtimeCaps = {};
    }
    return joined;
}

std::expected<DuplexStageResult, IOReturn> CompositeDeviceProtocol::ArmDeviceTxAndEnable() {
    const auto primary = primaryFamily_->ArmDeviceTxAndEnable();
    if (!primary) {
        return primary;
    }
    const auto secondary = secondaryFamily_->ArmDeviceTxAndEnable();
    if (!secondary) {
        ASFW_LOG_ERROR(Audio, "[Composite] secondary 0x%016llx ArmDeviceTxAndEnable failed kr=0x%08x",
                       secondaryGuid_, secondary.error());
        return std::unexpected(secondary.error());
    }
    DuplexStageResult joined = *primary;
    joined.channels = JoinChannels(primary->channels, secondary->channels);
    if (primary->runtimeCaps.hostOutputPcmChannels != 0 &&
        secondary->runtimeCaps.hostOutputPcmChannels != 0) {
        joined.runtimeCaps = MergedOrPrimary(primary->runtimeCaps, secondary->runtimeCaps);
    } else {
        joined.runtimeCaps = {};
    }
    return joined;
}

std::expected<DuplexConfirmResult, IOReturn> CompositeDeviceProtocol::Confirm() {
    const auto primary = primaryFamily_->Confirm();
    if (!primary) {
        return primary;
    }
    const auto secondary = secondaryFamily_->Confirm();
    if (!secondary) {
        ASFW_LOG_ERROR(Audio, "[Composite] secondary 0x%016llx Confirm failed kr=0x%08x",
                       secondaryGuid_, secondary.error());
        return std::unexpected(secondary.error());
    }
    // Clock sharing over FireWire (secondary on ARX1) is NOT enabled yet.
    // Hardware, 2026-11-27: switching the running secondary to ARX1 by hand
    // locked (STATUS 0x201, EXT 0x40) and kept playing; doing it here, right
    // after Confirm, read a stale lock bit at 0 ms, the unit then lost lock
    // (0x200) and its receiver stopped seeing the stream (EXT 0x00) even
    // after returning to the internal clock, until a reboot.
    // FollowReceivedStreamClock() stays for that investigation.
    // DICE EXT_STATUS bit 6: ARX1 (the first receiver) locked to its stream.
    if (!AwaitSecondaryReceiverLock(1000)) {
        bool recovered = false;
        for (uint32_t attempt = 1; attempt <= 3 && !recovered; ++attempt) {
            ASFW_LOG(Audio,
                     "[Composite] secondary 0x%016llx receiver not locked; restarting it alone "
                     "(attempt %u)",
                     secondaryGuid_, attempt);
            recovered = RestartSecondary() && AwaitSecondaryReceiverLock(1000);
        }
        ASFW_LOG(Audio, "[Composite] secondary 0x%016llx receiver %{public}s", secondaryGuid_,
                 recovered ? "locked after restart" : "still not locked; its outputs stay silent");
    }
    DuplexConfirmResult joined = *primary;
    joined.channels = JoinChannels(primary->channels, secondary->channels);
    joined.runtimeCaps = MergedOrPrimary(primary->runtimeCaps, secondary->runtimeCaps);
    ASFW_LOG(Audio,
             "[Composite] running primary=0x%016llx secondary=0x%016llx out=%u in=%u streams out=%u in=%u",
             primaryGuid_, secondaryGuid_, joined.runtimeCaps.hostOutputPcmChannels,
             joined.runtimeCaps.hostInputPcmChannels, joined.runtimeCaps.hostToDeviceStreamCount,
             joined.runtimeCaps.deviceToHostStreamCount);
    return joined;
}

bool CompositeDeviceProtocol::AwaitSecondaryReceiverLock(uint32_t timeoutMs) {
    constexpr uint32_t kArx1Locked = 0x40;
    for (uint32_t waited = 0; waited <= timeoutMs; waited += 100) {
        const auto health = secondaryFamily_->ReadHealth(100);
        if (health && (health->extStatus & kArx1Locked) != 0) {
            return true;
        }
        IOSleep(100);
    }
    return false;
}

bool CompositeDeviceProtocol::RestartSecondary() {
    const PrimaryStreamCounts counts = Counts();
    const AudioDuplexChannels channels = SecondaryChannels(lastChannels_, counts);
    (void)secondaryFamily_->Stop();
    (void)secondary_->UseInternalClock();
    if (!secondaryFamily_->Configure(channels, lastClock_)) return false;
    if (!secondaryFamily_->AssignChannels(channels)) return false;
    if (!secondaryFamily_->ArmDeviceRx()) return false;
    if (!secondaryFamily_->ArmDeviceTxAndEnable()) return false;
    return secondaryFamily_->Confirm().has_value();
}

std::expected<DuplexClockApplyResult, IOReturn>
CompositeDeviceProtocol::ApplyClockIdle(const AudioClockConfig& clock) {
    // The idle rate change runs on the primary only. Hardware, 2026-11-27
    // (two Mbox Pro, the 44.1 -> 48 kHz change CoreAudio makes at every
    // boot): when the secondary's idle clock apply succeeded, its receiver
    // never locked to its stream again ("NEVER observed locked") until a
    // reboot; when it failed and the session restarted through Configure,
    // the secondary played. Configure sets the secondary's rate at the next
    // start, as it already does when the unit is not at the target.
    const auto primary = primaryFamily_->ApplyClockIdle(clock);
    if (!primary) {
        return primary;
    }
    DuplexClockApplyResult joined = *primary;
    const auto secondaryCaps = secondaryFamily_->RuntimeCaps();
    joined.runtimeCaps = secondaryCaps ? MergedOrPrimary(primary->runtimeCaps, *secondaryCaps)
                                       : primary->runtimeCaps;
    joined.runtimeCaps.sampleRateHz = primary->runtimeCaps.sampleRateHz;
    return joined;
}

// ---------------------------------------------------------------------------
// Stopping: secondary first, then primary. Both always run; the first error
// is the primary's if it has one.
// ---------------------------------------------------------------------------

IOReturn CompositeDeviceProtocol::DisconnectPlayback() {
    const IOReturn secondary = secondaryFamily_->DisconnectPlayback();
    const IOReturn primary = primaryFamily_->DisconnectPlayback();
    return primary != kIOReturnSuccess ? primary : secondary;
}

IOReturn CompositeDeviceProtocol::DisconnectCapture() {
    const IOReturn secondary = secondaryFamily_->DisconnectCapture();
    const IOReturn primary = primaryFamily_->DisconnectCapture();
    return primary != kIOReturnSuccess ? primary : secondary;
}

IOReturn CompositeDeviceProtocol::BreakConnections() {
    const IOReturn secondary = secondaryFamily_->BreakConnections();
    const IOReturn primary = primaryFamily_->BreakConnections();
    return primary != kIOReturnSuccess ? primary : secondary;
}

IOReturn CompositeDeviceProtocol::Stop() {
    const IOReturn secondary = secondaryFamily_->Stop();
    // With no stream to follow, ARX1 would leave the unit unlocked until the
    // next start; standalone use needs its own clock.
    (void)secondary_->UseInternalClock();
    const IOReturn primary = primaryFamily_->Stop();
    return primary != kIOReturnSuccess ? primary : secondary;
}

} // namespace ASFW::Audio::Composite
