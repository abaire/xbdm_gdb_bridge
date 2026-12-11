#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <boost/test/unit_test.hpp>
#include <cerrno>
#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <thread>

#include "net/select_thread.h"
#include "net/task_connection.h"
#include "net/tcp_connection.h"
#include "net/tcp_server.h"

namespace {

constexpr auto kWaitTimeout = std::chrono::seconds(5);

struct SocketPair {
  SocketPair() {
    BOOST_REQUIRE_EQUAL(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  }
  ~SocketPair() {
    for (int fd : fds) {
      if (fd >= 0) {
        close(fd);
      }
    }
  }

  //! Takes ownership of the local end, which will be closed by a connection.
  int TakeLocal() {
    int ret = fds[0];
    fds[0] = -1;
    return ret;
  }

  void ClosePeer() {
    close(fds[1]);
    fds[1] = -1;
  }

  //! Reads from the peer until EOF.
  std::string ReadPeerUntilEOF() const {
    std::string ret;
    char buffer[256];
    ssize_t bytes;
    while (true) {
      bytes = read(fds[1], buffer, sizeof(buffer));
      if (bytes > 0) {
        ret.append(buffer, bytes);
      } else if (bytes < 0 && errno == EINTR) {
        continue;
      } else {
        return ret;
      }
    }
  }

  int fds[2]{-1, -1};
};

struct SelectThreadFixture {
  SelectThreadFixture() { select_thread.Start(); }
  ~SelectThreadFixture() { select_thread.Stop(); }

