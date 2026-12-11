#include "gdb_bridge_fixture.h"

#include <boost/test/unit_test.hpp>
#include <cstdio>

#include "configure_test.h"
#include "rdcp/rdcp_response_processors.h"
#include "xbox/bridge/gdb_xbox_interface.h"

namespace xbdm_gdb_bridge::testing {

GDBBridgeFixture::GDBBridgeFixture() {
  server = std::make_unique<MockXBDMServer>(TEST_MOCK_XBDM_PORT);
  BOOST_REQUIRE(server->Start());

  interface =
      std::make_shared<GDBXBOXInterface>("Client", server->GetAddress());
  interface->Start();

  server->AddExecutionStateCallback(S_STARTED, [this]() {
    execution_state_condition_variable_.notify_all();
  });

  server->SimulateBootToDashboard();
  BOOST_REQUIRE(AwaitState(S_STARTED));

  server->SetAfterCommandHandler("isstopped", [this](const std::string& p) {
    RDCPMapResponse params(p);
    auto thread_id = params.GetOptionalDWORD("thread");
    if (thread_id.has_value()) {
      const std::lock_guard lock(isstopped_mutex_);
      ++isstopped_requests_[*thread_id];
    }
  });
}

GDBBridgeFixture::~GDBBridgeFixture() {
  gdb.Close();
  if (interface) {
    interface->StopGDBServer();
    interface->Stop();
    interface.reset();
  }

  server->Stop();
  server.reset();
}

void GDBBridgeFixture::ConnectGDB() {
  BOOST_REQUIRE(interface->StartGDBServer(IPAddress("127.0.0.1", 0)));
  IPAddress address;
  BOOST_REQUIRE(interface->GetGDBListenAddress(address));
  BOOST_REQUIRE(gdb.Connect(address));
}

void GDBBridgeFixture::ContinueAndExpectNoReply() {
  BOOST_REQUIRE(gdb.Send("vCont;c"));
  auto reply = gdb.Receive(kQuietPeriod);
  BOOST_TEST(!reply.has_value(), "Unexpected reply " << reply.value_or(""));
}

uint32_t GDBBridgeFixture::IsStoppedRequests(uint32_t thread_id) {
  const std::lock_guard lock(isstopped_mutex_);
  auto it = isstopped_requests_.find(thread_id);
  return it == isstopped_requests_.end() ? 0 : it->second;
}

void GDBBridgeFixture::ResetIsStoppedRequests() {
  const std::lock_guard lock(isstopped_mutex_);
  isstopped_requests_.clear();
}

std::string GDBBridgeFixture::StopReplyForThread(uint32_t thread_id) {
  char buffer[32];
  snprintf(buffer, sizeof(buffer), "T05thread:%x;", thread_id);
  return buffer;
}

bool GDBBridgeFixture::AwaitState(ExecutionState state,
                                  uint32_t max_wait_milliseconds) {
  std::unique_lock lock(execution_state_mutex_);
  return execution_state_condition_variable_.wait_for(
      lock, std::chrono::milliseconds(max_wait_milliseconds),
      [this, state]() { return server->GetExecutionState() == state; });
}

}  // namespace xbdm_gdb_bridge::testing
