#include <algorithm>
#include <boost/test/unit_test.hpp>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "configure_test.h"
#include "gdb_bridge_fixture.h"
#include "rdcp/rdcp_response_processors.h"
#include "rdcp/types/thread_context.h"
#include "rdcp/xbdm_requests.h"
#include "xbox/bridge/gdb_bridge.h"
#include "xbox/bridge/gdb_registers.h"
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

//! Stepping a thread that does not exist fails without resuming the target or
//! changing the thread that is reported as stopped.
BRIDGE_TEST_CASE(StepUnknownThreadSendsError) {
  server->AddThread("thread");
  ConnectGDB();
  auto stop_reply = gdb.Request("?", kConnectReplyTimeout);
  BOOST_REQUIRE(stop_reply.has_value());
  auto go_commands = RecordCommand(*server, "go");

  auto reply = gdb.Request("vCont;s:7ff0", kReplyTimeout);

  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(reply->starts_with("E"));
  ExpectNoPacket();
  BOOST_TEST(go_commands->Count() == 0u);
  BOOST_TEST(gdb.Request("?", kReplyTimeout).value_or("") == *stop_reply);
}

//! If XBDM refuses to resume a stopped target, GDB receives an error instead of
//! waiting for a stop that will never occur.
BRIDGE_TEST_CASE(ResumeFailureSendsError) {
  server->AddThread("thread");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  server->SetCommandHandler(
      "go", [this](ClientTransport& client, const std::string&) {
        server->SendResponse(client, ERR_UNEXPECTED, "go failed");
        return true;
      });

  BOOST_REQUIRE(gdb.Send("vCont;c"));
  auto reply = gdb.Receive(kReplyTimeout);

  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(reply->starts_with("E"));
  ExpectNoPacket();
}

