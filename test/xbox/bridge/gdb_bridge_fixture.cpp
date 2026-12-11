#include "gdb_bridge_fixture.h"

#include <boost/test/unit_test.hpp>
#include <cstdio>
#include <thread>

#include "configure_test.h"
#include "notification/xbdm_notification.h"
#include "rdcp/rdcp_response_processors.h"
#include "xbox/bridge/gdb_xbox_interface.h"
#include "xbox/xbdm_context.h"

namespace xbdm_gdb_bridge::testing {

namespace {

constexpr char kSentinelPrefix[] = "gdbbridgefixturesentinel";
constexpr std::chrono::milliseconds kSentinelTimeout{500};

//! Notification used to determine when all previously posted notifications
//! have been processed.
struct NotificationSentinel : XBDMNotification {
  NotificationSentinel(const char*, const char*) {}
  [[nodiscard]] NotificationType Type() const override { return NT_CUSTOM; }
  [[nodiscard]] std::string NotificationPrefix() const override {
    return kSentinelPrefix;
  }
  std::ostream& WriteStream(std::ostream& os) const override {
    return os << "Sentinel";
  }
};

}  // namespace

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
  // Threads added by tests should not be subject to thread creation events.
  BOOST_REQUIRE(AwaitStartupComplete());

  server->SetAfterCommandHandler("isstopped", [this](const std::string& p) {
    RDCPMapResponse params(p);
    auto thread_id = params.GetOptionalDWORD("thread");
    if (thread_id.has_value()) {
      const std::lock_guard lock(isstopped_mutex_);
      ++isstopped_requests_[*thread_id];
    }
  });

  RegisterXBDMNotificationConstructor(
      kSentinelPrefix, MakeXBDMNotificationConstructor<NotificationSentinel>());
  notification_handler_id_ = interface->Context()->RegisterNotificationHandler(
      [this](const std::shared_ptr<XBDMNotification>& notification,
             XBDMContext&) {
        if (notification->NotificationPrefix() != kSentinelPrefix) {
          return;
        }
        const std::lock_guard lock(sentinel_mutex_);
        ++sentinels_received_;
        sentinel_condition_variable_.notify_all();
      });
}

GDBBridgeFixture::~GDBBridgeFixture() {
  // Handlers may still be making requests in response to a recent stop (e.g.,
  // the debugger processing a break notification), so wait for them to finish
  // before tearing down.
  AwaitNotificationProcessing();

  interface->Context()->UnregisterNotificationHandler(notification_handler_id_);
  UnregisterXBDMNotificationConstructor(kSentinelPrefix);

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

IPAddress GDBBridgeFixture::GDBListenAddress() {
  IPAddress address;
  BOOST_REQUIRE(interface->GetGDBListenAddress(address));
  return address;
}

void GDBBridgeFixture::ReconnectGDB() {
  auto address = GDBListenAddress();
  gdb.Close();
  BOOST_REQUIRE(gdb.Connect(address));
}

void GDBBridgeFixture::ExpectNoPacket() {
  auto packet = gdb.Receive(kQuietPeriod);
  BOOST_TEST(!packet.has_value(), "Unexpected packet " << packet.value_or(""));
}

void GDBBridgeFixture::ContinueAndExpectNoReply() {
  BOOST_REQUIRE(gdb.Send("vCont;c"));
  ExpectNoPacket();
}

uint32_t GDBBridgeFixture::IsStoppedRequests(uint32_t thread_id) {
  const std::lock_guard lock(isstopped_mutex_);
  auto it = isstopped_requests_.find(thread_id);
  return it == isstopped_requests_.end() ? 0 : it->second;
}

uint32_t GDBBridgeFixture::TotalIsStoppedRequests(uint32_t excluded_thread_id) {
  const std::lock_guard lock(isstopped_mutex_);
  uint32_t ret = 0;
  for (const auto& [thread_id, count] : isstopped_requests_) {
    if (thread_id != excluded_thread_id) {
      ret += count;
    }
  }
  return ret;
}

void GDBBridgeFixture::ResetIsStoppedRequests() {
  const std::lock_guard lock(isstopped_mutex_);
  isstopped_requests_.clear();
}

void GDBBridgeFixture::AwaitNotificationProcessing() {
  // Notifications are dispatched to every handler sequentially and in order,
  // so receipt of a sentinel posted after any pending notifications implies
  // that they have been processed. Processing may itself cause the mock to post
  // further notifications, so this is repeated.
  for (int i = 0; i < 2; ++i) {
    server->AwaitQuiescence();
    interface->AwaitQuiescence();

    uint32_t sentinel;
    {
      const std::lock_guard lock(sentinel_mutex_);
      sentinel = ++sentinels_sent_;
    }
    server->SimulateNotification(std::string(kSentinelPrefix) + "!\r\n");

    std::unique_lock lock(sentinel_mutex_);
    if (!sentinel_condition_variable_.wait_for(
            lock, kSentinelTimeout,
            [this, sentinel] { return sentinels_received_ >= sentinel; })) {
      // No notification channel may have been established.
      return;
    }
  }
}

std::string GDBBridgeFixture::StopReplyForThread(uint32_t thread_id) {
  char buffer[32];
  snprintf(buffer, sizeof(buffer), "T05thread:%x;", thread_id);
  return buffer;
}

bool GDBBridgeFixture::AwaitStartupComplete(uint32_t max_wait_milliseconds) {
  auto deadline = std::chrono::steady_clock::now() +
                  std::chrono::milliseconds(max_wait_milliseconds);
  while (server->IsStartingUp()) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

bool GDBBridgeFixture::AwaitState(ExecutionState state,
                                  uint32_t max_wait_milliseconds) {
  std::unique_lock lock(execution_state_mutex_);
  return execution_state_condition_variable_.wait_for(
      lock, std::chrono::milliseconds(max_wait_milliseconds),
      [this, state]() { return server->GetExecutionState() == state; });
}

}  // namespace xbdm_gdb_bridge::testing
