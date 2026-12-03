#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

namespace OW::MapData {
// Complete 0x09F map catalogue generated from Overwatch CASC 154905
// (02_RESEARCH/map-geometry-20261130/track1-casc-owlib/batch/manifest.json).
// Covers all 322 map IDs (112 playable combat/arena/workshop/PVE maps + 210 menu/backdrop/placeholder IDs).
inline constexpr uint64_t singletonIndex = 0x30;
inline constexpr uint64_t idOffset = 0x18;
inline constexpr uint64_t resourceType = 0x0800000000000000ULL;

struct CatalogEntry {
    uint32_t index;
    const char* name;
    bool playableGeometry;
};

inline constexpr std::array<CatalogEntry, 322> kCatalog{{
    {0x005Bu, "Temple of Anubis", true},
    {0x00D4u, "King's Row", true},
    {0x0165u, "Hanamura", true},
    {0x0184u, "Watchpoint Gibraltar", true},
    {0x01D4u, "Numbani", true},
    {0x01DBu, "Volskaya Industries", true},
    {0x02AFu, "Hollywood", true},
    {0x02C3u, "Dorado", true},
    {0x04B7u, "Nepal", true},
    {0x05BBu, "Route 66", true},
    {0x0661u, "Tutorial", true},
    {0x0662u, "Lijiang Tower", true},
    {0x066Du, "Ilios", true},
    {0x0688u, "Practice Range", true},
    {0x068Du, "Eichenwalde", true},
    {0x069Eu, "Oasis", true},
    {0x06ABu, "Hollywood (Halloween)", true},
    {0x06B1u, "King's Row (Winter)", true},
    {0x06B3u, "Estadio das Ras", true},
    {0x06B5u, "Hanamura (Winter)", true},
    {0x06B7u, "Lijiang Tower (Lunar)", true},
    {0x06C7u, "VPP Green Room", false},
    {0x06C9u, "Junkenstein's Revenge", true},
    {0x06D1u, "Ecopoint: Antarctica", true},
    {0x06D3u, "Horizon Lunar Colony", true},
    {0x0705u, "Necropolis", true},
    {0x070Cu, "Black Forest", true},
    {0x070Du, "Ecopoint: Antarctica (Winter)", true},
    {0x0710u, "Menu/Busan (Lunar)", false},
    {0x0711u, "Lijiang Garden (Lunar New Year)", true},
    {0x0712u, "Lijiang Night Market (Lunar New Year)", true},
    {0x0717u, "Nepal Sanctum", true},
    {0x071Au, "Lijiang Control Center (Lunar New Year)", true},
    {0x071Cu, "Castillo", true},
    {0x0736u, "Nepal Village", true},
    {0x0738u, "Nepal Shrine", true},
    {0x073Au, "Ilios Well", true},
    {0x073Du, "Ilios Lighthouse", true},
    {0x073Eu, "Ilios Ruins", true},
    {0x0744u, "Lijiang Control Center", true},
    {0x0745u, "Lijiang Garden", true},
    {0x0746u, "Lijiang Night Market", true},
    {0x074Au, "Oasis City Center", true},
    {0x074Cu, "Oasis Gardens", true},
    {0x074Du, "Oasis University", true},
    {0x0756u, "Junkertown", true},
    {0x075Eu, "Blizzard World", true},
    {0x07A1u, "Ayutthaya", true},
    {0x07A4u, "Chateau Guillard", true},
    {0x07E2u, "Busan", true},
    {0x07F4u, "Eichenwalde (Halloween)", true},
    {0x07F7u, "Black Forest (Winter)", true},
    {0x07FDu, "Nepal Village (Winter)", true},
    {0x0807u, "Menu/BattlePass", false},
    {0x0827u, "Circuit Royal", true},
    {0x0836u, "Chateau Guillard (Halloween)", true},
    {0x0862u, "Menu/OWL", false},
    {0x0864u, "Menu/OWL", false},
    {0x0871u, "Rialto", true},
    {0x0890u, "Petra", true},
    {0x0891u, "Paris", true},
    {0x092Du, "Title Screen", false},
    {0x0938u, "Paraiso", true},
    {0x0A44u, "Havana", true},
    {0x0A5Bu, "Blizzard World (Winter)", true},
    {0x0A7Au, "Busan Sanctuary (Lunar New Year)", true},
    {0x0A86u, "Busan Downtown (Lunar New Year)", true},
    {0x0AEBu, "New Queen Street", true},
    {0x0AFCu, "Rio De Janeiro", true},
    {0x0B34u, "Colosseo", true},
    {0x0B4Cu, "Midtown", true},
    {0x0B6Bu, "Menu/Cupid Hanzo", false},
    {0x0BC0u, "Toronto", true},
    {0x0BCEu, "Menu/Summer Games Beach", false},
    {0x0BD6u, "Gothenburg", true},
    {0x0C40u, "Workshop Island", true},
    {0x0C44u, "Workshop Expanse", true},
    {0x0C48u, "Workshop Chamber", true},
    {0x0C4Au, "Title Screen", false},
    {0x0C85u, "Shambali Monastery", true},
    {0x0CD0u, "Workshop Expanse (Night)", true},
    {0x0CD1u, "Workshop Island (Night)", true},
    {0x0CD3u, "Kanezaka", true},
    {0x0CD7u, "Malevento", true},
    {0x0CDCu, "Busan Stadium", true},
    {0x0CEBu, "Sydney Harbour Arena", true},
    {0x0CF2u, "Antarctic Peninsula", true},
    {0x0D3Eu, "Suravasa", true},
    {0x0D4Cu, "Workshop Green Screen", false},
    {0x0D53u, "Esperanca", true},
    {0x0D77u, "Menu/Kings Row (Winter) (2020)", false},
    {0x0DADu, "Menu/Lijang (Lunar) (2023)", false},
    {0x0E13u, "New Junk City", true},
    {0x0E77u, "Title Screen", false},
    {0x0EB2u, "Runasapi", true},
    {0x0EC0u, "Samoa", true},
    {0x0EF0u, "Menu/Hero Gallery", false},
    {0x0EFBu, "Title Screen", false},
    {0x0F35u, "Aatlis", true},
    {0x1018u, "Underworld", true},
    {0x102Cu, "NEON JUNCTION", true},
    {0x10D6u, "Antarctic Peninsula (PVE)", true},
    {0x1128u, "Sanctuary", true},
    {0x1157u, "Hanaoka", true},
    {0x1160u, "Throne of Anubis", true},
    {0x11ADu, "Menu/Winter Wonderland (Blizzard World Art)", false},
    {0x1202u, "Title Screen", false},
    {0x120Eu, "Watchpoint: Gibraltar (Talon)", true},
    {0x1216u, "Menu/Mythic Shop", false},
    {0x1257u, "Thames District", true},
    {0x125Au, "Gogadoro", true},
    {0x125Eu, "Place Lacroix", true},
    {0x1260u, "Redwood Dam", true},
    {0x1271u, "Powder Keg Mine", true},
    {0x1274u, "Serenza", true},
    {0x127Bu, "Ilios - Ruins", true},
    {0x127Fu, "Oasis - Gardens", true},
    {0x1289u, "Menu/Ana Midnight Sun Mythic Weapon", false},
    {0x12AAu, "Arena Victoriae", true},
    {0x12B0u, "Esperanca (Stadium)", true},
    {0x12B5u, "Throne of Anubis (Stadium)", true},
    {0x12B6u, "Hanaoka (Stadium)", true},
    {0x12B7u, "Colosseo (Stadium)", true},
    {0x12F1u, "Nepal - Shrine", true},
    {0x1318u, "Title Screen", false},
    {0x1355u, "Samoa (Stadium)", true},
    {0x1375u, "Wuxing University - Water College", true},
    {0x1378u, "Menu/S17 Mythics Art", false},
    {0x1379u, "Menu/GI Joe Collab Art", false},
    {0x1388u, "Busan - Sanctuary", true},
    {0x1389u, "Menu/Nerf Collab Art", false},
    {0x138Au, "Title Screen", false},
    {0x139Du, "Menu/Wuyang Art", false},
    {0x139Fu, "Menu/S18 Mythics 3D", false},
    {0x13A2u, "Menu/S18 Mythics Art", false},
    {0x13AAu, "Title Screen", false},
    {0x13ACu, "Menu/Persona Collab Art", false},
    {0x13ADu, "Menu/Anniversary Art", false},
    {0x13B2u, "Title Screen", false},
    {0x13B3u, "Title Screen", false},
    {0x13B7u, "Menu/S19 Mythics 3D", false},
    {0x13BAu, "Grimsvotn", true},
    {0x13C2u, "Menu/S19 One Punch Man Art", false},
    {0x13C4u, "Menu/S19 Stadium Art", false},
    {0x13C5u, "Menu/S19 Halloween Art", false},
    {0x13C9u, "Title Screen", false},
    {0x13CAu, "Menu/S19 OWCS Art", false},
    {0x13DCu, "Menu/Junkrat Mythic 3D", false},
    {0x13E9u, "Menu/Vendetta 3D", false},
    {0x13EFu, "Heroes Never Die", false},
    {0x13F0u, "Menu/S20 Christmas Art", false},
    {0x13F1u, "Menu/S20 Mythics 3D", false},
    {0x13F8u, "COMPETITIVE 2026", false},
    {0x1407u, "Menu/Doomfist Mythic 3D", false},
    {0x1436u, "Title Screen", false},
    {0x144Bu, "Lijiang Tower - Night Market", true},
    {0x1451u, "Unlock Devourer Genji!", false},
    {0x1459u, "Conquest", false},
    {0x145Au, "Hello Kitty and Friends", false},
    {0x145Bu, "New Lore Drop", false},
    {0x145Cu, "NARAKA: BLADEPOINT", false},
    {0x146Du, "Mythic Shop", false},
    {0x14B7u, "New Lore Drop", false},
    {0x14BAu, "New Lore Drop", false},
    {0x14BEu, "New Lore Drop", false},
    {0x14BFu, "Conquest", false},
    {0x14C0u, "Conquest", false},
    {0x14C3u, "Conquest", false},
    {0x1539u, "Mythic Shop", false},
    {0x153Du, "Conquest", false},
    {0x1542u, "Stadium", true},
    {0x154Bu, "Webview Test Lobby", false},
    {0x154Cu, "Project YoRHa", false},
    {0x154Du, "ON SALE", false},
    {0x154Eu, "Maximilien's Vault", false},
    {0x154Fu, "Mythic Shop", false},
    {0x1550u, "VICTORY FOR OVERWATCH", false},
    {0x1568u, "OWCS 2026", false},
    {0x156Bu, "Junkrat's Loot Hunt", false},
    {0x156Fu, "Underwatch", false},
    {0x1574u, "Competitive Drives", false},
    {0x1583u, "New Lore Drop", false},
    {0x1584u, "VICTORY FOR TALON", false},
    {0x1585u, "New Lore Drop", false},
    {0x158Bu, "New Shop Bundle", false},
    {0x158Cu, "New Shop Bundle", false},
    {0x158Eu, "Le Sserafim", false},
    {0x158Fu, "Mythic Shop", false},
    {0x1590u, "Hatred's Reckoning", false},
    {0x1591u, "Operation: Grand Mesa", false},
    {0x1593u, "New Shop Bundle", false},
    {0x1596u, "Oasis - University", true},
    {0x1597u, "New Lore Drop", false},
    {0x159Cu, "Enter the Void", false},
    {0x15A0u, "Exclusive Rewards", false},
    {0x15A1u, "4v4 Evolved", false},
    {0x15A9u, "New Lore Drop", false},
    {0x15B1u, "White Rabbit", false},
    {0x15B2u, "Just for You", false},
    {0x15B3u, "New Lore Drop", false},
    {0x15B4u, "Celebrate Anniversary", false},
    {0x15B5u, "Mythic Shop", false},
    {0x15BFu, "Junkrat's Loot Hunt", false},
    {0x15C8u, "OWWC is Here!", false},
    {0x15CCu, "What If", false},
    {0x15CDu, "Loverwatch", false},
    {0x15CEu, "Elysian Keeper", false},
    {0x15D0u, "New Lore Drop", false},
    {0x15D1u, "Apocalypse", false},
    {0x15D2u, "Competitive Drives", false},
    {0x15D3u, "New Lore Drop", false},
    {0x15D4u, "Junkrat's Loot Hunt", false},
    {0x15D7u, "Celebrate Anniversary", false},
    {0x15DAu, "Celebrate Anniversary", false},
    {0x15DEu, "[PH] BACKGROUND TEST MAP 1", false},
    {0x15DFu, "[PH] BACKGROUND TEST MAP 2", false},
    {0x15E4u, "Successors", false},
    {0x15E7u, "YOASOBI", false},
    {0x15E8u, "Mythic Shop", false},
    {0x15EDu, "Excavation Initiative", false},
    {0x15EEu, "Community Crafted", false},
    {0x15EFu, "Junkrat's Loot Hunt", false},
    {0x15F2u, "Exclusive Rewards", false},
    {0x15F3u, "New Shop Bundle", false},
    {0x15F4u, "New Shop Bundle", false},
    {0x15F5u, "BlizzCon Bundle", false},
    {0x15F6u, "Anima Strike", false},
    {0x15FAu, "Ultra Skins", false},
    {0x15FDu, "Anima Strike", false},
    {0x15FFu, "Anima Strike", false},
    {0x1603u, "Competitive Drives", false},
    {0x1610u, "Junkrat's Loot Hunt", false},
    {0x1611u, "Quick Play Hacked", false},
    {0x1612u, "Mythic Shop", false},
    {0x1613u, "New Shop Bundle", false},
    {0x1614u, "Paths We Choose", false},
    {0x1617u, "Support OWCS", false},
    {0x1618u, "New Shop Bundle", false},
    {0x161Au, "Ambush", false},
    {0x161Du, "Quick Play Hacked", false},
    {0x161Fu, "Growing Pains", false},
    {0x1621u, "Midseason Championship is here!", false},
    {0x1625u, "Title Screen", false},
    {0x1627u, "New Shop Bundle", false},
    {0x1629u, "My MEKA Mania", false},
    {0x162Bu, "New Shop Bundle", false},
    {0x162Cu, "New Shop Bundle", false},
    {0x162Du, "Shop Bundle", false},
    {0x162Eu, "Shop Bundle", false},
    {0x162Fu, "World Cup Cheer Rally", false},
    {0x1630u, "Left Behind", false},
    {0x164Cu, "Team Drives", false},
    {0x164Du, "MAP UPDATES", false},
    {0x164Eu, "Competitive Updates", false},
    {0x164Fu, "D.Mon wins!", false},
    {0x1650u, "New Shop Bundle", false},
    {0x1651u, "OWWC is Here!", false},
    {0x1658u, "Title Screen", false},
    {0x1659u, "Mythic Shop", false},
    {0x165Eu, "Junkrat's Loot Hunt", false},
    {0x165Fu, "Junkrat's Loot Hunt", false},
    {0x1660u, "Junkrat's Loot Hunt", false},
    {0x1661u, "Crucible", false},
    {0x1662u, "D.Va wins!", false},
    {0x1663u, "Casino wins!", false},
    {0x1664u, "King wins!", false},
    {0x1665u, "Overlord wins!", false},
    {0x1668u, "Battle Pass Revamp", false},
    {0x166Au, "New Shop Bundle", false},
    {0x166Eu, "Congratulations AMER!", false},
    {0x166Fu, "Congratulations ASIA!", false},
    {0x1670u, "Congratulations EMEA!", false},
    {0x1671u, "CHAMPIONS", false},
    {0x1672u, "CHAMPIONS", false},
    {0x1673u, "CHAMPIONS", false},
    {0x1674u, "CHAMPIONS", false},
    {0x1675u, "CHAMPIONS", false},
    {0x1676u, "CHAMPIONS", false},
    {0x1677u, "CHAMPIONS", false},
    {0x1678u, "CHAMPIONS", false},
    {0x1679u, "BlizzCon 2026 Bundle", false},
    {0x167Au, "Breakout", false},
    {0x167Bu, "Cost of Life", false},
    {0x167Cu, "Mythic Shop", false},
    {0x167Du, "New Shop Bundle", false},
    {0x167Eu, "Competitive Drives", false},
    {0x1680u, "LE SSERAFIM", false},
    {0x1681u, "BlizzCon Mythic Gift", false},
    {0x1682u, "Shop Bundle", false},
    {0x1683u, "BlizzCon Mythic Gift", false},
    {0x168Bu, "Breakout", false},
    {0x16A5u, "Team Drives", false},
    {0x16A6u, "Hero Reworks", false},
    {0x16ACu, "Grimsvotn (Menu)", false},
    {0x16AEu, "Battle Pass", false},
    {0x16B2u, "Shop Bundle", false},
    {0x16B3u, "Shop Bundle", false},
    {0x16B5u, "Shadow Monarch", false},
    {0x16BEu, "Mystery Madness", false},
    {0x16C0u, "Mystery Madness", false},
    {0x16C1u, "Mystery Madness", false},
    {0x16C2u, "Mystery Madness", false},
    {0x16CFu, "Shop Bundle", false},
    {0x16D1u, "Mythic Shop", false},
    {0x16D3u, "Junkrat's Loot Hunt", false},
    {0x16D7u, "EVE Protocol", false},
    {0x16D8u, "Excavation Initiative", false},
    {0x16DEu, "Unvaulted Passes", false},
    {0x16E0u, "Shop", false},
    {0x16E1u, "Shop Bundle", false},
    {0x16E2u, "Shop Bundle", false},
    {0x16E3u, "Shop Bundle", false},
    {0x16E5u, "All That Follows", false},
    {0x16E6u, "Drives", false},
    {0x16E7u, "OWCS World Finals", false},
    {0x16E8u, "No Easy Answers", false},
    {0x16E9u, "Mythic Shop", false},
    {0x16EAu, "Taking Reign Pass", false},
    {0x16ECu, "Terms of Justice", false},
    {0x16EDu, "Sale!", false},
    {0x16EEu, "IT ALL STARTS NOW", false},
    {0x1704u, "OWCS World Finals", false},
}};

constexpr bool ValidId(uint64_t id) {
    return (id & ~0xFFFFFFULL) == resourceType && (id & 0xFFFFFFULL) != 0;
}

constexpr const CatalogEntry* FindCatalogEntry(uint64_t id) {
    if (!ValidId(id)) return nullptr;
    const uint32_t target = static_cast<uint32_t>(id & 0xFFFFFFULL);
    size_t lo = 0;
    size_t hi = kCatalog.size();
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (kCatalog[mid].index < target) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo < kCatalog.size() && kCatalog[lo].index == target) {
        return &kCatalog[lo];
    }
    return nullptr;
}

