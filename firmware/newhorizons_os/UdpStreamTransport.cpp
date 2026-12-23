#include "UdpStreamTransport.h"

#include <lwip/sockets.h>

#include "FindMeClient.h"

namespace nhos {

namespace {

// WiFiUDP keeps its socket private: find it by the port it is bound to.
int boundUdpSocket(uint16_t port) {
  for (int fd = LWIP_SOCKET_OFFSET; fd < LWIP_SOCKET_OFFSET + CONFIG_LWIP_MAX_SOCKETS; ++fd) {
    int type = 0;
    socklen_t len = sizeof(type);
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) != 0 || type != SOCK_DGRAM) {
      continue;
    }
    sockaddr_in addr = {};
    len = sizeof(addr);
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0 && addr.sin_family == AF_INET &&
        ntohs(addr.sin_port) == port) {
      return fd;
    }
  }
  return -1;
}

}  // namespace

void UdpStreamTransport::begin() {
  // A failed bind still sends (beginPacket() opens a socket), as before.
  socket_ = udp_.begin(kUdpStreamPort) != 0 ? boundUdpSocket(kUdpStreamPort) : -1;
  started_ = true;
}

void UdpStreamTransport::stop() {
  socket_ = -1;
  udp_.stop();
  started_ = false;
}

void UdpStreamTransport::attach(FindMeClient& findme) { findme_ = &findme; }

bool UdpStreamTransport::ready() const {
  return started_ && findme_->hasGateway() && !findme_->streamHost().isEmpty();
}

bool UdpStreamTransport::sendFrame(const uint8_t* data, size_t len) {
  if (!ready()) {
    return false;
  }
  const String& host = findme_->streamHost();
  // The whole frame in one sendto(), so a frame above the MTU (raw ADC on a
  // large matrix) leaves as one datagram in IP fragments. WiFiUDP::write()
  // sends what it has at 1460 bytes and starts a new datagram, and the relay
  // then gets two broken packets.
  sockaddr_in to = {};
  if (socket_ >= 0 && inet_aton(host.c_str(), &to.sin_addr) != 0) {
    to.sin_family = AF_INET;
    to.sin_port = htons(findme_->streamPort());
    return sendto(socket_, data, len, 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) ==
           static_cast<ssize_t>(len);
  }
  udp_.beginPacket(host.c_str(), findme_->streamPort());
  udp_.write(data, len);
  return udp_.endPacket() == 1;
}

}  // namespace nhos
