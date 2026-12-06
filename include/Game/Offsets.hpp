#pragma once

#include <atomic>
#include <cstdint>
#include "Game/Cn155284.hpp"

// Current builds: World 155284, CN 155284N, Nexon 155284KB.
// Evidence: 03_DOWNP/202611060630, Pure 1106 Profile and forum 516727 p394.

namespace OW {
    namespace offset {

        enum class RuntimeProfile {
            World151722,
            Cn,
            World155284,
            Nexon155284,
        };

        // Initialization baseline for consumers outside an attached session.
        inline constexpr RuntimeProfile kProductRuntimeProfile = RuntimeProfile::Cn;

        enum class ComponentTransformMode {
            World0527,
            World150818,
            World151177,
            World151293,
            World151722,
            Identity,
            Cn155284,
            World155284,
        };

        // Checked independently from component decoding at every version update.
        enum class ContextMapMode { Plain, Protected155284, World155284 };

        enum class SingletonListMode {
            EncryptedWorld,
            EncryptedWorld151293,
            EncryptedWorld151722,
            LiveGameAdminWorld,
            Plain,
            Cn155284,
            World155284,
        };

        // Transform that protects the ClientGame + 0x30 level-context pointer.
        // Each value names the RegionalLayout decoder that inverts it.
        enum class GameAdminMode {
            None,
            World155284,
            Cn155284,
        };

        // Decode variant for the static ray-scene chain (context + 0x220 -> setup + 0x1E8).
        enum class RaySceneDecode {
            CnNexon,
            World155284,
        };

        enum class ViewMatrixMode {
            EncryptedChain,
            EncryptedChainSubXorSub,
            EncryptedChainXorAdd,
            DirectChain,
            EncryptedDirectMatrix,
        };

        // The chain is selected by the version profile. Runtime must never
        // switch between these layouts based on an environment variable or a
        // failed read; a new layout is promoted only after static and live
        // evidence agree.
        enum class ViewMatrixChainMode {
            LegacyLong,
            CameraProjectionShort,
        };

        // Render backend layout dimension (orthogonal to region/build profile).
        // Mapped strictly per build profile; never assumed DX11 when unknown.
        enum class RenderBackend : uint8_t {
            Unknown = 0,
            DirectX11 = 1,
            DirectX12 = 2,
        };

        constexpr const char* RenderBackendName(RenderBackend backend) noexcept
        {
            switch (backend) {
            case RenderBackend::DirectX11: return "DirectX 11";
            case RenderBackend::DirectX12: return "DirectX 12";
            case RenderBackend::Unknown:
            default:
                return "Unknown";
            }
        }

        struct CameraMatrixOffsets {
            uint64_t viewMatrix = 0;
            uint64_t projMatrix = 0;
            bool valid = false;
        };

        struct RuntimeOffsetProfile {
            const char* name = "world";
            ComponentTransformMode componentTransform = ComponentTransformMode::World0527;
            uint32_t typeTeam = 0;
            uint32_t typePlayerController = 0;
            uint32_t typeRotation = 0;
            uint32_t typeLink = 0;
            uint32_t typeHealth = 0;
            uint32_t typeHeroId = 0;

            uint64_t Address_entity_base = 0;
            uint64_t InputMouseScaleX_RVA = 0;
            uint64_t InputMouseScaleY_RVA = 0;
            uint64_t GameResolutionWidth_RVA = 0;
            uint64_t GameResolutionHeight_RVA = 0;
            uint64_t VisibilityValueOffset = 0;

            uint64_t Address_viewmatrix_base = 0;
            uint64_t offset_viewmatrix_xor_key = 0;
            uint64_t offset_viewmatrix_xor_key2 = 0;
            uint64_t offset_viewmatrix_xor_key3 = 0;
            uint64_t VM_P1 = 0;
            uint64_t VM_P2 = 0;
            uint64_t VM_ViewProjectionParent = 0;
            uint64_t VM_ViewProjectionPtr = 0;
            uint64_t VM_ViewProjectionMatrix = 0;
            uint64_t VM_ViewMatrix = 0;
            uint64_t VM_ProjMatrix = 0;