constexpr const char* FindName(uint64_t id) {
    const CatalogEntry* entry = FindCatalogEntry(id);
    return entry ? entry->name : nullptr;
}

constexpr bool IsPlayableGeometry(uint64_t id) {
    const CatalogEntry* entry = FindCatalogEntry(id);
    return entry ? entry->playableGeometry : false;
}

inline std::string DisplayName(uint64_t id) {
    if (!ValidId(id)) return "--";
    if (const char* name = FindName(id)) return name;
    char text[32]{};
    std::snprintf(text, sizeof(text), "Unknown (0x%06X)", unsigned(id & 0xFFFFFFULL));
    return text;
}

struct Snapshot {
    uint64_t id = 0;
    uint64_t connection = 0;
    uint64_t scene = 0;
    uint64_t sampledAtMs = 0;

    bool Fresh(uint64_t now, uint64_t expectedConnection, uint64_t expectedScene) const {
        return ValidId(id) && sampledAtMs != 0 && now >= sampledAtMs &&
            now - sampledAtMs <= 1500 && connection == expectedConnection && scene == expectedScene;
    }
};

constexpr bool UserPointer(uint64_t value) {
    return value >= 0x10000 && value < 0x800000000000ULL && (value & 7) == 0;
}

// Re-read the owner, encrypted table, slot and ID so a map load cannot mix generations.
template <typename Read, typename Decode>
bool TryRead(Read&& read, Decode&& decode, uint64_t module, uint64_t adminRva, uint64_t& id) {
    id = 0;
    if (!UserPointer(module) || !adminRva) return false;
    uint64_t admin = 0, encrypted = 0, record = 0, candidate = 0;
    if (!read(module + adminRva, &admin, sizeof(admin)) || !UserPointer(admin) ||
        !read(admin + 0x160, &encrypted, sizeof(encrypted)) || !encrypted) return false;
    const uint64_t table = decode(encrypted);
    if (!UserPointer(table) || !read(table + singletonIndex * 8, &record, sizeof(record)) ||
        !UserPointer(record) || !read(record + idOffset, &candidate, sizeof(candidate)) ||
        !ValidId(candidate)) return false;
    uint64_t adminAgain = 0, encryptedAgain = 0, recordAgain = 0, idAgain = 0;
    if (!read(module + adminRva, &adminAgain, sizeof(adminAgain)) || adminAgain != admin ||
        !read(admin + 0x160, &encryptedAgain, sizeof(encryptedAgain)) || encryptedAgain != encrypted ||
        !read(table + singletonIndex * 8, &recordAgain, sizeof(recordAgain)) || recordAgain != record ||
        !read(record + idOffset, &idAgain, sizeof(idAgain)) || idAgain != candidate) return false;
    id = candidate;
    return true;
}
}