  SelectThread select_thread{"TestSelectThread"};
};

}  // namespace

BOOST_FIXTURE_TEST_SUITE(select_thread_suite, SelectThreadFixture)

BOOST_AUTO_TEST_CASE(close_callback_invoked_on_local_close_and_released) {
  SocketPair sockets;
  auto conn = std::make_shared<TCPConnection>("conn", sockets.TakeLocal());

  std::promise<void> called;
  auto token = std::make_shared<int>(0);
  std::weak_ptr<int> weak_token = token;
  select_thread.AddConnection(
      conn, [&called, token = std::move(token)]() { called.set_value(); });

  conn->Close();

  BOOST_REQUIRE(called.get_future().wait_for(kWaitTimeout) ==
                std::future_status::ready);
  select_thread.AwaitQuiescence();

  // Neither the callback (and its captures) nor the connection may be retained
  // by the SelectThread once the connection has been removed.
  BOOST_TEST(weak_token.expired());
  BOOST_TEST(conn.use_count() == 1);
}

BOOST_AUTO_TEST_CASE(close_callback_invoked_on_remote_close) {
  SocketPair sockets;
  auto conn = std::make_shared<TCPConnection>("conn", sockets.TakeLocal());

  std::promise<void> called;
  select_thread.AddConnection(conn, [&called]() { called.set_value(); });

  sockets.ClosePeer();

  BOOST_REQUIRE(called.get_future().wait_for(kWaitTimeout) ==
                std::future_status::ready);
  BOOST_TEST(conn->IsShutdown());
}

BOOST_AUTO_TEST_CASE(flush_and_close_delivers_pending_data) {
  // Repeated to exercise FlushAndClose() racing with the SelectThread's
  // Select()/DoSend(), which take socket_lock_ before write_lock_.
  for (int i = 0; i < 200; ++i) {
    SocketPair sockets;
    auto conn = std::make_shared<TCPConnection>("conn", sockets.TakeLocal());

    std::promise<void> called;
    select_thread.AddConnection(conn, [&called]() { called.set_value(); });

    std::string expected;
    for (int j = 0; j < 8; ++j) {
      std::string chunk = "chunk" + std::to_string(j) + ";";
      conn->Send(chunk);
      expected += chunk;
    }
    conn->FlushAndClose();

    BOOST_REQUIRE(called.get_future().wait_for(kWaitTimeout) ==
                  std::future_status::ready);
    BOOST_TEST(sockets.ReadPeerUntilEOF() == expected);
  }
}

BOOST_AUTO_TEST_CASE(flush_and_close_without_pending_data_closes) {
  SocketPair sockets;
  auto conn = std::make_shared<TCPConnection>("conn", sockets.TakeLocal());

  std::promise<void> called;
  select_thread.AddConnection(conn, [&called]() { called.set_value(); });

  conn->FlushAndClose();

  BOOST_REQUIRE(called.get_future().wait_for(kWaitTimeout) ==
                std::future_status::ready);
  BOOST_TEST(sockets.ReadPeerUntilEOF().empty());
}

BOOST_AUTO_TEST_CASE(flush_and_close_unconnected_with_pending_data_closes) {
  auto conn = std::make_shared<TCPConnection>("conn");

  std::promise<void> called;
  select_thread.AddConnection(conn, [&called]() { called.set_value(); });

  conn->Send(std::string("never sent"));
  conn->FlushAndClose();

  BOOST_TEST(conn->IsShutdown());
  BOOST_REQUIRE(called.get_future().wait_for(kWaitTimeout) ==
                std::future_status::ready);
}

BOOST_AUTO_TEST_CASE(closed_task_connection_is_removed) {
  auto task_connection = std::make_shared<TaskConnection>("tasks");

  std::promise<void> called;
  select_thread.AddConnection(task_connection,
                              [&called]() { called.set_value(); });
  select_thread.AwaitQuiescence();

  task_connection->Close();
  BOOST_TEST(task_connection->IsShutdown());

  BOOST_REQUIRE(called.get_future().wait_for(kWaitTimeout) ==
                std::future_status::ready);
}

BOOST_AUTO_TEST_CASE(closed_server_releases_port_once_removed) {
  class Server : public TCPServer {
   public:
    using TCPServer::TCPServer;

   protected:
    void OnAccepted(int sock, IPAddress&) override { close(sock); }
  };

  auto server = std::make_shared<Server>("server");
  std::promise<void> removed;
  select_thread.AddConnection(server, [&removed]() { removed.set_value(); });
  BOOST_REQUIRE(server->Listen(IPAddress("127.0.0.1:0")));
  IPAddress bound_address = server->Address();

  server->Close();
  BOOST_REQUIRE(removed.get_future().wait_for(kWaitTimeout) ==
                std::future_status::ready);

  auto replacement = std::make_shared<Server>("replacement");
  select_thread.AddConnection(replacement);
  BOOST_TEST(replacement->Listen(bound_address));
  replacement->Close();
}

BOOST_AUTO_TEST_CASE(failed_listen_removes_server) {
  class Server : public TCPServer {
   public:
    using TCPServer::TCPServer;

   protected:
    void OnAccepted(int sock, IPAddress&) override { close(sock); }
  };

  auto server = std::make_shared<Server>("server");
  std::promise<void> removed;
  select_thread.AddConnection(server, [&removed]() { removed.set_value(); });

  // 192.0.2.0/24 (TEST-NET-1) is never a local address, so bind() fails.
  BOOST_REQUIRE(!server->Listen(IPAddress("192.0.2.1:7310")));
  BOOST_TEST(server->IsShutdown());
  BOOST_REQUIRE(removed.get_future().wait_for(kWaitTimeout) ==
                std::future_status::ready);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_CASE(signaling_never_blocks_when_wake_pipe_is_full) {
  // Far more signals than a pipe buffer can hold, with no SelectThread
  // draining them. A blocking write end would hang here.
  TaskConnection task_connection("tasks");
  for (int i = 0; i < 256 * 1024; ++i) {
    task_connection.SignalProcessingNeeded();
  }
}

BOOST_AUTO_TEST_CASE(destroying_connected_socket_closes_descriptor) {
  SocketPair sockets;
  int fd = sockets.TakeLocal();
  {
    TCPConnection conn("conn", fd);
  }
  BOOST_TEST(fcntl(fd, F_GETFD) == -1);
  BOOST_TEST(errno == EBADF);
}
