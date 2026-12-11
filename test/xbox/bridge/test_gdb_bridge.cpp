#include <boost/test/unit_test.hpp>
#include <chrono>

#include "configure_test.h"
#include "gdb_bridge_fixture.h"
#include "rdcp/xbdm_requests.h"
#include "xbox/bridge/gdb_bridge.h"
#include "xbox/bridge/gdb_xbox_interface.h"
#include "xbox/xbdm_context.h"

using namespace xbdm_gdb_bridge::testing;
using namespace std::chrono_literals;

#define BRIDGE_TEST_CASE(__name) \
  BOOST_AUTO_TEST_CASE(__name, *boost::unit_test::timeout(TEST_TIMEOUT_SECONDS))

namespace {
constexpr uint32_t kBreakAddress = 0x00012340;
}

BOOST_FIXTURE_TEST_SUITE(StopReplyTests, GDBBridgeFixture)

//! Connecting halts the target, so a halt reason is immediately available.
BRIDGE_TEST_CASE(ConnectReportsHaltedThread) {
  server->AddThread("thread");
  ConnectGDB();

  auto reply = gdb.Request("?", kConnectReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(reply->starts_with("T05thread:"));
}

//! No stop reply is sent while the target is running.
BRIDGE_TEST_CASE(ContinueSendsNoStopReplyWhileRunning) {
  server->AddThread("thread");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));

  ContinueAndExpectNoReply();
}

//! An interrupt halts the target and produces a stop reply.
BRIDGE_TEST_CASE(InterruptReportsStop) {
  server->AddThread("thread");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  ContinueAndExpectNoReply();

  BOOST_REQUIRE(gdb.SendInterrupt());
  auto reply = gdb.Receive(kReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(reply->starts_with("T05thread:"));
}

//! A breakpoint reports the thread named by the break notification without
//! interrogating other threads.
BRIDGE_TEST_CASE(BreakpointReportsBreakingThreadWithoutPolling) {
  auto first_thread = server->AddThread("first");
  auto second_thread = server->AddThread("second");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  ContinueAndExpectNoReply();
  ResetIsStoppedRequests();

  auto start = std::chrono::steady_clock::now();
  BOOST_REQUIRE(
      server->SimulateExecutionBreakpoint(kBreakAddress, second_thread));
  auto reply = gdb.Receive(kReplyTimeout);
  auto elapsed = std::chrono::steady_clock::now() - start;

  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(*reply == StopReplyForThread(second_thread));
  BOOST_TEST(IsStoppedRequests(first_thread) == 0);
  // The reply should be driven by the break notification rather than the
  // S_STOPPED fallback.
  BOOST_TEST(elapsed < GDBBridge::kStopPacketGracePeriod);
}

//! Resuming immediately after a breakpoint does not produce a stale stop reply
//! from the S_STOPPED fallback.
BRIDGE_TEST_CASE(ResumeAfterBreakpointSendsNoStaleStopReply) {
  server->AddThread("first");
  auto second_thread = server->AddThread("second");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  ContinueAndExpectNoReply();

  BOOST_REQUIRE(
      server->SimulateExecutionBreakpoint(kBreakAddress, second_thread));
  auto reply = gdb.Receive(kReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(*reply == StopReplyForThread(second_thread));

  ContinueAndExpectNoReply();
}

//! A stop that is not followed by a thread-specific notification (e.g., a
//! debugstr/assert prompt) is reported after the grace period by polling for
//! a stopped thread.
//!
//! The notification sequence for such stops is modeled rather than observed.
BRIDGE_TEST_CASE(StopWithoutThreadNotificationFallsBackAfterGracePeriod) {
  server->AddThread("first");
  auto second_thread = server->AddThread("second");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  ContinueAndExpectNoReply();

  auto start = std::chrono::steady_clock::now();
  BOOST_REQUIRE(
      server->SimulateStopWithoutThreadNotification(second_thread, "debugstr"));
  auto reply = gdb.Receive(kReplyTimeout);
  auto elapsed = std::chrono::steady_clock::now() - start;

  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(*reply == StopReplyForThread(second_thread));
  BOOST_TEST(elapsed >= GDBBridge::kStopPacketGracePeriod);
}

//! An XBDM "stop" issued outside of GDB stops execution without stopping any
//! thread. The bridge halts a thread so that GDB receives a stop reply, and the
//! target can then be resumed and interrupted normally.
BRIDGE_TEST_CASE(ExternalStopReportsHaltedThread) {
  server->AddThread("first");
  server->AddThread("second");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  ContinueAndExpectNoReply();

  auto start = std::chrono::steady_clock::now();
  auto stop = std::make_shared<Stop>();
  interface->Context()->SendCommandSync(stop);
  BOOST_REQUIRE(stop->IsOK());

  auto reply = gdb.Receive(kReplyTimeout);
  auto elapsed = std::chrono::steady_clock::now() - start;
  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(reply->starts_with("T05thread:"));
  BOOST_TEST(elapsed >= GDBBridge::kStopPacketGracePeriod);

  ContinueAndExpectNoReply();
  BOOST_REQUIRE(gdb.SendInterrupt());
  reply = gdb.Receive(kReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(reply->starts_with("T05thread:"));
}

BOOST_AUTO_TEST_SUITE_END()