            uint64_t GlobalAdmin_RVA = 0;
            SingletonListMode singletonListMode = SingletonListMode::EncryptedWorld;
            ViewMatrixMode viewMatrixMode = ViewMatrixMode::EncryptedChain;
            uint64_t VM_DirectMatrix = 0;
            ViewMatrixChainMode viewMatrixChain = ViewMatrixChainMode::LegacyLong;
            bool projectionFromRender = false;
            uint32_t typeSkill = 0x37;
            uint64_t componentKeyRootRva = 0;
            uint64_t componentKeyByteRva = 0;
            uint64_t componentKeyOffset = 0;
            uint64_t clientGameRva = 0;
            bool capacityBoundRegistry = false;
            bool pooledHealth = false;
            uint64_t visibilityClearMask = 0;
            uint64_t componentKeySecondByteRva = 0;
            uint64_t registryLockRva = 0;
            uint32_t imageTimestamp = 0;
            uint32_t imageSize = 0;
            uint32_t typeItemTransform = 0;
            uint32_t typeItemTransformAlt = 0;
            ContextMapMode contextMap = ContextMapMode::Plain;
            // ClientGame + 0x30 level-context protection. rayContextVtableRva is the
            // expected first qword of the decoded object; 0 means "do not check".
            GameAdminMode gameAdminMode = GameAdminMode::None;
            uint64_t rayContextVtableRva = 0;
            // Ray trace wrapper called as wrapper(setup, result, 0). 0 means the profile
            // has no verified Unicorn entry and the live probe stays disabled.
            uint64_t rayEntryRva = 0;
            // Layer mask written to setup + 0x58.
            //   rayMask: default world/LOS trace mask (0x0690000000000017; statically present
            //            across CN/World/Nexon 155284 and live-verified on CN & World 155284).
            //   rayWorldMask: static world-occlusion mask (0x0690000000000017; live-verified
            //            2026-11-27 on CN 155284N to return fraction=1.0 on visible actors and
            //            wall hits flags=0x24 on occluded actors. 0x0690000000000002 collides
            //            with actor hitboxes and must NOT be used for world occlusion).
            //   rayBarrierMask: dynamic barrier-layer mask for Slot 3 WaitBarrierDrop queries.
            //            0 means "unsupported / not yet live-verified for this build". Legacy
            //            149004 values (0x15 / 0x51) have 0 occurrences in 155284 dumps and
            //            must never be copied forward.
            uint64_t rayMask = 0x0690000000000017ull;
            uint64_t rayWorldMask = 0x0690000000000017ull;
            uint64_t rayBarrierMask = 0;
            // setup + 0x1A0 ray callback. CN visibility/aim captures use base + 0xFDCBF0;
            // the ground/movement variant base + 0xFF33F0 clears the collision bit at
            // [rcx+2] and must not be used for world occlusion. 0 means "not established
            // for this build".
            uint64_t rayAuxCallbackRva = 0;
            // Static ray-scene chain: context + 0x220 -> sub60 -> setup + 0x1E8.
            RaySceneDecode raySceneDecode = RaySceneDecode::CnNexon;
            // Expected first qword of sub60 (base + RVA); 0 disables the check.
            uint64_t raySceneSub60VtableRva = 0;
            // Render backend device type field on `device` (root + VM_P1) and DX12
            // matrix offsets on `view` (device + VM_P2). Bound to each build profile;
            // 0 means backend detection is unsupported on that profile.
            uint64_t VM_BackendTypeOffset = 0;
            uint32_t VM_BackendDx11Value = 0;
            uint32_t VM_BackendDx12Value = 0;
            uint64_t VM_Dx12ViewMatrix = 0;
            uint64_t VM_Dx12ProjMatrix = 0;
        };

        // =========================================================================
        // STATIC-VERIFIED (2026-05-27): IDA xrefs + forum p330/p331
        // =========================================================================

        // World 151722 component transform owner is statically mapped, but its
        // historical builder-style diagnostic RVA has not been re-established.
        // OLD (0521): static constexpr auto DecryptComponent_RVA = 0x563700;
        static constexpr auto DecryptComponent_RVA = 0x0; // diagnostic only; unresolved for World 151722
        static constexpr auto DecryptTable_Mask    = 0x7FF;    // 2048 entries

        // Component pointer resolver (forum p331 NormPlayer, IDA tail at RVA 0x5637D2).
        // OLD (0521): static constexpr auto ComponentXorQword_RVA = 0x3A86E30;
        static constexpr auto ComponentXorQword_RVA = 0x3A8A578; // IDA + live reverified 2026-08-04: World 151722 key source root
        // OLD (0521): static constexpr auto ComponentXorQword_Off = 0x10C;
        static constexpr auto ComponentXorQword_Off = 0x186;     // IDA + live verified: [keySource+0x186]
        // OLD (0521): static constexpr auto ComponentXorByte_RVA = 0x3772769;
        static constexpr auto ComponentXorByte_RVA  = 0x3770195; // IDA + live reverified: World 151722 component tail byte
        static constexpr auto ComponentPreXorByte_RVA = 0x3800A7D; // helper/list byte in sub_7FF6444DCA40; not active component tail
        // OLD (0521): Component_Add1=0x4C8675CDE55BA1B2, Component_Add2=0x7BE57670994040F6
        // OLD (0521): Component_Xor1=0x3864150DB528414C, Component_Xor2=0xA4764E53CD34159B, Component_Ror=3
        static constexpr auto Component_Xor1        = 0xDC01B58B9BDFFB4B; // verified 0527: fixed xor
        static constexpr auto Component_Add1        = 0x024620C984E36588; // verified 0527: add after ROR32
        static constexpr auto Component_Sub1        = 0x7D957CD64821F39B; // verified 0527: subtract before final rotates
        static constexpr auto Component_Ror1        = 32;                 // verified 0527
        static constexpr auto Component_Ror2        = 60;                 // verified 0527
        static constexpr auto Component_Ror3        = 57;                 // verified 0527 helper call
        static constexpr auto Component150818_Add1  = 0x4C8675CDE55BA1B2;
        static constexpr auto Component150818_Add2  = 0x7BE57670994040F6;
        static constexpr auto Component150818_Xor1  = 0x3864150DB528414C;
        static constexpr auto Component150818_Xor2  = 0xA4764E53CD34159B;
        static constexpr auto Component150818_Ror   = 3;
        static constexpr auto Component151177_Add1  = 0x0BA96615BF373CE1;
        static constexpr auto Component151177_Xor1  = 0x71B2AC20DD7FA037;
        static constexpr auto Component151177_Xor2  = 0x9A2687D39D0D255A;
        static constexpr auto Component151177_Ror1  = 9;
        static constexpr auto Component151177_Ror2  = 47;
        // World 151293 returned to the add/xor/add/xor/xor/ROR3 transform shape.
        static constexpr auto Component151293_Add1  = Component150818_Add1;
        static constexpr auto Component151293_Add2  = Component150818_Add2;
        static constexpr auto Component151293_Xor1  = Component150818_Xor1;
        static constexpr auto Component151293_Xor2  = Component150818_Xor2;
        static constexpr auto Component151293_Ror   = Component150818_Ror;
        static constexpr auto Component151722_Sub1  = 0x55CDD22AED39B79C;
        static constexpr auto Component151722_Xor1  = 0xBDDFD6824A7577A0;
        static constexpr auto Component151722_Xor2  = 0x525D8E9BA11DDBFD;
        static constexpr auto Component151722_Add1  = 0xB41B65702C34F776;
        static constexpr auto Component151722_Ror1  = 11;
        static constexpr auto Component151722_Ror2  = 25;
        static constexpr auto Component151722_Ror3  = 3;
        static constexpr auto Component151722_Ror4  = 13;

