// Shared lexical step of entity_thread.
    auto sanitizeStaleRosterEntity = [](OW::c_entity& entity) {
        entity.body_valid = false;
        OW::InvalidateEntityBody(entity.address,entity.actor_generation,entity.body_authority_revision);
        entity.Alive = false;
        entity.Vis = false;
        entity.Trg = false;
        entity.velocity = Vector3(0, 0, 0);
        entity.previous_velocity = Vector3(0, 0, 0);
        entity.stable_velocity = Vector3(0, 0, 0);
        entity.stable_velocity_time_us = 0;
        entity.stable_velocity_tick_ms = 0;
        entity.has_stable_velocity = false;
        entity.previous_stable_velocity = Vector3(0, 0, 0);
        entity.previous_stable_velocity_time_us = 0;
        entity.previous_stable_velocity_tick_ms = 0;
        entity.has_previous_stable_velocity = false;
        entity.has_previous_render_sample = false;
    };