//! An interrupt that arrives after the stop has already been reported (e.g., a
//! breakpoint that raced GDB's interrupt) produces no second stop reply and
//! does not halt the target.
BRIDGE_TEST_CASE(InterruptAfterStopReportedIsIgnored) {
  auto thread_id = server->AddThread("thread");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  ContinueAndExpectNoReply();
  BOOST_REQUIRE(server->SimulateExecutionBreakpoint(kBreakAddress, thread_id));
  auto reply = gdb.Receive(kReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_REQUIRE(*reply == StopReplyForThread(thread_id));
  auto halts = RecordCommand(*server, "halt");

  BOOST_REQUIRE(gdb.SendInterrupt());

  ExpectNoPacket();
  BOOST_TEST(halts->Count() == 0);
  // The next request receives its own reply rather than a stale stop reply.
  BOOST_TEST(gdb.Request("qC", kReplyTimeout).value_or("").starts_with("QC"));
}

//! If the target is running although no stop is awaited (e.g., it was resumed
//! by another XBDM client), an interrupt still halts it and reports the stop.
BRIDGE_TEST_CASE(InterruptWhileRunningWithoutPendingStopHalts) {
  server->AddThread("thread");
  ConnectGDB();
  auto stop_reply = gdb.Request("?", kConnectReplyTimeout);
  BOOST_REQUIRE(stop_reply.has_value());
  // Resume the target as another debugger would: continue the halted thread,
  // then resume execution.
  auto continue_thread =
      std::make_shared<Continue>(ThreadIDFromStopReply(*stop_reply));
  interface->Context()->SendCommandSync(continue_thread);
  BOOST_REQUIRE(continue_thread->IsOK());
  auto go = std::make_shared<Go>();
  interface->Context()->SendCommandSync(go);
  BOOST_REQUIRE(go->IsOK());
  BOOST_REQUIRE(server->GetExecutionState() == S_STARTED);
  // The mock replies to "go" before it sends "execution started". The bridge
  // must have seen the target resume, or it would treat the interrupt as stale.
  AwaitNotificationProcessing();

  BOOST_REQUIRE(gdb.SendInterrupt());
  auto reply = gdb.Receive(kReplyTimeout);

  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(reply->starts_with("T05thread:"));
  BOOST_TEST(server->GetExecutionState() == S_STOPPED);
  ExpectNoPacket();
}

//! If an interrupt fails to halt the target, GDB receives a single error reply,
//! which it treats as the stop, and no stop reply follows later.
BRIDGE_TEST_CASE(InterruptHaltFailureSendsOnlyAnError) {
  auto thread_id = server->AddThread("thread");
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  ContinueAndExpectNoReply();
  server->SetCommandHandler(
      "halt", [this](ClientTransport& client, const std::string&) {
        server->SendResponse(client, ERR_UNEXPECTED, "halt failed");
        return true;
      });

  BOOST_REQUIRE(gdb.SendInterrupt());
  auto reply = gdb.Receive(kReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(reply->starts_with("E"));

  server->RemoveCommandHandler("halt");
  BOOST_REQUIRE(server->SimulateExecutionBreakpoint(kBreakAddress, thread_id));
  ExpectNoPacket();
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

BOOST_AUTO_TEST_SUITE(RegisterEncodingTests)

BOOST_AUTO_TEST_CASE(DecodeRegisterValueIsLittleEndian) {
  BOOST_TEST(DecodeRegisterValue("97030000").value_or(0) == 0x397u);
  BOOST_TEST(DecodeRegisterValue("78563412").value_or(0) == 0x12345678u);
  BOOST_TEST(DecodeRegisterValue("EFBEADDE").value_or(0) == 0xDEADBEEFu);
}

BOOST_AUTO_TEST_CASE(DecodeRegisterValueRejectsMalformedValues) {
  BOOST_TEST(!DecodeRegisterValue("").has_value());
  BOOST_TEST(!DecodeRegisterValue("397").has_value());
  BOOST_TEST(!DecodeRegisterValue("9703000000").has_value());
  BOOST_TEST(!DecodeRegisterValue("9703000g").has_value());
}

BOOST_AUTO_TEST_CASE(EncodeRegisterValueIsLittleEndian) {
  BOOST_TEST(EncodeRegisterValue(0x397) == "97030000");
  BOOST_TEST(EncodeRegisterValue(0x12345678) == "78563412");
  BOOST_TEST(EncodeRegisterValue(0) == "00000000");
}

namespace {
//! Sets ST(index) to the 80-bit value with the given sign/exponent and
//! mantissa.
void SetStRegister(ThreadFloatContext& context, uint32_t index,
                   uint16_t sign_exponent, uint64_t mantissa) {
  auto* raw = context.St(index);
  for (int i = 0; i < 8; ++i) {
    raw[i] = static_cast<uint8_t>(mantissa >> (i * 8));
  }
  raw[8] = static_cast<uint8_t>(sign_exponent);
  raw[9] = static_cast<uint8_t>(sign_exponent >> 8);
}
}  // namespace

//! The full tag word is built per physical register, using TOP to find each
//! register's stack slot and classifying the value as GDB does.
BOOST_AUTO_TEST_CASE(FullTagWordClassifiesPhysicalRegisters) {
  ThreadFloatContext context;
  // TOP = 2, so ST(0) is physical register 2.
  context.Write(ThreadFloatContext::kStatusWordOffset, 2, 2 << 11);
  // Physical registers 2-5 are in use.
  context.Write(ThreadFloatContext::kAbridgedTagWordOffset, 1, 0x3C);
  SetStRegister(context, 0, 0x3FFF, 0x8000000000000000ULL);  // 1.0: valid
  SetStRegister(context, 1, 0, 0);                           // zero
  SetStRegister(context, 2, 0, 1);                           // denormal
  SetStRegister(context, 3, 0x7FFF, 0xC000000000000000ULL);  // NaN
  // Stale contents of an empty register are ignored.
  SetStRegister(context, 4, 0x3FFF, 0x8000000000000000ULL);

  // Physical: 7=empty 6=empty 5=special 4=special 3=zero 2=valid 1,0=empty
  BOOST_TEST(FullTagWord(context) == 0xFA4F);
}

BOOST_AUTO_TEST_CASE(AbridgedTagWordMarksNonEmptyRegisters) {
  BOOST_TEST(AbridgedTagWord(0xFA4F) == 0x3C);
  BOOST_TEST(AbridgedTagWord(0xFFFF) == 0);
  BOOST_TEST(AbridgedTagWord(0x0000) == 0xFF);
}

//! The "g" reply follows GDB's i386 layout with SSE.
BOOST_AUTO_TEST_CASE(SerializeRegistersUsesGDBLayout) {
  ThreadContext context;
  context.eax = 0x11223344;
  ThreadFloatContext float_context;
  float_context.Write(ThreadFloatContext::kControlWordOffset, 2, 0x037F);
  float_context.Write(ThreadFloatContext::kMxcsrOffset, 4, 0x1F80);
  SetStRegister(float_context, 0, 0x3FFF, 0x8000000000000000ULL);
  float_context.Xmm(0)[0] = 0xAB;

  auto registers = SerializeRegisters(context, float_context);

  // 16 x 4 general, 8 x 10 ST, 8 x 4 FPU control, 8 x 16 XMM, 4 MXCSR.
  BOOST_TEST(registers.size() == 308 * 2);
  BOOST_TEST(registers.substr(0, 8) == "44332211");
  // Segment registers are not provided by XBDM.
  BOOST_TEST(registers.substr(10 * 8, 6 * 8) == std::string(48, 'x'));
  BOOST_TEST(registers.substr(64 * 2, 20) == "0000000000000080ff3f");
  BOOST_TEST(registers.substr(144 * 2, 8) == "7f030000");
  BOOST_TEST(registers.substr(176 * 2, 32) ==
             "ab000000000000000000000000000000");
  BOOST_TEST(registers.substr(304 * 2, 8) == "801f0000");
}

//! Without an extended context every FPU/SSE register is unavailable.
BOOST_AUTO_TEST_CASE(SerializeRegistersWithoutFloatContext) {
  ThreadContext context;
  context.eax = 0;

  auto registers = SerializeRegisters(context, std::nullopt);

  BOOST_TEST(registers.size() == 308 * 2);
  BOOST_TEST(registers.substr(64 * 2) == std::string((308 - 64) * 2, 'x'));
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_FIXTURE_TEST_SUITE(RegisterTests, GDBBridgeFixture)

namespace {
constexpr uint32_t kEaxIndex = 0;
constexpr uint32_t kEflagsIndex = 9;
constexpr size_t kGeneralRegisterHexChars = 8;

std::string SelectThreadPacket(uint32_t thread_id) {
  char buffer[32];
  snprintf(buffer, sizeof(buffer), "Hg%x", thread_id);
  return buffer;
}
}  // namespace

//! "P" values are in target byte order, so the register receives the value GDB
//! means rather than its byte-swapped form.
BRIDGE_TEST_CASE(WriteRegisterUsesTargetByteOrder) {
  auto thread_id = server->AddThread("thread");
  server->SetThreadRegister(thread_id, "eax", 0);
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  BOOST_REQUIRE(
      gdb.Request(SelectThreadPacket(thread_id), kReplyTimeout).value_or("") ==
      "OK");

  auto reply = gdb.Request("P0=78563412", kReplyTimeout);

  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(*reply == "OK");
  BOOST_TEST(server->GetThreadRegister(thread_id, "eax").value_or(0) ==
             0x12345678u);
}

//! "p" and "P" act on the thread selected with "Hg".
BRIDGE_TEST_CASE(RegisterAccessUsesSelectedThread) {
  auto first_thread = server->AddThread("first");
  auto second_thread = server->AddThread("second");
  server->SetThreadRegister(first_thread, "eax", 0);
  server->SetThreadRegister(second_thread, "eax", 0);
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));

  for (auto [thread_id, value] :
       {std::pair{first_thread, "11000000"}, {second_thread, "22000000"}}) {
    BOOST_REQUIRE(gdb.Request(SelectThreadPacket(thread_id), kReplyTimeout)
                      .value_or("") == "OK");
    BOOST_REQUIRE(
        gdb.Request(std::string("P0=") + value, kReplyTimeout).value_or("") ==
        "OK");
    BOOST_TEST(gdb.Request("p0", kReplyTimeout).value_or("") == value);
  }

  BOOST_TEST(server->GetThreadRegister(first_thread, "eax").value_or(0) ==
             0x11u);
  BOOST_TEST(server->GetThreadRegister(second_thread, "eax").value_or(0) ==
             0x22u);
}

//! A "p" reply carries the same encoding as the register's slot in "g".
BRIDGE_TEST_CASE(ReadRegisterMatchesGeneralRegisters) {
  auto thread_id = server->AddThread("thread");
  server->SetThreadRegister(thread_id, "eax", 0x12345678);
  server->SetThreadRegister(thread_id, "eflags", 0x297);
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  BOOST_REQUIRE(
      gdb.Request(SelectThreadPacket(thread_id), kReplyTimeout).value_or("") ==
      "OK");

  auto registers = gdb.Request("g", kReplyTimeout);
  BOOST_REQUIRE(registers.has_value());
  auto eax = gdb.Request("p0", kReplyTimeout);
  auto eflags = gdb.Request("p9", kReplyTimeout);

  BOOST_REQUIRE(eax.has_value());
  BOOST_REQUIRE(eflags.has_value());
  BOOST_TEST(*eax == "78563412");
  BOOST_TEST(*eflags == "97020000");
  BOOST_TEST(*eax == registers->substr(kEaxIndex * kGeneralRegisterHexChars,
                                       kGeneralRegisterHexChars));
  BOOST_TEST(*eflags ==
             registers->substr(kEflagsIndex * kGeneralRegisterHexChars,
                               kGeneralRegisterHexChars));
}

namespace {
//! Connects GDB and selects the thread the connection halted, returning its
//! id. Only stopped threads report an extended context.
uint32_t ConnectAndSelectHaltedThread(GDBBridgeFixture& fixture) {
  fixture.ConnectGDB();
  auto reply = fixture.gdb.Request("?", GDBBridgeFixture::kConnectReplyTimeout);
  BOOST_REQUIRE(reply.has_value());
  auto start = reply->find("thread:");
  BOOST_REQUIRE(start != std::string::npos);
  start += 7;
  auto end = reply->find(';', start);
  auto thread_id = static_cast<uint32_t>(
      std::stoul(reply->substr(start, end - start), nullptr, 16));
  BOOST_REQUIRE(fixture.gdb
                    .Request(SelectThreadPacket(thread_id),
                             GDBBridgeFixture::kReplyTimeout)
                    .value_or("") == "OK");
  return thread_id;
}
}  // namespace

//! Float registers are read from the FXSAVE image, and "p" matches "g".
BRIDGE_TEST_CASE(ReadFloatRegisters) {
  server->AddThread("thread");
  auto thread_id = ConnectAndSelectHaltedThread(*this);
  auto ext = server->GetThreadExtContext(thread_id);
  // ST(0) = 1.0, xmm1 has a marker byte, FCW 0x037F, MXCSR 0x1F80.
  const uint8_t st0[] = {0, 0, 0, 0, 0, 0, 0, 0x80, 0xFF, 0x3F};
  std::copy(std::begin(st0), std::end(st0), ext.begin() + 32);
  ext[176] = 0xAB;
  ext[0] = 0x7F;
  ext[1] = 0x03;
  ext[24] = 0x80;
  ext[25] = 0x1F;
  server->SetThreadExtContext(thread_id, ext);

  auto registers = gdb.Request("g", kReplyTimeout);
  BOOST_REQUIRE(registers.has_value());
  BOOST_REQUIRE(registers->size() == 308 * 2);

  BOOST_TEST(registers->substr(64 * 2, 20) == "0000000000000080ff3f");
  BOOST_TEST(gdb.Request("p10", kReplyTimeout).value_or("") ==
             registers->substr(64 * 2, 20));
  BOOST_TEST(gdb.Request("p18", kReplyTimeout).value_or("") == "7f030000");
  BOOST_TEST(gdb.Request("p21", kReplyTimeout).value_or("") ==
             "ab000000000000000000000000000000");
  BOOST_TEST(gdb.Request("p28", kReplyTimeout).value_or("") == "801f0000");
  BOOST_TEST(gdb.Request("p28", kReplyTimeout).value_or("") ==
             registers->substr(304 * 2, 8));
}

namespace {
//! Returns the offsets at which two contexts differ.
std::vector<size_t> DifferingOffsets(const std::vector<uint8_t>& a,
                                     const std::vector<uint8_t>& b) {
  std::vector<size_t> ret;
  for (size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
    if (a[i] != b[i]) {
      ret.push_back(i);
    }
  }
  return ret;
}

std::vector<size_t> Range(size_t start, size_t end) {
  std::vector<size_t> ret;
  for (auto i = start; i < end; ++i) {
    ret.push_back(i);
  }
  return ret;
}
}  // namespace

//! Writing a float register changes only that register's bytes of the
//! FXSAVE image.
BRIDGE_TEST_CASE(WriteFloatRegistersChangesOnlyTheirBytes) {
  server->AddThread("thread");
  auto thread_id = ConnectAndSelectHaltedThread(*this);
  auto original = server->GetThreadExtContext(thread_id);
  // Fill the image so that unintended writes are detectable.
  for (size_t i = 0; i < original.size(); ++i) {
    original[i] = static_cast<uint8_t>(i * 7 + 1);
  }
  server->SetThreadExtContext(thread_id, original);

  struct Case {
    std::string packet;
    size_t offset;
    std::vector<uint8_t> bytes;
  };
  const Case cases[] = {
      // st0 = 1.0
      {"P10=0000000000000080ff3f", 32, {0, 0, 0, 0, 0, 0, 0, 0x80, 0xFF, 0x3F}},
      // st7
      {"P17=0102030405060708090a",
       32 + 7 * 16,
       {1, 2, 3, 4, 5, 6, 7, 8, 9, 10}},
      // xmm7
      {"P27=101112131415161718191a1b1c1d1e1f",
       160 + 7 * 16,
       {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x1B,
        0x1C, 0x1D, 0x1E, 0x1F}},
      // fctrl is 16 bits in the image.
      {"P18=7f030000", 0, {0x7F, 0x03}},
      // ftag is converted to the abridged form.
      {"P1a=4ffa0000", 4, {0x3C}},
      // mxcsr
      {"P28=801f0000", 24, {0x80, 0x1F, 0, 0}},
  };

  for (const auto& test_case : cases) {
    BOOST_TEST_CONTEXT(test_case.packet) {
      auto before = server->GetThreadExtContext(thread_id);
      BOOST_TEST(gdb.Request(test_case.packet, kReplyTimeout).value_or("") ==
                 "OK");
      auto after = server->GetThreadExtContext(thread_id);

      std::vector<uint8_t> written(
          after.begin() + static_cast<long>(test_case.offset),
          after.begin() +
              static_cast<long>(test_case.offset + test_case.bytes.size()));
      BOOST_TEST(written == test_case.bytes, boost::test_tools::per_element());
      auto changed = DifferingOffsets(before, after);
      auto allowed =
          Range(test_case.offset, test_case.offset + test_case.bytes.size());
      for (auto offset : changed) {
        BOOST_TEST_CONTEXT("offset " << offset) {
          BOOST_TEST(std::count(allowed.begin(), allowed.end(), offset) == 1);
        }
      }
    }
  }
}

//! "fop" holds only the low 11 bits of its field; the reserved bits above it
//! are preserved, as GDB does.
BRIDGE_TEST_CASE(WriteFopPreservesReservedBits) {
  server->AddThread("thread");
  auto thread_id = ConnectAndSelectHaltedThread(*this);
  auto original = server->GetThreadExtContext(thread_id);
  original[6] = 0x00;
  original[7] = 0xA8;
  server->SetThreadExtContext(thread_id, original);

  BOOST_TEST(gdb.Request("P1f=ffff0000", kReplyTimeout).value_or("") == "OK");

  auto after = server->GetThreadExtContext(thread_id);
  BOOST_TEST(after[6] == 0xFF);
  BOOST_TEST(after[7] == 0xAF);
  BOOST_TEST(gdb.Request("p1f", kReplyTimeout).value_or("") == "ff070000");
}

//! A float register value of the wrong size, or a register XBDM cannot set,
//! is rejected without changing the context.
BRIDGE_TEST_CASE(WriteRegisterRejectsInvalidFloatAndSegmentWrites) {
  server->AddThread("thread");
  auto thread_id = ConnectAndSelectHaltedThread(*this);
  auto original = server->GetThreadExtContext(thread_id);

  for (const char* packet : {"P10=0000000000000080", "P20=00", "P18=7f03",
                             "Pa=08000000", "P29=00000000"}) {
    BOOST_TEST_CONTEXT(packet) {
      auto reply = gdb.Request(packet, kReplyTimeout);
      BOOST_REQUIRE(reply.has_value());
      BOOST_TEST(reply->starts_with("E"));
    }
  }
  BOOST_TEST(server->GetThreadExtContext(thread_id) == original,
             boost::test_tools::per_element());
}

//! If XBDM does not provide the extended context, float registers are
//! reported as unavailable rather than failing the whole read.
BRIDGE_TEST_CASE(UnavailableFloatContextIsReportedAsUnavailable) {
  server->AddThread("thread");
  ConnectAndSelectHaltedThread(*this);
  server->SetCommandHandler(
      "getextcontext", [this](ClientTransport& client, const std::string&) {
        server->SendResponse(client, ERR_NOT_STOPPED, "not stopped");
        return true;
      });

  auto registers = gdb.Request("g", kReplyTimeout);
  auto st0 = gdb.Request("p10", kReplyTimeout);

  BOOST_REQUIRE(registers.has_value());
  BOOST_TEST(registers->substr(0, 8) != "xxxxxxxx");
  BOOST_TEST(registers->substr(64 * 2) == std::string((308 - 64) * 2, 'x'));
  BOOST_TEST(st0.value_or("") == std::string(20, 'x'));
}

//! A general register value that is not exactly four bytes is rejected without
//! changing the register.
BRIDGE_TEST_CASE(WriteRegisterRejectsShortValue) {
  auto thread_id = server->AddThread("thread");
  server->SetThreadRegister(thread_id, "eax", 0x11111111);
  ConnectGDB();
  BOOST_REQUIRE(gdb.Request("?", kConnectReplyTimeout));
  BOOST_REQUIRE(
      gdb.Request(SelectThreadPacket(thread_id), kReplyTimeout).value_or("") ==
      "OK");

  auto reply = gdb.Request("P0=1234", kReplyTimeout);

  BOOST_REQUIRE(reply.has_value());
  BOOST_TEST(reply->starts_with("E"));
  BOOST_TEST(server->GetThreadRegister(thread_id, "eax").value_or(0) ==
             0x11111111u);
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
  ContinueAndExpectNoReply();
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
