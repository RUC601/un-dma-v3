// Shared lexical step of entity_thread; requires its surrounding cycle state.
    struct ComponentBaseCache {
        uint64_t linkParent = 0;
        std::array<uint64_t,6> componentLayout{},linkLayout{};
        bool layoutsKnown = false;
        DWORD layoutCheckTick = 0;
        OW::EntityRosterPolicy::TeamConfirmation confirmedTeam{};
        DWORD teamUpdateTick = 0;
        uint64_t health = 0;
        uint64_t link = 0;
        uint64_t team = 0;
        uint64_t transform = 0;
        uint64_t velocity = 0;
        uint64_t hero = 0;
        uint64_t bone = 0;
        uint64_t rotation = 0;
        uint64_t rotationLeaf = 0;
        uint64_t skill = 0;
        uint64_t visibility = 0;
        uint64_t angle = 0;
        uint64_t enemyAngle = 0;
        uint64_t stat = 0;
        uint32_t matchId = 0;
        DWORD baseUpdateTick = 0;
        bool matchIdValid = false;
        DWORD healthUpdateTick = 0;
        bool healthValid = false;
        uint32_t healthLayoutFailStreak = 0;
        DWORD healthLayoutBackoffUntilTick = 0;
        bool healthLayoutQuarantined = false;
        float playerHealth = 0.0f;
        float playerHealthMax = 0.0f;
        float minHealth = 0.0f;
        float maxHealth = 0.0f;
        float minArmorHealth = 0.0f;
        float maxArmorHealth = 0.0f;
        float minBarrierHealth = 0.0f;
        float maxBarrierHealth = 0.0f;
        bool alive = false;
        bool deathKnown = false;
        bool dead = false;
        DWORD deathUpdateTick = 0;
        bool imort = false;
        bool barrprot = false;
        bool heroValid = false;
        uint64_t heroId = 0;
        DWORD heroUpdateTick = 0;
        DWORD nameTeamUpdateTick = 0;
        bool nameTeamValid = false;
        bool isEnemy = false;
        bool vis = false;
        OW::VisibilitySample visibilitySample{};
        std::string heroName = "Unknown";
        OW::c_entity::SkeletonBoneCache skeletonCache{};
        OW::ModelShapes::Sample cachedModelShapes{};
        OW::NativeHitboxes::Layout nativeHitboxLayout{};
        OW::NativeHitboxes::Sample cachedNativeHitboxes{};
        std::array<OW::Vector3, 18> cachedSkeletonBones{};
        std::array<bool, 18> cachedSkeletonBoneValid{};
        OW::Vector3 cachedSkeletonPos{};
        OW::Vector3 cachedBotChestBone{};
        bool cachedBotChestBoneValid = false;
        bool cachedSkeletonValid = false;
        DWORD skeletonUpdateTick = 0;
        uint8_t skeletonJumpRejectCount = 0;
        bool retainedAcrossLinkChange = false;
        DWORD linkRetainTick = 0;
        size_t linkRetainCount = 0;
        void ApplyBases(OW::c_entity& entity) const {
            entity.HealthBase=health;entity.LinkBase=link;entity.TeamBase=team;
            entity.VelocityBase=velocity;entity.HeroBase=hero;entity.BoneBase=bone;
            entity.RotationBase=rotation;entity.SkillBase=skill;entity.VisBase=visibility;
            entity.AngleBase=angle;entity.EnemyAngleBase=enemyAngle;entity.statcombase=stat;
        }
        OW::Skeleton::BodyIdentity ExpectedSkeletonIdentity(
            const OW::c_entity& entity,
            uint64_t connectionEpoch,
            uint64_t sceneGeneration) const noexcept {
            return entity.SkeletonIdentityWithOverrides(
                connectionEpoch, sceneGeneration, velocity, bone, link, alive, playerHealth);
        }
    };
    struct BaseDecryptCycleKey {
        uint64_t parent = 0;
        uint32_t type = 0;

        bool operator==(const BaseDecryptCycleKey& other) const {
            return parent == other.parent && type == other.type;
        }
    };
    struct BaseDecryptCycleKeyHash {
        size_t operator()(const BaseDecryptCycleKey& key) const {
            uint64_t mixed = key.parent;
            mixed ^= static_cast<uint64_t>(key.type) +
                0x9E3779B97F4A7C15ull +
                (mixed << 6) +
                (mixed >> 2);
            return static_cast<size_t>(mixed ^ (mixed >> 32));
        }
    };
    struct RosterEntry : ComponentBaseCache {
        OW::EntityMaintenance::ComponentRefresh componentRefresh{};
        OW::EntityMaintenance::ColdSchedule coldSchedule{};
        std::array<uint64_t,10> stealthIdentity{};
        DWORD stealthSampleTick=0,stealthAttemptTick=0;
        bool stealthKnown=false,stealthActive=false;
        OW::EdOutline::State outlineState{};
        std::array<uint64_t, 6> outlineIdentity{};
        // Actor state must survive replacing the component-address cache in CacheRebuild.inl.
        DWORD skillUpdateTick = 0;
        bool skillValid = false;
        uint8_t skillRefreshCursor = 0;
        std::array<OW::FieldDeadline, 3> skillDeadlines{};
        DWORD localSkillUpdateTick = 0;
        bool localSkillValid = false;
        uint8_t localSkillRefreshCursor = 0;
        bool skill1act = false;
        bool skill2act = false;
        std::array<uint32_t, 2> skillActiveTick{};
        OW::HeroSkillSignals::Sample heroSkillSignals{};
        OW::HeroSkillSignals::ScalarCache heroSkillScalarCache{};
        OW::HeroSkillSignals::WeaponChargeCache localChargeCache{};
        std::array<uint64_t, 10> heroSkillSignalIdentity{};
        uint32_t heroSkillSignalAttemptTick = 0;
        uint32_t localChargeAttemptTick = 0;
        uint32_t localChargeCapAttemptTick = 0;
        uint32_t localAmmoAttemptTick = 0;
        uint32_t localReloadAttemptTick = 0;
        float ultimate = 0.0f;
        bool ultimateValid = false;
        DWORD displayUltimateTick = 0;
        std::array<uint64_t, 3> ultimateIdentity{};
        float skillcd1 = 0.0f;
        float skillcd2 = 0.0f;
        std::array<OW::OverlayStatus::CooldownSample, 2> displayCooldowns{};
        std::array<OW::CooldownTimers::State, 2> cooldownTimers{};
        std::array<uint64_t, 4> cooldownIdentity{};
        bool reloading = false;
        uint64_t participantKey = 0;
        DWORD participantIdentityUpdateTick = 0;
        bool participantIdentityValid = false;
        std::string participantLabel{};
        uint64_t participantController = 0;
        uint32_t participantControllerUid = 0;
        uint64_t participantControllerCacheComponentParent = 0;
        uint32_t participantControllerCacheMatchId = 0;
        uint64_t participantControllerCacheActorGen = 0;
        uint64_t participantControllerCacheBodyAuthRev = 0;
        uint64_t participantControllerCacheEpoch = 0;
        uint64_t participantControllerCacheScene = 0;
        uint64_t participantControllerCacheRegistryGen = 0;
        bool participantControllerUidCached = false;
        OW::EntityRosterPolicy::ParticipantBindingContext participantBindingContext{};
        DWORD participantBindingContextAttemptTick = 0;
        uint64_t fallbackMapOwner = 0;
        uint64_t fallbackMapLinkBase = 0;
        DWORD fallbackMapOwnerAttemptTick = 0;
        std::string_view admissionRejectReason{};
        DWORD admissionRejectTick = 0;
        OW::c_entity entity{};
        OW::c_entity lastRawObservation{};
        bool seenThisCycle = false;
        bool scanSeenThisCycle = false;
        bool hotReadRetainedThisCycle = false;
        int skippedJumpObservations = 0;
        DWORD lastScanSeenTick = 0;
        DWORD lastHotReadTick = 0;
        DWORD consecutiveScanMissCount = 0;
        DWORD respawnWatchStartedTick = 0;
        DWORD respawnLastScanRequestTick = 0;
        bool respawnFirstScanRequested = false;
        // Phase 3 lock-free RCU cold metadata merge watermarks (owned strictly by entity_thread).
        uint64_t lastMergedHandoffEpoch = 0;
        uint64_t lastMergedHandoffScene = 0;
        uint64_t lastMergedHandoffRegGen = 0;
        uint64_t lastMergedColdCommitSeq = 0;
        std::array<uint64_t, 2> lastMergedSkillSlotSeq{};
        uint64_t lastMergedUltimateSeq = 0;
        uint64_t lastMergedStealthSeq = 0;
        uint64_t lastMergedLocalSignalsSeq = 0;
    };
    // Two indexes reference the same owner record; no mirrored record store.
    std::unordered_map<uint64_t, std::shared_ptr<RosterEntry>> componentBaseCache{};
    componentBaseCache.reserve(128);

    // Persists health layout_fail backoff/quarantine across componentBaseCache erasures/rebuilds.
    struct HealthLayoutBackoffKey {
        uint64_t componentParent = 0;
        uint32_t matchId = 0;
        uint64_t connectionEpoch = 0;
        uint64_t sceneGeneration = 0;
        bool operator==(const HealthLayoutBackoffKey&) const = default;
    };
    struct HealthLayoutBackoffKeyHash {
        size_t operator()(const HealthLayoutBackoffKey& key) const noexcept {
            uint64_t h = key.componentParent;
            h ^= static_cast<uint64_t>(key.matchId) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
            h ^= key.connectionEpoch + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
            h ^= key.sceneGeneration + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
            return static_cast<size_t>(h ^ (h >> 32));
        }
    };
    struct HealthLayoutBackoffState {
        uint32_t streak = 0;
        DWORD backoffUntilTick = 0;
        bool quarantined = false;
    };
    std::unordered_map<HealthLayoutBackoffKey, HealthLayoutBackoffState, HealthLayoutBackoffKeyHash> healthLayoutBackoffMap{};
    healthLayoutBackoffMap.reserve(64);
    auto isHealthLayoutBackedOff = [&](const ComponentBaseCache& cache, uint64_t parent, uint32_t matchId,
                                       uint64_t epoch, uint64_t scene, DWORD nowTick) -> bool {
        if (cache.healthLayoutFailStreak >= 2 && cache.healthLayoutBackoffUntilTick != 0 &&
            static_cast<int32_t>(nowTick - cache.healthLayoutBackoffUntilTick) < 0) {
            return true;
        }
        const auto it = healthLayoutBackoffMap.find({parent, matchId, epoch, scene});
        return it != healthLayoutBackoffMap.end() && it->second.streak >= 2 &&
            it->second.backoffUntilTick != 0 &&
            static_cast<int32_t>(nowTick - it->second.backoffUntilTick) < 0;
    };
    auto clearHealthLayoutBackoff = [&](ComponentBaseCache& cache, uint64_t parent, uint32_t matchId,
                                        uint64_t epoch, uint64_t scene) {
        cache.healthLayoutFailStreak = 0;
        cache.healthLayoutBackoffUntilTick = 0;
        cache.healthLayoutQuarantined = false;
        healthLayoutBackoffMap.erase({parent, matchId, epoch, scene});
    };
    auto recordHealthLayoutFailure = [&](ComponentBaseCache& cache, uint64_t parent, uint32_t matchId,
                                         uint64_t epoch, uint64_t scene, DWORD nowTick) -> uint32_t {
        if (healthLayoutBackoffMap.size() > 512) healthLayoutBackoffMap.clear();
        auto& state = healthLayoutBackoffMap[{parent, matchId, epoch, scene}];
        state.streak = (std::max)(state.streak, cache.healthLayoutFailStreak) + 1;
        if (state.streak >= 2) {
            const uint32_t shift = (std::min<uint32_t>)(state.streak - 2, 3u);
            const DWORD backoffMs = 250u << shift; // 250ms, 500ms, 1000ms, 2000ms
            state.backoffUntilTick = nowTick + backoffMs;
            if (state.streak >= 4) state.quarantined = true;
        }
        cache.healthLayoutFailStreak = state.streak;
        cache.healthLayoutBackoffUntilTick = state.backoffUntilTick;
        cache.healthLayoutQuarantined = state.quarantined;
        return state.streak;
    };
    auto invalidateBackedOffActorHealth = [](RosterEntry& entry) {
        entry.healthValid = false;
        entry.alive = false;
        entry.playerHealth = 0.0f;
        if (entry.entity.address) {
            if (entry.entity.body_valid) {
                OW::RevokeEntityBodyObservation(
                    entry.entity.address,
                    entry.entity.actor_generation,
                    entry.entity.body_authority_revision);
            }
            entry.entity.body_valid = false;
            entry.entity.Alive = false;
            entry.entity.PlayerHealth = 0.0f;
            entry.entity.health_sample_tick_ms = 0;
        }
    };

    struct DynamicEntityCache {
        uint64_t linkParent = 0;
        bool valid = false;
        uint64_t entityId = 0;
        uintptr_t meshBase = 0;
        XMFLOAT3 pos{};
        DWORD updateTick = 0, lastAttemptTick = 0;
        DWORD idVerifiedTick = 0;
        uint64_t registryGeneration = 0;
        uint32_t positionOffset = 0x200;
        DWORD statusTick = 0, statusAttemptTick = 0;
        uint32_t teamKey = 0;
        bool teamKnown = false, healthKnown = false;
        float health = 0, healthMax = 0;
    };
    std::unordered_map<uint64_t, DynamicEntityCache> dynamicEntityCache{};
    dynamicEntityCache.reserve(64);

