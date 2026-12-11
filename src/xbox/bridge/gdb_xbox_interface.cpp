#include "gdb_xbox_interface.h"

#include <boost/asio/dispatch.hpp>
#include <chrono>

#include "gdb/gdb_transport.h"
#include "net/delegating_server.h"
#include "net/select_thread.h"
#include "util/logging.h"
#include "util/timer.h"
#include "xbox/bridge/gdb_bridge.h"
#include "xbox/debugger/xbdm_debugger.h"

constexpr int kMaxDebuggerAttachAttempts = 5;
constexpr int kMaxDebuggerHaltAttempts = 5;

bool GDBXBOXInterface::StartGDBServer(const IPAddress& address) {
  StopGDBServer();
  gdb_executor_ = std::make_shared<boost::asio::thread_pool>(1);
  if (!xbdm_debugger_) {
    xbdm_debugger_ = std::make_shared<XBDMDebugger>(xbdm_context_);
  }
  gdb_bridge_ =
      std::make_shared<GDBBridge>(xbdm_context_, xbdm_debugger_, gdb_executor_);

  gdb_server_ = std::make_shared<DelegatingServer>(
      name_ + "__gdb_server", [this](int sock, IPAddress& address) {
        this->OnGDBClientConnected(sock, address);
      });
  auto removed = std::make_shared<std::promise<void>>();
  gdb_server_removed_ = removed->get_future().share();
  select_thread_->AddConnection(gdb_server_,
                                [removed]() { removed->set_value(); });

  return gdb_server_->Listen(address);
}

void GDBXBOXInterface::StopGDBServer() {
  if (gdb_server_) {
    gdb_server_->Close();
    gdb_server_.reset();

    // The SelectThread closes the listening socket asynchronously. Wait for
    // that so the port may be immediately rebound by a subsequent Listen().
    static constexpr auto kServerRemovalTimeout = std::chrono::seconds(2);
    if (gdb_server_removed_.valid() && select_thread_ &&
        select_thread_->IsRunning() &&
        gdb_server_removed_.wait_for(kServerRemovalTimeout) !=
            std::future_status::ready) {
      LOG(warning) << "Timed out waiting for GDB server to close.";
    }
    gdb_server_removed_ = {};
  }
  if (gdb_bridge_) {
    gdb_bridge_->Stop();
    gdb_bridge_.reset();
  }
  if (gdb_executor_) {
    gdb_executor_->stop();
    gdb_executor_->join();
    gdb_executor_.reset();
  }
}

bool GDBXBOXInterface::GetGDBListenAddress(IPAddress& ret) const {
  if (!gdb_server_) {
    return false;
  }

  ret = gdb_server_->Address();
  return true;
}

void GDBXBOXInterface::OnGDBClientConnected(int sock, IPAddress& address) {
  assert(gdb_bridge_);
  if (gdb_bridge_->HasGDBClient()) {
    LOG_XBDM(warning) << "Disallowing additional GDB connection from "
                      << address;
    shutdown(sock, SHUT_RDWR);
    close(sock);
    return;
  }

  LOG_XBDM(trace) << "GDB channel established from " << address;
  auto transport = std::make_shared<GDBTransport>(
      "GDB", sock, address, [this](const std::shared_ptr<GDBPacket>& packet) {
        this->OnGDBPacketReceived(packet);
      });

  // Bounce to the executor so the select thread is not blocked by any attempt
  // to communicate with XBDM.
  assert(gdb_executor_);
  boost::asio::dispatch(*gdb_executor_, [this, transport]() mutable {
    uint32_t i;

    if (!this->xbdm_debugger_->IsAttached()) {
      for (i = 0;
           i < kMaxDebuggerAttachAttempts && !this->xbdm_debugger_->Attach();
           ++i) {
        LOG_XBDM(trace) << "GDB: Debugger attach failed. Attempt " << (i + 1);
        WaitMilliseconds(50);
      }
      if (i == kMaxDebuggerAttachAttempts) {
        LOG_XBDM(error) << "GDB: Failed to attach debugger.";
        transport->Close();
        return;
      }
    }

    if (!gdb_launch_target_.empty()) {
      this->xbdm_debugger_->DebugXBE(gdb_launch_target_);
      ClearGDBLaunchTarget();
    }

    for (i = 0; i < kMaxDebuggerHaltAttempts &&
                !this->xbdm_debugger_->HaltAllResumingIfNeeded();
         ++i) {
      LOG_XBDM(trace) << "GDB: Debugger initial halt failed. Attempt "
                      << (i + 1);
      WaitMilliseconds(50);
    }
    if (i == kMaxDebuggerHaltAttempts) {
      LOG_XBDM(error) << "GDB: Failed to halt target.";
      transport->Close();
      return;
    }

    this->select_thread_->AddConnection(transport);

    if (!this->gdb_bridge_->AddTransport(transport)) {
      LOG_XBDM(error) << "Failed to add transport to GDB bridge.";
      transport->Close();
      return;
    }
  });
}

void GDBXBOXInterface::OnGDBPacketReceived(
    const std::shared_ptr<GDBPacket>& packet) {
  assert(gdb_executor_);
  boost::asio::dispatch(*gdb_executor_, [this, packet]() mutable {
    this->DispatchGDBPacket(packet);
  });
}

void GDBXBOXInterface::DispatchGDBPacket(
    const std::shared_ptr<GDBPacket>& packet) {
  gdb_bridge_->HandlePacket(*packet);
}
