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
  // The server must be listening before it is added to the SelectThread. The
  // SelectThread only polls sockets that are valid when it builds its fd set,
  // and nothing wakes it once Listen() completes, so a client could otherwise
  // wait indefinitely to be accepted.
  if (!gdb_server_->Listen(address)) {
    gdb_server_.reset();
    return false;
  }

  auto removed = std::make_shared<std::promise<void>>();
  gdb_server_removed_ = removed->get_future().share();
  select_thread_->AddConnection(gdb_server_,
                                [removed]() { removed->set_value(); });
  return true;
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
  // Closing the client first stops further packets from being queued on the
  // executor. Tasks on the executor use gdb_bridge_, so they must finish before
  // it is released.
  if (gdb_bridge_) {
    gdb_bridge_->Stop();
  }
  if (gdb_executor_) {
    gdb_executor_->stop();
    gdb_executor_->join();
    gdb_executor_.reset();
  }
  if (gdb_bridge_) {
    // A client that was being connected while the executor stopped may have
    // been added to the bridge.
    gdb_bridge_->Stop();
    gdb_bridge_.reset();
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
  auto transport = std::make_shared<GDBTransport>(
      "GDB", sock, address, [this](const std::shared_ptr<GDBPacket>& packet) {
        this->OnGDBPacketReceived(packet);
      });

  // Bounce to the executor so the select thread is not blocked by any attempt
  // to communicate with XBDM.
  assert(gdb_executor_);
  boost::asio::dispatch(*gdb_executor_, [this, transport, address]() mutable {
    if (!this->WaitForPreviousGDBClientToDisconnect()) {
      LOG_XBDM(warning) << "Disallowing additional GDB connection from "
                        << address;
      transport->Close();
      return;
    }
    LOG_XBDM(trace) << "GDB channel established from " << address;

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

    if (!this->HaltForNewClient()) {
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

bool GDBXBOXInterface::WaitForPreviousGDBClientToDisconnect() const {
  // A client that reconnects immediately after disconnecting may be accepted
  // by the SelectThread before it has processed the previous client's
  // disconnection, so allow a short grace period for it to do so.
  static constexpr auto kPreviousClientDisconnectTimeout =
      std::chrono::milliseconds(250);
  static constexpr uint32_t kPollIntervalMilliseconds = 10;

  auto deadline =
      std::chrono::steady_clock::now() + kPreviousClientDisconnectTimeout;
  while (gdb_bridge_->HasGDBClient()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    WaitMilliseconds(kPollIntervalMilliseconds);
  }
  return true;
}

bool GDBXBOXInterface::HaltForNewClient() {
  for (int i = 0; i < kMaxDebuggerHaltAttempts; ++i) {
    if (!xbdm_debugger_->HaltAllResumingIfNeeded()) {
      // Every thread may have been left halted while execution continues
      // (e.g., by another XBDM client resuming execution after a halt, as
      // GDBBridge::HandleInterruptRequest once did). Halting again in that
      // state has no effect, so HaltAll never observes the "stopped" state.
      auto stopped_thread = xbdm_debugger_->GetFirstStoppedThread();
      if (!stopped_thread) {
        LOG_XBDM(trace) << "GDB: Debugger initial halt failed. Attempt "
                        << (i + 1);
        WaitMilliseconds(50);
        continue;
      }
      xbdm_debugger_->SetActiveThread(stopped_thread->thread_id);
    }

    // Even if HaltAll succeeds, execution may have been resumed with every
    // thread halted, with the notification reporting the resumption still in
    // flight. Stop execution explicitly so that the new client sees the same
    // state as after a fresh halt. "stop" succeeds if already stopped.
    if (!xbdm_debugger_->Stop() ||
        !xbdm_debugger_->WaitForState(
            S_STOPPED, XBDMDebugger::kDefaultHaltAllMaxWaitMilliseconds)) {
      LOG_XBDM(warning) << "GDB: Failed to stop execution after halt.";
    }
    return true;
  }

  return false;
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
