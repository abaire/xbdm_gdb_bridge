#include "gdb_test_client.h"

#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>

namespace xbdm_gdb_bridge::testing {

GDBTestClient::~GDBTestClient() { Close(); }

bool GDBTestClient::Connect(const IPAddress& address) {
  Close();
  socket_ = socket(PF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (socket_ < 0) {
    return false;
  }

  const auto& addr = address.Address();
  if (connect(socket_, reinterpret_cast<const struct sockaddr*>(&addr),
              sizeof(addr))) {
    Close();
    return false;
  }
  return true;
}

void GDBTestClient::Close() {
  if (socket_ >= 0) {
    shutdown(socket_, SHUT_RDWR);
    close(socket_);
    socket_ = -1;
  }
  buffer_.clear();
}

bool GDBTestClient::Send(const std::string& payload) {
  uint8_t checksum = 0;
  for (auto c : payload) {
    checksum += static_cast<uint8_t>(c);
  }
  char suffix[4];
  snprintf(suffix, sizeof(suffix), "#%02x", checksum);
  return SendRaw("$" + payload + suffix);
}

bool GDBTestClient::SendInterrupt() { return SendRaw("\x03"); }

std::optional<std::string> GDBTestClient::Receive(
    std::chrono::milliseconds timeout) {
  auto deadline = std::chrono::steady_clock::now() + timeout;
  while (true) {
    auto packet = ExtractPacket();
    if (packet) {
      SendRaw("+");
      return packet;
    }

    auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (remaining.count() <= 0 || socket_ < 0) {
      return std::nullopt;
    }

    struct pollfd pfd{socket_, POLLIN, 0};
    int ret = poll(&pfd, 1, static_cast<int>(remaining.count()));
    if (ret <= 0) {
      continue;
    }

    char data[4096];
    auto bytes = recv(socket_, data, sizeof(data), 0);
    if (bytes <= 0) {
      Close();
      return std::nullopt;
    }
    buffer_.append(data, bytes);
  }
}

std::optional<std::string> GDBTestClient::Request(
    const std::string& payload, std::chrono::milliseconds timeout) {
  if (!Send(payload)) {
    return std::nullopt;
  }
  return Receive(timeout);
}

bool GDBTestClient::SendRaw(const std::string& data) {
  if (socket_ < 0) {
    return false;
  }
  auto sent = send(socket_, data.data(), data.size(), 0);
  return sent == static_cast<ssize_t>(data.size());
}

std::optional<std::string> GDBTestClient::ExtractPacket() {
  auto start = buffer_.find('$');
  if (start == std::string::npos) {
    // Only acknowledgements ('+'/'-') precede packets.
    buffer_.clear();
    return std::nullopt;
  }

  auto end = buffer_.find('#', start);
  if (end == std::string::npos || buffer_.size() < end + 3) {
    return std::nullopt;
  }

  auto payload = buffer_.substr(start + 1, end - start - 1);
  buffer_.erase(0, end + 3);
  return payload;
}

}  // namespace xbdm_gdb_bridge::testing
