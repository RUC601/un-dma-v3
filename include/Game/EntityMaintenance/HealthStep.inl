// Shared lexical step of entity_thread; requires its surrounding cycle state.
            // ---- Health ----
            {
            ScopedPipelinePhaseTimer phaseTimer(pipelineStats.phase.healthMs);
            if (entity.HealthBase) {
                if (isHealthLayoutBackedOff(componentCache, ComponentParent, entity.match_id,
                                            connectionEpoch, processSceneGeneration, processLoopTick)) {
                    invalidateBackedOffActorHealth(*cacheIt->second);
                    continue;
                }
                uint8_t death=hotReads.health.death;
                bool deathRead=hotReads.DeathRead();
                DWORD deathTick=entity.read_started_tick_ms;
                if(!deathRead) {
                    deathTick=entityAdmissionNow();
                    deathRead=SDK->read_range(entity.HealthBase+OW::kHealthDeathOffset,&death,1) && death<=1;
                }
                if(!deathRead) {
                    ++dmaFieldWindow.healthReadFail;
                    requestTopologyRescan(processLoopTick);
                    if(!refreshHealthBaseAfterTransportFailure(entity,processLoopTick))componentBaseCache.erase(ComponentParent);
                    ++processStats.healthBaseFail;++processStats.healthReadFail;
                    recordHealthFailureSample(entity,ComponentParent,LinkParent,false);
                    Diagnostics::RecordInvalidEntity();continue;
                }
                entity.death_known=true;entity.is_dead=death==1;entity.death_sample_tick_ms=deathTick;
                if(death==1) {
                    auto& record=*cacheIt->second;
                    const auto* proof=cycleDiscoveries.Find(entity.address,entity.LinkParent,entityAdmissionNow());
                    uint32_t liveUid=0;
                    if(proof && SDK->read_range(entity.address+offset::Entity_MatchId,&liveUid,sizeof(liveUid)) &&
                       liveUid==entity.match_id && record.entity.address==entity.address)
                        commitObservedDeath(record,record.entity,*proof,
                            {entity.body_observation_fence,entity.body_absence_revision},deathTick);
                    continue;
                }
                if(componentCache.dead || !componentCache.deathKnown)refreshHealth=true;
                componentCache.deathKnown=true;componentCache.dead=false;componentCache.deathUpdateTick=deathTick;
                if (refreshHealth) {
                    dmaFieldWindow.healthRequested++;
                    auto health_compo = hotReads.health;
                    bool healthRead = hotReads.HealthRead();
                    if (healthRead) {
                        dmaFieldWindow.healthScatterHit++;
                        pipelineStats.hotScatterSuccessCount++;
                    } else if (hotReads.healthRequested && hotReads.scatterOk) {
                        dmaFieldWindow.healthScatterPartial++;
                        pipelineStats.hotScatterPartialCount++;
                    }
                    if (!healthRead) {
                        dmaFieldWindow.healthFallback++;
                        pipelineStats.hotScatterFallbackReadCount++;
                        healthRead =
                            readHealthFields(entity.HealthBase, health_compo);
                    }
                    if (!healthRead) {
                        dmaFieldWindow.healthReadFail++;
                        requestTopologyRescan(processLoopTick);
                        if (!refreshHealthBaseAfterTransportFailure(entity, processLoopTick)) {

                            componentBaseCache.erase(ComponentParent);
                        }
                        processStats.healthBaseFail++;
                        processStats.healthReadFail++;
                        recordHealthFailureSample(entity, ComponentParent, LinkParent, false);
                        Diagnostics::RecordInvalidEntity();
                        continue;
                    }
                    OW::HealthPayloadSummary parsedHealth{};
                    const bool plausibleHealthLayout = OW::TryParseHealthPayload(health_compo, parsedHealth);
                    if (!plausibleHealthLayout) {
                        dmaFieldWindow.healthLayoutFail++;
                        const uint32_t layoutFailStreak = recordHealthLayoutFailure(
                            componentCache, ComponentParent, entity.match_id,
                            connectionEpoch, processSceneGeneration, processLoopTick);
                        if (layoutFailStreak == 1) {
                            if (!refreshHealthBaseAfterTransportFailure(entity, processLoopTick)) {
                                // Only request topology rescan on genuine initial layout transition/parse failure.
                                // Streak persists in healthLayoutBackoffMap across cache rebuilds.
                                requestTopologyRescan(processLoopTick);
                                componentBaseCache.erase(ComponentParent);
                            }
                        } else {
                            // Repeated layout_fail: invalidate health/body authority immediately without
                            // forcing topology rescan or re-decrypting headers (eliminates 4Hz EntityScan
                            // and HealthCacheRecovery storms while preventing stale Alive/HP publication).
                            invalidateBackedOffActorHealth(*cacheIt->second);
                        }
                        processStats.healthBaseFail++;
                        processStats.healthReadFail++;
                        recordHealthFailureSample(entity, ComponentParent, LinkParent, true);
                        Diagnostics::RecordInvalidEntity();
                        continue;
                    }
                    clearHealthLayoutBackoff(
                        componentCache, ComponentParent, entity.match_id,
                        connectionEpoch, processSceneGeneration);
                    componentCache.playerHealth = parsedHealth.total;
                    componentCache.playerHealthMax = parsedHealth.total_max;
                    componentCache.minHealth = parsedHealth.health;
                    componentCache.maxHealth = parsedHealth.health_max;
                    componentCache.minArmorHealth = parsedHealth.armor;
                    componentCache.maxArmorHealth = parsedHealth.armor_max;
                    componentCache.minBarrierHealth = parsedHealth.barrier;
                    componentCache.maxBarrierHealth = parsedHealth.barrier_max;
                    componentCache.alive = !parsedHealth.isDead && componentCache.playerHealth > 0.f;
                    componentCache.dead=parsedHealth.isDead;
                    entity.is_dead=parsedHealth.isDead;
                    componentCache.imort = parsedHealth.isImmortal;
                    componentCache.barrprot = parsedHealth.isBarrierProjected;
                    componentCache.healthUpdateTick = processLoopTick;
                    componentCache.healthValid = true;

                }
                entity.PlayerHealth = componentCache.playerHealth;
                entity.PlayerHealthMax = componentCache.playerHealthMax;
                entity.health_sample_tick_ms = componentCache.healthValid ? componentCache.healthUpdateTick : 0;
                entity.MinHealth = componentCache.minHealth;
                entity.MaxHealth = componentCache.maxHealth;
                entity.MinArmorHealth = componentCache.minArmorHealth;
                entity.MaxArmorHealth = componentCache.maxArmorHealth;
                entity.MinBarrierHealth = componentCache.minBarrierHealth;
                entity.MaxBarrierHealth = componentCache.maxBarrierHealth;
                entity.Alive = componentCache.alive;
                entity.imort = componentCache.imort;
                entity.barrprot = componentCache.barrprot;
            } else {
                dmaFieldWindow.healthBaseMissing++;
                requestTopologyRescan(processLoopTick);
                processStats.healthBaseFail++;
                processStats.healthBaseMissing++;
                recordHealthFailureSample(entity, ComponentParent, LinkParent, false);
                Diagnostics::RecordInvalidEntity();
                continue;
            }
            }
