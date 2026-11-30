// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// CompositeDeviceProtocolTests.cpp
//
// Two daisy-chained units sharing a factory GUID stream as one device (issue
// #280): the primary unit's streams first, the secondary's after. These tests
// pin the stream arithmetic, the order the family stages reach each unit, and
// the registry pairing.

#include "Audio/Core/AudioRuntimeRegistry.hpp"
#include "Audio/Protocols/Composite/CompositeDeviceProtocol.hpp"
#include "Audio/Protocols/Composite/CompositeGeometry.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace ASFW::Audio;
using namespace ASFW::Audio::Composite;
using ASFW::FW::Generation;

// One Mbox Pro as DICE reports it: one stream per direction, 8 PCM channels
// plus a MIDI slot.
AudioStreamRuntimeCaps MboxCaps(uint32_t rate = 48000) {
    AudioStreamRuntimeCaps caps{};
    caps.hostInputPcmChannels = 8;
    caps.hostOutputPcmChannels = 8;
    caps.deviceToHostAm824Slots = 9;
    caps.hostToDeviceAm824Slots = 9;
    caps.sampleRateHz = rate;
    caps.deviceRateMask = 0x7E;
    caps.deviceToHostStreamCount = 1;
    caps.hostToDeviceStreamCount = 1;
    caps.deviceToHostStreams[0] = {.isoChannel = 1, .pcmChannels = 8, .am824Slots = 9, .midiPorts = 1};
    caps.hostToDeviceStreams[0] = {.isoChannel = 0, .pcmChannels = 8, .am824Slots = 9, .midiPorts = 1};
    return caps;
}

AudioDuplexChannels CompositeChannels() {
    AudioDuplexChannels c{};
    c.playbackStreamCount = 2;
    c.captureStreamCount = 2;
    c.hostToDeviceIsoChannel = 3;
    c.playbackIsoChannels[0] = 3;
    c.playbackIsoChannels[1] = 5;
    c.deviceToHostIsoChannel = 4;
    c.captureIsoChannels[0] = 4;
    c.captureIsoChannels[1] = 6;
    return c;
}

// A unit that records every stage it receives, with the channels it saw.
class UnitFake final : public IDeviceProtocol, public FamilyDriver {
public:
    UnitFake(std::string name, std::vector<std::string>& trace, AudioStreamRuntimeCaps caps)
        : name_(std::move(name)), trace_(trace), caps_(caps) {}

    IOReturn Initialize() override { return kIOReturnSuccess; }
    IOReturn Shutdown() override { return kIOReturnSuccess; }
    const char* GetName() const override { return name_.c_str(); }
    FamilyDriver* AsFamilyDriver() noexcept override { return this; }
    bool GetRuntimeAudioStreamCaps(AudioStreamRuntimeCaps& out) const override {
        out = caps_;
        return true;
    }
    bool GetChannelLabels(std::vector<std::string>& in, std::vector<std::string>& out) const override {
        in = {"Analog 1", "Analog 2"};
        out = {"Line 1"};
        return true;
    }

    void SetTeardownCancelToken(const std::atomic<bool>*) noexcept override {}
    IOReturn LoadGeometry() override { return Log("geometry"); }
    std::optional<AudioStreamRuntimeCaps> RuntimeCaps() const override { return caps_; }
    std::expected<DuplexPrepareResult, IOReturn> Configure(const AudioDuplexChannels& c,
                                                           const AudioClockConfig& clock) override {
        if (const IOReturn s = Log("configure" + Describe(c)); s != kIOReturnSuccess) return std::unexpected(s);
        return DuplexPrepareResult{.generation = Generation{1}, .channels = c, .appliedClock = clock,
                                   .runtimeCaps = caps_};
    }
    std::expected<AudioDuplexChannels, IOReturn> AssignChannels(const AudioDuplexChannels& c) override {
        if (const IOReturn s = Log("assign" + Describe(c)); s != kIOReturnSuccess) return std::unexpected(s);
        channels_ = c;
        return c;
    }
    std::expected<DuplexHealthResult, IOReturn> ReadHealth(uint32_t) override {
        Log("health");
        return DuplexHealthResult{.generation = Generation{1}, .runtimeCaps = caps_, .sourceLocked = locked,
                                  .extStatus = locked ? 0x40U : 0U};
    }
    std::expected<DuplexStageResult, IOReturn> ArmDeviceRx() override { return Stage("arm_rx"); }
    std::expected<DuplexStageResult, IOReturn> ArmDeviceTxAndEnable() override { return Stage("arm_tx"); }
    std::expected<DuplexConfirmResult, IOReturn> Confirm() override {
        if (const IOReturn s = Log("confirm"); s != kIOReturnSuccess) return std::unexpected(s);
        return DuplexConfirmResult{.generation = Generation{1}, .channels = channels_, .runtimeCaps = caps_};
    }
    std::expected<DuplexClockApplyResult, IOReturn> ApplyClockIdle(const AudioClockConfig& clock) override {
        Log("apply_clock");
        return DuplexClockApplyResult{.generation = Generation{1}, .appliedClock = clock, .runtimeCaps = caps_};
    }
    IOReturn FollowReceivedStreamClock() override { return Log("follow_clock"); }
    IOReturn DisconnectPlayback() override { return Log("disconnect_playback"); }
    IOReturn DisconnectCapture() override { return Log("disconnect_capture"); }
    IOReturn BreakConnections() override { return Log("break"); }
    IOReturn Stop() override { return Log("stop"); }

