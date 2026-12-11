#ifndef XBDM_GDB_BRIDGE_TEST_XBOX_BRIDGE_GDB_BRIDGE_FIXTURE_H_
#define XBDM_GDB_BRIDGE_TEST_XBOX_BRIDGE_GDB_BRIDGE_FIXTURE_H_

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "gdb_test_client.h"
#include "test_util/mock_xbdm_server/mock_xbdm_server.h"

class GDBXBOXInterface;

namespace xbdm_gdb_bridge::testing {

//! Connects a GDBTestClient to a GDBXBOXInterface talking to a
//! MockXBDMServer.
//!
//! The mock's stop/halt/break notification sequences are modeled on behavior
//! observed with xemu running a debug BIOS (see MockXBDMServer::HandleHalt and
//! MockXBDMServer::HandleStop).
struct GDBBridgeFixture {
  static constexpr std::chrono::milliseconds kReplyTimeout{1000};
  //! Maximum time to wait for the reply to the first request on a new GDB
  //! connection, which includes accepting the connection and attaching the
  //! debugger.
  static constexpr std::chrono::milliseconds kConnectReplyTimeout{5000};

  //! Time to wait when asserting that no packet is sent. Comfortably longer
  //! than GDBBridge::kStopPacketGracePeriod.
  static constexpr std::chrono::milliseconds kQuietPeriod{300};

  GDBBridgeFixture();
  ~GDBBridgeFixture();

  //! Starts the GDB server and connects the client. The bridge attaches and
  //! halts the target before processing any packets.
  void ConnectGDB();

  //! Resumes all threads and verifies that no stop reply is sent.
  void ContinueAndExpectNoReply();

  //! Counts "isstopped" requests per thread since the last call to
  //! ResetIsStoppedRequests.
  uint32_t IsStoppedRequests(uint32_t thread_id);
  void ResetIsStoppedRequests();

  static std::string StopReplyForThread(uint32_t thread_id);

  std::unique_ptr<MockXBDMServer> server;
  std::shared_ptr<GDBXBOXInterface> interface;
  GDBTestClient gdb;

 private:
  bool AwaitState(ExecutionState state, uint32_t max_wait_milliseconds = 10000);

  std::mutex execution_state_mutex_;
  std::condition_variable execution_state_condition_variable_;

  std::mutex isstopped_mutex_;
  std::map<uint32_t, uint32_t> isstopped_requests_;
};

}  // namespace xbdm_gdb_bridge::testing

#endif  // XBDM_GDB_BRIDGE_TEST_XBOX_BRIDGE_GDB_BRIDGE_FIXTURE_H_
