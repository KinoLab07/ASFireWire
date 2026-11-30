// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// CompositeDeviceProtocol.hpp - two units of one product, streamed as one device.
//
// Issue #280: daisy-chained Avid Mbox Pro units share their factory GUID.
// Discovery keys them apart by bus position (DuplicateGuidResolution.hpp) and
// publishes only the nearer one. This protocol stands in for that one: its
// geometry is the primary unit's streams followed by the secondary's, so the
// host's existing multi-stream path (the master stream owns clock, ZTS and
// replay; each secondary writes its channel slice at an offset) carries both
// units as one CoreAudio device.
//
// Each family stage runs on the primary, then the secondary; stopping runs in
// reverse. Once the secondary's receiver locks, Confirm moves its media clock
// onto that stream (DICE ARX1), so both units run on the primary's clock
// without a word clock cable; if that switch does not hold, the secondary
// stays on its own clock and drifts (an occasional glitch on its channels).
//
// Lifetime: the two unit protocols stay owned by AudioRuntimeRegistry under
// their own keys. This object only holds shared references and never
// initializes or shuts them down.

#pragma once

#include "../Duplex/FamilyDriver.hpp"
#include "../IDeviceProtocol.hpp"
#include "CompositeGeometry.hpp"

#include <DriverKit/IOLib.h>

#include <atomic>
#include <memory>

namespace ASFW::Audio::Composite {

/// GetName() of the composite: how publication tells it from a single unit.
inline constexpr const char* kProtocolName = "Composite";

class CompositeDeviceProtocol final : public IDeviceProtocol, public FamilyDriver {
public:
    /// Both protocols must expose a FamilyDriver; Create returns null otherwise.
    [[nodiscard]] static std::shared_ptr<CompositeDeviceProtocol>
    Create(std::shared_ptr<IDeviceProtocol> primary, std::shared_ptr<IDeviceProtocol> secondary,
           uint64_t primaryGuid, uint64_t secondaryGuid);

    CompositeDeviceProtocol(std::shared_ptr<IDeviceProtocol> primary,
                            std::shared_ptr<IDeviceProtocol> secondary, uint64_t primaryGuid,
                            uint64_t secondaryGuid) noexcept;
    ~CompositeDeviceProtocol() override = default;

    [[nodiscard]] uint64_t SecondaryGuid() const noexcept { return secondaryGuid_; }
    [[nodiscard]] const std::shared_ptr<IDeviceProtocol>& Primary() const noexcept { return primary_; }
    [[nodiscard]] const std::shared_ptr<IDeviceProtocol>& Secondary() const noexcept { return secondary_; }

    // ---- IDeviceProtocol ----
    IOReturn Initialize() override { return kIOReturnSuccess; }  // units are owned elsewhere
    IOReturn Shutdown() override { return kIOReturnSuccess; }
    const char* GetName() const override { return kProtocolName; }
    bool HasDsp() const override { return primary_->HasDsp(); }
    bool HasMixer() const override { return primary_->HasMixer(); }
    bool GetRuntimeAudioStreamCaps(AudioStreamRuntimeCaps& outCaps) const override;
    bool CopyDiceReceiverLock(DICE::Diagnostics::DiceLockSnapshot& out) const override {
        return primary_->CopyDiceReceiverLock(out);
    }
    IOReturn RequestDiceReceiverDump(bool fifoEvents) override {
        return primary_->RequestDiceReceiverDump(fifoEvents);
    }
    bool CopyDiceReceiverDump(DICE::Diagnostics::DiceReceiverDumpSnapshot& out) const override {
        return primary_->CopyDiceReceiverDump(out);
    }
    std::shared_ptr<const std::vector<Runtime::RateFormation>> RateFormations() const override;
    void ReadRateObservation(std::function<void(IOReturn, RateHardwareObservation)> callback) override;
    void EnsureRuntimeStreamGeometry(std::function<void(IOReturn)> callback) override;
    void CancelPendingPreparation() override {
        secondary_->CancelPendingPreparation();
        primary_->CancelPendingPreparation();
    }
    bool GetChannelLabels(std::vector<std::string>& inNames,
                          std::vector<std::string>& outNames) const override;
    IOReturn StopDuplex() override;
    FamilyDriver* AsFamilyDriver() noexcept override { return this; }
    void UpdateRuntimeContext(const Discovery::DeviceRouteToken& route,
                              std::shared_ptr<ASFW::AVC::IAvcUnit> avcUnit) override {
        // The route is the primary's; the registry updates the secondary
        // under its own key.
        primary_->UpdateRuntimeContext(route, std::move(avcUnit));
    }
    Controls::IControlProvider* Controls() noexcept override { return primary_->Controls(); }
    void RebindNotifications(VoidCallback callback) override;

