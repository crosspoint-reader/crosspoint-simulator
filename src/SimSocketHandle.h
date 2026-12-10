#pragma once

#include <cstdint>

// The handle type of the simulator's own socket code. POSIX keeps lwip's int
// descriptors. Winsock hands out SOCKET (UINT_PTR): a valid 64-bit handle is
// not guaranteed to fit in an int, so Windows keeps it whole, and since SOCKET
// is unsigned, validity is a comparison with the invalid sentinel, never < 0.
// The header stays free of <winsock2.h> so NetworkClient.h can use the type;
// lwip/sockets.h checks that it matches SOCKET.
#ifdef _WIN32
using SimSocket = std::uintptr_t;
inline constexpr SimSocket kSimInvalidSocket = ~SimSocket{0};  // INVALID_SOCKET
#else
using SimSocket = int;
inline constexpr SimSocket kSimInvalidSocket = -1;
#endif

inline bool simSocketValid(SimSocket handle) { return handle != kSimInvalidSocket; }
