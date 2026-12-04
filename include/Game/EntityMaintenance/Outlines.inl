        // Optional game writes stay on the acquisition owner, separate from Overlay rendering.
#ifndef UNLEASHED_OBSERVATION_ONLY
        if (UI::Preferences::ActiveAllowMemoryWrite()) {
            size_t outlineBudget = 1;
            const bool world = offset::ActiveProfile() == offset::RuntimeProfile::World155284;
            const bool supported = world || offset::Active().componentTransform == offset::ComponentTransformMode::Cn155284;
            const auto selectedOutlineTarget = OW::TargetingDetail::SnapshotTargetLockRuntime();
            const auto visionState = V2::Vision::GetService().Status().state;
            const bool fixedPalette = visionState == V2::Vision::ServiceState::Starting ||
                visionState == V2::Vision::ServiceState::Running;
            for (auto& [key, record] : entityRoster) {
                auto& state = record->outlineState;
                if (!OW::Config::gameOutlines && !state.Active()) continue;
                const auto& actor = record->entity;
                const std::array<uint64_t, 6> identity{actor.address, actor.LinkParent, actor.HeroID,
                    actor.actor_generation, actor.connection_epoch, actor.scene_generation};
                if (record->outlineIdentity != identity) {
                    state = {};
                    record->outlineIdentity = identity;
                }
                const DWORD outlineNow = GetTickCount();
                // Vis chooses the unselected colour only. The game's native
                // depth handling determines which fragments can be rendered.
                const bool bodyUsable = actor.HasUsableBody(outlineNow, processSceneGeneration);
                const bool enabled = OW::Config::gameOutlines && actor.Team && actor.team_known && bodyUsable;
                if (!enabled && !state.Active()) continue;
                const bool selected = selectedOutlineTarget.active &&
                    selectedOutlineTarget.entityKey == OW::TargetingDetail::StableTargetKey(actor) &&
                    selectedOutlineTarget.actorGeneration == actor.actor_generation &&
                    uint32_t(outlineNow - selectedOutlineTarget.lastSeenTick) <= 120;
                const bool selectedColor = selected && OW::Config::gameOutlineTargetColor;
                const auto& color = selectedColor ? OW::Config::outlineTargetColor :
                    (actor.Vis ? OW::Config::enargb : OW::Config::invisnenargb);
                const bool animated = OW::Config::gameOutlineRainbow && !fixedPalette && !selectedColor;
                const uint32_t packed = OW::EdOutline::AnimatedColor(color.x, color.y, color.z,
                    animated, GetTickCount64());
                const bool outlineDue = supported && state.Due(outlineNow, enabled, actor.Vis, packed, animated);
                if (!outlineDue || !outlineBudget) continue;
                --outlineBudget;
                auto read = [](uint64_t at, void* data, size_t size) { return SDK->read_range(at, data, size); };
                auto freshRead = [](uint64_t at, void* data, size_t size) { return mem.ReadFreshExact(at, data, size); };
                auto write = [](uint64_t at, const void* data, size_t size) { return mem.Write(at, data, size); };
                const auto component = OW::DecryptComponent(actor.address, 0x5A);
                auto identityCurrent = [&] {
                    uint32_t match = 0;
                    return OW::RuntimeWorkersRunning() && offset::ActiveProfile() == runtimeProfile &&
                        OW::ProcessConnection::ConnectionEpoch() == connectionEpoch &&
                        freshRead(actor.address + offset::Entity_MatchId, &match, sizeof(match)) && match == actor.match_id &&
                        OW::DecryptComponent(actor.address, 0x5A) == component;
                };
                auto bodyCurrent = [&] {
                    return identityCurrent() && actor.HasUsableBody(GetTickCount(), processSceneGeneration);
                };
                state.restoring = !enabled;
                state.attempted = true;
                state.nextAttempt = outlineNow + 500;
                state.lastVisible = actor.Vis;
                state.lastColor = packed;
                OW::EdOutline::Target target{};
                if (!OW::EdOutline::Resolve(component, read, target)) continue;
                auto current = [&] {
                    OW::EdOutline::Target checked{};
                    return bodyCurrent() && OW::EdOutline::Resolve(component, read, checked) && checked == target;
                };
                auto restoreCurrent = [&] {
                    OW::EdOutline::Target checked{};
                    return identityCurrent() && OW::EdOutline::Resolve(component, read, checked) && checked == target;
                };
                if (enabled) {
                    state.ApplyColorOnly(target, actor.Vis, packed, outlineNow, freshRead, write, current,
                        animated ? 100 : 500);
                } else if (state.target == target) {
                    if (state.Restore(read, write, restoreCurrent)) state = {};
                } else state = {};
            }
        }
#endif