        // Wrapper/helper path from plexies p332. This is not the main
        // DecryptComponent tail above: it uses a helper XOR/ROR stage plus a
        // different byte/key-field pair. IDA at RVA 0x58EF91 references the same
        // qword slot as ComponentXorQword_RVA; plexies' 0x4092E70 entry is not a
        // referenced slot in the 0527 IDA database.
        static constexpr auto ComponentWrapperHelper_XorKey = 0x3450DD4E165D1B80;
        static constexpr auto ComponentWrapperHelper_Ror    = 29;
        static constexpr auto ComponentWrapperByte_RVA      = 0x377E422;
        static constexpr auto ComponentWrapperQword_RVA     = ComponentXorQword_RVA;
        static constexpr auto ComponentWrapperQword_Off     = 0x45;
        static constexpr auto ComponentWrapper_SubK         = 0x5E1EE52880C2AB5C;
        static constexpr auto ComponentWrapper_XorK         = 0x0C42F747C128EF56;
        static constexpr auto ComponentWrapper_AddK         = 0x476DC63CD7A9AA1C;
        static constexpr auto ComponentWrapper_Ror1         = 12;
        static constexpr auto ComponentWrapper_Ror2         = 19;

        // Visibility/data flag resolver (forum p331 full disassembly, IDA RVA 0x58C880).
        // Legacy World 150818 encrypted-visibility formula. Active World/CN 151752
        // profiles both read +0x98, but only CN exposes a raw bool there.
        // OLD (0521): static constexpr auto VisibilityGlobalKeyPtr_RVA = 0x3B76970;
        static constexpr auto VisibilityGlobalKeyPtr_RVA = ComponentXorQword_RVA; // live World 150818 shared key source
        // OLD (0521): static constexpr auto VisibilityQwordOffset = 0x1B1;
        static constexpr auto VisibilityQwordOffset      = 0x6A;      // live World 150818 sujung formula
        // OLD (0521): static constexpr auto VisibilityValueOffset = 0x98;
        static constexpr auto VisibilityValueOffset      = 0x98;     // active World/CN visibility payload
        static constexpr auto VisibilityWorldVisibleMask    = 0x80000000ull; // World 151722: set means visible
        static constexpr auto VisibilityMagicByte_RVA    = 0x3746659; // live World 150818 sujung formula
        static constexpr auto Visibility_Add1            = 0x5CE60F50EA1D337F;
        static constexpr auto Visibility_Ror1            = 3;
        static constexpr auto Visibility_Add2            = 0x78D75198F1D34D38;
        static constexpr auto Visibility_Ror2            = 12;
        static constexpr auto Visibility_Rol1            = 28;        // verified 0527
        static constexpr auto Visibility_Xor1            = 0x53DB07B6B873760C;
        static constexpr auto Visibility_Sub1            = 0x7A7DB4DE6CD03BBC;
        static constexpr auto Visibility_FinalRor        = 26;        // verified 0527

        // New decryption table base (24-byte entry format, not simple qword array).
        static constexpr auto DecryptTable_New = 0x3800000;

        // Entity system.
        // OLD (0521): static constexpr auto Address_entity_base = 0x39298C8;
        static constexpr auto Address_entity_base = 0x392BF58; // IDA, dumper and live reverified: World 151722 entity list root
        static constexpr auto EntityList_SlotCount_RVA = 0x392BF40; // World 151722 entity state/version qword
        static constexpr auto entity_entry_stride = 0x10;      // entity list slot: { entity, pad }
        static constexpr auto Entity_MatchId      = 0x138;     // u32 on component parent; retained from 0521
        static constexpr auto Entity_PoolPtr      = 0x30;      // masked with 0xFFFFFFFFFFFFFFC0
        static constexpr auto Pool_PoolId         = 0x10;
        static constexpr auto Link_TargetId       = 0xD0;      // u32 on CN link component for target-map lookup
        static constexpr auto Link_UniqueId       = 0xD4;      // u32 on decrypted link component
        static constexpr auto Link_UniqueIdAlt    = 0xD8;

        // p344 verified/carry-forward structural constants. Keep these named even
        // when a runtime path still uses older local helpers.
        static constexpr auto Address_LiveFov_RVA = 0x4037628; // unresolved for World 150818; not used by runtime path
        static constexpr auto Default_FOV_Horizontal_Deg = 103.0f;
        static constexpr auto kOpenProcessFlags = 0x438;