    std::string failAt;
    bool locked{true};

private:
    IOReturn Log(const std::string& stage) {
        trace_.push_back(name_ + " " + stage);
        return stage.rfind(failAt, 0) == 0 && !failAt.empty() ? kIOReturnError : kIOReturnSuccess;
    }
    std::expected<DuplexStageResult, IOReturn> Stage(const std::string& stage) {
        if (const IOReturn s = Log(stage); s != kIOReturnSuccess) return std::unexpected(s);
        return DuplexStageResult{.generation = Generation{1}, .channels = channels_, .runtimeCaps = caps_};
    }
    static std::string Describe(const AudioDuplexChannels& c) {
        std::string s = " out";
        for (uint32_t i = 0; i < c.playbackStreamCount; ++i) s += "=" + std::to_string(c.PlaybackChannel(i));
        s += " in";
        for (uint32_t i = 0; i < c.captureStreamCount; ++i) s += "=" + std::to_string(c.CaptureChannel(i));
        return s;
    }

    std::string name_;
    std::vector<std::string>& trace_;
    AudioStreamRuntimeCaps caps_;
    AudioDuplexChannels channels_{};
};

struct Pair {
    std::vector<std::string> trace;
    std::shared_ptr<UnitFake> a = std::make_shared<UnitFake>("A", trace, MboxCaps());
    std::shared_ptr<UnitFake> b = std::make_shared<UnitFake>("B", trace, MboxCaps());
    std::shared_ptr<CompositeDeviceProtocol> composite =
        CompositeDeviceProtocol::Create(a, b, 0x00A07E0401000000ULL, 0x00A07E0401000001ULL);
};

// ---------------------------------------------------------------------------
// Stream arithmetic
// ---------------------------------------------------------------------------

TEST(CompositeGeometry, TwoMboxProUnitsMakeSixteenChannelsInTwoStreams) {
    const auto merged = MergeCaps(MboxCaps(), MboxCaps());
    ASSERT_TRUE(merged.has_value());
    EXPECT_EQ(merged->hostOutputPcmChannels, 16U);
    EXPECT_EQ(merged->hostInputPcmChannels, 16U);
    EXPECT_EQ(merged->hostToDeviceAm824Slots, 18U);
    EXPECT_EQ(merged->hostToDeviceStreamCount, 2U);
    EXPECT_EQ(merged->deviceToHostStreamCount, 2U);
    EXPECT_EQ(merged->hostToDeviceStreams[1].pcmChannels, 8U);
    EXPECT_EQ(merged->deviceToHostStreams[1].am824Slots, 9U);
    EXPECT_EQ(merged->sampleRateHz, 48000U);
}

// Seen on hardware: the nearer unit idles at 48 kHz, the farther at its
// standalone 44.1 kHz. Starting the composite sets both to one rate.
TEST(CompositeGeometry, IdleUnitsAtDifferentRatesMergeAtThePrimaryRate) {
    const auto merged = MergeCaps(MboxCaps(48000), MboxCaps(44100));
    ASSERT_TRUE(merged.has_value());
    EXPECT_EQ(merged->sampleRateHz, 48000U);
    EXPECT_EQ(merged->hostOutputPcmChannels, 16U);
}

TEST(CompositeGeometry, TooManyStreamsDoNotMerge) {
    auto wide = MboxCaps();
    wide.hostToDeviceStreamCount = 4;  // 4 + 1 exceeds the per-direction limit
    EXPECT_FALSE(MergeCaps(wide, MboxCaps()).has_value());
}

