// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project
//
// DuplicateGuidResolutionTests.cpp
//
// Units of a product whose factory GUID is not serialised (Avid Mbox Pro 3rd
// gen, issue #280) must get distinct, reset-stable registry keys from their
// bus position. Every other shared GUID must stay quarantined.

#include "Bus/TopologyTypes.hpp"
#include "DeviceProfiles/Audio/AudioDeviceIds.hpp"
#include "Discovery/DeviceRegistry.hpp"
#include "Discovery/DiscoveryTypes.hpp"
#include "Discovery/DuplicateGuidResolution.hpp"

#include <gtest/gtest.h>

#include <array>
#include <unordered_set>
#include <vector>

namespace {

using ASFW::Discovery::CfgKey;
using ASFW::Discovery::ConfigROM;
using ASFW::Discovery::DeviceRegistry;
using ASFW::Discovery::DisambiguateDuplicateGuid;
using ASFW::Discovery::DuplicateGuidMember;
using ASFW::Discovery::LinkPolicy;
using ASFW::Discovery::PortPathFromLocal;
using ASFW::Discovery::RomEntry;
using ASFW::Discovery::UnitDirectory;
using ASFW::Driver::TopologyGraphStatus;
using ASFW::Driver::TopologyNodeRecord;
using ASFW::Driver::TopologySnapshot;

// Read from both units on 2026-11-27: identical Config ROMs.
constexpr uint64_t kMboxProGuid = 0x00A07E0401000000ULL;

struct Edge {
    uint8_t a;
    uint8_t aPort;
    uint8_t b;
    uint8_t bPort;
};

[[nodiscard]] TopologySnapshot MakeTopology(uint8_t nodeCount, uint8_t local,
                                            std::initializer_list<Edge> edges) {
    TopologySnapshot snapshot{};
    snapshot.graphStatus = TopologyGraphStatus::Valid;
    snapshot.localNodeId = local;
    snapshot.nodeCount = nodeCount;
    for (uint8_t id = 0; id < nodeCount; ++id) {
        TopologyNodeRecord node{};
        node.physicalId = id;
        node.linkActive = true;
        node.portCount = 3;
        node.isLocal = (id == local);
        snapshot.physical.nodes.push_back(node);
    }
    for (const auto& e : edges) {
        auto& a = snapshot.physical.nodes[e.a].links[e.aPort];
        a.connected = true;
        a.remoteNodeId = e.b;
        a.remotePort = e.bPort;
        auto& b = snapshot.physical.nodes[e.b].links[e.bPort];
        b.connected = true;
        b.remoteNodeId = e.a;
        b.remotePort = e.aPort;
    }
    return snapshot;
}

// The bench chain of issue #280: Mac (node 0) - port 0 - Mbox A (node 2),
// A port 1 - Mbox B (node 1). Self-ID numbers the leaf B lowest.
[[nodiscard]] TopologySnapshot BenchChain() {
    return MakeTopology(3, 0, {Edge{0, 0, 2, 0}, Edge{2, 1, 1, 0}});
}

[[nodiscard]] ConfigROM MakeMboxProRom(uint8_t nodeId) {
    ConfigROM rom{};
    rom.bib.guid = kMboxProGuid;
    rom.gen = ASFW::Discovery::Generation{1};
    rom.nodeId = nodeId;
    rom.rootDirMinimal.push_back(
        RomEntry{.key = CfgKey::VendorId, .value = ASFW::DeviceProfiles::Audio::kAvidVendorId});
    rom.rootDirMinimal.push_back(
        RomEntry{.key = CfgKey::ModelId, .value = ASFW::DeviceProfiles::Audio::kMboxProModelId});
    UnitDirectory unit{};
    unit.offsetQuadlets = 5;
    unit.unitSpecId = ASFW::DeviceProfiles::Audio::kAvidVendorId;
    unit.unitSwVersion = 0x000001;
    unit.modelId = ASFW::DeviceProfiles::Audio::kMboxProModelId;
    rom.unitDirectories.push_back(unit);
    return rom;
}

// ---------------------------------------------------------------------------
// Bus position
// ---------------------------------------------------------------------------

TEST(DuplicateGuidResolution, PortPathFollowsTheCableFromTheLocalNode) {
    const auto topology = BenchChain();
    EXPECT_EQ(PortPathFromLocal(topology, 0), std::vector<uint8_t>{});
    EXPECT_EQ(PortPathFromLocal(topology, 2), (std::vector<uint8_t>{0}));
    EXPECT_EQ(PortPathFromLocal(topology, 1), (std::vector<uint8_t>{0, 1}));
}

TEST(DuplicateGuidResolution, PortPathIsUnavailableWithoutAValidGraph) {
    auto topology = BenchChain();
    topology.graphStatus = TopologyGraphStatus::Invalid;
    EXPECT_FALSE(PortPathFromLocal(topology, 1).has_value());

    const auto island = MakeTopology(3, 0, {Edge{0, 0, 2, 0}});
    EXPECT_FALSE(PortPathFromLocal(island, 1).has_value());
}

// ---------------------------------------------------------------------------
// Keys
// ---------------------------------------------------------------------------

TEST(DuplicateGuidResolution, NearestUnitKeepsTheFactoryGuidTheNextGetsADerivedKey) {
    const auto topology = BenchChain();
    // Discovery order is by node number: B (node 1) before A (node 2).
    const std::array members{DuplicateGuidMember{.nodeId = 1, .knownNonUnique = true},
                             DuplicateGuidMember{.nodeId = 2, .knownNonUnique = true}};
    const std::unordered_set<uint64_t> onBus{kMboxProGuid};

    const auto keys = DisambiguateDuplicateGuid(kMboxProGuid, members, &topology, onBus);
    ASSERT_TRUE(keys.has_value());
    ASSERT_EQ(keys->size(), 2U);
    EXPECT_EQ((*keys)[1], kMboxProGuid);       // A, next to the Mac
    EXPECT_NE((*keys)[0], kMboxProGuid);       // B, behind A
    // Same OUI and GUID-encoded model, so identity matching sees the same product.
    EXPECT_EQ((*keys)[0] & ~0xFFFFULL, kMboxProGuid & ~0xFFFFULL);
}

TEST(DuplicateGuidResolution, KeysSurviveRenumberingAfterABusReset) {
    const std::unordered_set<uint64_t> onBus{kMboxProGuid};

    // Same cabling, different Self-ID numbering: A is now node 1, B node 2.
    const auto before = BenchChain();
    const auto after = MakeTopology(3, 0, {Edge{0, 0, 1, 0}, Edge{1, 1, 2, 0}});

    const std::array beforeMembers{DuplicateGuidMember{.nodeId = 2, .knownNonUnique = true},
                                   DuplicateGuidMember{.nodeId = 1, .knownNonUnique = true}};
    const std::array afterMembers{DuplicateGuidMember{.nodeId = 1, .knownNonUnique = true},
                                  DuplicateGuidMember{.nodeId = 2, .knownNonUnique = true}};

    const auto keysBefore = DisambiguateDuplicateGuid(kMboxProGuid, beforeMembers, &before, onBus);
    const auto keysAfter = DisambiguateDuplicateGuid(kMboxProGuid, afterMembers, &after, onBus);
    ASSERT_TRUE(keysBefore.has_value());
    ASSERT_TRUE(keysAfter.has_value());
    // Unit A: node 2 before, node 1 after. Its key does not move.
    EXPECT_EQ((*keysBefore)[0], (*keysAfter)[0]);
    EXPECT_EQ((*keysBefore)[1], (*keysAfter)[1]);
}

TEST(DuplicateGuidResolution, SiblingsOnTheSameHubAreOrderedByPort) {
    // Mac on port 0 of a repeater (node 3); units on repeater ports 1 and 2.
    const auto topology = MakeTopology(
        4, 0, {Edge{0, 0, 3, 0}, Edge{3, 2, 1, 0}, Edge{3, 1, 2, 0}});
    const std::array members{DuplicateGuidMember{.nodeId = 1, .knownNonUnique = true},
                             DuplicateGuidMember{.nodeId = 2, .knownNonUnique = true}};
    const auto keys =
        DisambiguateDuplicateGuid(kMboxProGuid, members, &topology, {kMboxProGuid});
    ASSERT_TRUE(keys.has_value());
    EXPECT_EQ((*keys)[1], kMboxProGuid);  // node 2 hangs off the lower port
    EXPECT_NE((*keys)[0], kMboxProGuid);
}

TEST(DuplicateGuidResolution, DerivedKeysAvoidEveryGuidOnTheBus) {
    const auto topology = BenchChain();
    const std::array members{DuplicateGuidMember{.nodeId = 1, .knownNonUnique = true},
                             DuplicateGuidMember{.nodeId = 2, .knownNonUnique = true}};
    const std::unordered_set<uint64_t> onBus{kMboxProGuid, kMboxProGuid ^ 1ULL};
    const auto keys = DisambiguateDuplicateGuid(kMboxProGuid, members, &topology, onBus);
    ASSERT_TRUE(keys.has_value());
    EXPECT_FALSE(onBus.contains((*keys)[0]));
}

TEST(DuplicateGuidResolution, AnyUnitNotKnownToShareItsGuidKeepsTheGroupQuarantined) {
    const auto topology = BenchChain();
    const std::array members{DuplicateGuidMember{.nodeId = 1, .knownNonUnique = true},
                             DuplicateGuidMember{.nodeId = 2, .knownNonUnique = false}};
    EXPECT_FALSE(
        DisambiguateDuplicateGuid(kMboxProGuid, members, &topology, {kMboxProGuid}).has_value());
}

TEST(DuplicateGuidResolution, NoTopologyKeepsTheGroupQuarantined) {
    const std::array members{DuplicateGuidMember{.nodeId = 1, .knownNonUnique = true},
                             DuplicateGuidMember{.nodeId = 2, .knownNonUnique = true}};
    EXPECT_FALSE(
        DisambiguateDuplicateGuid(kMboxProGuid, members, nullptr, {kMboxProGuid}).has_value());
}

// ---------------------------------------------------------------------------
// Registry
// ---------------------------------------------------------------------------

TEST(DuplicateGuidResolution, TheCatalogMarksTheMboxProGuidAsKnownNonUnique) {
    EXPECT_TRUE(DeviceRegistry::HasKnownNonUniqueGuid(MakeMboxProRom(1)));

    ConfigROM other{};
    other.bib.guid = 0x0001F2'0400112233ULL;
    other.rootDirMinimal.push_back(RomEntry{.key = CfgKey::VendorId, .value = 0x0001F2});
    EXPECT_FALSE(DeviceRegistry::HasKnownNonUniqueGuid(other));
}

TEST(DuplicateGuidResolution, TwoUnitsUnderTheirKeysAreTwoRecordsWithTheGuidAsRead) {
    DeviceRegistry registry{};
    const uint64_t derived = kMboxProGuid ^ 1ULL;

    const auto a = registry.UpsertFromROM(MakeMboxProRom(2), LinkPolicy{}, kMboxProGuid);
    const auto b = registry.UpsertFromROM(MakeMboxProRom(1), LinkPolicy{}, derived);

    EXPECT_EQ(a.guid, kMboxProGuid);
    EXPECT_EQ(b.guid, derived);
    EXPECT_NE(a.instanceId, b.instanceId);
    // The evidence keeps what the ROM said; only the registry key differs.
    EXPECT_EQ(b.identity.observedGuid, kMboxProGuid);
    EXPECT_NE(b.state, ASFW::Discovery::LifeState::Quarantined);
    EXPECT_TRUE(b.isAudioCandidate);

    ASSERT_TRUE(registry.SnapshotByGuid(kMboxProGuid).has_value());
    ASSERT_TRUE(registry.SnapshotByGuid(derived).has_value());
    EXPECT_EQ(registry.SnapshotByGuid(derived)->nodeId, 1U);
}

} // namespace