        static constexpr auto Transform_PositionOffset = 0x3D0;
        static constexpr auto ReplicatedTransform_PositionOffset = 0x180;
        static constexpr auto Velocity_PositionOffset = 0x200;
        static constexpr auto Velocity_LocationOffset = 0x200;
        static constexpr auto Velocity_VelocityOffset = 0x050;
        static constexpr auto Velocity_LocationYBias = 1.0f;
        static constexpr auto Velocity_BoneDataPtrOffset = 0x8B0;
        static constexpr auto BoneData_BonesArrayOffset = 0x20;
        static constexpr auto BoneEntryStride = 0x30;
        static constexpr auto Bone_PosOffset = 0x20;
        static constexpr auto Actor_TeamOffsetFromHeroId = 0x180;
        static constexpr auto Actor_PositionOffsetFromHeroId = 0x1C;
        static constexpr auto HeroId_HighWord = 0x02E0;
        static constexpr auto RotationBase_Sub1 = 0x888;
        static constexpr auto RotationBase_Sub2 = 0x8EC;
        static constexpr auto Vis_DataOffsetInComp = 0x98;
        static constexpr auto Vis_OccludedBitMask = 0x800;
        static constexpr auto Team_FlagsOffset = 0x58;
        static constexpr auto Team_LegacyMask = 0x0F800000;
        static constexpr auto Team_CnComparisonMask = 0x00FFFFFF;
        static constexpr auto Team_CnRelationMask = 0x000000FF;
        static constexpr auto Team1_Mask = 0x00800000;
        static constexpr auto Team2_Mask = 0x01000000;

        static constexpr auto Outline_ByteRva = 0x37528E4;
        static constexpr auto Outline_QwordBaseRva = ComponentXorQword_RVA;
        static constexpr auto Outline_QwordOffset = 0x97;
        static constexpr auto Outline_Rol1Amount = 23;
        static constexpr auto Outline_XorK1 = 0xEF781B6466FAB59B;
        static constexpr auto Outline_SubK2 = 0x2240EA534C11100D;
        static constexpr auto Outline_AddK3 = 0x605EC85DF1D6897D;
        static constexpr auto Outline_AddK4 = 0x1F21DE5151741226;

        static constexpr auto Healthpack_Small = 0x40000000000005F;
        static constexpr auto Healthpack_Large = 0x400000000000060;
        static constexpr auto Healthpack_Mega = 0x40000000000480A;

        // Current game sensitivity.
        // Static 150818: +0x2224/+0x2228 are per-frame input deltas scaled by
        // input.MouseScaleX/Y. The durable setting is singleton[0x6] + 0x2238,
        // stored as normalized UI sensitivity (4.5 -> 0.045).
        static constexpr auto Sensitivity_EncryptedPtr_RVA = 0x0; // direct pointer unresolved for World 151177
        static constexpr auto GlobalAdmin_World_RVA = 0x3A903F0; // IDA + live reverified World 151722 direct admin root
        static constexpr auto SensitivityAdmin_World_RVA = GlobalAdmin_World_RVA; // admin +0x160 live-decode -> slot[6]
        static constexpr auto GlobalAdmin_Ne_2_22_1_1_150434_RVA = 0x43F1BF0;
        static constexpr auto GlobalAdmin_Ne_2_23_0_0_150818_RVA = 0x43C97F0;
        static constexpr auto GlobalAdmin_Ne_2_23_0_3_151177_RVA = 0x43CB8B0;
        static constexpr auto GlobalAdmin_Ne_2_23_1_0_151293_RVA = 0x43C70C0;
        static constexpr auto GlobalAdmin_Ne_2_23_1_0_151752_RVA = 0x43C70C0;
        static constexpr auto GlobalAdmin_Ne_2_23_11_151722_RVA = 0x43CB300;
        static constexpr auto GlobalAdmin_Ne_2_24_0_0_152690_RVA = 0x4447970;
        static constexpr auto GlobalAdmin_Ne_2_24_1_0_153480_RVA = 0x446C6F0;
        static constexpr auto GlobalAdmin_RVA = GlobalAdmin_World_RVA;
        static constexpr auto Singleton_K1_xor = 0x5E3E2720BC53F290;
        static constexpr auto Singleton_K2_sub = 0x7A8EE1534F59D103;
        static constexpr auto Singleton_K3_add = 0xEFFE7E69F8213D2E;
        static constexpr auto Singleton_Ror = 3;
        static constexpr auto Singleton_InputOffset = 0x160;
        static constexpr auto LiveGameAdmin_InputOffset = 0x30;
        static constexpr auto LiveGameAdmin_Add1 = 0x78B568A5D3C8EF76;
        static constexpr auto LiveGameAdmin_Xor1 = 0x8B846BECDFD77B79;
        static constexpr auto LiveGameAdmin_Add2 = 0x73978469CB862683;
        static constexpr auto LiveGameAdmin_Ror = 48;
        static constexpr auto Singleton151722_Ror1 = 36;
        static constexpr auto Singleton151722_Sub1 = 0x6B044D449593AB9B;
        static constexpr auto Singleton151722_Xor1 = 0xD606A0DFAFD1DCFA;
        static constexpr auto Singleton151722_Ror2 = 47;
        static constexpr auto LiveGameAdmin_RejectedSensitivityHit1 = 0x1D09C; // transient float hit; not wired
        static constexpr auto LiveGameAdmin_RejectedSensitivityHit2 = 0x23F94; // input state +0x2224 in static ECS path
        static constexpr auto LiveGameAdmin_RejectedSensitivityHit3 = 0x23F98; // input state +0x2228 in static ECS path
        static constexpr auto LiveGameAdmin_RejectedSensitivityHit4 = 0xB5E4; // transient float hit; not wired
        static constexpr auto SensitivitySingletonIndex = 0x6;
        static constexpr auto Sensitivity = 0x2238;
        static constexpr auto SensX_Scale = 0x2224;
        static constexpr auto SensY_Scale = 0x2228;
        static constexpr auto Sensitivity_NormalizedToUserScale = 100.0f;
        static constexpr auto Invert_Y_Flag = 0x2156;