    // ---- FamilyDriver ----
    [[nodiscard]] bool TakeRestartRequest() noexcept override {
        return restartRequested_.exchange(false, std::memory_order_acq_rel);
    }
    [[nodiscard]] StartReadinessPolicy GetStartReadinessPolicy() const noexcept override {
        return primaryFamily_->GetStartReadinessPolicy();
    }
    void SetTeardownCancelToken(const std::atomic<bool>* cancel) noexcept override {
        primaryFamily_->SetTeardownCancelToken(cancel);
        secondaryFamily_->SetTeardownCancelToken(cancel);
    }
    void AdoptDiscoveredRates(std::span<const uint32_t> rates) override {
        primaryFamily_->AdoptDiscoveredRates(rates);
        secondaryFamily_->AdoptDiscoveredRates(rates);
    }
    // Composite formations and geometry describe both units; neither unit can
    // adopt them as its own. Each unit reads its own (DICE ignores these).
    void AdoptDiscoveredFormations(std::span<const Runtime::RateFormation>) override {}
    void AdoptDiscoveredGeometry(const AudioStreamRuntimeCaps&) noexcept override {}
    [[nodiscard]] IOReturn LoadGeometry() override;
    [[nodiscard]] std::optional<AudioStreamRuntimeCaps> RuntimeCaps() const override;
    [[nodiscard]] std::expected<DuplexPrepareResult, IOReturn> Configure(
        const AudioDuplexChannels& channels, const AudioClockConfig& clock) override;
    [[nodiscard]] std::expected<AudioDuplexChannels, IOReturn> AssignChannels(
        const AudioDuplexChannels& channels) override;
    [[nodiscard]] ResourcePolicy GetResourcePolicy() const noexcept override {
        return primaryFamily_->GetResourcePolicy();
    }
    [[nodiscard]] StopPolicy GetStopPolicy() const noexcept override {
        return primaryFamily_->GetStopPolicy();
    }
    [[nodiscard]] std::optional<uint32_t> PostEnableDelayMs() const noexcept override;
    [[nodiscard]] std::expected<DuplexHealthResult, IOReturn> ReadHealth(uint32_t timeoutMs) override;
    [[nodiscard]] std::expected<DuplexStageResult, IOReturn> ArmDeviceRx() override;
    [[nodiscard]] std::expected<DuplexStageResult, IOReturn> ArmDeviceTxAndEnable() override;
    [[nodiscard]] std::expected<DuplexConfirmResult, IOReturn> Confirm() override;
    [[nodiscard]] std::expected<DuplexClockApplyResult, IOReturn> ApplyClockIdle(
        const AudioClockConfig& clock) override;
    [[nodiscard]] IOReturn DisconnectPlayback() override;
    [[nodiscard]] IOReturn DisconnectCapture() override;
    [[nodiscard]] IOReturn BreakConnections() override;
    [[nodiscard]] IOReturn Stop() override;

private:
    // The secondary's receiver locks to its stream on only about half the
    // starts (two Mbox Pro, 2026-11-27..30). Its stream carries presentation
    // times the host replays from the PRIMARY's capture stream, while the
    // secondary runs on its own clock: whether its receiver accepts them
    // depends on where the two clocks happen to stand at the start. Linux
    // replays each device's own sequence for this reason (dice-stream.c,
    // "sequence replay for media clock recovery"). Restarting the secondary
    // alone keeps the same relation and never helped (0 of 9); a full start
    // re-draws it. A failed start would unpublish the device (the first start
    // runs inside publication), so Confirm succeeds and asks the session for a
    // follow-up full restart (TakeRestartRequest), up to kMaxUnlockedStarts
    // times in a row; after that the primary plays alone.
    static constexpr uint32_t kMaxUnlockedStarts = 3;
    [[nodiscard]] bool AwaitSecondaryReceiverLock(uint32_t timeoutMs);
    [[nodiscard]] PrimaryStreamCounts Counts() const noexcept;
    AudioDuplexChannels lastChannels_{};
    AudioClockConfig lastClock_{};
    uint32_t unlockedStarts_{0};
    std::atomic<bool> restartRequested_{false};
    [[nodiscard]] AudioStreamRuntimeCaps MergedOrPrimary(const AudioStreamRuntimeCaps& primary,
                                                         const AudioStreamRuntimeCaps& secondary) const noexcept;

    std::shared_ptr<IDeviceProtocol> primary_;
    std::shared_ptr<IDeviceProtocol> secondary_;
    FamilyDriver* primaryFamily_{nullptr};
    FamilyDriver* secondaryFamily_{nullptr};
    uint64_t primaryGuid_{0};
    uint64_t secondaryGuid_{0};
};

} // namespace ASFW::Audio::Composite
