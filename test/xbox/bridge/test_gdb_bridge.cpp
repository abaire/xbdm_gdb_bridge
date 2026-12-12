#include <boost/test/unit_test.hpp>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <set>
#include <string>

#include "configure_test.h"
#include "gdb_bridge_fixture.h"
#include "rdcp/rdcp_response_processors.h"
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

//! Extracts the thread ID from a "T..thread:<id>;" stop reply.
uint32_t ThreadIDFromStopReply(const std::string& reply) {
  static constexpr char kThreadKey[] = "thread:";
  auto start = reply.find(kThreadKey);
  BOOST_REQUIRE(start != std::string::npos);
  return std::stoul(reply.substr(start + sizeof(kThreadKey) - 1), nullptr, 16);
}

//! Records the thread IDs of commands received by the mock server. Shared with
//! the server's callbacks, which may run after a test body has completed.
struct CommandRecorder {
  void Record(const std::string& parameters) {
    RDCPMapResponse params(parameters);
    auto thread_id = params.GetOptionalDWORD("thread");
    const std::lock_guard lock(mutex);
    ++count;
    if (thread_id.has_value()) {
      thread_ids.insert(static_cast<uint32_t>(*thread_id));
    }
  }

  uint32_t Count() {
    const std::lock_guard lock(mutex);
    return count;
  }

  std::set<uint32_t> ThreadIDs() {
    const std::lock_guard lock(mutex);
    return thread_ids;
  }

  std::mutex mutex;
  uint32_t count{0};
  std::set<uint32_t> thread_ids;
};

//! Begins recording the given command, replacing any existing handler.
std::shared_ptr<CommandRecorder> RecordCommand(MockXBDMServer& server,
                                               const std::string& command) {
  auto recorder = std::make_shared<CommandRecorder>();
  server.RemoveAfterCommandHandler(command);
  server.SetAfterCommandHandler(command,
                                [recorder](const std::string& parameters) {
                                  recorder->Record(parameters);
                                });
  return recorder;
}

std::string StepCommand(const char* format, uint32_t thread_id) {
  char buffer[32];
  snprintf(buffer, sizeof(buffer), format, thread_id);
  return buffer;
}
}  // namespace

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

//! Resuming does not interrogate threads for an earlier stop, as they have
//! just been continued.
BRIDGE_TEST_CASE(ResumeDoesNotPollThreads) {
  server->AddThread("first");
  server->AddThread("second");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  ResetIsStoppedRequests();

  ContinueAndExpectNoReply();

  BOOST_TEST(TotalIsStoppedRequests() == 0);
}