        // ViewMatrix - World 2.23.11.151722
        //   Chain root:
        //   0x38D03C0 -> (raw ^ 0x35614A18A98F5D88) +
        //                 0x5A62179C65E68926.
        //   Then +0x20 -> +0x48 -> +0x6D0 -> +0x8 -> render VP +0xC0.
        // OLD (0521): static constexpr auto Address_viewmatrix_base = 0x38D0220;
        static constexpr auto Address_viewmatrix_chain_base = 0x38D03C0; // IDA + live reverified World 151722 chain root
        static constexpr auto Address_viewmatrix_primary_base = 0x3960A58; // historical World 151177 diagnostic only
        static constexpr auto Address_viewmatrix_direct_base = 0x3960A70; // historical World 151177 diagnostic only
        static constexpr auto Address_viewmatrix_base = Address_viewmatrix_chain_base;
        // OLD (0521): key1=0x59D406B75C2A4377, key2=0xD54D81BA4EED36CE, key3=0x1C840F09D6923D76
        static constexpr auto offset_viewmatrix_xor_key  = 0x35614A18A98F5D88;
        static constexpr auto offset_viewmatrix_xor_key2 = 0x5A62179C65E68926;
        static constexpr auto offset_viewmatrix_xor_key3 = 0x0;
        static constexpr auto VM_P1          = 0x20;
        static constexpr auto VM_P2          = 0x48;
        static constexpr auto VM_ViewProjectionParent = 0x6D0;
        static constexpr auto VM_ViewProjectionPtr    = 0x8;
        static constexpr auto VM_ViewProjectionMatrix = 0xC0;
        static constexpr auto VM_ViewMatrix  = 0x140;
        static constexpr auto VM_ProjMatrix  = 0xB0;
        static constexpr auto World150818_DirectViewProjectionMatrix = 0x1C0;
        static constexpr auto World151177_DirectViewProjectionMatrix = 0xF70; // legacy dynamic-context seed; unused by World 151177 chain mode

        // FullScreenWidth/FullScreenHeight settings records. The current
        // value is at record +0x28 and the limit is at record +0x2C.
        // These are game-resolution settings records, not a vtable viewport
        // or a backbuffer-size field.
        static constexpr auto GameResolutionCurrentValue_Offset = 0x28;
        static constexpr auto GameResolutionLimitValue_Offset = 0x2C;
        static constexpr auto LegacyGameResolutionWidth_RVA = 0x0;
        static constexpr auto LegacyGameResolutionHeight_RVA = 0x0;

        // Input globals.
        static constexpr auto InputMouseScaleX_RVA      = 0x3776BDC; // IDA + live reverified World 151722 input.MouseScaleX
        static constexpr auto InputMouseScaleY_RVA      = 0x3776BF4; // IDA + live reverified World 151722 input.MouseScaleY

        static constexpr auto changefov = 0x402B658; // current candidate; not revalidated in 0527 pass

        inline constexpr RuntimeOffsetProfile kWorld151722RuntimeProfile{
            "world 151722",
            ComponentTransformMode::World151722,
            0x20, // live semantic proof: Ana local 0x01000000, 6 enemies 0x00800000
            0x42, // live semantic proof: unique Ana +0x1260 unit vector
            0x2E, // rotation payload; 0x2F is now a compact wrapper
            0x33, // link payload; 0x34 is now a compact wrapper
            0x3A, // health payload; 0x3B is now a compact wrapper
            0x53, // hero payload; +0xD0 hero id retained
            Address_entity_base,
            InputMouseScaleX_RVA,
            InputMouseScaleY_RVA,
            LegacyGameResolutionWidth_RVA,
            LegacyGameResolutionHeight_RVA,
            VisibilityValueOffset,
            Address_viewmatrix_base,
            offset_viewmatrix_xor_key,
            offset_viewmatrix_xor_key2,
            offset_viewmatrix_xor_key3,
            VM_P1,
            VM_P2,
            VM_ViewProjectionParent,
            VM_ViewProjectionPtr,
            VM_ViewProjectionMatrix,
            VM_ViewMatrix,
            VM_ProjMatrix,
            GlobalAdmin_World_RVA,
            SingletonListMode::EncryptedWorld151722,
            ViewMatrixMode::EncryptedChainXorAdd,
            World151177_DirectViewProjectionMatrix,
            ViewMatrixChainMode::LegacyLong,
        };