TEST(CompositeGeometry, ChannelsSplitPerUnitAndJoinBack) {
    const auto composite = CompositeChannels();
    const PrimaryStreamCounts counts{.playback = 1, .capture = 1};

    const auto a = PrimaryChannels(composite, counts);
    EXPECT_EQ(a.playbackStreamCount, 1U);
    EXPECT_EQ(a.PlaybackChannel(0), 3U);
    EXPECT_EQ(a.CaptureChannel(0), 4U);

    const auto b = SecondaryChannels(composite, counts);
    EXPECT_EQ(b.playbackStreamCount, 1U);
    EXPECT_EQ(b.captureStreamCount, 1U);
    EXPECT_EQ(b.PlaybackChannel(0), 5U);  // renumbered: the unit's own stream 0
    EXPECT_EQ(b.CaptureChannel(0), 6U);

    const auto joined = JoinChannels(a, b);
    EXPECT_EQ(joined.playbackStreamCount, 2U);
    EXPECT_EQ(joined.PlaybackChannel(0), 3U);
    EXPECT_EQ(joined.PlaybackChannel(1), 5U);
    EXPECT_EQ(joined.CaptureChannel(0), 4U);
    EXPECT_EQ(joined.CaptureChannel(1), 6U);
}

TEST(CompositeGeometry, FormationsKeepOnlyRatesBothUnitsRun) {
    Runtime::RateFormation a48{.sampleRateHz = 48000};
    a48.playback = {Runtime::RateWireStream{.pcmChannels = 8, .dataBlockSize = 9}};
    a48.capture = a48.playback;
    a48.protocolSupported = true;
    Runtime::RateFormation a96 = a48;
    a96.sampleRateHz = 96000;
    Runtime::RateFormation b48 = a48;

    const auto merged = MergeFormations({a48, a96}, {b48});
    ASSERT_EQ(merged.size(), 1U);
    EXPECT_EQ(merged[0].sampleRateHz, 48000U);
    EXPECT_EQ(merged[0].playback.size(), 2U);
    EXPECT_EQ(merged[0].capture.size(), 2U);
    EXPECT_TRUE(merged[0].protocolSupported);
}

// ---------------------------------------------------------------------------
// Stage order
// ---------------------------------------------------------------------------

TEST(CompositeDeviceProtocol, StartRunsEachStageOnThePrimaryThenTheSecondary) {
    Pair p;
    ASSERT_NE(p.composite, nullptr);
    auto& family = *p.composite->AsFamilyDriver();

    const auto caps = family.RuntimeCaps();
    ASSERT_TRUE(caps.has_value());
    EXPECT_EQ(caps->hostOutputPcmChannels, 16U);

    const auto prepared = family.Configure(CompositeChannels(), AudioClockConfig{.sampleRateHz = 48000});
    ASSERT_TRUE(prepared.has_value());
    EXPECT_EQ(prepared->runtimeCaps.hostToDeviceStreamCount, 2U);
    const auto assigned = family.AssignChannels(CompositeChannels());
    ASSERT_TRUE(assigned.has_value());
    EXPECT_EQ(assigned->PlaybackChannel(1), 5U);
    ASSERT_TRUE(family.ArmDeviceRx().has_value());
    ASSERT_TRUE(family.ArmDeviceTxAndEnable().has_value());
    const auto confirmed = family.Confirm();
    ASSERT_TRUE(confirmed.has_value());
    EXPECT_EQ(confirmed->runtimeCaps.hostInputPcmChannels, 16U);

    const std::vector<std::string> expected{
        "A configure out=3 in=4", "B configure out=5 in=6",
        "A assign out=3 in=4",    "B assign out=5 in=6",
        "A arm_rx",               "B arm_rx",
        "A arm_tx",               "B arm_tx",
        "A confirm",              "B confirm",
        // The secondary's receiver lock is checked once both run; once it
        // locks, the secondary follows the primary's clock through it.
        "B health",               "B follow_clock",
    };
    EXPECT_EQ(p.trace, expected);
}

TEST(CompositeDeviceProtocol, StopRunsOnTheSecondaryFirstAndOnBothEvenIfOneFails) {
    Pair p;
    p.b->failAt = "stop";
    auto& family = *p.composite->AsFamilyDriver();
    EXPECT_NE(family.Stop(), kIOReturnSuccess);
    EXPECT_EQ(p.trace, (std::vector<std::string>{"B stop", "A stop"}));
}

TEST(CompositeDeviceProtocol, ASecondaryFailureFailsTheStage) {
    Pair p;
    p.b->failAt = "arm_rx";
    auto& family = *p.composite->AsFamilyDriver();
    EXPECT_FALSE(family.ArmDeviceRx().has_value());
    EXPECT_EQ(p.trace, (std::vector<std::string>{"A arm_rx", "B arm_rx"}));
}

