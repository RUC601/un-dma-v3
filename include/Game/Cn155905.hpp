#pragma once
#include <cstdint>
#include "Game/Cn155284.hpp"

// CN 2.26.0.0.155905N only. Static and read-only live evidence:
// 03_DOWNP/vertifytool/cn155905-20261209. World/Nexon remain independent.
// 155284 transform-family functions are retained after native/live corroboration.
namespace OW::Cn155905 {
inline constexpr uint32_t timestamp = 0x6B07EF7A, imageSize = 0x5ADF000;
inline constexpr uint64_t keyByteA = 0x4AD5635, keyByteB = 0x4AD5B41;
inline constexpr uint64_t entityRoot = 0x4CAC938, entityState = 0x4CAC920;
inline constexpr uint64_t entityLock = 0x53FF660;
inline constexpr uint64_t viewRoot = 0x4C429E8, globalAdmin = 0x4E12E60;
inline constexpr uint64_t mouseScaleX = 0x4ADC79C, mouseScaleY = 0x4ADC7B4;
inline constexpr uint64_t pointerXor = 0xD9B0DF0D8532B5A0ULL;
inline constexpr uint64_t pointerAdd = 0x488A1F0DC13B6040ULL;
inline constexpr uint64_t playerControllerViewDirectionOffset = 0x1230;
inline constexpr uint64_t playerControllerActionOffset = 0x11EC;
}