        inline constexpr RuntimeOffsetProfile kCnRuntimeProfile{
            .name = "CN 2.25.1.0.155284N",
            .componentTransform = ComponentTransformMode::Cn155284,
            .typeTeam = 0x20,
            .typePlayerController = 0x42,
            .typeRotation = 0x2E,
            .typeLink = 0x33,
            .typeHealth = 0x3A,
            .typeHeroId = 0x53,
            .Address_entity_base = Cn155284::entityRoot,
            .InputMouseScaleX_RVA = Cn155284::mouseScaleX,
            .InputMouseScaleY_RVA = Cn155284::mouseScaleY,
            .GameResolutionWidth_RVA = 0x5396570,
            .GameResolutionHeight_RVA = 0x53965E0,
            .VisibilityValueOffset = 0x98,
            .Address_viewmatrix_base = Cn155284::viewRoot,
            .offset_viewmatrix_xor_key = Cn155284::pointerXor,
            .offset_viewmatrix_xor_key2 = Cn155284::pointerAdd,
            .VM_P1 = 0x20,
            .VM_P2 = 0x48,
            .VM_ViewProjectionParent = 0x6D0,
            .VM_ViewProjectionPtr = 0x8,
            .VM_ViewProjectionMatrix = 0xC0,
            .VM_ViewMatrix = 0x140,
            .VM_ProjMatrix = 0xB0,
            .GlobalAdmin_RVA = Cn155284::globalAdmin,
            .singletonListMode = SingletonListMode::Cn155284,
            .viewMatrixMode = ViewMatrixMode::EncryptedChainXorAdd,
            .typeSkill = 0x36,
            .componentKeyByteRva = Cn155284::keyByteA,
            .clientGameRva = 0x4DD4B00,
            .pooledHealth = true,
            .componentKeySecondByteRva = Cn155284::keyByteB,
            .registryLockRva = Cn155284::entityLock,
            .imageTimestamp = Cn155284::timestamp,
            .imageSize = Cn155284::imageSize,
            .typeItemTransform = 4,
            .typeItemTransformAlt = 0x2A,
            .contextMap = ContextMapMode::Protected155284,
            .gameAdminMode = GameAdminMode::Cn155284,
            .rayContextVtableRva = 0x35933C0,
            .rayEntryRva = 0x10222E0,
            .rayMask = 0x0690000000000017ull,
            .rayWorldMask = 0x0690000000000017ull,
            // Dynamic barrier mask is not yet live-verified on CN 155284N (0 = unsupported).
            .rayBarrierMask = 0,
            .rayAuxCallbackRva = 0xFDCBF0,
            .raySceneDecode = RaySceneDecode::CnNexon,
            .raySceneSub60VtableRva = 0x359E1D0,
            // CN 155284N DX12 backend/layout: statically confirmed (2026-12-06); live unverified.
            .VM_BackendTypeOffset = 0x2C,
            .VM_BackendDx11Value = 1,
            .VM_BackendDx12Value = 5,
            .VM_Dx12ViewMatrix = 0x190,
            .VM_Dx12ProjMatrix = 0x100,
        };

        inline constexpr RuntimeOffsetProfile kWorld155284RuntimeProfile{
            .name = "World 2.25.1.0.155284",
            .componentTransform = ComponentTransformMode::World155284,
            .typeTeam = 0x20,
            .typePlayerController = 0x42,
            .typeRotation = 0x2E,
            .typeLink = 0x33,
            .typeHealth = 0x3A,
            .typeHeroId = 0x53,
            .Address_entity_base = 0x3A4E998,
            .InputMouseScaleX_RVA = 0x3884C0C,
            .InputMouseScaleY_RVA = 0x3884C24,
            .GameResolutionWidth_RVA = 0x4175E40,
            .GameResolutionHeight_RVA = 0x4175EB0,
            .VisibilityValueOffset = 0x98,
            .Address_viewmatrix_base = 0x39E60D8,
            .offset_viewmatrix_xor_key = 0xCA296338AF46F0EEULL,
            .offset_viewmatrix_xor_key2 = 0xDD551D50F1E53C4BULL,
            .VM_P1 = 0x20,
            .VM_P2 = 0x48,
            .VM_ViewMatrix = 0x140,
            .VM_ProjMatrix = 0xB0,
            .GlobalAdmin_RVA = 0x3BB7E10,
            .singletonListMode = SingletonListMode::World155284,
            .viewMatrixMode = ViewMatrixMode::EncryptedChain,
            .viewMatrixChain = ViewMatrixChainMode::CameraProjectionShort,
            .typeSkill = 0x36,
            .componentKeyRootRva = 0x3BB1F98,
            .componentKeyByteRva = 0x387E182,
            .componentKeyOffset = 0x2C,
            .clientGameRva = 0x3BB20A0,
            .capacityBoundRegistry = true,
            .pooledHealth = true,
            .visibilityClearMask = 0x80,
            .registryLockRva = 0x419B3D0,
            .imageTimestamp = 0x6AEBEABB,
            .imageSize = 0x4876000,
            .typeItemTransform = 4,
            .typeItemTransformAlt = 0x2A,
            .contextMap = ContextMapMode::World155284,
            .gameAdminMode = GameAdminMode::World155284,
            .rayContextVtableRva = 0x2FB25F0,
            .rayEntryRva = 0xD0E030,
            .rayMask = 0x0690000000000017ull,
            .rayWorldMask = 0x0690000000000017ull,
            // Dynamic barrier mask is not yet live-verified on World 155284 (0 = unsupported).
            .rayBarrierMask = 0,
            // World +0x1A0 callback not established; keep 0 rather than borrowing CN's.
            .rayAuxCallbackRva = 0,
            .raySceneDecode = RaySceneDecode::World155284,
            .raySceneSub60VtableRva = 0x2FBE260,
            // World 155284 DX12 backend/layout: live-verified 148/148 samples (2026-12-06).
            .VM_BackendTypeOffset = 0x2C,
            .VM_BackendDx11Value = 1,
            .VM_BackendDx12Value = 5,
            .VM_Dx12ViewMatrix = 0x190,
            .VM_Dx12ProjMatrix = 0x100,
        };

