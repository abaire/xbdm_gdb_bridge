#include "tcp_socket_base.h"

#include <sys/socket.h>
#include <unistd.h>

void TCPSocketBase::SetConnection(int sock, const IPAddress& address) {
  const std::lock_guard lock(socket_lock_);
  socket_ = sock;
  address_ = address;
}

void TCPSocketBase::Close() {
  const std::lock_guard lock(socket_lock_);
  is_shutdown_ = true;
  if (socket_ >= 0) {
    shutdown(socket_, SHUT_RDWR);
    DeferClose(socket_);
    socket_ = -1;
  }
  SignalingBase::Close();
}
