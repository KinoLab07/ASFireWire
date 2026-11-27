// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFW Project
//
// DuplicateGuidResolution.hpp — registry keys for units that share a factory GUID.
//
// Some products leave the factory with the same EUI-64 in every unit (the Avid
// Mbox Pro 3rd gen reads 0x00A07E0401000000 on every unit seen so far, Config
// ROM identical bit for bit). Two such units on one bus would collide in every
// GUID-keyed map, so discovery quarantines duplicates by default.
//
// For products the catalog marks GuidReliability::KnownNonUnique, discovery
// can instead key each unit by where it hangs on the bus: the chain of PHY
// ports from the local node to the unit. That path does not depend on root
// election or node numbering, so it survives bus resets for as long as the
// cabling does. The nearest unit keeps the factory GUID (a lone unit is
// therefore keyed exactly as before); the others get a derived key that keeps
// the OUI and the GUID-encoded model bits and changes only the low bits.
//
// Behavioral reference: Linux does not key device identity by GUID alone; it
// creates one fw_device per node and only revives a device already marked
// gone (cross-checked with Linux drivers/firewire/core-device.c:1107-1135), so
// two identical Config ROMs both get a device there.

#pragma once

#include "../Bus/TopologyTypes.hpp"
#include "DiscoveryTypes.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <unordered_set>
#include <vector>

namespace ASFW::Discovery {

/// The exit port taken at each hop from the local node to `nodeId`, in order.
/// Empty for the local node itself. nullopt when the topology is not valid or
/// the node is not reachable over connected links.
[[nodiscard]] inline std::optional<std::vector<uint8_t>>
PortPathFromLocal(const Driver::TopologySnapshot& topology, uint8_t nodeId) {
    using Driver::kInvalidPhysicalId;
    using Driver::kMaxPhysicalIds;

    if (topology.graphStatus != Driver::TopologyGraphStatus::Valid) {
        return std::nullopt;
    }
    const uint8_t local = topology.localNodeId;
    if (local >= kMaxPhysicalIds || nodeId >= kMaxPhysicalIds) {
        return std::nullopt;
    }

    std::array<const Driver::TopologyNodeRecord*, kMaxPhysicalIds> byId{};
    for (const auto& node : topology.physical.nodes) {
        if (node.physicalId < kMaxPhysicalIds) {
            byId[node.physicalId] = &node;
        }
    }
    if (byId[local] == nullptr || byId[nodeId] == nullptr) {
        return std::nullopt;
    }

    // Breadth-first from the local node. The bus is a tree, so the first visit
    // of a node is along its only path.
    std::array<uint8_t, kMaxPhysicalIds> parent{};
    std::array<uint8_t, kMaxPhysicalIds> viaPort{};
    std::array<bool, kMaxPhysicalIds> seen{};
    parent.fill(kInvalidPhysicalId);
    viaPort.fill(kInvalidPhysicalId);

    std::array<uint8_t, kMaxPhysicalIds> queue{};
    size_t head = 0;
    size_t tail = 0;
    seen[local] = true;
    queue[tail++] = local;

    while (head < tail) {
        const uint8_t current = queue[head++];
        const auto* record = byId[current];
        if (record == nullptr) {
            continue;
        }
        const size_t ports = std::min<size_t>(record->portCount, record->links.size());
        for (size_t port = 0; port < ports; ++port) {
            const auto& link = record->links[port];
            if (!link.connected || link.remoteNodeId >= kMaxPhysicalIds ||
                seen[link.remoteNodeId]) {
                continue;
            }
            seen[link.remoteNodeId] = true;
            parent[link.remoteNodeId] = current;
            viaPort[link.remoteNodeId] = static_cast<uint8_t>(port);
            queue[tail++] = link.remoteNodeId;
        }
    }

    if (!seen[nodeId]) {
        return std::nullopt;
    }

    std::vector<uint8_t> path;
    for (uint8_t step = nodeId; step != local; step = parent[step]) {
        path.push_back(viaPort[step]);
    }
    std::ranges::reverse(path);
    return path;
}

/// One unit carrying the shared GUID, as discovery saw it.
struct DuplicateGuidMember {
    uint8_t nodeId{Driver::kInvalidPhysicalId};
    /// The catalog row for this unit says its GUID is known not to be unique.
    bool knownNonUnique{false};
};

/// Registry keys for every member, in the order given, or nullopt when the
/// group must stay quarantined: any member not known to share its GUID by
/// design, or any member whose bus position cannot be read.
///
/// `guidsOnBus` holds every GUID seen in this scan; derived keys avoid them.
[[nodiscard]] inline std::optional<std::vector<Guid64>>
DisambiguateDuplicateGuid(Guid64 guid,
                          std::span<const DuplicateGuidMember> members,
                          const Driver::TopologySnapshot* topology,
                          const std::unordered_set<uint64_t>& guidsOnBus) {
    if (guid == 0 || members.size() < 2 || topology == nullptr) {
        return std::nullopt;
    }
    if (!std::ranges::all_of(members, &DuplicateGuidMember::knownNonUnique)) {
        return std::nullopt;
    }

    struct Placed {
        size_t index;
        std::vector<uint8_t> path;
    };
    std::vector<Placed> placed;
    placed.reserve(members.size());
    for (size_t i = 0; i < members.size(); ++i) {
        auto path = PortPathFromLocal(*topology, members[i].nodeId);
        if (!path.has_value()) {
            return std::nullopt;
        }
        placed.push_back(Placed{i, std::move(*path)});
    }

    // Nearest first; at equal depth, the lower port path first.
    std::ranges::sort(placed, [](const Placed& a, const Placed& b) {
        if (a.path.size() != b.path.size()) {
            return a.path.size() < b.path.size();
        }
        return a.path < b.path;
    });

    // Low 16 bits only: the OUI (bits 63..40) and the GUID-encoded model
    // (bits 27..22) stay as read, so identity matching sees the same product.
    constexpr uint64_t kSaltMask = 0xFFFFULL;
    std::vector<Guid64> keys(members.size(), 0);
    std::unordered_set<uint64_t> taken = guidsOnBus;
    keys[placed.front().index] = guid;
    uint64_t salt = 0;
    for (size_t rank = 1; rank < placed.size(); ++rank) {
        Guid64 candidate = 0;
        do {
            ++salt;
            if (salt > kSaltMask) {
                return std::nullopt;
            }
            candidate = guid ^ salt;
        } while (taken.contains(candidate));
        taken.insert(candidate);
        keys[placed[rank].index] = candidate;
    }
    return keys;
}

} // namespace ASFW::Discovery
