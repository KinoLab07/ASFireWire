// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 ASFireWire Project

#include "AudioRuntimeRegistry.hpp"

#include "AudioEndpointRuntime.hpp"
#include "../../Logging/Logging.hpp"
#include "../Protocols/IDeviceProtocol.hpp"
#include "../Protocols/Composite/CompositeDeviceProtocol.hpp"
#include "../../Discovery/DiscoveryTypes.hpp"
#include "../../Discovery/DeviceRegistry.hpp"
#include "../../DeviceProfiles/Audio/ResolvedDevicePolicy.hpp"
#include "../../Common/TimingUtils.hpp"

#include <algorithm>
#include <vector>

#if !defined(ASFW_HOST_TEST)
#include "../Protocols/FamilyProtocolConstruction.hpp"
#include "../Protocols/DeviceProtocolChoice.hpp"
#include "../../DeviceProfiles/Audio/AudioDeviceCatalog.hpp"
#include "../../Protocols/Ports/FireWireBusPort.hpp"
#endif

namespace ASFW::Audio {

AudioRuntimeRegistry::AudioRuntimeRegistry() noexcept : lock_(IOLockAlloc()) {
    if (!lock_) {
        ASFW_LOG_ERROR(Audio, "AudioRuntimeRegistry: Failed to allocate lock");
    }
}

AudioRuntimeRegistry::~AudioRuntimeRegistry() noexcept {
    Clear();
    if (lock_) {
        IOLockFree(lock_);
        lock_ = nullptr;
    }
}

std::shared_ptr<IDeviceProtocol> AudioRuntimeRegistry::FindShared(uint64_t guid) noexcept {
    std::shared_ptr<IDeviceProtocol> result;
    if (lock_) {
        IOLockLock(lock_);
        if (const auto composite = compositesByPrimary_.find(guid);
            composite != compositesByPrimary_.end()) {
            result = composite->second;
            IOLockUnlock(lock_);
            return result;
        }
        auto it = protocolsByGuid_.find(guid);
        if (it != protocolsByGuid_.end()) {
            result = it->second; // copy keeps the protocol alive past the lock
        }
        IOLockUnlock(lock_);
    }
    return result;
}

std::shared_ptr<AudioEndpointRuntime> AudioRuntimeRegistry::FindEndpointRuntime(uint64_t guid) noexcept {
    std::shared_ptr<AudioEndpointRuntime> result;
    if (lock_) {
        IOLockLock(lock_);
        auto it = endpointsByGuid_.find(guid);
        if (it != endpointsByGuid_.end()) {
            result = it->second;
        }
        IOLockUnlock(lock_);
    }
    return result;
}

std::shared_ptr<AudioEndpointRuntime> AudioRuntimeRegistry::EnsureEndpointRuntime(uint64_t guid) noexcept {
    if (guid == 0 || !lock_) {
        return nullptr;
    }

    IOLockLock(lock_);
    auto it = endpointsByGuid_.find(guid);
    if (it != endpointsByGuid_.end()) {
        auto existing = it->second;
        IOLockUnlock(lock_);
        return existing;
    }

    auto created = std::make_shared<AudioEndpointRuntime>(guid);
    endpointsByGuid_.emplace(guid, created);
    IOLockUnlock(lock_);
    return created;
}

uint32_t AudioRuntimeRegistry::CopyAudioTelemetrySnapshots(
    Runtime::AudioTelemetrySnapshot& out) noexcept {
    out = {};
    // Stamp capture time and the tick->ns ratio so a reader can turn the
    // completed-interval tick fields into time without its own timebase.
    out.header.captureHostTicks = mach_absolute_time();
    if (ASFW::Timing::initializeHostTimebase()) {
        out.header.hostTimebaseNumer = ASFW::Timing::gHostTimebaseInfo.numer;
        out.header.hostTimebaseDenom = ASFW::Timing::gHostTimebaseInfo.denom;
    }
    if (!lock_) {
        return 0;
    }

    std::vector<std::shared_ptr<AudioEndpointRuntime>> endpoints;
    IOLockLock(lock_);
    endpoints.reserve(std::min<size_t>(
        endpointsByGuid_.size(), Runtime::kAudioTelemetryMaxEndpoints));
    for (const auto& [guid, endpoint] : endpointsByGuid_) {
        (void)guid;
        if (endpoint) {
            endpoints.push_back(endpoint);
        }
        if (endpoints.size() == Runtime::kAudioTelemetryMaxEndpoints) {
            break;
        }
    }
    IOLockUnlock(lock_);

    for (const auto& endpoint : endpoints) {
        if (endpoint->CopyAudioTelemetrySnapshot(
                out.endpoints[out.header.endpointCount])) {
            ++out.header.endpointCount;
        }
    }
    return out.header.endpointCount;
}

std::shared_ptr<IDeviceProtocol> AudioRuntimeRegistry::EnsureForDevice(
    const Discovery::DeviceRecord& record,
    Async::IFireWireBusOps* busOps,
    Async::IFireWireBusInfo* busInfo,
    Discovery::DeviceRegistry& routeRegistry,
    IRM::IRMClient* irmClient) noexcept {
    const uint64_t guid = record.guid;
    const auto route = routeRegistry.CurrentRoute(guid);
    if (!route.has_value()) {
        return nullptr;
    }
    // The farther unit of a shared factory GUID: remember it for the nearer
    // one (keyed by the factory GUID itself), which discovery visits next.
    const uint64_t observedGuid = record.identity.observedGuid;
    const bool secondaryUnit = observedGuid != 0 && observedGuid != guid;
    if (secondaryUnit) {
        NoteSecondaryUnit(observedGuid, guid);
    }
    const auto* policy = DeviceProfiles::Audio::CurrentAudioPolicy(record);
    if (policy == nullptr || policy->route != *route ||
        !routeRegistry.IsCurrent(*route) ||
        !DeviceProfiles::Audio::AllowsAudioRuntime(policy->plan.support)) {
        return nullptr;
    }

    // Creation is orchestrator-serialized: EnsureForDevice runs only on the single Default
    // queue (the controller discovery path), so there is no concurrent create for the same
    // GUID. The lock below still guards the map against off-queue FindShared/Remove callers.
    // Idempotent: an existing instance short-circuits (e.g. re-scan on resume).
    if (auto existing = FindShared(guid)) {
        existing->UpdateRuntimeContext(*route, nullptr);
        // Discovery visits idle and streaming devices after every reset. Keep
        // the protocol alive across async registration, independently of a nub.
        existing->RebindNotifications([existing, guid](IOReturn status) {
            if (status != kIOReturnSuccess)
                ASFW_LOG(Audio, "AudioRuntimeRegistry: notification rebind failed guid=0x%016llx kr=0x%x (%{public}s)",
                         guid, status, Logging::IOReturnName(status));
        });
        return existing;
    }

#if !defined(ASFW_HOST_TEST)
    const auto operationalNodeId = Discovery::TryOperationalNodeId(record.nodeId);
    if (!busOps || !busInfo || !operationalNodeId.has_value()) {
        ASFW_LOG(Audio,
                 "AudioRuntimeRegistry: cannot create protocol for GUID=0x%016llx node=%u - bus "
                 "ports or operational node id unavailable",
                 guid,
                 record.nodeId);
        return nullptr;
    }

    // Create() returns nullptr for everything the catalog does not name a
    // profile builder for. That gate used to be a vendor/model if-chain that
    // could disagree with the profile layer in silence -- issue #115, where the
    // StudioLive 24.4.2 had a profile and a DiceProfileRegistry entry but no
    // factory clause, published a nub, allocated isoch, and then failed every
    // StartIO with nothing logged.
    //
    // It cannot disagree any more: one table decides both, a Supported row must
    // name a builder (asserted in AudioDeviceCatalogTests), and Create()'s
    // switch over builders has no default arm. The loud "supported but no
    // clause" check below is therefore about a state that is now a compile
    // error -- kept only as a runtime witness for a device whose catalog row
    // says Supported while its units resolve to nothing at all.
    auto created = CreateFamilyDeviceProtocol(
        policy->plan, *busOps, *busInfo, routeRegistry, *route,
        irmClient, cmpClient_, timerScheduler_, diceNotifications_,
        record.link.isochToNode == FW::FwSpeed::S800);
    if (!created) {
        ASFW_LOG_ERROR(Audio,
                       "AudioRuntimeRegistry: no protocol for SUPPORTED device "
                       "GUID=0x%016llx unitOffset=%u builder=%u implementation=%u",
                       guid, policy->plan.unit.unitDirectoryOffset,
                       static_cast<unsigned>(policy->plan.profileBuilder),
                       static_cast<unsigned>(policy->plan.protocolImplementation));
        return nullptr;
    }

    ASFW_LOG(Audio,
             "AudioRuntimeRegistry: ✅ protocol created: %{public}s for GUID=0x%016llx node=%u",
             created->GetName(),
             guid,
             record.nodeId);
    const auto initKr = created->Initialize();
    if (initKr != kIOReturnSuccess) {
        ASFW_LOG_ERROR(Audio,
                       "AudioRuntimeRegistry: protocol Initialize failed (0x%x) for GUID=0x%016llx",
                       initKr,
                       guid);
        return nullptr;
    }

    std::shared_ptr<IDeviceProtocol> shared = std::move(created);
    if (lock_) {
        IOLockLock(lock_);
        protocolsByGuid_[guid] = shared;
        IOLockUnlock(lock_);
    }
    if (!secondaryUnit && PairOnPrimaryCreated(guid)) {
        return FindShared(guid);
    }
    return shared;
#else
    (void)busOps;
    (void)busInfo;
    (void)routeRegistry;
    (void)irmClient;
    return nullptr;
#endif
}

void AudioRuntimeRegistry::Insert(uint64_t guid,
                                  std::shared_ptr<IDeviceProtocol> protocol) noexcept {
    std::shared_ptr<IDeviceProtocol> previous; // destruct outside the lock
    if (lock_) {
        IOLockLock(lock_);
        auto it = protocolsByGuid_.find(guid);
        if (it != protocolsByGuid_.end()) {
            previous = std::move(it->second);
            it->second = std::move(protocol);
        } else {
            protocolsByGuid_.emplace(guid, std::move(protocol));
        }
        IOLockUnlock(lock_);
    }
}

void AudioRuntimeRegistry::NoteSecondaryUnit(uint64_t primaryGuid, uint64_t secondaryGuid) noexcept {
    if (!lock_ || primaryGuid == 0 || secondaryGuid == 0) return;
    IOLockLock(lock_);
    const auto [it, inserted] = secondaryByPrimary_.try_emplace(primaryGuid, secondaryGuid);
    const uint64_t kept = it->second;
    IOLockUnlock(lock_);
    if (!inserted && kept != secondaryGuid) {
        // One composite pairs two units; a third waits for a later design.
        ASFW_LOG(Audio,
                 "[Composite] primary=0x%016llx already paired with 0x%016llx; unit 0x%016llx "
                 "stays unused",
                 primaryGuid, kept, secondaryGuid);
    }
}

bool AudioRuntimeRegistry::PairOnPrimaryCreated(uint64_t primaryGuid) noexcept {
    if (!lock_) return false;
    std::shared_ptr<IDeviceProtocol> primary;
    std::shared_ptr<IDeviceProtocol> secondary;
    uint64_t secondaryGuid = 0;
    IOLockLock(lock_);
    if (const auto pending = secondaryByPrimary_.find(primaryGuid);
        pending != secondaryByPrimary_.end() && !compositesByPrimary_.contains(primaryGuid)) {
        secondaryGuid = pending->second;
        if (const auto it = protocolsByGuid_.find(primaryGuid); it != protocolsByGuid_.end()) {
            primary = it->second;
        }
        if (const auto it = protocolsByGuid_.find(secondaryGuid); it != protocolsByGuid_.end()) {
            secondary = it->second;
        }
    }
    IOLockUnlock(lock_);
    if (!primary || !secondary) return false;

    auto composite = Composite::CompositeDeviceProtocol::Create(primary, secondary, primaryGuid,
                                                                secondaryGuid);
    if (!composite) {
        ASFW_LOG_ERROR(Audio,
                       "[Composite] cannot pair primary=0x%016llx secondary=0x%016llx: a unit "
                       "has no streaming driver",
                       primaryGuid, secondaryGuid);
        return false;
    }
    IOLockLock(lock_);
    compositesByPrimary_[primaryGuid] = std::move(composite);
    IOLockUnlock(lock_);
    ASFW_LOG(Audio, "[Composite] paired primary=0x%016llx with secondary=0x%016llx", primaryGuid,
             secondaryGuid);
    return true;
}

bool AudioRuntimeRegistry::HasComposite(uint64_t primaryGuid) const noexcept {
    if (!lock_) return false;
    IOLockLock(lock_);
    const bool found = compositesByPrimary_.contains(primaryGuid);
    IOLockUnlock(lock_);
    return found;
}

void AudioRuntimeRegistry::Remove(uint64_t guid) noexcept {
    std::shared_ptr<IDeviceProtocol> removed; // destruct outside the lock
    std::shared_ptr<AudioEndpointRuntime> removedEndpoint;
    std::shared_ptr<IDeviceProtocol> removedComposite;
    if (lock_) {
        IOLockLock(lock_);
        // Either unit leaving dissolves the pair. A primary whose nub was
        // published with the composite geometry keeps it until it is
        // rediscovered on its own (see the manual: power both units together).
        for (auto it = compositesByPrimary_.begin(); it != compositesByPrimary_.end();) {
            const auto* composite =
                static_cast<const Composite::CompositeDeviceProtocol*>(it->second.get());
            if (it->first == guid || composite->SecondaryGuid() == guid) {
                ASFW_LOG(Audio, "[Composite] unit 0x%016llx left; dissolving pair primary=0x%016llx",
                         guid, it->first);
                removedComposite = std::move(it->second);
                it = compositesByPrimary_.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = secondaryByPrimary_.begin(); it != secondaryByPrimary_.end();) {
            it = (it->first == guid || it->second == guid) ? secondaryByPrimary_.erase(it)
                                                           : std::next(it);
        }
        auto it = protocolsByGuid_.find(guid);
        if (it != protocolsByGuid_.end()) {
            removed = std::move(it->second);
            protocolsByGuid_.erase(it);
        }
        auto endpointIt = endpointsByGuid_.find(guid);
        if (endpointIt != endpointsByGuid_.end()) {
            removedEndpoint = std::move(endpointIt->second);
            endpointsByGuid_.erase(endpointIt);
        }
        IOLockUnlock(lock_);
    }
}

void AudioRuntimeRegistry::CancelPendingPreparation() noexcept {
    std::vector<std::shared_ptr<IDeviceProtocol>> protocols;
    if (lock_) IOLockLock(lock_);
    protocols.reserve(protocolsByGuid_.size());
    for (const auto& [guid, protocol] : protocolsByGuid_) {
        (void)guid;
        protocols.push_back(protocol);
    }
    if (lock_) IOLockUnlock(lock_);
    // Cancellation completes publication callbacks, which can enter the
    // registry again. Hold strong references, never the registry lock.
    for (const auto& protocol : protocols) {
        if (protocol) protocol->CancelPendingPreparation();
    }
}

void AudioRuntimeRegistry::Clear() noexcept {
    std::unordered_map<uint64_t, std::shared_ptr<IDeviceProtocol>> drained;
    std::unordered_map<uint64_t, std::shared_ptr<AudioEndpointRuntime>> drainedEndpoints;
    if (lock_) {
        IOLockLock(lock_);
        drained.swap(protocolsByGuid_);
        drainedEndpoints.swap(endpointsByGuid_);
        compositesByPrimary_.clear();
        secondaryByPrimary_.clear();
        IOLockUnlock(lock_);
    }
    // drained destructs here, outside the lock, releasing each protocol.
}

} // namespace ASFW::Audio
