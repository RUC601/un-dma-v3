#pragma once

#include <bit>
#include <cstdint>

namespace OW::RegionalLayout {
namespace World155284 {
// World 2.26.0.0.155905 live-verified transforms (sites: D0 0xCAABAF / D4 0xCAB9EF,
// Component 0x54B7B3/0x56CF36/0x54C380, GlobalAdmin 0xBC5691, GameAdmin 0x560411/0x560757).
// Namespace name World155284 is retained for compatibility with existing callers.
constexpr uint64_t DecodeMapParent(uint64_t raw)
{
    return (std::rotr(raw - 0x446D4FED63128147ULL, 2) + 0x6BA8046583799334ULL) ^
           0x564F54C4A3DD78CBULL;
}
constexpr uint64_t DecodeMapOwner(uint64_t raw)
{
    return (raw + 0x0D4050DAEC29B4B5ULL) ^ 0x373BC4B4D8823A9EULL;
}
constexpr uint64_t DecodeMapBuckets(uint64_t raw)
{
    return std::rotr((std::rotr(raw, 3) ^ 0x375A815D77A4967AULL) +
                     0x7BD8AA8882219462ULL, 18) + 0x2FF5905D7DC779D7ULL;
}

constexpr uint64_t DecodeComponent(uint64_t value, uint64_t key, uint8_t byteKey)
{
    value = std::rotr(value ^ byteKey, 26) + 0xA288C32C79A87B10ULL;
    value = (value ^ 0x729A5AFB5127FBD2ULL) + 0x6270E3F6000D067DULL;
    value ^= 0x8253C2D98592ED46ULL;
    return std::rotr(value, 41) ^ key;
}

constexpr uint64_t DecodeGlobalAdmin(uint64_t value)
{
    value = std::rotr(value ^ 0x873E5B50BF92543AULL, 59) + 0x8CE679DAC2F28BB1ULL;
    return std::rotr(value, 63) + 0xB96CF2734801F3FCULL;
}

constexpr uint64_t DecodeGameAdmin(uint64_t value)
{
    value = (std::rotr(value, 11) ^ 0x910394134FD34D57ULL) - 0x52EF226157507EB9ULL;
    return std::rotr(value, 17);
}

// World 2.26.0.0.155905 visibility decryptor (0x6E9B05..0x6E9C04 + helper 0x570780):
// key = *(uint64_t*)(*(uint64_t*)(base + 0x3CF7D98) + 0xC9), byteKey = *(uint8_t*)(base + 0x39C0908).
constexpr uint64_t DecodeVisibility(uint64_t value, uint64_t key, uint8_t byteKey)
{
    value ^= key;
    value += 0x41456CA8ECADA53EULL;
    value -= 0x0B0C86D6B5BA5F91ULL;
    value ^= 0x2C042F3C4868BF34ULL;
    value  = std::rotr(value, 32);
    value  = std::rotr(value, 47); // rol 17
    value ^= byteKey;
    value  = std::rotr(value, 13);
    value += 0x7117D8703F055046ULL;
    value ^= 0x6FDE0E8A26B665C0ULL;
    return value != 0 ? 1ULL : 0ULL;
}

// Known-answer vectors from live World 2.26.0.0.155905 capture (v3-suite-live.json,
// key = 0x9AD279CF8DE11A7E, byteKey = 0x84).
static_assert(DecodeVisibility(0xE69421563D328CD6ULL, 0x9AD279CF8DE11A7EULL, 0x84) == 0ULL);
static_assert(DecodeVisibility(0xE69421564D328CD6ULL, 0x9AD279CF8DE11A7EULL, 0x84) == 1ULL);

// Self-consistent inverse vector for World 2.26.0.0.155905 DecodeGameAdmin (verified live against ClientGame + 0x30).
static_assert(DecodeGameAdmin(0x6E7D7AD8199F7626ULL) == 0x16F9CAD5EC0ULL);
}

namespace Cn155284 {
// CN 155284N: ClientGame + 0x30 holds the level context pointer.
// Encrypt site 0x5603F7, decode site 0x56035C, both verified against the live value.
// Evidence: 03_DOWNP/202611060630/context-source-20261125/.
constexpr uint64_t DecodeGameAdmin(uint64_t value)
{
    value = std::rotr(value - 0x5026DD063BC2B35FULL, 48);
    value ^= 0xE729C3158E263901ULL;
    return std::rotr(value, 21) + 0xF2445640CC14CEF6ULL;
}

// Inverse of DecodeGameAdmin: the site encoder at 0x5603D9..0x5603FA.
constexpr uint64_t EncodeGameAdmin(uint64_t value)
{
    value = std::rotr(value + 0x0DBBA9BF33EB310AULL, 43) ^ 0xE729C3158E263901ULL;
    return std::rotr(value, 16) + 0x5026DD063BC2B35FULL;
}

// Known-answer pairs (live CN 155284N, 2026-11-25): plaintext object -> stored qword.
static_assert(DecodeGameAdmin(0xDE9B5F624DF5AAC6ULL) == 0x16C7A9E0AC0ULL);
static_assert(DecodeGameAdmin(0xDE9B5F4A1283AAC6ULL) == 0x16C1CC37AC0ULL);
static_assert(EncodeGameAdmin(0x16C1CC37AC0ULL) == 0xDE9B5F4A1283AAC6ULL);
// Nexon 155284KB uses the same transform with its own ClientGame global and context
// vtable (live 2026-11-25, base + 0x409B580 -> + 0x30).
static_assert(DecodeGameAdmin(0xDE9B6FDA30251AC6ULL) == 0x1F09DD08E40ULL);

// CN 155284N (0x5526E0) & Nexon 155284KB (0x550D40): levelContext + 0x2E0 -> ServerSystemManager.
constexpr uint64_t DecodeServerSystemManager(uint64_t value)
{
    value = std::rotr(value + 0x5840968A141D2918ULL, 0x2D);
    value ^= 0x9263B41DE467363EULL;
    return value + 0x489BDD5EAEA5619FULL;
}
// Known-answer pair (live CN 155284N, 2026-12-04): [levelContext + 0x2E0] -> ServerSystemManager.
static_assert(DecodeServerSystemManager(0x51E34E16DDF0787FULL) == 0x1CF977FC8C0ULL);
}
}