//! An interrupt reports the halted thread named by the break notification
//! without interrogating other threads, and leaves the target stopped so that a
//! subsequent continue resumes it.
BRIDGE_TEST_CASE(InterruptReportsHaltedThreadWithoutPolling) {
  server->AddThread("first");
  auto second_thread = server->AddThread("second");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  ContinueAndExpectNoReply();

  // Make a thread that will not be halted the active thread, so that any
  // polling would interrogate it.
  BOOST_REQUIRE(
      server->SimulateExecutionBreakpoint(kBreakAddress, second_thread));
  auto reply = gdb.Receive(kReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_REQUIRE(*reply == StopReplyForThread(second_thread));
  ContinueAndExpectNoReply();
  ResetIsStoppedRequests();

  BOOST_REQUIRE(gdb.SendInterrupt());
  reply = gdb.Receive(kReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_REQUIRE(reply->starts_with("T05thread:"));
  auto halted_thread = ThreadIDFromStopReply(*reply);
  BOOST_TEST(halted_thread != second_thread);

  BOOST_TEST(TotalIsStoppedRequests(halted_thread) == 0);
  BOOST_TEST(server->GetExecutionState() == S_STOPPED);

  // The break notification for the halt must not produce a second reply,
  // either immediately or once GDB resumes.
  ContinueAndExpectNoReply();
  BOOST_TEST(server->GetExecutionState() == S_STARTED);
}

//! A single step is reported via the single step notification without
//! interrogating other threads.
//!
//! The notification sequence for a single step is modeled rather than
//! observed (see MockXBDMServer::CompletePendingSingleSteps).
BRIDGE_TEST_CASE(StepReportsSteppedThreadWithoutPolling) {
  server->AddThread("first");
  auto second_thread = server->AddThread("second");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  ContinueAndExpectNoReply();

  BOOST_REQUIRE(
      server->SimulateExecutionBreakpoint(kBreakAddress, second_thread));
  auto reply = gdb.Receive(kReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_REQUIRE(*reply == StopReplyForThread(second_thread));
  ResetIsStoppedRequests();

  char step_command[32];
  snprintf(step_command, sizeof(step_command), "vCont;s:%x", second_thread);
  BOOST_REQUIRE(gdb.Send(step_command));
  reply = gdb.Receive(kReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(*reply == StopReplyForThread(second_thread));
  BOOST_TEST(TotalIsStoppedRequests(second_thread) == 0);

  auto extra_reply = gdb.Receive(kQuietPeriod);
  BOOST_TEST(!extra_reply.has_value(),
             "Unexpected reply " << extra_reply.value_or(""));
}

//! A thread whose trap flag is already set (e.g., by a step that was
//! interrupted) is still continued, so the step completes and is reported.
BRIDGE_TEST_CASE(StepWithTrapFlagAlreadySetReportsStop) {
  server->AddThread("first");
  auto second_thread = server->AddThread("second");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  ContinueAndExpectNoReply();

  BOOST_REQUIRE(
      server->SimulateExecutionBreakpoint(kBreakAddress, second_thread));
  auto reply = gdb.Receive(kReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_REQUIRE(*reply == StopReplyForThread(second_thread));

  static constexpr uint32_t kTrapFlag = 0x100;
  server->SetThreadRegister(second_thread, "eflags", 0x202 | kTrapFlag);

  BOOST_REQUIRE(gdb.Send(StepCommand("vCont;s:%x", second_thread)));
  reply = gdb.Receive(kReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(*reply == StopReplyForThread(second_thread));
}

//! Stepping resumes execution exactly once. A second "go" would fail with "not
//! stopped" or, if the step had already completed, resume the whole target.
BRIDGE_TEST_CASE(StepResumesExecutionOnce) {
  server->AddThread("first");
  auto second_thread = server->AddThread("second");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  ContinueAndExpectNoReply();

  BOOST_REQUIRE(
      server->SimulateExecutionBreakpoint(kBreakAddress, second_thread));
  BOOST_REQUIRE(gdb.Receive(kReplyTimeout));

  auto go_commands = RecordCommand(*server, "go");
  BOOST_REQUIRE(gdb.Send(StepCommand("vCont;s:%x", second_thread)));
  auto reply = gdb.Receive(kReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(*reply == StopReplyForThread(second_thread));
  ExpectNoPacket();
  BOOST_TEST(go_commands->Count() == 1u);
}

//! A "c" action without a thread continues every thread that has no earlier
//! action, identifying each by its own ID.
BRIDGE_TEST_CASE(StepAndContinueOthersContinuesEachOtherThread) {
  auto first_thread = server->AddThread("first");
  auto second_thread = server->AddThread("second");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  ContinueAndExpectNoReply();

  BOOST_REQUIRE(
      server->SimulateExecutionBreakpoint(kBreakAddress, second_thread));
  BOOST_REQUIRE(gdb.Receive(kReplyTimeout));

  auto continue_commands = RecordCommand(*server, "continue");
  BOOST_REQUIRE(gdb.Send(StepCommand("vCont;s:%x;c", second_thread)));
  auto reply = gdb.Receive(kReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(*reply == StopReplyForThread(second_thread));

  auto continued = continue_commands->ThreadIDs();
  BOOST_TEST(continued.contains(first_thread));
  BOOST_TEST(continued.contains(second_thread));
  BOOST_TEST(!continued.contains(0xFFFFFFFF));
}

//! A step requested with a signal ("S sig:thread") is performed like "s".
BRIDGE_TEST_CASE(StepWithSignalIsPerformed) {
  server->AddThread("first");
  auto second_thread = server->AddThread("second");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  ContinueAndExpectNoReply();

  BOOST_REQUIRE(
      server->SimulateExecutionBreakpoint(kBreakAddress, second_thread));
  BOOST_REQUIRE(gdb.Receive(kReplyTimeout));

  BOOST_REQUIRE(gdb.Send(StepCommand("vCont;S05:%x", second_thread)));
  auto reply = gdb.Receive(kReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(*reply == StopReplyForThread(second_thread));
}

//! An invalid vCont produces exactly one reply and does not resume the target.
BRIDGE_TEST_CASE(InvalidVContSendsOneReplyWithoutResuming) {
  server->AddThread("thread");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  auto go_commands = RecordCommand(*server, "go");
  auto continue_commands = RecordCommand(*server, "continue");

  struct Case {
    const char* packet;
    bool expect_error;
  };
  for (const auto& test_case :
       {Case{"vCont;c:zz", true}, Case{"vCont;s", true}, Case{"vCont;c;", true},
        Case{"vCont;x", false}}) {
    BOOST_TEST_CONTEXT(test_case.packet) {
      auto reply = gdb.Request(test_case.packet, kReplyTimeout);
      BOOST_REQUIRE(reply.has_value());
      if (test_case.expect_error) {
        BOOST_TEST(reply->starts_with("E"));
      } else {
        BOOST_TEST(reply->empty());
      }
      ExpectNoPacket();
    }
  }

  BOOST_TEST(go_commands->Count() == 0u);
  BOOST_TEST(continue_commands->Count() == 0u);

  // The target can still be resumed and interrupted normally.
  ContinueAndExpectNoReply();
  BOOST_REQUIRE(gdb.SendInterrupt());
  auto reply = gdb.Receive(kReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(reply->starts_with("T05thread:"));
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_FIXTURE_TEST_SUITE(ReconnectTests, GDBBridgeFixture)

//! A new client may attach after a previous client disconnects while the target
//! is halted, and receives a stop reply for the fresh halt.
BRIDGE_TEST_CASE(ReconnectAfterDisconnectWhileHalted) {
  server->AddThread("thread");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));

  ReconnectGDB();
  ExpectNoPacket();
  auto reply = gdb.Request("?", kConnectReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(reply->starts_with("T05thread:"));
}

//! A new client may attach after a previous client disconnects while the target
//! is running, halting the target and receiving a stop reply.
BRIDGE_TEST_CASE(ReconnectAfterDisconnectWhileRunning) {
  server->AddThread("thread");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  ContinueAndExpectNoReply();

  ReconnectGDB();
  ExpectNoPacket();
  auto reply = gdb.Request("?", kConnectReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(reply->starts_with("T05thread:"));
}

//! A new client may attach after a previous client interrupted the target and
//! then disconnected.
BRIDGE_TEST_CASE(ReconnectAfterInterrupt) {
  server->AddThread("thread");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  ContinueAndExpectNoReply();
  BOOST_REQUIRE(gdb.SendInterrupt());
  auto interrupt_reply = gdb.Receive(kReplyTimeout);
  BOOST_REQUIRE(interrupt_reply.has_value());
  BOOST_TEST(interrupt_reply->starts_with("T05thread:"));

  ReconnectGDB();
  ExpectNoPacket();
  auto reply = gdb.Request("?", kConnectReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(reply->starts_with("T05thread:"));
}

//! A client that attaches after a previous client interrupted the target can
//! resume it without receiving a stop reply for a halt it did not request.
BRIDGE_TEST_CASE(ContinueAfterReconnectAfterInterruptSendsNoStopReply) {
  server->AddThread("thread");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  ContinueAndExpectNoReply();
  BOOST_REQUIRE(gdb.SendInterrupt());
  BOOST_REQUIRE(gdb.Receive(kReplyTimeout));

  ReconnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  ContinueAndExpectNoReply();
}

//! A client that attaches after a previous client interrupted the target may
//! itself interrupt the target.
BRIDGE_TEST_CASE(InterruptAfterReconnectAfterInterrupt) {
  server->AddThread("thread");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  ContinueAndExpectNoReply();
  BOOST_REQUIRE(gdb.SendInterrupt());
  BOOST_REQUIRE(gdb.Receive(kReplyTimeout));

  ReconnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  BOOST_REQUIRE(gdb.SendInterrupt());
  auto reply = gdb.Receive(kReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(reply->starts_with("T05thread:"));
}

//! A stop that occurs while no client is attached is not reported to the next
//! client as an unsolicited stop reply.
BRIDGE_TEST_CASE(ReconnectAfterBreakpointWhileDisconnected) {
  server->AddThread("first");
  auto second_thread = server->AddThread("second");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  ContinueAndExpectNoReply();

  gdb.Close();
  BOOST_REQUIRE(
      server->SimulateExecutionBreakpoint(kBreakAddress, second_thread));

  ReconnectGDB();
  ExpectNoPacket();
  auto reply = gdb.Request("?", kConnectReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(*reply == StopReplyForThread(second_thread));
}

//! A client that connects just before the previous client's disconnect is
//! processed is accepted.
BRIDGE_TEST_CASE(ConnectWhilePreviousClientDisconnecting) {
  server->AddThread("thread");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));

  GDBTestClient next_client;
  BOOST_REQUIRE(next_client.Connect(GDBListenAddress()));
  gdb.Close();

  auto reply = next_client.Request("?", kReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(reply->starts_with("T05thread:"));
}

//! A second client is rejected while the first remains connected.
BRIDGE_TEST_CASE(SecondConcurrentClientIsRejected) {
  server->AddThread("thread");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));

  GDBTestClient next_client;
  BOOST_REQUIRE(next_client.Connect(GDBListenAddress()));
  BOOST_TEST(!next_client.Request("?", kReplyTimeout).has_value());

  auto reply = gdb.Request("?", kConnectReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(reply->starts_with("T05thread:"));
}

//! A client that detaches before disconnecting does not prevent a new client
//! from attaching.
BRIDGE_TEST_CASE(ReconnectAfterDetach) {
  server->AddThread("thread");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  auto detach_reply = gdb.Request("D", kReplyTimeout);
  BOOST_REQUIRE(detach_reply.has_value());
  BOOST_TEST(*detach_reply == "OK");

  ReconnectGDB();
  ExpectNoPacket();
  auto reply = gdb.Request("?", kConnectReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(reply->starts_with("T05thread:"));
}

BOOST_AUTO_TEST_SUITE_END()
