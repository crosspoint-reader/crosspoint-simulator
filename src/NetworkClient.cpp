#include "NetworkClient.h"

#include <lwip/sockets.h>
#ifndef _WIN32
#include <netdb.h>
#include <sys/socket.h>
#endif
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

#include "Stream.h"

struct NetworkClient::Impl {
  explicit Impl(SimSocket socketFd) : fd(socketFd) {}
  ~Impl() {
    if (simSocketValid(fd))
      simCloseSocket(fd);
  }

  SimSocket fd = kSimInvalidSocket;
};

NetworkClient::NetworkClient(SimSocket fd) : impl_(std::make_shared<Impl>(fd)) {}

int NetworkClient::connect(const char *host, uint16_t port) {
  if (!host || host[0] == '\0')
    return 0;

  char service[8] = {};
  snprintf(service, sizeof(service), "%u", static_cast<unsigned>(port));

  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;

  addrinfo *results = nullptr;
  if (getaddrinfo(host, service, &hints, &results) != 0)
    return 0;

  SimSocket fd = kSimInvalidSocket;
  for (addrinfo *addr = results; addr != nullptr; addr = addr->ai_next) {
    fd = ::socket(addr->ai_family, addr->ai_socktype, addr->ai_protocol);
    if (!simSocketValid(fd))
      continue;
    if (::connect(fd, addr->ai_addr, addr->ai_addrlen) == 0)
      break;
    simCloseSocket(fd);
    fd = kSimInvalidSocket;
  }
  freeaddrinfo(results);

  if (!simSocketValid(fd))
    return 0;

  stop();
  impl_ = std::make_shared<Impl>(fd);
  return 1;
}

size_t NetworkClient::write(const uint8_t *buf, size_t size) {
  if (!buf || size == 0)
    return 0;
  if (!impl_)
    return 0;
  if (!simSocketValid(impl_->fd))
    return 0;

  size_t writtenTotal = 0;
#ifdef MSG_NOSIGNAL
  constexpr int sendFlags = MSG_NOSIGNAL;
#else
  constexpr int sendFlags = 0;
#endif
  while (writtenTotal < size) {
    const ssize_t written =
        ::send(impl_->fd, buf + writtenTotal, size - writtenTotal, sendFlags);
    if (written <= 0)
      break;
    writtenTotal += static_cast<size_t>(written);
  }
  return writtenTotal;
}

size_t NetworkClient::write(Stream &stream) {
  uint8_t buffer[4096];
  size_t total = 0;
  while (stream.available() > 0) {
    size_t count = 0;
    while (count < sizeof(buffer) && stream.available() > 0) {
      const int value = stream.read();
      if (value < 0)
        break;
      buffer[count++] = static_cast<uint8_t>(value);
    }
    if (count == 0)
      break;
    const size_t written = write(buffer, count);
    total += written;
    if (written != count)
      break;
  }
  return total;
}

void NetworkClient::stop() {
  if (impl_ && simSocketValid(impl_->fd)) {
    simCloseSocket(impl_->fd);
    impl_->fd = kSimInvalidSocket;
  }
}

uint8_t NetworkClient::connected() { return (impl_ && simSocketValid(impl_->fd)) ? 1 : 0; }
