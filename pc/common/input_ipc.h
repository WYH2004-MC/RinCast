// Local IPC protocol between RinCast Streamer (unprivileged) and
// rincast-input-service (SYSTEM helper in the active console session).
//
// The streamer sends raw INPUT batches over a message-mode named pipe so clicks
// and keystrokes reach elevated (administrator) windows without elevating the
// streamer itself. If the service isn't installed or running, input_injector.cpp
// falls back to local SendInput.
#pragma once

#include <cstdint>

namespace rcin {

inline constexpr wchar_t kServiceName[] = L"RinCastInputService";
inline constexpr wchar_t kServiceDisplayName[] = L"RinCast Input Service";
inline constexpr wchar_t kServiceDescription[] =
    L"Injects headset mouse and keyboard input into elevated Windows apps for RinCast Streamer.";
inline constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\RinCastInput.v1";

inline constexpr uint32_t kMagic = 0x4E494352;  // 'RCIN'
inline constexpr uint32_t kVersion = 1;
inline constexpr uint32_t kMaxInputsPerPacket = 64;

struct PacketHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t count;      // number of INPUT structs immediately following (1..kMaxInputsPerPacket)
    uint32_t inputSize;  // sizeof(INPUT), checked by the helper
};

}  // namespace rcin