        // 155284KB shares the protected transforms and table layout with 155284N.
        inline constexpr RuntimeOffsetProfile kNexon155284RuntimeProfile = [] {
            auto profile = kCnRuntimeProfile;
            profile.name = "Nexon 2.25.1.0.155284KB";
            profile.Address_entity_base = 0x3F37FF8;
            profile.InputMouseScaleX_RVA = 0x3D6DBCC;
            profile.InputMouseScaleY_RVA = 0x3D6DBE4;
            profile.GameResolutionWidth_RVA = 0x465B4B0;
            profile.GameResolutionHeight_RVA = 0x465B520;
            profile.Address_viewmatrix_base = 0x3ECF728;
            // Nexon 155284KB DX12 backend/layout: statically confirmed (2026-12-06); live unverified.
            // Explicitly set rather than relying on CN copy inheritance.
            profile.VM_BackendTypeOffset = 0x2C;
            profile.VM_BackendDx11Value = 1;
            profile.VM_BackendDx12Value = 5;
            profile.VM_Dx12ViewMatrix = 0x190;
            profile.VM_Dx12ProjMatrix = 0x100;
            profile.GlobalAdmin_RVA = 0x409D740;
            profile.componentKeyByteRva = 0x3D67455;
            profile.componentKeySecondByteRva = 0x3D67961;
            profile.registryLockRva = 0x4680860;
            profile.imageTimestamp = 0x6AEBEA26;
            profile.imageSize = 0x4D6B000;
            // Independently checked in Nexon D0/D4/D8 native getters, not
            // inferred from the shared component transform (2026-11-16).
            profile.contextMap = ContextMapMode::Protected155284;
            // Ray context source (2026-11-25): the +0x30 transform is the same one
            // CN uses, but the ClientGame global and the context vtable are Nexon's
            // own. Must not inherit CN's values - the image ends before them.
            profile.clientGameRva = 0x409B580;
            profile.gameAdminMode = GameAdminMode::Cn155284;
            profile.rayContextVtableRva = 0x357DA58;
            // Ray wrapper verified in the 155284KB dump (2026-11-25): the function at
            // 0x100C5E0 is byte-identical to CN 0x10222E0 / World 0xD0E030 apart from its
            // two call displacements ((ctx) parser 0x1196C10, core 0x100AC70), and has the
            // same 21 `lea rcx,[rbp+..]` call sites as CN.
            profile.rayEntryRva = 0x100C5E0;
            // Explicitly set Nexon ray masks rather than relying on CN copy inheritance.
            // 0x...17 (17 sites in .text) and 0x...02 (1 site + 4 live stack hits) are
            // independently verified in 155284KB; dynamic barrier mask stays 0 (unsupported).
            profile.rayMask = 0x0690000000000017ull;
            profile.rayWorldMask = 0x0690000000000017ull;
            profile.rayBarrierMask = 0;
            // Nexon is built from a CN copy; never let it inherit CN's +0x1A0 callback
            // RVA (0xFDCBF0 is CN's address and has not been verified in this image).
            profile.rayAuxCallbackRva = 0;
            // Nexon shares CN's context + 0x220 decode, but not its sub60 vtable.
            profile.raySceneDecode = RaySceneDecode::CnNexon;
            profile.raySceneSub60VtableRva = 0x3588260;
            return profile;
        }();

        constexpr const RuntimeOffsetProfile& ForProfile(RuntimeProfile profile)
        {
            switch (profile) {
            case RuntimeProfile::Cn: return kCnRuntimeProfile;
            case RuntimeProfile::World155284: return kWorld155284RuntimeProfile;
            case RuntimeProfile::Nexon155284: return kNexon155284RuntimeProfile;
            case RuntimeProfile::World151722: return kWorld151722RuntimeProfile;
            }
            return kCnRuntimeProfile;
        }

        constexpr uint64_t DecodeCameraRoot(const RuntimeOffsetProfile& offsets, uint64_t root)
        {
            switch (offsets.viewMatrixMode) {
            case ViewMatrixMode::DirectChain: return root;
            case ViewMatrixMode::EncryptedChainXorAdd:
                return (root ^ offsets.offset_viewmatrix_xor_key) + offsets.offset_viewmatrix_xor_key2;
            case ViewMatrixMode::EncryptedChainSubXorSub:
                return ((root - offsets.offset_viewmatrix_xor_key) ^ offsets.offset_viewmatrix_xor_key2) -
                    offsets.offset_viewmatrix_xor_key3;
            default:
                return (root + offsets.offset_viewmatrix_xor_key) ^ offsets.offset_viewmatrix_xor_key2;
            }
        }