// A start whose secondary receiver does not lock still succeeds (a failed
// start would unpublish the device) and asks for a follow-up full restart,
// three times in a row; the fourth runs with the primary only.
TEST(CompositeDeviceProtocol, AnUnlockedSecondaryAsksForFollowUpRestartsThenGivesUp) {
    Pair p;
    auto& family = *p.composite->AsFamilyDriver();
    p.b->locked = false;
    for (int start = 1; start <= 3; ++start) {
        SCOPED_TRACE(start);
        EXPECT_TRUE(family.Confirm().has_value());
        EXPECT_TRUE(family.TakeRestartRequest());
        EXPECT_FALSE(family.TakeRestartRequest()) << "consumed once";
    }
    EXPECT_TRUE(family.Confirm().has_value());
    EXPECT_FALSE(family.TakeRestartRequest());
    EXPECT_EQ(std::count(p.trace.begin(), p.trace.end(), std::string("B stop")), 0);
    EXPECT_EQ(std::count(p.trace.begin(), p.trace.end(), std::string("B follow_clock")), 0)
        << "an unlocked receiver has no clock to follow";

    // A locked start resets the count and asks for nothing.
    p.b->locked = true;
    EXPECT_TRUE(family.Confirm().has_value());
    EXPECT_FALSE(family.TakeRestartRequest());
    p.b->locked = false;
    EXPECT_TRUE(family.Confirm().has_value());
    EXPECT_TRUE(family.TakeRestartRequest());
}

TEST(CompositeDeviceProtocol, HealthIsLockedOnlyIfBothUnitsAre) {
    Pair p;
    p.b->locked = false;
    const auto health = p.composite->AsFamilyDriver()->ReadHealth(100);
    ASSERT_TRUE(health.has_value());
    EXPECT_FALSE(health->sourceLocked);
}

TEST(CompositeDeviceProtocol, ChannelLabelsAreTaggedPerUnit) {
    Pair p;
    std::vector<std::string> in;
    std::vector<std::string> out;
    ASSERT_TRUE(p.composite->GetChannelLabels(in, out));
    EXPECT_EQ(in, (std::vector<std::string>{"A Analog 1", "A Analog 2", "B Analog 1", "B Analog 2"}));
    EXPECT_EQ(out, (std::vector<std::string>{"A Line 1", "B Line 1"}));
}

// ---------------------------------------------------------------------------
// Registry pairing
// ---------------------------------------------------------------------------

TEST(CompositeRegistry, PrimaryCreatedAfterItsSecondaryIsServedAsTheComposite) {
    constexpr uint64_t kPrimary = 0x00A07E0401000000ULL;
    constexpr uint64_t kSecondary = 0x00A07E0401000001ULL;
    std::vector<std::string> trace;
    AudioRuntimeRegistry registry;
    registry.Insert(kSecondary, std::make_shared<UnitFake>("B", trace, MboxCaps()));
    registry.NoteSecondaryUnit(kPrimary, kSecondary);
    registry.Insert(kPrimary, std::make_shared<UnitFake>("A", trace, MboxCaps()));

    ASSERT_TRUE(registry.PairOnPrimaryCreated(kPrimary));
    EXPECT_TRUE(registry.HasComposite(kPrimary));
    AudioStreamRuntimeCaps caps{};
    ASSERT_TRUE(registry.FindShared(kPrimary)->GetRuntimeAudioStreamCaps(caps));
    EXPECT_EQ(caps.hostOutputPcmChannels, 16U);
    // The secondary is still reachable under its own key.
    EXPECT_STREQ(registry.FindShared(kSecondary)->GetName(), "B");

    // Either unit leaving dissolves the pair.
    registry.Remove(kSecondary);
    EXPECT_FALSE(registry.HasComposite(kPrimary));
    EXPECT_STREQ(registry.FindShared(kPrimary)->GetName(), "A");
}

TEST(CompositeRegistry, NoPairWithoutTheSecondaryProtocol) {
    constexpr uint64_t kPrimary = 0x00A07E0401000000ULL;
    std::vector<std::string> trace;
    AudioRuntimeRegistry registry;
    registry.NoteSecondaryUnit(kPrimary, 0x00A07E0401000001ULL);
    registry.Insert(kPrimary, std::make_shared<UnitFake>("A", trace, MboxCaps()));
    EXPECT_FALSE(registry.PairOnPrimaryCreated(kPrimary));
    EXPECT_STREQ(registry.FindShared(kPrimary)->GetName(), "A");
}

} // namespace
