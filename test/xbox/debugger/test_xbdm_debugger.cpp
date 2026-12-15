#include <atomic>
#include <boost/test/unit_test.hpp>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "configure_test.h"
#include "net/select_thread.h"
#include "notification/xbdm_notification.h"
#include "rdcp/rdcp_response_processors.h"
#include "test_util/mock_xbdm_server/mock_xbdm_server.h"
#include "xbdm_debugger_fixture.h"
#include "xbox/debugger/xbdm_debugger.h"
#include "xbox/xbdm_context.h"

using namespace xbdm_gdb_bridge;
using namespace xbdm_gdb_bridge::testing;
using namespace std::chrono_literals;

#define DEBUGGER_TEST_CASE(__name) \
  BOOST_AUTO_TEST_CASE(__name, *boost::unit_test::timeout(TEST_TIMEOUT_SECONDS))

namespace {

void WriteInt(std::vector<uint8_t>& data, size_t offset, uint32_t val) {
  if (offset + 4 > data.size()) {
    return;
  }
  data[offset] = val & 0xFF;
  data[offset + 1] = (val >> 8) & 0xFF;
  data[offset + 2] = (val >> 16) & 0xFF;
  data[offset + 3] = (val >> 24) & 0xFF;
}

void DefineCall(std::vector<uint8_t>& text_data, uint32_t text_base,
                uint32_t ret_addr, uint32_t call_target) {
  const uint32_t call_instruction_addr = ret_addr - text_base - 5;
  if (call_instruction_addr + 5 > text_data.size()) {
    return;
  }
  text_data[call_instruction_addr] = 0xE8;
  WriteInt(text_data, call_instruction_addr + 1, call_target - ret_addr);
}

void DefineIndirectCall(std::vector<uint8_t>& text_data, uint32_t text_base,
                        uint32_t ret_addr) {
  const uint32_t call_instruction_addr = ret_addr - text_base - 2;
  if (call_instruction_addr + 2 > text_data.size()) {
    return;
  }
  text_data[call_instruction_addr] = 0xFF;
  text_data[call_instruction_addr + 1] = 0xD0;
}

}  // namespace

// ============================================================================
// ConnectionTests
// ============================================================================

BOOST_FIXTURE_TEST_SUITE(ConnectionTests, XBDMDebuggerFixture)

DEBUGGER_TEST_CASE(ConnectToValidServerSucceeds) {
  Bootup();
  BOOST_REQUIRE(debugger->Attach());
  BOOST_CHECK(debugger->IsAttached());

  debugger->Shutdown();
  BOOST_CHECK(!debugger->IsAttached());
}

DEBUGGER_TEST_CASE(ConnectToInvalidPortFails) {
  IPAddress addr("127.0.0.1:1");
  auto bad_ctx = std::make_shared<XBDMContext>("Client", addr, select_thread_);

  debugger = std::make_shared<XBDMDebugger>(bad_ctx);
  BOOST_CHECK(!debugger->Attach());
  BOOST_CHECK(!debugger->IsAttached());
  bad_ctx->Shutdown();
}