        constexpr RenderBackend RenderBackendFromDeviceValue(
            const RuntimeOffsetProfile& offsets, uint32_t rawValue) noexcept
        {
            if (offsets.VM_BackendTypeOffset == 0)
                return RenderBackend::Unknown;
            if (offsets.VM_BackendDx11Value != 0 && rawValue == offsets.VM_BackendDx11Value)
                return RenderBackend::DirectX11;
            if (offsets.VM_BackendDx12Value != 0 && rawValue == offsets.VM_BackendDx12Value)
                return RenderBackend::DirectX12;
            return RenderBackend::Unknown;
        }

        constexpr CameraMatrixOffsets CameraOffsetsForBackend(
            const RuntimeOffsetProfile& offsets, RenderBackend backend) noexcept
        {
            if (backend == RenderBackend::DirectX11) {
                if (offsets.VM_ViewMatrix != 0 && offsets.VM_ProjMatrix != 0)
                    return { offsets.VM_ViewMatrix, offsets.VM_ProjMatrix, true };
                return {};
            }
            if (backend == RenderBackend::DirectX12) {
                if (offsets.VM_Dx12ViewMatrix != 0 && offsets.VM_Dx12ProjMatrix != 0)
                    return { offsets.VM_Dx12ViewMatrix, offsets.VM_Dx12ProjMatrix, true };
                return {};
            }
            return {};
        }

        inline std::atomic<RuntimeProfile>& ActiveProfileStorage()
        {
            static std::atomic<RuntimeProfile> profile{ kProductRuntimeProfile };
            return profile;
        }

        struct RenderBackendSnapshot {
            RenderBackend backend = RenderBackend::Unknown;
            uint64_t generation = 1;
        };

        inline std::atomic<uint64_t>& ActiveRenderBackendPackedStorage()
        {
            // Packed [63:2] = generation (starts at 1), [1:0] = RenderBackend (0..2).
            static std::atomic<uint64_t> packed{ (1ULL << 2) | static_cast<uint64_t>(RenderBackend::Unknown) };
            return packed;
        }

        inline RenderBackendSnapshot ActiveRenderBackendSnapshot()
        {
            const uint64_t packed = ActiveRenderBackendPackedStorage().load(std::memory_order_acquire);
            return {
                static_cast<RenderBackend>(packed & 0x3ULL),
                packed >> 2
            };
        }

        inline void SetActiveProfile(RuntimeProfile profile)
        {
            ActiveProfileStorage().store(profile, std::memory_order_release);
        }

        inline RuntimeProfile ActiveProfile()
        {
            return ActiveProfileStorage().load(std::memory_order_acquire);
        }

        inline void SetActiveRenderBackend(RenderBackend backend)
        {
            const uint64_t code = static_cast<uint64_t>(backend) & 0x3ULL;
            auto& storage = ActiveRenderBackendPackedStorage();
            uint64_t current = storage.load(std::memory_order_relaxed);
            uint64_t next = 0;
            do {
                const uint64_t nextGen = (current >> 2) + 1ULL;
                next = (nextGen << 2) | code;
            } while (!storage.compare_exchange_weak(
                current, next, std::memory_order_acq_rel, std::memory_order_relaxed));
        }

        inline RenderBackend ActiveRenderBackend()
        {
            return ActiveRenderBackendSnapshot().backend;
        }

        inline uint64_t ActiveRenderBackendGeneration()
        {
            return ActiveRenderBackendSnapshot().generation;
        }

        inline const RuntimeOffsetProfile& Active()
        {
            return ForProfile(ActiveProfile());
        }

        inline CameraMatrixOffsets ActiveCameraOffsets()
        {
            return CameraOffsetsForBackend(Active(), ActiveRenderBackend());
        }

        inline const char* ActiveProfileName()
        {
            return Active().name;
        }

        inline bool IsCnProfile()
        {
            return ActiveProfile() == RuntimeProfile::Cn;
        }

        inline bool UsesNativeModelGeometry()
        {
            const auto profile = ActiveProfile();
            return profile == RuntimeProfile::Cn ||
                profile == RuntimeProfile::World155284 ||
                profile == RuntimeProfile::Nexon155284;
        }

        inline bool UsesEntityRegistryRecovery()
        {
            const auto profile = ActiveProfile();
            return profile == RuntimeProfile::Cn ||
                profile == RuntimeProfile::World155284 ||
                profile == RuntimeProfile::Nexon155284;
        }

        inline bool UsesProtectedEntityLayout()
        {
            return Active().componentTransform == ComponentTransformMode::Cn155284;
        }

        inline uint32_t TeamRawComparisonKeyFromFlags(uint32_t flags)
        {
            return UsesProtectedEntityLayout()
                ? (flags & Team_CnComparisonMask)
                : (flags & Team_LegacyMask);
        }

        inline uint32_t TeamRelationCodeFromFlags(uint32_t flags)
        {
            return flags & Team_CnRelationMask;
        }

        inline uint32_t TeamComparisonKeyFromFlags(uint32_t flags)
        {
            // The low byte contains relation detail, not the stable team key.
            // Live data shows same-team actors can differ there, so compare
            // only the legacy team bits for active World 151722 / CN 153480.
            return flags & Team_LegacyMask;
        }

        // =========================================================================
        // Legacy / unresolved offsets
        // =========================================================================

        static constexpr auto VisFN        = 0x79E722;  // broken legacy table-walk path
        static constexpr auto Vis_Key      = 0x1AAC46FF0D473EBA; // broken legacy table-walk path
        static constexpr auto DecryptTable_2 = 0x389A700;      // legacy table-walk path; not current DecryptVis

    }
}
