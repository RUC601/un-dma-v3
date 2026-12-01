            if(hotAlreadyApplied) {
                OW::EntityMaintenance::ParticipantReplacementVerifier::Maintain(*cacheIt->second,entity,
                    processRegistry,processSceneGeneration,entityAdmissionNow);
                cacheIt->second->entity=entity;
                if(localStats.selectedAddress==entity.address && OW::TryCommitLocalEntity(entity,entityAdmissionNow()))
                    localCycleSnapshot=entity;
            } else {
// Shared lexical step of entity_thread; requires its surrounding cycle state.
            if (ComponentParent && LinkParent && name != "Unknown" && hasRenderablePosition) {
                auto& admissionRecord=*cacheIt->second;
                auto rejectAdmission=[&](size_t reason,const char* detail,const char* liveDetail="none",uint64_t liveHero=0) {
                    const DWORD now=entityAdmissionNow();
                    if(admissionRecord.admissionRejectReason==detail && admissionRecord.admissionRejectTick &&
                        uint32_t(now-admissionRecord.admissionRejectTick)<1000)return;
                    admissionRecord.admissionRejectReason=detail;admissionRecord.admissionRejectTick=now;
                    const auto found=cycleDiscoveries.actors.find(entity.address);
                    const auto* expected=found==cycleDiscoveries.actors.end()?nullptr:&found->second;
                    Diagnostics::Warn("[V3-ADMISSION] reason=%zu detail=%s live_detail=%s live_hero=0x%llX actor=0x%llX link=0x%llX match=%u hero=0x%llX expected_link=0x%llX expected_match=%u expected_hero=0x%llX proof_age_ms=%u member=%d roster=0x%llX life=%llu hp=%.1f healthDue=%d healthValid=%d healthTick=%u cycleTick=%u fence=%llu absence=%llu",
                        reason,detail,liveDetail,liveHero,entity.address,entity.LinkParent,entity.match_id,entity.HeroID,
                        expected?expected->link:0,expected?expected->match:0,expected?expected->hero:0,
                        expected?uint32_t(now-expected->tick):0,latestCompleteActorMembers.contains(entity.address),entity.roster_key,entity.actor_generation,
                        entity.PlayerHealth,int(refreshHealth),int(componentCache.healthValid),componentCache.healthUpdateTick,
                        processLoopTick,entity.body_observation_fence,entity.body_absence_revision);
                };
                const auto* initialFailure=OW::EntityRosterPolicy::DiscoveryAdmissionFailure(cycleDiscoveries,
                    {entity.address,entity.LinkParent,entity.HeroID,entity.match_id,0},completeActorMembershipKnown,
                    std::find(cycleMemberPairs.begin(),cycleMemberPairs.end(),std::make_pair(ComponentParent,LinkParent))!=cycleMemberPairs.end(),
                    entityAdmissionNow());
                bool liveBindingConfirmed=false;
                if(initialFailure) {
                    const char* liveFailure="not_local";
                    uint64_t liveHero=0;
                    if(entity.AngleBase && entity.Alive && verifyCurrentLocalBinding(entity,admissionRecord.participantControllerUid,liveFailure,&liveHero)) {
                        const OW::EntityRosterPolicy::Discovery current{entity.address,entity.LinkParent,entity.HeroID,entity.match_id,entityAdmissionNow()};
                        liveBindingConfirmed=publishCurrentLocalBinding(current);
                        if(!liveBindingConfirmed)liveFailure="live_context_changed";
                        else {
                            const auto observation=OW::CaptureEntityBodyObservation(entity.address);
                            entity.body_observation_fence=observation.fence;entity.body_absence_revision=observation.absence;
                            Diagnostics::Info("[V3-LOCAL-BINDING] accepted actor=0x%llX link=0x%llX hero=0x%llX match=%u bypassed=%s",
                                entity.address,entity.LinkParent,entity.HeroID,entity.match_id,initialFailure);
                        }
                    }
                    if(!liveBindingConfirmed){
                        if(std::string_view(initialFailure)=="discovery_hero_mismatch")
                            RequestDiscoveryLinkProbe(LinkParent);
                        rejectAdmission(0,initialFailure,liveFailure,liveHero);continue;
                    }
                }
                const auto* discovery=cycleDiscoveries.Find(ComponentParent,LinkParent,entityAdmissionNow());
                if(!discovery){rejectAdmission(0,"discovery_expired");continue;}
                entity.scene_generation=processSceneGeneration;
                entity.last_discovered_tick_ms=discovery->tick;
                entity.body_valid=entity.Alive;
                entity.roster_state = entity.Alive
                    ? OW::EntityRosterState::Fresh
                    : OW::EntityRosterState::Dead;
                entity.last_seen_tick_ms = processLoopTick;
                entity.missing_since_tick_ms = 0;
                if (entity.roster_state == OW::EntityRosterState::Dead)
                    sanitizeStaleRosterEntity(entity);

                const auto resolveCnMapOwner = [](const OW::c_entity& candidate, OW::CnLinkTargetMapIdentity& outMap) -> bool {
                    outMap = {};
                    if (!candidate.LinkBase || !candidate.address || !candidate.match_id ||
                        OW::offset::Active().componentTransform != OW::offset::ComponentTransformMode::Cn155284) {
                        return false;
                    }
                    uint32_t mappedUid = 0;
                    if (OW::ResolveCnLinkTargetMapBase(candidate.LinkBase, OW::offset::Link_UniqueId, &mappedUid, &outMap) == candidate.address &&
                        mappedUid == candidate.match_id) {
                        return true;
                    }
                    outMap = {};
                    mappedUid = 0;
                    if (OW::ResolveCnLinkTargetMapBase(candidate.LinkBase, OW::offset::Link_TargetId, &mappedUid, &outMap) == candidate.address &&
                        mappedUid == candidate.match_id) {
                        return true;
                    }
                    outMap = {};
                    return false;
                };
                const auto entryMapOwner = [](const RosterEntry& entry) -> uint64_t {
                    return entry.participantBindingContext.owner != 0
                        ? entry.participantBindingContext.owner
                        : entry.fallbackMapOwner;
                };
                OW::CnLinkTargetMapIdentity cachedIncomingMap{};
                bool incomingMapResolved = false;
                bool incomingMapValid = false;
                const auto getIncomingMap = [&](OW::CnLinkTargetMapIdentity& outMap) -> bool {
                    if (!incomingMapResolved) {
                        incomingMapResolved = true;
                        incomingMapValid = resolveCnMapOwner(entity, cachedIncomingMap);
                    }
                    outMap = cachedIncomingMap;
                    return incomingMapValid;
                };
                auto eraseFallbackSeatsForIncomingAddress = [&]() {
                    for (auto it = entityRoster.begin(); it != entityRoster.end();) {
                        if (it->first != entity.roster_key && it->second &&
                            it->second->entity.participant_key == 0 &&
                            it->second->entity.address == entity.address) {
                            it = entityRoster.erase(it);
                        } else {
                            ++it;
                        }
                    }
                };

                if (entity.participant_key != 0) {
                    const auto legacyActorIt = std::find_if(
                        entityRoster.begin(),
                        entityRoster.end(),
                        [&](const auto& rosterPair) {
                            return rosterPair.first != entity.roster_key &&
                                (rosterPair.second->entity.address == ComponentParent ||
                                 (!rosterPair.second->entity.participant_key &&
                                  rosterPair.second->entity.LinkParent==LinkParent &&
                                  rosterPair.second->participantControllerUid==cacheIt->second->participantControllerUid));
                        });
                    if (legacyActorIt != entityRoster.end() &&
                        entityRoster.find(entity.roster_key) == entityRoster.end()) {
                        auto promotedEntry = legacyActorIt->second;
                        entityRoster.erase(legacyActorIt);
                        entityRoster.emplace(
                            entity.roster_key,
                            std::move(promotedEntry));
                    }
                }
                // An actor carrying a stat component whose participant label is still
                // unresolved must fail closed (e.g. a despawned killcam clone mid-teardown
                // cannot bypass same-participant and MapOwner checks with an empty name).
                if (OW::offset::UsesProtectedEntityLayout() && !liveBindingConfirmed &&
                    admissionRecord.stat != 0 && !admissionRecord.participantIdentityValid) {
                    rejectAdmission(1, "participant_identity_pending");
                    continue;
                }
                auto existingRosterIt = entityRoster.find(entity.roster_key);
                // Reject foreign-world or despawned killcam/replay clones fail-closed even
                // if the real player's seat was not yet populated or membership is incomplete.
                if (OW::offset::UsesProtectedEntityLayout() && !liveBindingConfirmed &&
                    entity.LinkBase && !entity.AngleBase) {
                    uint64_t expectedWorldOwner = 0;
                    uint64_t expectedWorldContext = 0;
                    if (existingRosterIt != entityRoster.end() &&
                        existingRosterIt->second->entity.address != entity.address) {
                        expectedWorldOwner = entryMapOwner(*existingRosterIt->second);
                        expectedWorldContext = existingRosterIt->second->participantBindingContext.context;
                    }
                    if (expectedWorldOwner == 0 && localCycleSnapshot.address) {
                        const auto localIt = componentBaseCache.find(localCycleSnapshot.address);
                        if (localIt != componentBaseCache.end() && localIt->second) {
                            const auto& localEntry = *localIt->second;
                            if (localEntry.participantBindingContext.owner != 0 &&
                                localEntry.participantBindingContext.epoch == connectionEpoch &&
                                localEntry.participantBindingContext.scene == processSceneGeneration &&
                                localEntry.participantBindingContext.registry == processRegistry.generation) {
                                expectedWorldOwner = localEntry.participantBindingContext.owner;
                            } else if (localEntry.fallbackMapOwner != 0) {
                                expectedWorldOwner = localEntry.fallbackMapOwner;
                            }
                        }
                    }
                    if (expectedWorldOwner == 0) {
                        for (const auto& [seatKey, seatPtr] : entityRoster) {
                            if (!seatPtr || seatPtr->entity.address == 0 || seatPtr->entity.address == entity.address)
                                continue;
                            const auto& seat = *seatPtr;
                            if (seat.participantBindingContext.owner != 0 &&
                                seat.participantBindingContext.epoch == connectionEpoch &&
                                seat.participantBindingContext.scene == processSceneGeneration &&
                                seat.participantBindingContext.registry == processRegistry.generation) {
                                expectedWorldOwner = seat.participantBindingContext.owner;
                                break;
                            }
                            if (seat.fallbackMapOwner != 0 &&
                                seat.entity.roster_state == OW::EntityRosterState::Fresh &&
                                seat.entity.Alive) {
                                expectedWorldOwner = seat.fallbackMapOwner;
                                break;
                            }
                        }
                    }
                    if (expectedWorldOwner != 0) {
                        OW::CnLinkTargetMapIdentity incomingMap{};
                        const bool livePairMatches = getIncomingMap(incomingMap);
                        const bool sameWorldOwner =
                            incomingMap.owner != 0 && incomingMap.owner == expectedWorldOwner;
                        const bool sameSavedContext =
                            expectedWorldContext != 0 && incomingMap.context == expectedWorldContext;
                        if (!livePairMatches || (!sameWorldOwner && !sameSavedContext)) {
                            rejectAdmission(1, "participant_ambiguous",
                                !livePairMatches ? "live_map_unconfirmed" : "foreign_world_owner");
                            continue;
                        }
                    }
                }
                const auto* incomingDiscovery = cycleDiscoveries.Find(
                    entity.address, entity.LinkParent, entityAdmissionNow());
                const bool currentMapProof = incomingDiscovery && incomingDiscovery->current_map;

                const auto isSameControllerSeat = [&](const RosterEntry& seat) -> bool {
                    if (LinkParent == 0 || seat.entity.LinkParent != LinkParent)
                        return false;
                    const uint32_t incomingUid = admissionRecord.participantControllerUid;
                    const uint32_t seatUid = seat.participantControllerUid;
                    if (incomingUid != 0 && seatUid != 0)
                        return incomingUid == seatUid;
                    // Transient controllerUid == 0 on same LinkParent: still arbitrate via
                    // Link_UniqueId/Link_TargetId/currentMapProof so two bodies cannot coexist.
                    return true;
                };
                const auto invalidateRetiredCacheEntry = [&](uint64_t staleAddress) {
                    const auto staleCacheIt = componentBaseCache.find(staleAddress);
                    if (staleCacheIt == componentBaseCache.end() || !staleCacheIt->second)
                        return;
                    auto& staleEntry = *staleCacheIt->second;
                    staleEntry.healthValid = false;
                    staleEntry.alive = false;
                    staleEntry.playerHealth = 0.0f;
                    staleEntry.participantControllerUidCached = false;
                    staleEntry.participantBindingContext = {};
                    staleEntry.fallbackMapOwner = 0;
                    staleEntry.fallbackMapLinkBase = 0;
                    staleEntry.fallbackMapOwnerAttemptTick = 0;
                    staleEntry.entity.body_valid = false;
                    staleEntry.entity.Alive = false;
                };

                // Fast-reject retired predecessors whose successor is still seated so an
                // unfreed old hero body lingering in cycleMemberPairs cannot re-submit/thrash.
                if (const auto earlyRetiredIt = retiredActors.find(entity.address);
                    earlyRetiredIt != retiredActors.end() &&
                    !liveBindingConfirmed &&
                    earlyRetiredIt->second.replacedByAddress != 0) {
                    const bool successorStillSeated = std::any_of(
                        entityRoster.begin(), entityRoster.end(),
                        [&](const auto& pair) {
                            return pair.second &&
                                pair.second->entity.address == earlyRetiredIt->second.replacedByAddress;
                        });
                    if (successorStillSeated &&
                        !OW::EntityRosterPolicy::CanReturnRetiredActor(
                            earlyRetiredIt->second.matchId == entity.match_id &&
                                earlyRetiredIt->second.link == entity.LinkParent,
                            earlyRetiredIt->second.absent ||
                                OW::EntityBodyAbsenceRevision(entity.address) > earlyRetiredIt->second.absenceRevision,
                            latestCompleteActorMembers.contains(entity.address))) {
                        rejectAdmission(2, "retired_body_unconfirmed", "successor_seated");
                        eraseFallbackSeatsForIncomingAddress();
                        continue;
                    }
                }

                // Unconditional same-controller seat uniqueness guard:
                // A single player controller (LinkParent, participantControllerUid — or LinkParent
                // alone during transient controllerUid == 0) cannot own two simultaneous hero
                // bodies in entityRoster (e.g. during an enemy hero swap).
                if (LinkParent != 0) {
                    bool sameControllerRejected = false;
                    for (const auto& [ctrlKey, ctrlPtr] : entityRoster) {
                        if (ctrlKey == entity.roster_key || !ctrlPtr ||
                            ctrlPtr->entity.address == 0 ||
                            ctrlPtr->entity.address == entity.address) {
                            continue;
                        }
                        if (!isSameControllerSeat(*ctrlPtr)) {
                            continue;
                        }
                        const auto& ctrlEntry = *ctrlPtr;
                        const auto& ctrlEntity = ctrlEntry.entity;
                        const bool ctrlFresh =
                            ctrlEntity.roster_state == OW::EntityRosterState::Fresh &&
                            ctrlEntity.Alive;
                        const bool incomingFresh =
                            entity.roster_state == OW::EntityRosterState::Fresh &&
                            entity.Alive;
                        const bool ctrlMember = latestCompleteActorMembers.contains(ctrlEntity.address);
                        const bool incomingMember = latestCompleteActorMembers.contains(entity.address);
                        OW::CnLinkTargetMapIdentity incomingMap{};
                        const bool incomingMapped = getIncomingMap(incomingMap);
                        const bool cnTransform =
                            OW::offset::Active().componentTransform == OW::offset::ComponentTransformMode::Cn155284;
                        const bool incomingPaired = liveBindingConfirmed || currentMapProof || incomingMapped ||
                            ((!cnTransform || entity.LinkBase == 0) &&
                             (!ctrlFresh || (completeActorMembershipKnown && !ctrlMember && incomingMember)));
                        if (OW::EntityRosterPolicy::ResolveSameParticipantObservation(
                                ctrlEntry.seenThisCycle || ctrlFresh,
                                false,
                                ctrlFresh,
                                incomingFresh,
                                completeActorMembershipKnown,
                                ctrlMember,
                                incomingMember,
                                true,
                                incomingPaired,
                                currentMapProof) ==
                            OW::EntityRosterPolicy::SameParticipantObservationAction::KeepExisting) {
                            rejectAdmission(1,
                                !incomingFresh ? "incoming_not_alive" : "controller_pair_unconfirmed",
                                "same_controller_seat");
                            eraseFallbackSeatsForIncomingAddress();
                            sameControllerRejected = true;
                            break;
                        }
                    }
                    if (sameControllerRejected)
                        continue;
                }

                OW::EntityRosterPolicy::VerifiedDeadParticipantReplacement deadReplacement;
                if (entity.participant_key != 0 &&
                    existingRosterIt != entityRoster.end() &&
                    existingRosterIt->second->entity.address != entity.address) {
                    const bool existingFresh =
                        existingRosterIt->second->entity.roster_state ==
                            OW::EntityRosterState::Fresh &&
                        existingRosterIt->second->entity.Alive;
                    const bool incomingFresh =
                        entity.roster_state == OW::EntityRosterState::Fresh &&
                        entity.Alive;
                    if(existingRosterIt->second->entity.participant_key &&
                       existingRosterIt->second->participantLabel!=cacheIt->second->participantLabel) {
                        entity.participant_key=0;
                        entity.roster_key=makeRosterKey(entity.match_id,LinkParent,ComponentParent);
                        existingRosterIt=entityRoster.find(entity.roster_key);
                    } else {
                    const auto& existingEntry = *existingRosterIt->second;
                    const auto& existingEntity = existingEntry.entity;
                    const bool sameController=existingEntity.LinkParent==LinkParent &&
                        existingEntry.participantControllerUid==cacheIt->second->participantControllerUid;
                    OW::CnLinkTargetMapIdentity incomingMap{};
                    const bool incomingMapped = sameController ? getIncomingMap(incomingMap) : false;
                    const bool incomingPaired = sameController && (liveBindingConfirmed || currentMapProof || incomingMapped);
                    const bool existingMember = latestCompleteActorMembers.contains(existingEntity.address);
                    const bool incomingMember = latestCompleteActorMembers.contains(entity.address);
                    const char* replacementFailure="none";
                    if(!sameController && !existingFresh && incomingFresh && completeActorMembershipKnown &&
                        existingMember && incomingMember) {
                        deadReplacement=OW::EntityMaintenance::ParticipantReplacementVerifier::Verify(
                            existingEntity,existingEntry.participantControllerUid,existingEntry.participantLabel,existingEntry.participantBindingContext,
                            entity,admissionRecord.participantControllerUid,admissionRecord.participantLabel,
                            processRegistry,processSceneGeneration,entityAdmissionNow,&replacementFailure);
                    }
                    // Verified same-world hero swap where both body and controller were recreated
                    // while the unlinked previous body in spawn has not yet aged out of the table.
                    bool sameWorldHeroSwapConfirmed = false;
                    if (!sameController && existingFresh && incomingFresh &&
                        entity.HeroID != 0 && existingEntity.HeroID != 0 &&
                        entity.HeroID != existingEntity.HeroID &&
                        getIncomingMap(incomingMap) && incomingMap.owner != 0) {
                        uint64_t existingOwner = entryMapOwner(existingEntry);
                        bool existingStillMapped = false;
                        if (existingMember || existingOwner == 0) {
                            OW::CnLinkTargetMapIdentity liveExistingMap{};
                            existingStillMapped = resolveCnMapOwner(existingEntity, liveExistingMap);
                            if (existingOwner == 0 && existingStillMapped)
                                existingOwner = liveExistingMap.owner;
                        }
                        if (existingOwner != 0 && incomingMap.owner == existingOwner &&
                            (!existingMember || !existingStillMapped)) {
                            sameWorldHeroSwapConfirmed = true;
                        }
                    }
                    if (!sameWorldHeroSwapConfirmed) {
                        switch (OW::EntityRosterPolicy::ResolveSameParticipantObservation(
                            existingEntry.seenThisCycle || existingFresh,
                            false,
                            existingFresh,
                            incomingFresh,
                            completeActorMembershipKnown,
                            existingMember,
                            incomingMember,sameController,incomingPaired,
                            currentMapProof,deadReplacement)) {
                        case OW::EntityRosterPolicy::SameParticipantObservationAction::KeepExisting:
                            rejectAdmission(1,!incomingFresh?"incoming_not_alive":sameController?"controller_pair_unconfirmed":"participant_ambiguous",replacementFailure);
                            eraseFallbackSeatsForIncomingAddress();
                            continue;
                        case OW::EntityRosterPolicy::SameParticipantObservationAction::ReplaceExisting:
                        default:
                            break;
                        }
                    }
                    }
                }

                // Symmetric cross-seat match_id duplicate guard across ALL seats in entityRoster:
                // prevents a foreign-world clone (whether participant_key == 0 or != 0) sharing
                // match_id with an already-seated body under another roster_key (0x4000... or
                // 0x1000...) from opening a duplicate seat or hijacking a live incumbent.
                if (entity.match_id != 0) {
                    bool crossSeatRejected = false;
                    for (const auto& [dupKey, dupPtr] : entityRoster) {
                        if (dupKey == entity.roster_key || !dupPtr ||
                            dupPtr->entity.address == 0 ||
                            dupPtr->entity.address == entity.address ||
                            dupPtr->entity.match_id != entity.match_id) {
                            continue;
                        }
                        const auto& dupEntry = *dupPtr;
                        const auto& dupEntity = dupEntry.entity;
                        if (entity.participant_key != 0 && dupEntity.participant_key != 0 &&
                            entity.participant_key != dupEntity.participant_key) {
                            continue;
                        }
                        const bool sameController =
                            dupEntity.LinkParent == LinkParent &&
                            dupEntry.participantControllerUid == cacheIt->second->participantControllerUid;
                        if (entity.participant_key != 0 && sameController)
                            continue;

                        const bool dupFresh =
                            dupEntity.roster_state == OW::EntityRosterState::Fresh &&
                            dupEntity.Alive;
                        const bool incomingFresh =
                            entity.roster_state == OW::EntityRosterState::Fresh &&
                            entity.Alive;
                        const bool dupMember = latestCompleteActorMembers.contains(dupEntity.address);
                        const bool incomingMember = latestCompleteActorMembers.contains(entity.address);

                        if (!incomingFresh) {
                            rejectAdmission(1, "incoming_not_alive", "match_id_duplicate");
                            crossSeatRejected = true;
                            break;
                        }
                        if (dupFresh && !(completeActorMembershipKnown && !dupMember && incomingMember)) {
                            rejectAdmission(1, "match_id_live_duplicate", sameController ? "same_controller" : "foreign_seat");
                            crossSeatRejected = true;
                            break;
                        }
                        bool sameWorldDeadCrossReplacement = false;
                        if (!sameController) {
                            uint64_t dupOwner = entryMapOwner(dupEntry);
                            if (dupOwner == 0 && (dupFresh || dupMember)) {
                                OW::CnLinkTargetMapIdentity dupMap{};
                                if (resolveCnMapOwner(dupEntity, dupMap))
                                    dupOwner = dupMap.owner;
                            }
                            if (dupOwner != 0) {
                                OW::CnLinkTargetMapIdentity incomingMap{};
                                if (getIncomingMap(incomingMap) && incomingMap.owner != 0) {
                                    if (incomingMap.owner != dupOwner) {
                                        rejectAdmission(1, "match_id_foreign_world", "owner_mismatch");
                                        crossSeatRejected = true;
                                        break;
                                    }
                                    if (!dupFresh && incomingMap.context == entity.LinkParent) {
                                        sameWorldDeadCrossReplacement = true;
                                    }
                                } else if (entity.LinkBase != 0 &&
                                           OW::offset::Active().componentTransform == OW::offset::ComponentTransformMode::Cn155284) {
                                    rejectAdmission(1, "match_id_map_unconfirmed", "incoming_map_failed");
                                    crossSeatRejected = true;
                                    break;
                                }
                            }
                        }
                        if (!sameWorldDeadCrossReplacement && !sameController &&
                            completeActorMembershipKnown && dupMember && incomingMember) {
                            rejectAdmission(1, "match_id_foreign_duplicate", "both_in_table");
                            crossSeatRejected = true;
                            break;
                        }
                    }
                    if (crossSeatRejected)
                        continue;
                }

                if (entity.participant_key == 0 &&
                    existingRosterIt != entityRoster.end() &&
                    existingRosterIt->second->entity.address != entity.address) {
                    // Guard same-roster_key collisions for participant_key == 0 (0x1000... | match_id)
                    // so a foreign-world killcam/replay clone cannot hijack and retire a live or
                    // recently-dead real body, while genuine same-world respawns/replacements
                    // succeed cleanly when the old body is dead/absent.
                    const auto& existingEntry = *existingRosterIt->second;
                    const auto& existingEntity = existingEntry.entity;
                    const bool existingFresh =
                        existingEntity.roster_state == OW::EntityRosterState::Fresh &&
                        existingEntity.Alive;
                    const bool incomingFresh =
                        entity.roster_state == OW::EntityRosterState::Fresh &&
                        entity.Alive;
                    const bool existingMember = latestCompleteActorMembers.contains(existingEntity.address);
                    const bool incomingMember = latestCompleteActorMembers.contains(entity.address);
                    const bool sameController =
                        existingEntity.LinkParent == LinkParent &&
                        existingEntry.participantControllerUid == cacheIt->second->participantControllerUid;

                    OW::CnLinkTargetMapIdentity incomingMap{};
                    const bool incomingMapped = getIncomingMap(incomingMap);
                    const bool incomingPaired = sameController && (liveBindingConfirmed || incomingMapped);

                    bool foreignWorldMismatch = false;
                    bool incomingMapUnconfirmed = false;
                    bool sameWorldDeadReplacement = false;
                    if (!sameController && incomingFresh) {
                        uint64_t existingOwner = entryMapOwner(existingEntry);
                        if (existingOwner == 0 && (existingFresh || existingMember)) {
                            OW::CnLinkTargetMapIdentity existingMap{};
                            if (resolveCnMapOwner(existingEntity, existingMap))
                                existingOwner = existingMap.owner;
                        }
                        if (existingOwner != 0) {
                            if (incomingMapped && incomingMap.owner != 0) {
                                if (incomingMap.owner != existingOwner) {
                                    foreignWorldMismatch = true;
                                } else if (!existingFresh && incomingMap.context == entity.LinkParent) {
                                    sameWorldDeadReplacement = true;
                                }
                            } else if (entity.LinkBase != 0 &&
                                       OW::offset::Active().componentTransform == OW::offset::ComponentTransformMode::Cn155284) {
                                incomingMapUnconfirmed = true;
                            }
                        }
                    }

                    if (foreignWorldMismatch) {
                        rejectAdmission(1, "fallback_foreign_world", "owner_mismatch");
                        continue;
                    }
                    if (incomingMapUnconfirmed) {
                        rejectAdmission(1, "fallback_map_unconfirmed", "incoming_map_failed");
                        continue;
                    }

                    if (!sameWorldDeadReplacement) {
                        switch (OW::EntityRosterPolicy::ResolveSameParticipantObservation(
                            existingEntry.seenThisCycle || existingFresh,
                            false,
                            existingFresh,
                            incomingFresh,
                            completeActorMembershipKnown,
                            existingMember,
                            incomingMember,
                            sameController,
                            incomingPaired,
                            currentMapProof)) {
                        case OW::EntityRosterPolicy::SameParticipantObservationAction::KeepExisting:
                            rejectAdmission(1,
                                !incomingFresh ? "incoming_not_alive"
                                    : (sameController ? "controller_pair_unconfirmed" : "fallback_seat_collision"),
                                existingFresh ? "existing_live" : "existing_in_table");
                            continue;
                        case OW::EntityRosterPolicy::SameParticipantObservationAction::ReplaceExisting:
                        default:
                            break;
                        }
                    }
                }
                const auto retiredIt=retiredActors.find(entity.address);
                if(retiredIt!=retiredActors.end()) {
                    bool vacantLiveRecovery = false;
                    if (!liveBindingConfirmed &&
                        existingRosterIt == entityRoster.end() &&
                        entity.Alive &&
                        entity.PlayerHealth > 0.0f &&
                        latestCompleteActorMembers.contains(entity.address) &&
                        retiredIt->second.replacedByAddress != 0) {
                        const bool successorStillSeated = std::any_of(
                            entityRoster.begin(), entityRoster.end(),
                            [&](const auto& pair) {
                                return pair.second &&
                                    pair.second->entity.address == retiredIt->second.replacedByAddress;
                            });
                        if (!successorStillSeated) {
                            if (OW::offset::Active().componentTransform == OW::offset::ComponentTransformMode::Cn155284) {
                                uint32_t mappedUid = 0;
                                const uint64_t mappedByUnique = entity.LinkBase
                                    ? OW::ResolveCnLinkTargetMapBase(entity.LinkBase, OW::offset::Link_UniqueId, &mappedUid)
                                    : 0;
                                bool liveMapped = mappedByUnique == entity.address && mappedUid == entity.match_id;
                                if (!liveMapped && entity.LinkBase) {
                                    mappedUid = 0;
                                    const uint64_t mappedByTarget = OW::ResolveCnLinkTargetMapBase(
                                        entity.LinkBase, OW::offset::Link_TargetId, &mappedUid);
                                    liveMapped = mappedByTarget == entity.address && mappedUid == entity.match_id;
                                }
                                vacantLiveRecovery = liveMapped;
                            } else {
                                vacantLiveRecovery = true;
                            }
                        }
                    }
                    if(!liveBindingConfirmed && !vacantLiveRecovery && !OW::EntityRosterPolicy::CanReturnRetiredActor(
                        retiredIt->second.matchId==entity.match_id && retiredIt->second.link==entity.LinkParent,
                        retiredIt->second.absent || OW::EntityBodyAbsenceRevision(entity.address)>retiredIt->second.absenceRevision,
                        latestCompleteActorMembers.contains(entity.address))){rejectAdmission(2,"retired_body_unconfirmed");continue;}
                    if (vacantLiveRecovery) {
                        Diagnostics::Info("[V3-RETIRED-RECOVERY] actor=0x%llX link=0x%llX match=%u replaced_by=0x%llX",
                            entity.address, entity.LinkParent, entity.match_id, retiredIt->second.replacedByAddress);
                    }
                    retiredActors.erase(retiredIt);
                }
                entity.connection_epoch=connectionEpoch;
                entity.actual_scan_generation=rawScanSeenComponents.contains(entity.address) ? OW::last_consumed_raw_scan_generation : 0;
                entity.actual_scan_source=rawScanSeenComponents.contains(entity.address) ? consumedScanSource : 0;
                const OW::c_entity* old=existingRosterIt==entityRoster.end()?nullptr:&existingRosterIt->second->entity;
                auto previousIdentity = old ? old->PresentationIdentity() : OW::PresentationTiming::ActorIdentity{};
                // A stale frame is hidden by the roster, but only an observed death ends this lifetime.
                if (old && old->roster_state == OW::EntityRosterState::Missing && old->death_known && !old->is_dead)
                    previousIdentity.alive = true;
                const bool sameLifetime=old && old->body_absence_revision==entity.body_absence_revision &&
                    OW::PresentationTiming::SameLifetime(previousIdentity,entity.PresentationIdentity());
                if(old && !rawScanSeenComponents.contains(entity.address)) {
                    entity.actual_scan_generation=old->actual_scan_generation;entity.actual_scan_source=old->actual_scan_source;
                }
                const bool sampledModelCurrent=entity.HasCurrentModelWorldTransform();
                const auto sampledModelIdentity=entity.model_world_identity;
                const auto sampledModelAnchor=entity.model_world.sampleAnchor;
                entity.actor_generation=sameLifetime && old->actor_generation ? old->actor_generation : ++actorGenerationSequence;
                const char* authorityFailure=nullptr;
                entity.body_authority_revision=OW::AdmitEntityBodyObservation(*discovery,entity.actor_generation,
                    processSceneGeneration,processRegistry,{entity.body_observation_fence,entity.body_absence_revision},
                    entity.Alive,(refreshHealth || hotReads.HealthRead()) && componentCache.healthValid &&
                        componentCache.healthUpdateTick==processLoopTick,entityAdmissionNow(),&authorityFailure);
                if(!entity.body_authority_revision){rejectAdmission(3,authorityFailure);continue;}
                OW::EntityMaintenance::ParticipantReplacementVerifier::Maintain(admissionRecord,entity,
                    processRegistry,processSceneGeneration,entityAdmissionNow);
                if (entity.Alive && entity.LinkBase && admissionRecord.participantControllerUid != 0 &&
                    OW::offset::Active().componentTransform == OW::offset::ComponentTransformMode::Cn155284) {
                    if (admissionRecord.participantBindingContext.owner != 0 &&
                        admissionRecord.participantBindingContext.context != 0 &&
                        admissionRecord.participantBindingContext.linkBase == entity.LinkBase) {
                        admissionRecord.fallbackMapOwner = admissionRecord.participantBindingContext.owner;
                        admissionRecord.fallbackMapLinkBase = entity.LinkBase;
                    } else if (admissionRecord.fallbackMapOwner == 0 ||
                               admissionRecord.fallbackMapLinkBase != entity.LinkBase) {
                        if (admissionRecord.fallbackMapLinkBase != 0 &&
                            admissionRecord.fallbackMapLinkBase != entity.LinkBase) {
                            admissionRecord.fallbackMapOwner = 0;
                            admissionRecord.fallbackMapLinkBase = 0;
                            admissionRecord.fallbackMapOwnerAttemptTick = 0;
                        }
                        const DWORD ownerNow = entityAdmissionNow();
                        if (!admissionRecord.fallbackMapOwnerAttemptTick ||
                            uint32_t(ownerNow - admissionRecord.fallbackMapOwnerAttemptTick) >= 250) {
                            admissionRecord.fallbackMapOwnerAttemptTick = ownerNow;
                            OW::CnLinkTargetMapIdentity admittedMap{};
                            if (getIncomingMap(admittedMap) && admittedMap.owner != 0) {
                                admissionRecord.fallbackMapOwner = admittedMap.owner;
                                admissionRecord.fallbackMapLinkBase = entity.LinkBase;
                            }
                        }
                    }
                }
                // A new body's observation was read before its admission generation existed.
                // Bind only that same fully checked sample to the newly admitted generation.
                auto& admittedSkeleton = cacheIt->second->skeletonCache;
                auto admittedIdentity = entity.SkeletonIdentity();
                auto sampledIdentity = admittedSkeleton.identity;
                sampledIdentity.generation = admittedIdentity.generation;
                if (admittedSkeleton.valid && sampledIdentity == admittedIdentity &&
                    entity.skeleton_revision == admittedSkeleton.revision) {
                    admittedSkeleton.identity = admittedIdentity;
                    auto candidateModelIdentity=sampledModelIdentity;
                    candidateModelIdentity.generation=admittedIdentity.generation;
                    if(sampledModelCurrent && candidateModelIdentity==admittedIdentity &&
                       entity.SetModelWorldTransform(entity.VelocityBase,entity.model_world.record))
                        entity.model_world.sampleAnchor=sampledModelAnchor;
                }
                admissionRecord.admissionRejectReason={};
                if(!entity.Alive)OW::TargetingDetail::InvalidateTargetBody(entity.address,entity.roster_key,entity.actor_generation);
                if(old && !sameLifetime) {
                    const auto oldAddress=old->address,oldGeneration=old->actor_generation;
                    if(oldAddress!=entity.address) {
                        retireObservedBody(*old, entity.address);
                        invalidateRetiredCacheEntry(oldAddress);
                        if(deadReplacement.Verified())Diagnostics::Info("[V3-DEAD-PARTICIPANT-REPLACEMENT] old=0x%llX actor=0x%llX generation=%llu",
                            oldAddress,entity.address,entity.actor_generation);
                    }
                    cacheIt->second->cachedSkeletonValid=false;cacheIt->second->skeletonCache={};
                    entity.has_previous_render_sample=false;
                    RuntimeTrace::Emit(RuntimeTrace::ActorReplace,oldAddress,entity.address,oldGeneration,entity.actor_generation);
                }
                // A match-key change or hero swap must not leave an obsolete seat for the
                // same body, same controller, or same verified participant in this frame.
                for(auto it=entityRoster.begin();it!=entityRoster.end();) {
                    const auto stale=it->second->entity;
                    const bool sameControllerSeat = isSameControllerSeat(*it->second);
                    const bool sameParticipantSeat =
                        entity.participant_key != 0 &&
                        stale.participant_key == entity.participant_key &&
                        it->second->participantLabel == admissionRecord.participantLabel;
                    if(it->first!=entity.roster_key &&
                       (stale.address==entity.address || sameControllerSeat || sameParticipantSeat)) {
                        if(stale.address!=entity.address) {
                            retireObservedBody(stale, entity.address);
                            invalidateRetiredCacheEntry(stale.address);
                        }
                        it=entityRoster.erase(it);
                    } else ++it;
                }
                if (entity.participant_key != 0) {
                    ScopedPipelinePhaseTimer recordTimer(
                        pipelineStats.phase.entityCacheRecordUpdateMs);

                }
                const bool beginRespawnWatch =
                    entity.roster_state == OW::EntityRosterState::Dead &&
                    (existingRosterIt == entityRoster.end() ||
                     existingRosterIt->second->entity.roster_state !=
                         OW::EntityRosterState::Dead);
                if (existingRosterIt == entityRoster.end()) {
                    ++lifecycleStats.entityRecordCreatedCount;
                    if (entity.roster_state == OW::EntityRosterState::Dead)
                        ++lifecycleStats.entityRecordMarkDeadCount;
                } else {
                    const OW::c_entity& previousRosterEntity = existingRosterIt->second->entity;
                    if (previousRosterEntity.address != 0 &&
                        previousRosterEntity.address != entity.address) {
                        ++lifecycleStats.entityRecordUpdatedActorCount;
                    }
                    if (previousRosterEntity.LinkParent != 0 &&
                        previousRosterEntity.LinkParent != entity.LinkParent) {
                        ++lifecycleStats.entityRecordLinkChangedCount;
                        if (previousRosterEntity.address == entity.address)
                            ++lifecycleStats.entityRecordLinkChangedSameComponentCount;
                        else
                            ++lifecycleStats.entityRecordLinkChangedComponentChangedCount;
                        if (previousRosterEntity.HeroID == 0 || entity.HeroID == 0)
                            ++lifecycleStats.entityRecordLinkChangedHeroUnknownCount;
                        else if (previousRosterEntity.HeroID == entity.HeroID)
                            ++lifecycleStats.entityRecordLinkChangedSameHeroCount;
                        else
                            ++lifecycleStats.entityRecordLinkChangedHeroChangedCount;
                        recordRosterLinkChangeKeyKind(entity.roster_key, lifecycleStats);
                    }
                    if (entity.roster_state == OW::EntityRosterState::Dead &&
                        previousRosterEntity.roster_state != OW::EntityRosterState::Dead) {
                        ++lifecycleStats.entityRecordMarkDeadCount;
                    }
                }
                entityRoster[entity.roster_key]=cacheIt->second;
                RosterEntry& rosterEntry = *cacheIt->second;
                if (entity.roster_state == OW::EntityRosterState::Fresh) {
                    rosterEntry.respawnWatchStartedTick = 0;
                    rosterEntry.respawnLastScanRequestTick = 0;
                    rosterEntry.respawnFirstScanRequested = false;
                } else if (beginRespawnWatch &&
                           rosterEntry.respawnWatchStartedTick == 0) {
                    rosterEntry.respawnWatchStartedTick = processLoopTick;
                    rosterEntry.respawnLastScanRequestTick = 0;
                    rosterEntry.respawnFirstScanRequested = false;
                }
                if (rosterEntry.lastScanSeenTick == 0 && entity.last_scan_seen_tick_ms != 0)
                    rosterEntry.lastScanSeenTick = entity.last_scan_seen_tick_ms;
                if (rosterEntry.lastHotReadTick == 0 && entity.last_hot_read_tick_ms != 0)
                    rosterEntry.lastHotReadTick = entity.last_hot_read_tick_ms;
                if (scanSeenThisCycle) {
                    rosterEntry.lastScanSeenTick = discovery->tick;
                    rosterEntry.consecutiveScanMissCount = 0;
                    rosterEntry.scanSeenThisCycle = true;
                } else if (scanMissHotRead) {
                    rosterEntry.hotReadRetainedThisCycle = true;
                    scanMissHotReadSucceededComponents.insert(ComponentParent);
                    ++lifecycleStats.entityRecordScanMissHotReadSuccessCount;
                }
                rosterEntry.lastHotReadTick = processLoopTick;
                entity.last_scan_seen_tick_ms = rosterEntry.lastScanSeenTick;
                entity.last_hot_read_tick_ms = rosterEntry.lastHotReadTick;
                entity.scan_seen_gap_ms =
                    rosterEntry.lastScanSeenTick != 0 ? processLoopTick - rosterEntry.lastScanSeenTick : 0;
                entity.hot_read_gap_ms =
                    rosterEntry.lastHotReadTick != 0 ? processLoopTick - rosterEntry.lastHotReadTick : 0;
                entity.consecutive_scan_miss_count = rosterEntry.consecutiveScanMissCount;

                if(!sameLifetime) {
                    resetRenderHistory(entity,entity.anchor_sample_tick_ms);
                    rosterEntry.lastRawObservation=entity;
                } else if (entity.roster_state == OW::EntityRosterState::Fresh &&
                    shouldSkipTeleportObservation(entity, rosterEntry, entity.anchor_sample_tick_ms)) {
                    if (rosterEntry.skippedJumpObservations < kObservationMaxSkippedJumpFrames) {
                        OW::c_entity held = rosterEntry.entity;
                        held.missing_since_tick_ms = 0;
                        held.roster_state = OW::EntityRosterState::Fresh;
                        held.last_scan_seen_tick_ms = rosterEntry.lastScanSeenTick;
                        held.last_hot_read_tick_ms = rosterEntry.lastHotReadTick;
                        held.scan_seen_gap_ms = entity.scan_seen_gap_ms;
                        held.hot_read_gap_ms = entity.hot_read_gap_ms;
                        held.consecutive_scan_miss_count = rosterEntry.consecutiveScanMissCount;
                        // Preserve positions and their original observation clocks.
                        rosterEntry.entity = held;
                        rosterEntry.seenThisCycle = true;
                        rosterEntry.skippedJumpObservations++;
                        tmp_entities.push_back(held);
                        if (detailedProcessLog) {
                            Diagnostics::Info("[PIPELINE] Stage 4 observation_gate skip_jump idx=%zu roster=0x%llX skipped=%d.",
                                i,
                                static_cast<unsigned long long>(entity.roster_key),
                                rosterEntry.skippedJumpObservations);
                        }
                        continue;
                    }

                    resetRenderHistory(entity, entity.anchor_sample_tick_ms);
                    if (detailedProcessLog) {
                        Diagnostics::Info("[PIPELINE] Stage 4 observation_gate accept_jump_reset idx=%zu roster=0x%llX skipped=%d.",
                            i,
                            static_cast<unsigned long long>(entity.roster_key),
                            rosterEntry.skippedJumpObservations);
                    }
                } else {
                    // Compare successive *observations*, not the last filtered
                    // output, so a persistent valid pose is accepted next time.
                    const OW::c_entity rawObservation = entity;
                    const size_t suppressedPoints = stabilizeObservationPointOutliers(
                        entity,
                        rosterEntry.entity,
                        rosterEntry.lastRawObservation.address ? rosterEntry.lastRawObservation : rosterEntry.entity,
                        entity.anchor_sample_tick_ms);
                    rosterEntry.lastRawObservation = rawObservation;
                    if (suppressedPoints > 0 && detailedProcessLog) {
                        Diagnostics::Info("[PIPELINE] Stage 4 observation_gate suppress_points idx=%zu roster=0x%llX count=%zu.",
                            i,
                            static_cast<unsigned long long>(entity.roster_key),
                            suppressedPoints);
                    }
                    attachPreviousRenderSample(entity);
                }

                entity.last_seen_tick_ms = entity.anchor_sample_tick_ms;
                rosterEntry.entity = entity;
                if(localStats.selectedAddress==entity.address) {
                    if(OW::TryCommitLocalEntity(entity,entityAdmissionNow()))localCycleSnapshot=entity;
                }
                rosterEntry.seenThisCycle = true;
                rosterEntry.skippedJumpObservations = 0;
                tmp_entities.push_back(entity);
            } else {
                if (name == "Unknown") {
                    processStats.nameUnknown++;
                    recordNameUnknownSample(entity, ComponentParent, LinkParent, name);
                }
                Diagnostics::RecordInvalidEntity();
            }

            }
