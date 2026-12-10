#pragma once

#include "SimSocketHandle.h"

#ifndef _WIN32

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

// The simulator's own socket code closes descriptors through this name so the
// native Windows build can map it to closesocket().
inline int simCloseSocket(SimSocket fd) { return ::close(fd); }
// A second descriptor for the same connection (see the Windows version).
inline SimSocket simDupSocket(SimSocket fd) { return ::dup(fd); }
// A listening socket's options: a restart may bind a port whose old
// connections are still in TIME_WAIT.
inline void simPrepareListener(SimSocket fd) {
  int yes = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
}
// Handles stay in this process on Windows (see there); nothing to do here.
inline void simSocketNoInherit(SimSocket) {}
// The last socket call's error as text.
inline const char *simSocketError() { return std::strerror(errno); }

#else  // Native Windows (MSYS2 UCRT64): lwip's descriptor-style sockets on Winsock.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
// <windows.h> declares the function Sleep(); firmware code uses Sleep as an
// enumerator name (a Home menu item), so the Windows one is renamed while
// Winsock's headers are read.
#define Sleep SimWindowsSleep
#include <winsock2.h>
#include <ws2tcpip.h>
#undef Sleep

// <windows.h> (pulled in by Winsock) defines macros with ordinary names that
// the firmware uses as enumerators, e.g. SHORT_PWRBTN::IGNORE. Nothing here
// needs them.
#undef IGNORE
#undef ERROR
#undef DELETE
#undef TRANSPARENT
#undef OPAQUE
#undef IN
#undef OUT
#undef OPTIONAL

#include <fcntl.h>
#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <type_traits>

static_assert(std::is_same_v<SimSocket, SOCKET>, "SimSocket must be Winsock SOCKET");

// Winsock needs WSAStartup() before the first socket(); an inline variable
// runs it once per program, before main().
inline const bool simWinsockStarted = [] {
  WSADATA data;
  return WSAStartup(MAKEWORD(2, 2), &data) == 0;
}();

inline int simCloseSocket(SimSocket fd) { return ::closesocket(fd); }

// dup() works on C runtime file descriptors only; a Winsock socket is not one,
// so dup() of it fails and a response written through the copy is lost.
// Winsock duplicates a socket through its protocol info instead. A socket made
// by socket()/accept() must be duplicated with WSA_FLAG_OVERLAPPED, or its
// send/receive timeouts never take effect (a blocked call never times out).
inline SimSocket simDupSocket(SimSocket fd) {
  WSAPROTOCOL_INFOW info;
  if (WSADuplicateSocketW(fd, GetCurrentProcessId(), &info) != 0)
    return kSimInvalidSocket;
  return WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &info, 0,
                    WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
}

// socket() and accept() return inheritable handles, and the woken instance is
// started with handle inheritance (CreateProcessW): an inherited copy of a
// listener would keep its port bound against the new instance.
inline void simSocketNoInherit(SimSocket fd) {
  SetHandleInformation(reinterpret_cast<HANDLE>(fd), HANDLE_FLAG_INHERIT, 0);
}

// Winsock's SO_REUSEADDR lets a second socket bind a port that is already
// listening and take its connections; SO_EXCLUSIVEADDRUSE refuses that, so a
// second simulator on the same ports fails to bind instead of sharing them.
inline void simPrepareListener(SimSocket fd) {
  BOOL yes = TRUE;
  ::setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char *>(&yes),
               static_cast<int>(sizeof(yes)));
  simSocketNoInherit(fd);
}

// Winsock reports errors through WSAGetLastError(), not errno.
inline const char *simSocketError() {
  const int code = WSAGetLastError();
  thread_local char text[256];
  DWORD length = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                                static_cast<DWORD>(code), 0, text, sizeof(text), nullptr);
  while (length > 0 && (text[length - 1] == '\r' || text[length - 1] == '\n' || text[length - 1] == ' '))
    --length;
  if (length > 0)
    std::snprintf(text + length, sizeof(text) - length, " (WSA error %d)", code);
  else
    std::snprintf(text, sizeof(text), "WSA error %d", code);
  return text;
}

// shutdown() directions: Winsock names them SD_*.
#ifndef SHUT_RD
#define SHUT_RD SD_RECEIVE
#endif
#ifndef SHUT_WR
#define SHUT_WR SD_SEND
#endif
#ifndef SHUT_RDWR
#define SHUT_RDWR SD_BOTH
#endif

// lwip/POSIX callers pass byte pointers and size_t lengths; Winsock takes
// char pointers and int lengths. These overloads are exact matches for those
// calls, so they win over the Winsock declarations.
inline ssize_t send(SOCKET fd, const char *data, size_t len, int flags) {
  return ::send(fd, data, static_cast<int>(len), flags);
}
inline ssize_t send(SOCKET fd, const uint8_t *data, size_t len, int flags) {
  return ::send(fd, reinterpret_cast<const char *>(data), static_cast<int>(len), flags);
}
inline ssize_t recv(SOCKET fd, char *data, size_t len, int flags) {
  return ::recv(fd, data, static_cast<int>(len), flags);
}
inline ssize_t recv(SOCKET fd, uint8_t *data, size_t len, int flags) {
  return ::recv(fd, reinterpret_cast<char *>(data), static_cast<int>(len), flags);
}

// Winsock takes SO_RCVTIMEO / SO_SNDTIMEO as a DWORD of milliseconds, POSIX
// as a timeval; every other option keeps its bytes.
inline int setsockopt(SOCKET fd, int level, int name, const void *value, size_t len) {
  if (level == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO) && len == sizeof(timeval)) {
    const auto *tv = static_cast<const timeval *>(value);
    const DWORD ms = static_cast<DWORD>(tv->tv_sec * 1000 + tv->tv_usec / 1000);
    return ::setsockopt(fd, level, name, reinterpret_cast<const char *>(&ms),
                        static_cast<int>(sizeof(ms)));
  }
  return ::setsockopt(fd, level, name, static_cast<const char *>(value), static_cast<int>(len));
}

// The firmware makes its UDP discovery socket non-blocking with fcntl(), as
// lwip allows; only that use is mapped.
#ifndef F_GETFL
#define F_GETFL 3
#endif
#ifndef F_SETFL
#define F_SETFL 4
#endif
#ifndef O_NONBLOCK
#define O_NONBLOCK 0x4000
#endif
inline int fcntl(SOCKET fd, int cmd, int arg = 0) {
  if (cmd == F_GETFL) return 0;
  if (cmd != F_SETFL) return -1;
  u_long nonBlocking = (arg & O_NONBLOCK) ? 1 : 0;
  return ::ioctlsocket(fd, FIONBIO, &nonBlocking) == 0 ? 0 : -1;
}

#endif  // _WIN32