//! A notification that is being handled when the owner releases the debugger
//! keeps the debugger alive until the handler returns, rather than running on a
//! destroyed debugger.
DEBUGGER_TEST_CASE(NotificationInProgressKeepsDebuggerAlive) {
  Bootup();
  auto thread_id = server->AddThread("thread");
  Connect();
  AwaitQuiescence();

  // Holds the debugger's break handler inside its stop reason request.
  struct Gate {
    std::mutex mutex;
    std::condition_variable condition_variable;
    bool entered{false};
    bool released{false};
  };
  auto gate = std::make_shared<Gate>();
  server->SetCommandHandler(
      "isstopped", [this, gate](ClientTransport& client, const std::string&) {
        {
          std::unique_lock lock(gate->mutex);
          gate->entered = true;
          gate->condition_variable.notify_all();
          gate->condition_variable.wait(lock, [&] { return gate->released; });
        }
        server->SendResponse(client, ERR_NOT_STOPPED);
        return true;
      });

  BOOST_REQUIRE(server->SimulateExecutionBreakpoint(0x80002000, thread_id));
  bool entered;
  {
    std::unique_lock lock(gate->mutex);
    entered = gate->condition_variable.wait_for(lock, std::chrono::seconds(5),
                                                [&] { return gate->entered; });
  }

  // Shutdown() would wait on the blocked mock, so the debugger is released
  // while still attached.
  std::weak_ptr<XBDMDebugger> weak_debugger = debugger;
  debugger.reset();
  BOOST_CHECK(entered);
  BOOST_CHECK(!weak_debugger.expired());

  {
    const std::lock_guard lock(gate->mutex);
    gate->released = true;
  }
  gate->condition_variable.notify_all();

  // The handler completes and then releases the debugger.
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (!weak_debugger.expired() &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  BOOST_CHECK(weak_debugger.expired());
  server->RemoveCommandHandler("isstopped");
}

DEBUGGER_TEST_CASE(ReconnectAfterDisconnectSucceeds) {
  Bootup();
  BOOST_REQUIRE(debugger->Attach());
  debugger->Shutdown();
  BOOST_CHECK(!debugger->IsAttached());

  BOOST_REQUIRE(debugger->Attach());
  BOOST_CHECK(debugger->IsAttached());
}

DEBUGGER_TEST_CASE(RestartAndReconnectSucceeds) {
  Bootup();
  BOOST_REQUIRE(debugger->Attach());
  BOOST_CHECK(debugger->IsAttached());

  uint32_t flags = Reboot::kWait | Reboot::kWarm;
  BOOST_REQUIRE(debugger->RestartAndAttach(flags));
  BOOST_CHECK(debugger->IsAttached());

  BOOST_REQUIRE(debugger->WaitForState(S_STOPPED, 5000));
  AwaitQuiescence();
}

BOOST_AUTO_TEST_SUITE_END()

// ============================================================================
// BreakpointConditionTests
// ============================================================================

BOOST_FIXTURE_TEST_SUITE(BreakpointConditionTests, XBDMDebuggerFixture)

DEBUGGER_TEST_CASE(SetAndRetrieveCondition) {
  const uint32_t kAddress = 0x80001000;
  const std::string kCondition = "$eax == 0";
  const auto kType = XBDMDebugger::BreakpointType::BREAKPOINT;

  // Ensure empty initially
  BOOST_CHECK(!debugger->FindBreakpointCondition(kType, kAddress));

  // Set and Verify
  debugger->SetBreakpointCondition(kType, kAddress, kCondition);
  auto result = debugger->FindBreakpointCondition(kType, kAddress);

  BOOST_REQUIRE(result.has_value());
  BOOST_CHECK_EQUAL(*result, kCondition);
}

DEBUGGER_TEST_CASE(UpdateExistingCondition) {
  const uint32_t kAddress = 0x80002000;
  const auto kType = XBDMDebugger::BreakpointType::READ_WATCH;

  debugger->SetBreakpointCondition(kType, kAddress, "old_condition");
  debugger->SetBreakpointCondition(kType, kAddress, "new_condition");

  auto result = debugger->FindBreakpointCondition(kType, kAddress);
  BOOST_REQUIRE(result.has_value());
  BOOST_CHECK_EQUAL(*result, "new_condition");
}

DEBUGGER_TEST_CASE(RemoveCondition) {
  const uint32_t kAddress = 0x80003000;
  const auto kType = XBDMDebugger::BreakpointType::WRITE_WATCH;

  debugger->SetBreakpointCondition(kType, kAddress, "condition");
  BOOST_REQUIRE(debugger->FindBreakpointCondition(kType, kAddress).has_value());

  debugger->RemoveBreakpointCondition(kType, kAddress);
  BOOST_CHECK(!debugger->FindBreakpointCondition(kType, kAddress).has_value());
}

DEBUGGER_TEST_CASE(ConditionsAreIsolatedByAddressAndType) {
  const uint32_t kAddrA = 0x1000;
  const uint32_t kAddrB = 0x2000;

  // Same Type, Different Address
  debugger->SetBreakpointCondition(XBDMDebugger::BreakpointType::BREAKPOINT,
                                   kAddrA, "condA");
  debugger->SetBreakpointCondition(XBDMDebugger::BreakpointType::BREAKPOINT,
                                   kAddrB, "condB");

  // Same Address, Different Type
  debugger->SetBreakpointCondition(XBDMDebugger::BreakpointType::EXECUTE_WATCH,
                                   kAddrA, "condExec");

  // Verify A
  auto resA = debugger->FindBreakpointCondition(
      XBDMDebugger::BreakpointType::BREAKPOINT, kAddrA);
  BOOST_TEST((resA && *resA == "condA"));

  // Verify B
  auto resB = debugger->FindBreakpointCondition(
      XBDMDebugger::BreakpointType::BREAKPOINT, kAddrB);
  BOOST_TEST((resB && *resB == "condB"));

  // Verify Exec (Same address as A)
  auto resExec = debugger->FindBreakpointCondition(
      XBDMDebugger::BreakpointType::EXECUTE_WATCH, kAddrA);
  BOOST_TEST((resExec && *resExec == "condExec"));
}

BOOST_AUTO_TEST_SUITE_END()

// ============================================================================
// GuessBackTraceTests
// ============================================================================

BOOST_FIXTURE_TEST_SUITE(GuessBackTraceTests, XBDMDebuggerFixture)

DEBUGGER_TEST_CASE(GuessBackTraceStopsAndResumesExecution) {
  Bootup();
  uint32_t tid = server->AddThread("test_thread");
  Connect();
  server->AwaitQuiescence();
  BOOST_REQUIRE(server->GetExecutionState() == S_STARTED);

  bool stopped_check = false;
  server->SetCommandHandler(
      "getcontext",
      [this, &stopped_check](ClientTransport& client, const std::string&) {
        BOOST_TEST(server->GetExecutionState() == S_STOPPED);
        stopped_check = true;
        server->SendResponse(client, ERR_UNEXPECTED, "Test Hook Rejection");
        return true;
      });

  debugger->GuessBackTrace(tid);
  server->AwaitQuiescence();

  BOOST_TEST(stopped_check);
  BOOST_TEST(server->GetExecutionState() == S_STARTED);
}

DEBUGGER_TEST_CASE(GuessBackTraceDoesNotResumeIfInitiallyStopped) {
  Bootup();
  uint32_t tid = server->AddThread("test_thread");
  Connect();

  // Stop the server explicitly
  {
    auto stop = std::make_shared<Stop>();
    context_->SendCommandSync(stop);
    BOOST_REQUIRE(stop->IsOK());
  }

  server->AwaitQuiescence();
  BOOST_REQUIRE(server->GetExecutionState() == S_STOPPED);

  bool stopped_check = false;
  server->SetCommandHandler(
      "getcontext",
      [this, &stopped_check](ClientTransport& client, const std::string&) {
        BOOST_TEST(server->GetExecutionState() == S_STOPPED);
        stopped_check = true;
        server->SendResponse(client, ERR_UNEXPECTED, "Test Hook Rejection");
        return true;
      });

  debugger->GuessBackTrace(tid);
  server->AwaitQuiescence();

  BOOST_TEST(stopped_check);
  BOOST_TEST(server->GetExecutionState() == S_STOPPED);
}

DEBUGGER_TEST_CASE(GuessBackTraceFindsCalls) {
  Bootup();
  BOOST_REQUIRE(debugger->Attach());

  constexpr uint32_t kStackBase = 0xD0001000;
  constexpr uint32_t kStackLimit = 0xD0000000;
  constexpr uint32_t kTextBase = 0x00010000;
  constexpr uint32_t kTextSize = 0x1000;
  constexpr uint32_t kFunctionStart = kTextBase + 0x20;
  constexpr uint32_t kCurrentEIP = kFunctionStart + 0x20;

  uint32_t thread_id = server->AddThread("TestThread", kTextBase, kStackBase,
                                         kTextBase, kStackLimit);
  server->SetThreadRegister(thread_id, "esp", kStackLimit);
  server->SetThreadRegister(thread_id, "eip", kCurrentEIP);
  server->AddModule("default.xbe", kTextBase, kTextSize);
  server->AddXbeSection("default.xbe", ".text", kTextBase, kTextSize, 1);
  server->AddRegion(kTextBase, kTextSize);
  uint32_t valid_ret_addr = kTextBase + 0x100;
  std::vector<uint8_t> stack_data(4);
  WriteInt(stack_data, 0, valid_ret_addr);
  server->AddRegion(kStackLimit, stack_data);
  // Valid Call: E8 xx xx xx xx at valid_ret_addr - 5
  std::vector<uint8_t> text_data(kTextSize, 0x90);  // NOPs
  DefineCall(text_data, kTextBase, valid_ret_addr, kFunctionStart);
  server->SetMemoryRegion(kTextBase, text_data);
  server->AwaitQuiescence();

  BOOST_REQUIRE(debugger->FetchModules());
  BOOST_REQUIRE(debugger->FetchThreads());
  auto frames = debugger->GuessBackTrace(thread_id);
  server->AwaitQuiescence();

  BOOST_REQUIRE_EQUAL(frames.size(), 1);
  BOOST_CHECK_EQUAL(frames[0].address, valid_ret_addr);
  BOOST_CHECK_EQUAL(frames[0].is_indirect_call, false);
  BOOST_CHECK(frames[0].call_target.has_value());
  BOOST_CHECK_EQUAL(*frames[0].call_target, kFunctionStart);
  BOOST_CHECK_EQUAL(frames[0].is_suspicious, false);
}

DEBUGGER_TEST_CASE(GuessBackTraceAnnotatesFarDirectCalls) {
  Bootup();
  BOOST_REQUIRE(debugger->Attach());

  constexpr uint32_t kStackBase = 0xD0001000;
  constexpr uint32_t kStackLimit = 0xD0000000;
  constexpr uint32_t kTextBase = 0x00010000;
  constexpr uint32_t kTextSize = 0x2000;  // Larger text to allow far calls
  uint32_t thread_id = server->AddThread("TestThread", kTextBase, kStackBase,
                                         kTextBase, kStackLimit);
  server->SetThreadRegister(thread_id, "esp", kStackLimit);
  // Set EIP far away from function start.
  constexpr uint32_t kFunctionStart = kTextBase + 0x20;
  constexpr uint32_t kCurrentEIP = kFunctionStart + 0x800;
  server->SetThreadRegister(thread_id, "eip", kCurrentEIP);
  server->AddModule("default.xbe", kTextBase, kTextSize);
  server->AddXbeSection("default.xbe", ".text", kTextBase, kTextSize, 1);
  server->AddRegion(kTextBase, kTextSize);
  std::vector<uint8_t> stack_data(4);
  constexpr uint32_t kFarRetAddr = kTextBase + 0x1000;
  WriteInt(stack_data, 0, kFarRetAddr);
  server->AddRegion(kStackLimit, stack_data);

  std::vector<uint8_t> text_data(kTextSize, 0x90);
  DefineCall(text_data, kTextBase, kFarRetAddr, kFunctionStart);
  server->SetMemoryRegion(kTextBase, text_data);
  server->AwaitQuiescence();

  BOOST_REQUIRE(debugger->FetchModules());
  BOOST_REQUIRE(debugger->FetchThreads());
  auto frames = debugger->GuessBackTrace(thread_id);
  server->AwaitQuiescence();

  // Should track the frame but mark it as suspicious
  BOOST_REQUIRE_EQUAL(frames.size(), 1);
  BOOST_CHECK_EQUAL(frames[0].address, kFarRetAddr);
  BOOST_CHECK_EQUAL(frames[0].is_indirect_call, false);
  BOOST_CHECK(frames[0].call_target.has_value());
  BOOST_CHECK_EQUAL(*frames[0].call_target, kFunctionStart);
  BOOST_CHECK_EQUAL(frames[0].is_suspicious, true);
}

DEBUGGER_TEST_CASE(GuessBackTraceAcceptsIndirectCalls) {
  Bootup();
  BOOST_REQUIRE(debugger->Attach());

  constexpr uint32_t kStackBase = 0xD0001000;
  constexpr uint32_t kStackLimit = 0xD0000000;
  constexpr uint32_t kTextBase = 0x00010000;
  constexpr uint32_t kTextSize = 0x1000;

  uint32_t thread_id = server->AddThread("TestThread", kTextBase, kStackBase,
                                         kTextBase, kStackLimit);
  server->SetThreadRegister(thread_id, "esp", kStackLimit);
  server->SetThreadRegister(thread_id, "eip", kTextBase + 0x50);
  server->AddModule("default.xbe", kTextBase, kTextSize);
  server->AddXbeSection("default.xbe", ".text", kTextBase, kTextSize, 1);
  server->AddRegion(kTextBase, kTextSize);

  constexpr uint32_t kRetAddr = kTextBase + 0x100;
  std::vector<uint8_t> stack_data(4);
  WriteInt(stack_data, 0, kRetAddr);
  server->AddRegion(kStackLimit, stack_data);

  // Text setup: Indirect Call (FF D0 -> call eax)
  // At ret_addr - 2.
  std::vector<uint8_t> text_data(kTextSize, 0x90);
  DefineIndirectCall(text_data, kTextBase, kRetAddr);
  server->SetMemoryRegion(kTextBase, text_data);
  server->AwaitQuiescence();

  BOOST_REQUIRE(debugger->FetchModules());
  BOOST_REQUIRE(debugger->FetchThreads());
  auto frames = debugger->GuessBackTrace(thread_id);
  server->AwaitQuiescence();

  BOOST_REQUIRE_EQUAL(frames.size(), 1);
  BOOST_CHECK_EQUAL(frames[0].address, kRetAddr);
  BOOST_CHECK_EQUAL(frames[0].is_indirect_call, true);
  BOOST_CHECK(!frames[0].call_target.has_value());
  BOOST_CHECK_EQUAL(frames[0].is_suspicious, false);
}

DEBUGGER_TEST_CASE(GuessBackTraceHandlesWeakMatches) {
  Bootup();
  BOOST_REQUIRE(debugger->Attach());

  constexpr uint32_t kStackBase = 0xD0001000;
  constexpr uint32_t kStackLimit = 0xD0000000;
  constexpr uint32_t kTextBase = 0x00010000;
  constexpr uint32_t kTextSize = 0x1000;
  constexpr uint32_t kFunctionStart = kTextBase + 0x20;
  constexpr uint32_t kCurrentEIP = kFunctionStart + 0x20;

  uint32_t thread_id = server->AddThread("TestThread", kTextBase, kStackBase,
                                         kTextBase, kStackLimit);
  server->SetThreadRegister(thread_id, "esp", kStackLimit);
  server->SetThreadRegister(thread_id, "eip", kCurrentEIP);
  server->AddModule("default.xbe", kTextBase, kTextSize);
  server->AddXbeSection("default.xbe", ".text", kTextBase, kTextSize, 1);
  server->AddRegion(kTextBase, kTextSize);

  // Stack Layout:
  // [ESP]   -> Valid Ret Addr (Targets kFunctionStart)
  // [ESP+4] -> Weak Ret Addr (Targets kUnrelatedFunction)
  // [ESP+8] -> Valid Ret Addr 2 (Targets instruction before Valid Ret Addr)

  constexpr uint32_t kValidRetAddr1 = kTextBase + 0x100;
  constexpr uint32_t kWeakRetAddr = kTextBase + 0x200;
  constexpr uint32_t kValidRetAddr2 = kTextBase + 0x300;
  constexpr uint32_t kUnrelatedFunction = kTextBase + 0x900;

  std::vector<uint8_t> stack_data(12);
  WriteInt(stack_data, 0, kValidRetAddr1);
  WriteInt(stack_data, 4, kWeakRetAddr);
  WriteInt(stack_data, 8, kValidRetAddr2);
  server->AddRegion(kStackLimit, stack_data);

  std::vector<uint8_t> text_data(kTextSize, 0x90);

  DefineCall(text_data, kTextBase, kValidRetAddr1, kFunctionStart);
  DefineCall(text_data, kTextBase, kWeakRetAddr, kUnrelatedFunction);
  // 10 is arbitrary, just needs to be something before the call
  DefineCall(text_data, kTextBase, kValidRetAddr2, kValidRetAddr1 - 10);

  server->SetMemoryRegion(kTextBase, text_data);
  server->AwaitQuiescence();

  BOOST_REQUIRE(debugger->FetchModules());
  BOOST_REQUIRE(debugger->FetchThreads());
  auto frames = debugger->GuessBackTrace(thread_id);
  server->AwaitQuiescence();

  BOOST_REQUIRE_EQUAL(frames.size(), 3);

  // Frame 0: Valid Ret Addr 1
  BOOST_CHECK_EQUAL(frames[0].address, kValidRetAddr1);
  BOOST_CHECK_EQUAL(frames[0].is_suspicious, false);

  // Frame 1: Weak Ret Addr
  BOOST_CHECK_EQUAL(frames[1].address, kWeakRetAddr);
  BOOST_CHECK_EQUAL(frames[1].is_suspicious, true);

  // Frame 2: Valid Ret Addr 2
  BOOST_CHECK_EQUAL(frames[2].address, kValidRetAddr2);
  BOOST_CHECK_EQUAL(frames[2].is_suspicious, false);
}

DEBUGGER_TEST_CASE(GuessBackTraceVerifiesIndirectCalls) {
  Bootup();
  BOOST_REQUIRE(debugger->Attach());

  constexpr uint32_t kStackBase = 0xD0001000;
  constexpr uint32_t kStackLimit = 0xD0000000;
  constexpr uint32_t kTextBase = 0x00010000;
  constexpr uint32_t kTextSize = 0x1000;
  constexpr uint32_t kFunctionStart = kTextBase + 0x20;
  constexpr uint32_t kCurrentEIP = kFunctionStart + 0x20;

  uint32_t thread_id = server->AddThread("TestThread", kTextBase, kStackBase,
                                         kTextBase, kStackLimit);
  server->SetThreadRegister(thread_id, "esp", kStackLimit);
  server->SetThreadRegister(thread_id, "eip", kCurrentEIP);
  server->AddModule("default.xbe", kTextBase, kTextSize);
  server->AddXbeSection("default.xbe", ".text", kTextBase, kTextSize, 1);
  server->AddRegion(kTextBase, kTextSize);

  uint32_t indirect_ret_addr = kTextBase + 0x100;
  uint32_t valid_ret_addr_2 = kTextBase + 0x200;

  std::vector<uint8_t> stack_data(8);
  WriteInt(stack_data, 0, indirect_ret_addr);
  WriteInt(stack_data, 4, valid_ret_addr_2);
  server->AddRegion(kStackLimit, stack_data);

  std::vector<uint8_t> text_data(kTextSize, 0x90);

  // Call 1: Indirect Call (FF D0 -> call eax) at indirect_ret_addr - 2
  DefineIndirectCall(text_data, kTextBase, indirect_ret_addr);

  // Call 2: Direct Call targeting the function containing the indirect call.
  // Say the indirect call is in a function starting at kTextBase + 0x80.
  uint32_t func_with_indirect = kTextBase + 0x80;
  DefineCall(text_data, kTextBase, valid_ret_addr_2, func_with_indirect);

  server->SetMemoryRegion(kTextBase, text_data);
  server->AwaitQuiescence();

  BOOST_REQUIRE(debugger->FetchModules());
  BOOST_REQUIRE(debugger->FetchThreads());
  auto frames = debugger->GuessBackTrace(thread_id);

  BOOST_REQUIRE_EQUAL(frames.size(), 2);
  // Frame 0: Indirect Call - Should be confirmed (not suspicious)
  BOOST_CHECK_EQUAL(frames[0].address, indirect_ret_addr);
  BOOST_CHECK_EQUAL(frames[0].is_indirect_call, true);
  BOOST_CHECK_EQUAL(frames[0].is_suspicious, false);

  // Frame 1: Direct Call - Confirmed Base
  BOOST_CHECK_EQUAL(frames[1].address, valid_ret_addr_2);
  BOOST_CHECK_EQUAL(frames[1].is_suspicious, false);
}

DEBUGGER_TEST_CASE(GuessBackTraceRejectsSpuriousIndirectCalls) {
  Bootup();
  BOOST_REQUIRE(debugger->Attach());

  constexpr uint32_t kStackBase = 0xD0001000;
  constexpr uint32_t kStackLimit = 0xD0000000;
  constexpr uint32_t kTextBase = 0x00010000;
  constexpr uint32_t kTextSize = 0x1000;
  constexpr uint32_t kFunctionStart = kTextBase + 0x20;
  constexpr uint32_t kCurrentEIP = kFunctionStart + 0x20;

  uint32_t thread_id = server->AddThread("TestThread", kTextBase, kStackBase,
                                         kTextBase, kStackLimit);
  server->SetThreadRegister(thread_id, "esp", kStackLimit);
  server->SetThreadRegister(thread_id, "eip", kCurrentEIP);
  server->AddModule("default.xbe", kTextBase, kTextSize);
  server->AddXbeSection("default.xbe", ".text", kTextBase, kTextSize, 1);
  server->AddRegion(kTextBase, kTextSize);

  uint32_t indirect_ret_addr = kTextBase + 0x100;
  uint32_t valid_ret_addr_2 = kTextBase + 0x200;

  std::vector<uint8_t> stack_data(8);
  WriteInt(stack_data, 0, indirect_ret_addr);
  WriteInt(stack_data, 4, valid_ret_addr_2);
  server->AddRegion(kStackLimit, stack_data);

  std::vector<uint8_t> text_data(kTextSize, 0x90);

  DefineIndirectCall(text_data, kTextBase, indirect_ret_addr);
  DefineCall(text_data, kTextBase, valid_ret_addr_2, kFunctionStart);

  server->SetMemoryRegion(kTextBase, text_data);
  server->AwaitQuiescence();

  BOOST_REQUIRE(debugger->FetchModules());
  BOOST_REQUIRE(debugger->FetchThreads());
  auto frames = debugger->GuessBackTrace(thread_id);

  BOOST_REQUIRE_EQUAL(frames.size(), 2);
  // Frame 0: Indirect Call - Should be SUSPICIOUS because Frame 1 confirmed the
  // Base (FunctionStart) excluding the indirect call.
  BOOST_CHECK_EQUAL(frames[0].address, indirect_ret_addr);
  BOOST_CHECK_EQUAL(frames[0].is_indirect_call, true);
  BOOST_CHECK_EQUAL(frames[0].is_suspicious, true);

  // Frame 1: Direct Call - Confirmed Base
  BOOST_CHECK_EQUAL(frames[1].address, valid_ret_addr_2);
  BOOST_CHECK_EQUAL(frames[1].is_suspicious, false);
}

DEBUGGER_TEST_CASE(GuessBackTraceCorrectlyResolvesMidChainConflicts) {
  Bootup();
  BOOST_REQUIRE(debugger->Attach());

  constexpr uint32_t kStackBase = 0xD0001000;
  constexpr uint32_t kStackLimit = 0xD0000000;
  constexpr uint32_t kTextBase = 0x00010000;
  constexpr uint32_t kTextSize = 0x1000;
  constexpr uint32_t kFunctionStart = kTextBase + 0x20;
  constexpr uint32_t kCurrentEIP = kFunctionStart + 0x20;

  uint32_t thread_id = server->AddThread("TestThread", kTextBase, kStackBase,
                                         kTextBase, kStackLimit);
  server->SetThreadRegister(thread_id, "esp", kStackLimit);
  server->SetThreadRegister(thread_id, "eip", kCurrentEIP);
  server->AddModule("default.xbe", kTextBase, kTextSize);
  server->AddXbeSection("default.xbe", ".text", kTextBase, kTextSize, 1);
  server->AddRegion(kTextBase, kTextSize);

  // Scenario:
  // [A] Confirmed EIP.
  // [Z] Weak Match (Starts speculative chain).
  // [NextIsZ] Valid relative to Z.
  // [NextIsA] Valid relative to A.

  // Z Chain should be SUSPICIOUS. NextIsA should be VALID.

  uint32_t z_ret_addr = kTextBase + 0x200;
  uint32_t next_is_z_ret_addr = kTextBase + 0x300;
  uint32_t next_is_a_ret_addr = kTextBase + 0x400;

  std::vector<uint8_t> stack_data(12);
  WriteInt(stack_data, 0, z_ret_addr);
  WriteInt(stack_data, 4, next_is_z_ret_addr);
  WriteInt(stack_data, 8, next_is_a_ret_addr);
  server->AddRegion(kStackLimit, stack_data);

  std::vector<uint8_t> text_data(kTextSize, 0x90);

  uint32_t z_call_site = z_ret_addr - 5;
  uint32_t x_target = kTextBase + 0x800;
  DefineCall(text_data, kTextBase, z_ret_addr, x_target);
  DefineCall(text_data, kTextBase, next_is_z_ret_addr, z_call_site);
  DefineCall(text_data, kTextBase, next_is_a_ret_addr, kFunctionStart);

  server->SetMemoryRegion(kTextBase, text_data);
  server->AwaitQuiescence();

  BOOST_REQUIRE(debugger->FetchModules());
  BOOST_REQUIRE(debugger->FetchThreads());
  auto frames = debugger->GuessBackTrace(thread_id);

  BOOST_REQUIRE_EQUAL(frames.size(), 3);

  BOOST_CHECK_EQUAL(frames[0].address, z_ret_addr);
  BOOST_CHECK_EQUAL(frames[0].is_suspicious, true);
  BOOST_CHECK_EQUAL(frames[1].address, next_is_z_ret_addr);
  BOOST_CHECK_EQUAL(frames[1].is_suspicious, true);
  BOOST_CHECK_EQUAL(frames[2].address, next_is_a_ret_addr);
  BOOST_CHECK_EQUAL(frames[2].is_suspicious, false);
}

BOOST_AUTO_TEST_SUITE_END()

// ============================================================================
// ActiveThreadResolutionTests
// ============================================================================

namespace {

//! Observes notifications after the debugger has processed them and counts
//! "isstopped" requests per thread.
struct ActiveThreadResolutionFixture : XBDMDebuggerFixture {
  ~ActiveThreadResolutionFixture() {
    if (notification_handler_id_) {
      context_->UnregisterNotificationHandler(notification_handler_id_);
    }
  }

  //! Connects the debugger and begins observing. Must be called after the
  //! debugger has attached so that the observer runs after the debugger's own
  //! notification handler.
  void ConnectAndObserve() {
    Connect();
    AwaitQuiescence();

    // Notifications and commands may still be in flight when the fixture is
    // destroyed, so the callbacks share ownership of the observed state.
    notification_handler_id_ = context_->RegisterNotificationHandler(
        [state = state_](const std::shared_ptr<XBDMNotification>& notification,
                         XBDMContext&) {
          const std::lock_guard lock(state->mutex);
          if (notification->Type() == NT_BREAKPOINT) {
            ++state->breakpoint_notifications;
          } else if (notification->Type() == NT_EXECUTION_STATE_CHANGED) {
            auto msg =
                std::dynamic_pointer_cast<NotificationExecutionStateChanged>(
                    notification);
            if (msg->state == S_STOPPED) {
              ++state->stopped_notifications;
            }
          }
          state->condition_variable.notify_all();
        });

    server->SetAfterCommandHandler(
        "isstopped", [state = state_](const std::string& p) {
          RDCPMapResponse params(p);
          auto thread_id = params.GetOptionalDWORD("thread");
          if (thread_id.has_value()) {
            const std::lock_guard lock(state->mutex);
            ++state->isstopped_requests[*thread_id];
          }
        });
  }

  //! Waits for the simulated title to finish creating its initial threads, so
  //! that threads added afterward are not subject to thread creation events.
  void AwaitStartupComplete() {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (server->IsStartingUp()) {
      BOOST_REQUIRE(std::chrono::steady_clock::now() < deadline);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  bool AwaitBreakpointNotifications(uint32_t count) {
    std::unique_lock lock(state_->mutex);
    return state_->condition_variable.wait_for(
        lock, std::chrono::seconds(5),
        [&]() { return state_->breakpoint_notifications >= count; });
  }

  bool AwaitStoppedNotifications(uint32_t count) {
    std::unique_lock lock(state_->mutex);
    return state_->condition_variable.wait_for(
        lock, std::chrono::seconds(5),
        [&]() { return state_->stopped_notifications >= count; });
  }

  uint32_t IsStoppedRequests(uint32_t thread_id) {
    const std::lock_guard lock(state_->mutex);
    auto it = state_->isstopped_requests.find(thread_id);
    return it == state_->isstopped_requests.end() ? 0 : it->second;
  }

  uint32_t TotalIsStoppedRequests(uint32_t excluded_thread_id = 0) {
    const std::lock_guard lock(state_->mutex);
    uint32_t ret = 0;
    for (auto& [thread_id, count] : state_->isstopped_requests) {
      if (thread_id != excluded_thread_id) {
        ret += count;
      }
    }
    return ret;
  }

  //! Records the number of "isstopped" requests made for each thread by the
  //! time the given command is processed. Empty until it is processed.
  std::shared_ptr<std::map<uint32_t, uint32_t>> RecordIsStoppedRequestsAt(
      const std::string& command) {
    auto ret = std::make_shared<std::map<uint32_t, uint32_t>>();
    server->SetAfterCommandHandler(command,
                                   [state = state_, ret](const std::string&) {
                                     const std::lock_guard lock(state->mutex);
                                     *ret = state->isstopped_requests;
                                   });
    return ret;
  }

  void StopTarget() {
    auto stop = std::make_shared<Stop>();
    context_->SendCommandSync(stop);
    BOOST_REQUIRE(stop->IsOK());
    BOOST_REQUIRE(AwaitStoppedNotifications(1));
  }

 private:
  struct ObservedState {
    std::mutex mutex;
    std::condition_variable condition_variable;
    uint32_t breakpoint_notifications{0};
    uint32_t stopped_notifications{0};
    std::map<uint32_t, uint32_t> isstopped_requests;
  };

  int notification_handler_id_{0};
  std::shared_ptr<ObservedState> state_{std::make_shared<ObservedState>()};
};

}  // namespace

BOOST_FIXTURE_TEST_SUITE(ActiveThreadResolutionTests,
                         ActiveThreadResolutionFixture)

DEBUGGER_TEST_CASE(BreakNotificationSetsActiveThreadWithoutPolling) {
  Bootup();
  uint32_t first_thread = server->AddThread("first_thread", 0x80001000);
  uint32_t second_thread = server->AddThread("second_thread", 0x80002000);
  ConnectAndObserve();

  BOOST_REQUIRE(server->SimulateExecutionBreakpoint(0x80002000, second_thread));
  BOOST_REQUIRE(AwaitStoppedNotifications(1));
  BOOST_REQUIRE(AwaitBreakpointNotifications(1));

  auto active_thread_id = debugger->ActiveThreadID();
  BOOST_REQUIRE(active_thread_id.has_value());
  BOOST_TEST(*active_thread_id == second_thread);

  // The breakpoint notification identifies the thread, so no other threads
  // should have been interrogated.
  BOOST_TEST(IsStoppedRequests(first_thread) == 0);
}

DEBUGGER_TEST_CASE(StopWithoutBreakResolvesActiveThreadLazily) {
  Bootup();
  uint32_t thread_id = server->AddThread("test_thread");
  ConnectAndObserve();

  BOOST_REQUIRE(
      server->SimulateStopWithoutThreadNotification(thread_id, "debugstr"));
  BOOST_REQUIRE(AwaitStoppedNotifications(1));
  AwaitQuiescence();

  BOOST_TEST(TotalIsStoppedRequests() == 0);

  auto active_thread = debugger->ActiveThread();
  BOOST_REQUIRE(active_thread);
  BOOST_TEST(active_thread->thread_id == thread_id);
  BOOST_TEST(active_thread->stopped);
  BOOST_TEST(IsStoppedRequests(thread_id) > 0);

  // Subsequent accesses should not repeat the lookup.
  auto requests = TotalIsStoppedRequests();
  auto again = debugger->ActiveThread();
  BOOST_TEST(again == active_thread);
  BOOST_TEST(TotalIsStoppedRequests() == requests);
}

DEBUGGER_TEST_CASE(StopCommandResolvesActiveThreadOnceWithoutStoppedThreads) {
  Bootup();
  server->AddThread("test_thread");
  ConnectAndObserve();

  // A "stop" leaves every thread reporting as not stopped.
  StopTarget();
  AwaitQuiescence();

  BOOST_TEST(TotalIsStoppedRequests() == 0);

  auto previous = debugger->ActiveThreadID();
  auto requests = TotalIsStoppedRequests();
  BOOST_TEST(requests > 0);

  BOOST_TEST((debugger->ActiveThreadID() == previous));
  BOOST_TEST(TotalIsStoppedRequests() == requests);
}

DEBUGGER_TEST_CASE(HaltAllUsesBreakNotificationWithoutPolling) {
  Bootup();
  AwaitStartupComplete();
  server->AddThread("first_thread");
  uint32_t second_thread = server->AddThread("second_thread");
  ConnectAndObserve();

  // Make a thread that will not be halted the active thread, so that any
  // polling would interrogate it.
  BOOST_REQUIRE(debugger->SetActiveThread(second_thread));

  BOOST_REQUIRE(debugger->HaltAll());
  // HaltAll may return while the break notification is still being processed.
  BOOST_REQUIRE(AwaitBreakpointNotifications(1));
  AwaitQuiescence();

  // The break notification that follows the halt identifies the halted
  // thread, so other threads should not have been interrogated.
  auto active_thread = debugger->ActiveThread();
  BOOST_REQUIRE(active_thread);
  BOOST_TEST(active_thread->thread_id != second_thread);
  BOOST_TEST(active_thread->stopped);
  BOOST_TEST(TotalIsStoppedRequests(active_thread->thread_id) == 0);
}

DEBUGGER_TEST_CASE(HaltAllWhileStoppedFindsStoppedThread) {
  Bootup();
  AwaitStartupComplete();
  server->AddThread("first_thread");
  uint32_t second_thread = server->AddThread("second_thread");
  ConnectAndObserve();

  // A stop without a thread notification leaves the active thread unresolved;
  // halting a stopped target produces no notifications at all.
  BOOST_REQUIRE(
      server->SimulateStopWithoutThreadNotification(second_thread, "debugstr"));
  BOOST_REQUIRE(AwaitStoppedNotifications(1));
  AwaitQuiescence();

  BOOST_REQUIRE(debugger->HaltAll());
  AwaitQuiescence();

  auto active_thread_id = debugger->ActiveThreadID();
  BOOST_REQUIRE(active_thread_id.has_value());
  BOOST_TEST(*active_thread_id == second_thread);
}

DEBUGGER_TEST_CASE(ExplicitSetActiveThreadSupersedesLazyResolution) {
  Bootup();
  server->AddThread("first_thread");
  uint32_t second_thread = server->AddThread("second_thread");
  ConnectAndObserve();

  StopTarget();
  AwaitQuiescence();

  BOOST_REQUIRE(debugger->SetActiveThread(second_thread));

  auto active_thread_id = debugger->ActiveThreadID();
  BOOST_REQUIRE(active_thread_id.has_value());
  BOOST_TEST(*active_thread_id == second_thread);
  BOOST_TEST(TotalIsStoppedRequests() == 0);
}

DEBUGGER_TEST_CASE(HaltAllResumingIfNeededAfterStopCommandHaltsThread) {
  Bootup();
  server->AddThread("test_thread");
  ConnectAndObserve();

  // A "stop" leaves every thread reporting as not stopped and XBDM defers any
  // subsequent "halt" until execution resumes.
  StopTarget();
  AwaitQuiescence();

  BOOST_REQUIRE(debugger->HaltAllResumingIfNeeded());
  // The halt takes effect on resume and is announced by a break notification.
  BOOST_REQUIRE(AwaitBreakpointNotifications(1));

  auto active_thread = debugger->ActiveThread();
  BOOST_REQUIRE(active_thread);
  BOOST_TEST(active_thread->stopped);
  BOOST_TEST(server->GetExecutionState() == S_STOPPED);
}

//! After resuming to apply a deferred halt, the halted thread is taken from
//! the resulting break notification rather than by polling every thread, so
//! the notifications have been processed by the time the halt is reported.
DEBUGGER_TEST_CASE(HaltAllResumingIfNeededAfterStopWaitsForBreak) {
  Bootup();
  server->AddThread("first_thread");
  server->AddThread("second_thread");
  ConnectAndObserve();
  StopTarget();
  AwaitQuiescence();

  // The "halt" is processed after the initial search for a stopped thread and
  // before the resume.
  auto isstopped_at_resume = RecordIsStoppedRequestsAt("halt");

  BOOST_REQUIRE(debugger->HaltAllResumingIfNeeded());
  // The debugger's break handler continues after making the thread active, and
  // must finish before the fixture is torn down.
  BOOST_REQUIRE(AwaitBreakpointNotifications(1));

  auto active_thread = debugger->ActiveThread();
  BOOST_REQUIRE(active_thread);
  BOOST_TEST(active_thread->stopped);
  // Only the halted thread is queried after resuming, and only once, by the
  // break notification handler fetching its stop reason.
  BOOST_REQUIRE(!isstopped_at_resume->empty());
  for (const auto& thread : debugger->Threads()) {
    auto thread_id = thread->thread_id;
    BOOST_TEST_CONTEXT("thread " << thread_id) {
      auto before = (*isstopped_at_resume)[thread_id];
      auto after = IsStoppedRequests(thread_id);
      if (thread_id == active_thread->thread_id) {
        BOOST_TEST(after - before <= 1u);
      } else {
        BOOST_TEST(after == before);
      }
    }
  }
  BOOST_TEST(debugger->CurrentKnownState() == S_STOPPED);
}

//! XBDM defers a "halt" requested while execution is stopped until execution
//! next resumes, where it would produce an unexpected break, so HaltAll must
//! not send one when a thread is already halted.
DEBUGGER_TEST_CASE(HaltAllWhileStoppedAtBreakpointDoesNotHalt) {
  Bootup();
  server->AddThread("first_thread", 0x80001000);
  uint32_t second_thread = server->AddThread("second_thread", 0x80002000);
  ConnectAndObserve();

  BOOST_REQUIRE(server->SimulateExecutionBreakpoint(0x80002000, second_thread));
  BOOST_REQUIRE(AwaitBreakpointNotifications(1));
  AwaitQuiescence();

  std::atomic<uint32_t> halt_requests{0};
  server->SetAfterCommandHandler(
      "halt", [&halt_requests](const std::string&) { ++halt_requests; });

  BOOST_REQUIRE(debugger->HaltAll());
  BOOST_TEST(halt_requests == 0u);
  auto active_thread_id = debugger->ActiveThreadID();
  BOOST_REQUIRE(active_thread_id.has_value());
  BOOST_TEST(*active_thread_id == second_thread);
}

BOOST_AUTO_TEST_SUITE_END()
