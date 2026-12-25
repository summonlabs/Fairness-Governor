// Fairness Governor - framed evidence link over real loopback sockets.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include "fairness_governor/link/link.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <exception>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "fairness_governor/core/checked.hpp"
#include "fairness_governor/core/entropy.hpp"
#include "fairness_governor/persist/codec.hpp"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace fairness_governor {
namespace {

#ifdef _WIN32
using SocketHandle = SOCKET;
using PollEntry = WSAPOLLFD;
constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;

/// Initialises Winsock exactly once and remembers whether it succeeded. The
/// result is checked rather than discarded: a process that could not start
/// Winsock must report a transport error, not fail later in a confusing way.
[[nodiscard]] bool ensure_winsock() {
  static std::once_flag once;
  static bool available = false;
  std::call_once(once, []() {
    WSADATA data {};
    available = WSAStartup(MAKEWORD(2, 2), &data) == 0;
  });
  return available;
}

[[nodiscard]] Status socket_error(std::string_view what) {
  return Status::failure(StatusCode::TransportError,
                         std::string(what) + " failed with winsock error " +
                             to_decimal(static_cast<std::uint64_t>(WSAGetLastError())));
}

void close_socket(SocketHandle handle) {
  if (handle != kInvalidSocket) {
    closesocket(handle);
  }
}

[[nodiscard]] bool would_block() {
  const int code = WSAGetLastError();
  return code == WSAETIMEDOUT || code == WSAEWOULDBLOCK || code == WSAEINTR;
}

/// Opens a TCP socket that child processes do not inherit: an inherited copy
/// would keep the port or the connection open after this process closed it.
[[nodiscard]] SocketHandle open_socket() {
  return ::WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0,
                      WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
}

/// Every wait goes through poll_sockets(), so no call on the socket may block.
[[nodiscard]] bool prepare_socket(SocketHandle handle) {
  u_long enabled = 1;
  (void)SetHandleInformation(reinterpret_cast<HANDLE>(handle), HANDLE_FLAG_INHERIT, 0);
  return ::ioctlsocket(handle, FIONBIO, &enabled) == 0;
}

[[nodiscard]] int poll_sockets(std::vector<PollEntry>& entries, std::uint32_t milliseconds) {
  return ::WSAPoll(entries.data(), static_cast<ULONG>(entries.size()),
                   static_cast<INT>(milliseconds));
}

[[nodiscard]] std::ptrdiff_t receive_some(SocketHandle handle, std::uint8_t* out,
                                          std::size_t size) {
  const int chunk = static_cast<int>(std::min<std::size_t>(size, 1u << 16));
  return ::recv(handle, reinterpret_cast<char*>(out), chunk, 0);
}

[[nodiscard]] std::ptrdiff_t send_some(SocketHandle handle, const std::uint8_t* data,
                                       std::size_t size) {
  const int chunk = static_cast<int>(std::min<std::size_t>(size, 1u << 16));
  return ::send(handle, reinterpret_cast<const char*>(data), chunk, 0);
}

void end_sending(SocketHandle handle) { (void)::shutdown(handle, SD_SEND); }
#else
using SocketHandle = int;
using PollEntry = pollfd;
constexpr SocketHandle kInvalidSocket = -1;
#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

[[nodiscard]] bool ensure_winsock() { return true; }

[[nodiscard]] Status socket_error(std::string_view what) {
  return Status::failure(StatusCode::TransportError,
                         std::string(what) + " failed with error " +
                             to_decimal(static_cast<std::uint64_t>(errno)));
}

void close_socket(SocketHandle handle) {
  if (handle != kInvalidSocket) {
    ::close(handle);
  }
}

[[nodiscard]] bool would_block() {
  return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

/// Opens a TCP socket that child processes do not inherit: an inherited copy
/// would keep the port or the connection open after this process closed it.
[[nodiscard]] SocketHandle open_socket() {
  const SocketHandle handle = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (handle != kInvalidSocket) {
    (void)::fcntl(handle, F_SETFD, FD_CLOEXEC);
  }
  return handle;
}

/// Every wait goes through poll_sockets(), so no call on the socket may block.
[[nodiscard]] bool prepare_socket(SocketHandle handle) {
#ifdef SO_NOSIGPIPE
  const int enabled = 1;
  (void)::setsockopt(handle, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
  (void)::fcntl(handle, F_SETFD, FD_CLOEXEC);
  const int flags = ::fcntl(handle, F_GETFL, 0);
  return flags >= 0 && ::fcntl(handle, F_SETFL, flags | O_NONBLOCK) == 0;
}

[[nodiscard]] int poll_sockets(std::vector<PollEntry>& entries, std::uint32_t milliseconds) {
  return ::poll(entries.data(), static_cast<nfds_t>(entries.size()),
                static_cast<int>(milliseconds));
}

[[nodiscard]] std::ptrdiff_t receive_some(SocketHandle handle, std::uint8_t* out,
                                          std::size_t size) {
  return ::recv(handle, out, size, 0);
}

[[nodiscard]] std::ptrdiff_t send_some(SocketHandle handle, const std::uint8_t* data,
                                       std::size_t size) {
  return ::send(handle, data, size, kSendFlags);
}

void end_sending(SocketHandle handle) { (void)::shutdown(handle, SHUT_WR); }
#endif

/// Longest wait for a peer that does not take what is sent to it.
constexpr std::uint32_t kSendBudgetMs = 5000;
/// Longest single wait before the stop flag is looked at again.
constexpr std::uint32_t kStopCheckMs = 50;
/// Idle polls a client waits for an answer. The server may be saving a window,
/// and saving may wait for another governor on the same store.
constexpr std::uint32_t kClientIdlePolls = 100;

/// Waits until the socket can be read or written. False when the time is over.
/// An error counts as ready: the call that follows reports it.
[[nodiscard]] bool wait_ready(SocketHandle handle, bool for_read, std::uint32_t milliseconds) {
  PollEntry entry {};
  entry.fd = handle;
  entry.events = static_cast<short>(for_read ? POLLIN : POLLOUT);
  std::vector<PollEntry> entries{entry};
  return poll_sockets(entries, std::min<std::uint32_t>(milliseconds, 1u << 30)) != 0;
}

[[nodiscard]] Status write_all(SocketHandle handle, const std::uint8_t* data, std::size_t size,
                               const std::atomic<bool>& stop) {
  std::size_t offset = 0;
  std::uint32_t waited = 0;
  while (offset < size) {
    const std::ptrdiff_t sent = send_some(handle, data + offset, size - offset);
    if (sent > 0) {
      offset += static_cast<std::size_t>(sent);
      waited = 0;
      continue;
    }
    if (sent == 0 || !would_block()) {
      return socket_error("send");
    }
    if (!wait_ready(handle, false, kStopCheckMs)) {
      waited += kStopCheckMs;
      // A peer that never reads must not hold this thread or a shutdown.
      if (waited >= kSendBudgetMs || stop.load(std::memory_order_acquire)) {
        return Status(StatusCode::TransportError, "the peer does not read what is sent to it");
      }
    }
  }
  return Status::success();
}

struct InboundFrame {
  FrameHeader header;
  ByteBuffer payload;
  /// True once at least one byte of the frame arrived.
  bool started{false};
};

/// Reads exactly `size` bytes, counting consecutive idle polls against
/// `idle_polls`. A stalled peer is dropped rather than holding a worker slot.
[[nodiscard]] Status read_exact(SocketHandle handle, std::uint8_t* out, std::size_t size,
                                const std::atomic<bool>& stop, std::uint32_t poll_ms,
                                std::uint32_t idle_polls, bool& started, bool& closed) {
  std::size_t offset = 0;
  std::uint32_t idle = 0;
  while (offset < size) {
    if (stop.load(std::memory_order_acquire)) {
      closed = true;
      return Status(StatusCode::LinkClosed, "link is stopping");
    }
    if (!wait_ready(handle, true, poll_ms)) {
      if (++idle > idle_polls) {
        return Status(StatusCode::IdleTimeout, started ? "peer went idle inside a frame"
                                                       : "peer went idle between frames");
      }
      continue;
    }
    const std::ptrdiff_t received = receive_some(handle, out + offset, size - offset);
    if (received == 0) {
      closed = true;
      return started ? Status(StatusCode::Truncated, "peer closed the link inside a frame")
                     : Status(StatusCode::LinkClosed, "peer closed the link between frames");
    }
    if (received < 0) {
      if (would_block()) {
        continue;
      }
      closed = true;
      return socket_error("recv");
    }
    idle = 0;
    started = true;
    offset += static_cast<std::size_t>(received);
  }
  return Status::success();
}

/// Reads one complete frame. A short read at a frame boundary is closure; a
/// short read inside a frame is a truncated frame and is reported as such.
[[nodiscard]] Status read_frame(SocketHandle handle, std::uint32_t max_payload,
                                const std::atomic<bool>& stop, std::uint32_t poll_ms,
                                std::uint32_t idle_polls, InboundFrame& out, bool& closed) {
  std::uint8_t header_bytes[kFrameHeaderSize];
  const Status header_read = read_exact(handle, header_bytes, kFrameHeaderSize, stop, poll_ms,
                                        idle_polls, out.started, closed);
  if (!header_read.ok()) {
    return header_read;
  }
  const Status header_status =
      decode_frame_header(header_bytes, kFrameHeaderSize, out.header, max_payload);
  if (!header_status.ok()) {
    return header_status;
  }
  out.payload.assign(out.header.payload_length, 0);
  if (!out.payload.empty()) {
    const Status payload_read = read_exact(handle, out.payload.data(), out.payload.size(), stop,
                                           poll_ms, idle_polls, out.started, closed);
    if (!payload_read.ok()) {
      return payload_read;
    }
  }
  return verify_frame_payload(out.header, out.payload.data(), out.payload.size());
}

/// Ends a connection whose peer was just told why. Closing with unread bytes
/// resets the connection and can destroy the reason before the peer reads it, so
/// what the peer still sends is dropped first, for a bounded time.
void finish_refused(SocketHandle handle, const std::atomic<bool>& stop) {
  end_sending(handle);
  std::uint8_t waste[4096];
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (!stop.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < end) {
    if (!wait_ready(handle, true, kStopCheckMs)) {
      continue;
    }
    const std::ptrdiff_t received = receive_some(handle, waste, sizeof(waste));
    if (received == 0 || (received < 0 && !would_block())) {
      return;
    }
  }
}

/// The reason inside an error frame. An error that names no known failure is
/// itself malformed; in particular it can never read as success.
[[nodiscard]] Status decode_error_frame(const ByteBuffer& payload) {
  ByteReader reader(payload.data(), payload.size());
  std::uint16_t raw = 0;
  std::string detail;
  if (reader.u16(raw) && reader.blob(detail, kMaxFrameDetailBytes) && reader.empty()) {
    const StatusCode code = static_cast<StatusCode>(raw);
    if (code != StatusCode::Ok && to_string(code) != "UNKNOWN_STATUS") {
      return Status(code, detail);
    }
  }
  return Status(StatusCode::FrameInvalid, "the peer sent a malformed error frame");
}

/// Reads an IPv4 literal. An empty host and "localhost" are the loopback address.
[[nodiscard]] bool parse_address(const std::string& host, in_addr& out) {
  if (host.empty() || host == "localhost") {
    out.s_addr = htonl(INADDR_LOOPBACK);
    return true;
  }
  return ::inet_pton(AF_INET, host.c_str(), &out) == 1;
}

}  // namespace

// --- Server ------------------------------------------------------------------

struct EvidenceLinkServer::Impl {
  FairnessGovernor* governor{nullptr};
  LinkServerOptions options{};
  SocketHandle listener{kInvalidSocket};
  std::uint16_t port{0};
  std::string address;
  std::atomic<bool> stop{false};
  std::atomic<bool> stopped{false};
  /// True while the accept loop is executing on some thread. Guarded by
  /// serving_mutex, so shutdown() can never overlook a loop that just began.
  bool serving{false};
  bool retired{false};
  std::mutex serving_mutex;
  std::condition_variable serving_changed;
  std::mutex shutdown_mutex;

  /// Connections being served, counted when they are admitted.
  std::uint32_t active_workers{0};
  std::mutex slots_mutex;
  std::condition_variable slot_freed;

  /// The incarnation that holds a publisher identity, and the ones it replaced.
  struct Publisher {
    Incarnation holder{};
    std::uint32_t sessions{0};
    std::uint32_t waiting{0};
    std::vector<BootId> fenced;
  };
  std::mutex publishers_mutex;
  std::condition_variable publisher_released;
  std::map<std::uint64_t, Publisher> publishers;

  mutable std::mutex stats_mutex;
  LinkStats stats{};

  struct Worker {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> done;
  };
  std::mutex workers_mutex;
  std::vector<Worker> workers;

  void record(const std::function<void(LinkStats&)>& update) {
    std::lock_guard<std::mutex> guard(stats_mutex);
    update(stats);
  }

  [[nodiscard]] LinkStats snapshot() const {
    std::lock_guard<std::mutex> guard(stats_mutex);
    return stats;
  }

  /// Takes one of the max_connections places. A session that is just ending gets
  /// a moment to give its place back before the new connection is refused.
  [[nodiscard]] bool take_slot() {
    std::unique_lock<std::mutex> lock(slots_mutex);
    (void)slot_freed.wait_for(lock, std::chrono::milliseconds(200),
                              [this]() { return active_workers < options.max_connections; });
    if (active_workers >= options.max_connections) {
      return false;
    }
    ++active_workers;
    return true;
  }

  void free_slot() {
    std::lock_guard<std::mutex> guard(slots_mutex);
    --active_workers;
    slot_freed.notify_all();
  }

  /// Binds a publisher identity to one incarnation for as long as it has a
  /// session. Another incarnation takes over only after that, and the one it
  /// replaced never returns.
  [[nodiscard]] Status claim_publisher(PublisherId publisher, const Incarnation& incarnation) {
    constexpr std::size_t kMaxFencedBoots = 64;
    constexpr std::size_t kMaxPublishers = 1024;
    std::unique_lock<std::mutex> lock(publishers_mutex);
    Publisher& entry = publishers[publisher.value()];
    ++entry.waiting;  // keeps the entry in place while this call waits
    const auto held_by_another = [&entry, &incarnation]() {
      return entry.sessions != 0 && entry.holder != incarnation;
    };
    // The previous process may have ended this very moment.
    for (int turn = 0; held_by_another() && turn < 20 && !stop.load(std::memory_order_acquire);
         ++turn) {
      (void)publisher_released.wait_for(lock, std::chrono::milliseconds(kStopCheckMs));
    }
    --entry.waiting;
    Status refused = Status::success();
    if (std::find(entry.fenced.begin(), entry.fenced.end(), incarnation.boot) !=
            entry.fenced.end() ||
        (entry.holder.boot == incarnation.boot && incarnation.ordinal < entry.holder.ordinal)) {
      refused = Status(StatusCode::StaleIncarnation,
                       "a later incarnation of this publisher has taken over");
    } else if (held_by_another()) {
      refused = Status(StatusCode::IncarnationMismatch,
                       "another incarnation holds this publisher identity");
    }
    if (!refused.ok()) {
      return refused;
    }
    if (entry.holder.valid() && entry.holder.boot != incarnation.boot) {
      if (entry.fenced.size() >= kMaxFencedBoots) {
        entry.fenced.erase(entry.fenced.begin());
      }
      entry.fenced.push_back(entry.holder.boot);
    }
    entry.holder = incarnation;
    ++entry.sessions;
    for (auto it = publishers.begin();
         publishers.size() > kMaxPublishers && it != publishers.end();) {
      it = it->second.sessions == 0 && it->second.waiting == 0 ? publishers.erase(it)
                                                               : std::next(it);
    }
    return refused;
  }

  void release_publisher(PublisherId publisher) {
    std::lock_guard<std::mutex> guard(publishers_mutex);
    const auto entry = publishers.find(publisher.value());
    if (entry != publishers.end() && entry->second.sessions > 0) {
      --entry->second.sessions;
    }
    publisher_released.notify_all();
  }

  /// Evaluates the staged window `request` names and commits it durably. Fails
  /// when the window is not committed, so that nobody confirms it.
  [[nodiscard]] Status commit_window(EvaluationRequest request) {
    for (;;) {
      // One atomic read: mixing separately read generations could bind a request
      // to a policy/epoch combination that never existed.
      const LiveAuthority before = governor->authority();
      request.policy_id = before.policy_id;
      request.policy_generation = before.policy_generation;
      request.epoch = before.epoch;
      Status result = Status::success();
      Result<FairnessDecision> decision = governor->evaluate(request);
      if (!decision.ok()) {
        result = decision.status();
      } else if (std::none_of(decision.value().subjects.begin(), decision.value().subjects.end(),
                              [](const SubjectFairnessState& state) { return state.has_authority; })) {
        // Committing this would consume the window without judging anyone.
        result = decision.value().outcome == Outcome::Unknown
                     ? Status(StatusCode::EvidenceMissing, "the evidence covers no governed subject")
                     : Status(StatusCode::StaleEvidence,
                              "the evidence has no authority under the live policy and epoch");
      } else {
        result = governor->commit(decision.value());
      }
      if (result.ok()) {
        return result;
      }
      // Another session may have committed or installed something in between; the
      // window is then judged again against the new state.
      const LiveAuthority after = governor->authority();
      const bool moved = after.accounting_generation != before.accounting_generation ||
                         after.policy_generation != before.policy_generation ||
                         after.epoch != before.epoch;
      if (!moved || after.last_committed_window.value() >= request.window.value()) {
        return result;
      }
    }
  }

  [[nodiscard]] Status send_frame(SocketHandle handle, FrameKind kind, const ByteBuffer& payload,
                                  std::uint64_t session, SequenceNumber sequence,
                                  std::uint16_t flags) {
    FrameHeader header;
    header.kind = kind;
    header.flags = flags;
    const LiveAuthority live = governor->authority();
    header.session_id = session;
    header.epoch = live.epoch;
    header.publisher = PublisherId::none();
    header.publisher_boot = live.governor.boot;
    header.publisher_ordinal = live.governor.ordinal;
    header.sequence = sequence;
    const ByteBuffer frame = encode_frame(header, payload);
    const Status status = write_all(handle, frame.data(), frame.size(), stop);
    if (status.ok()) {
      record([&](LinkStats& value) { value.bytes_sent += frame.size(); });
    }
    return status;
  }

  /// Best-effort error report. Every call site is already terminating the
  /// connection, so a failure to deliver the diagnostic changes nothing.
  void send_error(SocketHandle handle, std::uint64_t session, StatusCode code,
                  const std::string& detail) {
    ByteBuffer payload;
    ByteWriter writer(payload);
    writer.u16(static_cast<std::uint16_t>(code));
    writer.blob(detail.size() > kMaxFrameDetailBytes ? detail.substr(0, kMaxFrameDetailBytes)
                                                     : detail);
    (void)send_frame(handle, FrameKind::Error, payload, session, 0, kFrameFlagNone);
  }

  /// Tells the peer why its connection ends and lets it read the reason.
  void refuse(SocketHandle handle, std::uint64_t session, StatusCode code,
              const std::string& detail) {
    send_error(handle, session, code, detail);
    finish_refused(handle, stop);
  }

  void refuse_handshake(SocketHandle handle, StatusCode code, const std::string& detail) {
    record([](LinkStats& value) { ++value.handshakes_rejected; });
    const LiveAuthority live = governor->authority();
    HelloAck ack;
    ack.code = code;
    ack.epoch = live.epoch;
    ack.server_boot = live.governor.boot;
    ack.server_ordinal = live.governor.ordinal;
    ack.detail = detail;
    (void)send_frame(handle, FrameKind::HelloAck, encode_hello_ack(ack), 0, 0, kFrameFlagNone);
    finish_refused(handle, stop);
  }

  void request_shutdown() {
    record([](LinkStats& value) { ++value.shutdown_requests; });
    stop.store(true, std::memory_order_release);
  }

  void serve_connection(SocketHandle handle) {
    struct PublisherScope {
      Impl* impl;
      PublisherId publisher{};
      ~PublisherScope() {
        if (publisher.valid()) {
          impl->release_publisher(publisher);
        }
      }
    } claimed{this};

    std::uint64_t session = 0;
    SequenceNumber expected = 1;
    InboundFrame frame;
    bool closed = false;

    // --- Handshake ---------------------------------------------------------
    Status status = read_frame(handle, options.max_payload, stop, options.receive_poll_ms,
                               options.idle_polls, frame, closed);
    if (!status.ok()) {
      record([&](LinkStats& value) {
        ++value.frames_rejected;
        // A peer that connects and leaves without sending anything is a probe,
        // and a peer that connects and then goes silent is an abandoned
        // connection. Neither is a rejected handshake; everything else is, and
        // is counted with its specific cause.
        if (status.code() == StatusCode::IdleTimeout) {
          ++value.connections_idle_dropped;
        } else if (status.code() != StatusCode::LinkClosed) {
          ++value.handshakes_rejected;
        }
        if (status.code() == StatusCode::ChecksumMismatch) {
          ++value.checksum_failures;
        } else if (status.code() == StatusCode::FrameTooLarge) {
          ++value.oversized_frames;
        }
      });
      if (!closed && status.code() != StatusCode::IdleTimeout) {
        refuse(handle, 0, status.code(), status.detail_text());
      }
      return;
    }
    record([&](LinkStats& value) { ++value.frames_received; });
    if (frame.header.kind != FrameKind::Hello) {
      record([](LinkStats& value) { ++value.handshakes_rejected; });
      refuse(handle, 0, StatusCode::HandshakeRejected, "expected a HELLO frame");
      return;
    }
    if (!frame.payload.empty()) {
      record([](LinkStats& value) { ++value.handshakes_rejected; });
      refuse(handle, 0, StatusCode::FrameInvalid, "a HELLO frame carries no payload");
      return;
    }
    if (!frame.header.publisher.valid() || !frame.header.publisher_boot.valid() ||
        frame.header.publisher_ordinal == 0) {
      record([](LinkStats& value) { ++value.handshakes_rejected; });
      refuse(handle, 0, StatusCode::HandshakeRejected,
             "publisher identity or incarnation is missing");
      return;
    }
    if (frame.header.epoch != governor->authority().epoch) {
      refuse_handshake(handle, StatusCode::StaleEpoch,
                       "publisher epoch is not the live fabric epoch");
      return;
    }
    if (governor->shutting_down()) {
      record([](LinkStats& value) { ++value.handshakes_rejected; });
      refuse(handle, 0, StatusCode::ShuttingDown, "governor is shutting down");
      return;
    }
    const PublisherId publisher = frame.header.publisher;
    const Incarnation incarnation = frame.header.publisher_incarnation();
    status = claim_publisher(publisher, incarnation);
    if (!status.ok()) {
      refuse_handshake(handle, status.code(), status.detail_text());
      return;
    }
    claimed.publisher = publisher;
    // Fresh for every session: frames of an earlier session, also of one granted
    // before a restart, never fit a later one.
    session = make_boot_id().value();
    {
      HelloAck ack;
      const LiveAuthority live = governor->authority();
      ack.code = StatusCode::Ok;
      ack.session_id = session;
      ack.epoch = live.epoch;
      ack.max_payload = options.max_payload;
      ack.server_boot = live.governor.boot;
      ack.server_ordinal = live.governor.ordinal;
      ack.policy_id = live.policy_id;
      ack.policy_generation = live.policy_generation;
      ack.accounting_generation = live.accounting_generation;
      ack.detail = "handshake accepted";
      status = send_frame(handle, FrameKind::HelloAck, encode_hello_ack(ack), session, 0,
                          kFrameFlagNone);
    }
    record([](LinkStats& value) { ++value.handshakes_completed; });
    if (!status.ok()) {
      return;
    }
    if ((frame.header.flags & kFrameFlagRequestShutdown) != 0) {
      request_shutdown();
      return;
    }

    // --- Frame loop --------------------------------------------------------
    for (;;) {
      if (stop.load(std::memory_order_acquire)) {
        return;
      }
      frame = InboundFrame{};
      closed = false;
      status = read_frame(handle, options.max_payload, stop, options.receive_poll_ms,
                          options.idle_polls, frame, closed);
      if (!status.ok()) {
        record([&](LinkStats& value) {
          if (frame.started) {
            ++value.frames_rejected;
          }
          if (status.code() == StatusCode::ChecksumMismatch) {
            ++value.checksum_failures;
          } else if (status.code() == StatusCode::FrameTooLarge) {
            ++value.oversized_frames;
          } else if (status.code() == StatusCode::IdleTimeout) {
            ++value.connections_idle_dropped;
          }
        });
        if (!closed) {
          refuse(handle, session, status.code(), status.detail_text());
        }
        return;
      }
      record([&](LinkStats& value) {
        ++value.frames_received;
        value.bytes_received += frame.payload.size() + kFrameHeaderSize;
      });
      if (frame.header.session_id != session) {
        record([](LinkStats& value) { ++value.frames_rejected; });
        refuse(handle, session, StatusCode::FrameInvalid, "frame session does not match");
        return;
      }
      if (frame.header.publisher != publisher ||
          frame.header.publisher_incarnation() != incarnation) {
        record([](LinkStats& value) { ++value.frames_rejected; });
        refuse(handle, session, StatusCode::IncarnationMismatch,
               "frame names another publisher than its handshake");
        return;
      }
      if (frame.header.epoch != governor->authority().epoch) {
        record([](LinkStats& value) { ++value.frames_rejected; });
        refuse(handle, session, StatusCode::StaleEpoch, "frame epoch is not the live epoch");
        return;
      }
      switch (frame.header.kind) {
        case FrameKind::Goodbye: {
          if (!frame.payload.empty()) {
            record([](LinkStats& value) { ++value.frames_rejected; });
            refuse(handle, session, StatusCode::FrameInvalid, "a GOODBYE frame carries no payload");
            return;
          }
          if ((frame.header.flags & kFrameFlagRequestShutdown) != 0) {
            (void)send_frame(handle, FrameKind::Goodbye, ByteBuffer{}, session, expected,
                             kFrameFlagNone);
            request_shutdown();
          }
          return;
        }
        case FrameKind::Evidence: {
          if (frame.header.sequence < expected) {
            record([](LinkStats& value) {
              ++value.frames_rejected;
              ++value.sequence_violations;
            });
            refuse(handle, session, StatusCode::SequenceViolation,
                   "frame sequence went backwards");
            return;
          }
          if (frame.header.sequence > expected) {
            record([](LinkStats& value) {
              ++value.frames_rejected;
              ++value.sequence_violations;
            });
            refuse(handle, session, StatusCode::SequenceViolation, "frame sequence skipped");
            return;
          }
          ++expected;
          EvidenceSnapshot snapshot;
          const Status decode = codec::decode_evidence(frame.payload, snapshot);
          EvidenceAck ack;
          ack.snapshot = snapshot.id;
          ack.generation = snapshot.generation;
          ack.accounting_generation = governor->accounting_generation();
          if (!decode.ok()) {
            ack.code = decode.code();
            ack.detail = std::string(decode.detail());
            record([](LinkStats& value) { ++value.evidence_rejected; });
          } else {
            EvaluationRequest request;
            request.evidence_id = snapshot.id;
            request.evidence_generation = snapshot.generation;
            request.window = snapshot.window;
            request.window_generation = snapshot.window_generation;
            request.now_ns = snapshot.captured_at_ns;
            request.request_id = snapshot.sequence;
            Result<IngestResult> ingested = governor->ingest_evidence(std::move(snapshot));
            if (ingested.ok()) {
              ack.code = ingested.value().disposition == IngestResult::Disposition::Staged
                             ? StatusCode::Ok
                             : StatusCode::Duplicate;
              ack.disposition = ingested.value().disposition == IngestResult::Disposition::Staged
                                    ? 0
                                    : 1;
              ack.detail = "evidence accepted";
              record([&](LinkStats& value) {
                if (ack.disposition == 0) {
                  ++value.evidence_accepted;
                } else {
                  ++value.evidence_duplicate;
                }
              });
              if (options.evaluate_on_ingest) {
                // Staging and committing are separate authoritative steps, and the
                // publisher hears yes only after the second. A duplicate names a
                // window that is staged but not committed, because a committed one
                // is refused above: this is the retry after a failed commit.
                const Status committed = commit_window(request);
                if (committed.ok()) {
                  record([](LinkStats& value) { ++value.windows_committed; });
                } else {
                  record([](LinkStats& value) { ++value.evaluations_failed; });
                  ack.code = committed.code();
                  ack.detail = "evidence is staged but its window is not committed: " +
                               committed.detail_text();
                }
              }
              ack.accounting_generation = governor->accounting_generation();
            } else {
              ack.code = ingested.code();
              ack.detail = std::string(ingested.status().detail());
              record([](LinkStats& value) { ++value.evidence_rejected; });
            }
          }
          if (ack.code == StatusCode::Duplicate && ack.disposition == 0) {
            // As an answer DUPLICATE means "already accepted". Evidence that names
            // one subject twice is refused, and the publisher must see that.
            ack.code = StatusCode::EvidenceContradictory;
          }
          const Status sent = send_frame(handle, FrameKind::EvidenceAck,
                                         encode_evidence_ack(ack), session, frame.header.sequence,
                                         kFrameFlagNone);
          if ((frame.header.flags & kFrameFlagRequestShutdown) != 0) {
            request_shutdown();
          }
          if (!sent.ok()) {
            return;
          }
          break;
        }
        default: {
          record([](LinkStats& value) { ++value.frames_rejected; });
          refuse(handle, session, StatusCode::FrameInvalid, "unexpected frame kind");
          return;
        }
      }
    }
  }

  void run_worker(SocketHandle handle, std::shared_ptr<std::atomic<bool>> done) {
    try {
      serve_connection(handle);
    } catch (const std::exception&) {
      // One connection never ends the process, whatever it ran out of.
      try {
        refuse(handle, 0, StatusCode::Busy, "the server is out of resources");
      } catch (const std::exception&) {
        end_sending(handle);
      }
    }
    close_socket(handle);
    free_slot();
    done->store(true, std::memory_order_release);
  }

  /// Retires finished workers. The registry lock is held only to move finished
  /// entries out; the joins happen outside it.
  void prune_workers() {
    std::vector<Worker> finished;
    {
      std::lock_guard<std::mutex> guard(workers_mutex);
      auto it = workers.begin();
      while (it != workers.end()) {
        if (it->done->load(std::memory_order_acquire)) {
          finished.push_back(std::move(*it));
          it = workers.erase(it);
        } else {
          ++it;
        }
      }
    }
    for (Worker& worker : finished) {
      if (worker.thread.joinable()) {
        worker.thread.join();
      }
    }
  }
};

EvidenceLinkServer::EvidenceLinkServer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

EvidenceLinkServer::~EvidenceLinkServer() {
  if (impl_ != nullptr) {
    (void)shutdown();
  }
}

Result<std::unique_ptr<EvidenceLinkServer>> EvidenceLinkServer::start(
    FairnessGovernor& governor, LinkServerOptions options) {
  if (!ensure_winsock()) {
    return Status(StatusCode::TransportError, "the socket subsystem could not be initialised");
  }
  if (options.max_payload == 0 || options.max_payload > kMaxFramePayloadBytes) {
    return Status(StatusCode::OutOfRange, "max payload is outside the permitted range");
  }
  if (options.max_connections == 0 || options.max_connections > 64) {
    return Status(StatusCode::OutOfRange, "max connections is outside the permitted range");
  }
  options.receive_poll_ms = std::max<std::uint32_t>(options.receive_poll_ms, 20);

  auto impl = std::make_unique<Impl>();
  impl->governor = &governor;
  impl->options = options;

  sockaddr_in address {};
  address.sin_family = AF_INET;
  address.sin_port = htons(options.port);
  if (!parse_address(options.bind_address, address.sin_addr)) {
    return Status(StatusCode::InvalidArgument, "bind address is not a valid IPv4 literal");
  }
  if ((ntohl(address.sin_addr.s_addr) >> 24) != 127) {
    return Status(StatusCode::InvalidArgument, "the evidence link serves loopback addresses only");
  }

  SocketHandle listener = open_socket();
  if (listener == kInvalidSocket) {
    return socket_error("socket");
  }
  const auto abandon = [listener](std::string_view what) {
    const Status failure = socket_error(what);  // read before the close replaces it
    close_socket(listener);
    return failure;
  };
  int reuse = 1;
#ifdef _WIN32
  // SO_REUSEADDR on Windows lets a second socket bind a port that is still
  // listening; exclusive use makes that second bind fail instead.
  if (setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&reuse),
                 sizeof(reuse)) != 0) {
    return abandon("exclusive use of the port");
  }
#else
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse),
             sizeof(reuse));
#endif
  // A connection can vanish between the poll and the accept, which must not block.
  if (!prepare_socket(listener)) {
    return abandon("socket setup");
  }

  if (::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    return abandon("bind");
  }
  if (::listen(listener, static_cast<int>(options.accept_backlog)) != 0) {
    return abandon("listen");
  }
  sockaddr_in bound {};
#ifdef _WIN32
  int bound_length = sizeof(bound);
#else
  socklen_t bound_length = sizeof(bound);
#endif
  if (::getsockname(listener, reinterpret_cast<sockaddr*>(&bound), &bound_length) != 0) {
    return abandon("getsockname");
  }
  impl->listener = listener;
  impl->port = ntohs(bound.sin_port);
  impl->address = options.bind_address.empty() ? "127.0.0.1" : options.bind_address;

  return std::unique_ptr<EvidenceLinkServer>(new EvidenceLinkServer(std::move(impl)));
}

std::uint16_t EvidenceLinkServer::port() const noexcept { return impl_->port; }
const std::string& EvidenceLinkServer::bound_address() const noexcept { return impl_->address; }

void EvidenceLinkServer::serve() {
  {
    std::lock_guard<std::mutex> guard(impl_->serving_mutex);
    if (impl_->serving || impl_->retired) {
      return;
    }
    impl_->serving = true;
  }
  /// Refused connections stay open for a moment, so that the peer can read why.
  struct Refused {
    SocketHandle handle;
    std::chrono::steady_clock::time_point end;
  };
  constexpr std::size_t kMaxRefused = 32;
  constexpr auto kPause = std::chrono::milliseconds(20);
  std::vector<Refused> refused;
  while (!impl_->stop.load(std::memory_order_acquire)) {
    SocketHandle connection = kInvalidSocket;
    bool admitted = false;
    try {
      impl_->prune_workers();
      std::vector<PollEntry> watched;  // the listener, then the refused ones
      PollEntry watch {};
      watch.events = POLLIN;
      watch.fd = impl_->listener;
      watched.push_back(watch);
      for (const Refused& entry : refused) {
        watch.fd = entry.handle;
        watched.push_back(watch);
      }
      const int ready = poll_sockets(watched, 100);
      const auto now = std::chrono::steady_clock::now();
      for (std::size_t index = refused.size(); index-- > 0;) {
        bool over = now >= refused[index].end;
        if (ready > 0 && watched[index + 1].revents != 0) {
          std::uint8_t waste[4096];
          const std::ptrdiff_t received = receive_some(refused[index].handle, waste, sizeof(waste));
          over = over || received == 0 || (received < 0 && !would_block());
        }
        if (over) {
          close_socket(refused[index].handle);
          refused.erase(refused.begin() + static_cast<std::ptrdiff_t>(index));
        }
      }
      if (impl_->stop.load(std::memory_order_acquire)) {
        break;
      }
      if (ready < 0) {
        std::this_thread::sleep_for(kPause);
        continue;
      }
      if (watched[0].revents == 0) {
        continue;
      }
      sockaddr_in peer {};
#ifdef _WIN32
      int peer_length = sizeof(peer);
#else
      socklen_t peer_length = sizeof(peer);
#endif
      connection = ::accept(impl_->listener, reinterpret_cast<sockaddr*>(&peer), &peer_length);
      if (connection == kInvalidSocket) {
        if (!would_block()) {
          std::this_thread::sleep_for(kPause);  // for example out of descriptors
        }
        continue;
      }
      if (!prepare_socket(connection)) {
        close_socket(connection);
        continue;
      }
      admitted = impl_->take_slot();
      if (!admitted) {
        impl_->record([](LinkStats& value) { ++value.connections_rejected; });
        impl_->send_error(connection, 0, StatusCode::LinkBusy, "connection budget is exhausted");
        end_sending(connection);
        if (refused.size() >= kMaxRefused) {
          close_socket(refused.front().handle);
          refused.erase(refused.begin());
        }
        refused.push_back(Refused{connection, std::chrono::steady_clock::now() +
                                                  std::chrono::seconds(1)});
        continue;
      }
      impl_->record([](LinkStats& value) { ++value.connections_accepted; });
      auto done = std::make_shared<std::atomic<bool>>(false);
      std::lock_guard<std::mutex> guard(impl_->workers_mutex);
      impl_->workers.reserve(impl_->workers.size() + 1);
      std::thread thread(
          [impl = impl_.get(), connection, done]() { impl->run_worker(connection, done); });
      impl_->workers.push_back(Impl::Worker{std::move(thread), done});
    } catch (const std::exception&) {
      // No thread or no memory for this connection: it is refused, and the
      // server goes on serving the others.
      if (connection != kInvalidSocket) {
        close_socket(connection);
      }
      if (admitted) {
        impl_->free_slot();
      }
      std::this_thread::sleep_for(kPause);
    }
  }
  for (const Refused& entry : refused) {
    close_socket(entry.handle);
  }
  std::lock_guard<std::mutex> guard(impl_->serving_mutex);
  impl_->serving = false;
  impl_->stopped.store(true, std::memory_order_release);
  impl_->serving_changed.notify_all();
}

void EvidenceLinkServer::request_stop() noexcept { impl_->stop.store(true, std::memory_order_release); }

Status EvidenceLinkServer::shutdown() {
  std::lock_guard<std::mutex> once(impl_->shutdown_mutex);
  impl_->stop.store(true, std::memory_order_release);
  // Wait for the accept loop to finish before touching the worker registry, so a
  // connection it is still registering can never be missed or registered after
  // the registry is drained. The loop never blocks longer than its poll interval.
  {
    std::unique_lock<std::mutex> lock(impl_->serving_mutex);
    impl_->serving_changed.wait(lock, [this]() { return !impl_->serving; });
    impl_->retired = true;
  }
  // Drain the registry under the lock, then join OUTSIDE it: a worker must never
  // need a lock that the joining thread holds in order to finish.
  std::vector<Impl::Worker> pending;
  {
    std::lock_guard<std::mutex> guard(impl_->workers_mutex);
    pending.swap(impl_->workers);
  }
  for (Impl::Worker& worker : pending) {
    if (worker.thread.joinable()) {
      worker.thread.join();
    }
  }
  if (impl_->listener != kInvalidSocket) {
    close_socket(impl_->listener);
    impl_->listener = kInvalidSocket;
  }
  impl_->stopped.store(true, std::memory_order_release);
  return Status::success();
}

LinkStats EvidenceLinkServer::stats() const noexcept { return impl_->snapshot(); }
bool EvidenceLinkServer::stopped() const noexcept {
  return impl_->stopped.load(std::memory_order_acquire);
}

// --- Client ------------------------------------------------------------------

struct EvidenceLinkClient::Impl {
  SocketHandle handle{kInvalidSocket};
  LinkClientOptions options{};
  std::uint32_t max_payload{kMaxFramePayloadBytes};
  std::uint64_t session{0};
  SequenceNumber sequence{0};
  std::atomic<bool> stop{false};
};

EvidenceLinkClient::EvidenceLinkClient(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

EvidenceLinkClient::~EvidenceLinkClient() { close(); }

Result<std::unique_ptr<EvidenceLinkClient>> EvidenceLinkClient::connect(
    const LinkClientOptions& options, HelloAck& ack_out) {
  if (!ensure_winsock()) {
    return Status(StatusCode::TransportError, "the socket subsystem could not be initialised");
  }
  if (options.port == 0) {
    return Status(StatusCode::InvalidArgument, "a destination port is required");
  }
  if (!options.epoch.valid() || !options.publisher.valid()) {
    return Status(StatusCode::InvalidArgument, "epoch and publisher identity are required");
  }
  auto impl = std::make_unique<Impl>();
  impl->options = options;
  if (!impl->options.publisher_boot.valid()) {
    // One boot identity for this process, not one for each connection.
    static const BootId process_boot = make_boot_id();
    impl->options.publisher_boot = process_boot;
  }
  if (impl->options.publisher_ordinal == 0) {
    impl->options.publisher_ordinal = 1;
  }

  sockaddr_in address {};
  address.sin_family = AF_INET;
  address.sin_port = htons(options.port);
  if (!parse_address(options.host, address.sin_addr)) {
    return Status(StatusCode::InvalidArgument, "host is not a valid IPv4 literal");
  }

  SocketHandle handle = kInvalidSocket;
  const std::uint32_t attempts = std::max<std::uint32_t>(options.connect_attempts, 1);
  for (std::uint32_t attempt = 0; attempt < attempts; ++attempt) {
    handle = open_socket();
    if (handle == kInvalidSocket) {
      return socket_error("socket");
    }
    if (::connect(handle, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0) {
      break;
    }
    close_socket(handle);
    handle = kInvalidSocket;
    std::this_thread::sleep_for(std::chrono::milliseconds(options.connect_retry_ms));
  }
  if (handle == kInvalidSocket) {
    return Status(StatusCode::TransportError, "could not connect to the evidence link");
  }
  impl->options.receive_poll_ms = std::max<std::uint32_t>(options.receive_poll_ms, 20);
  impl->handle = handle;
  if (!prepare_socket(handle)) {
    const Status failure = socket_error("socket setup");
    close_socket(handle);
    return failure;
  }

  FrameHeader hello;
  hello.kind = FrameKind::Hello;
  hello.epoch = options.epoch;
  hello.publisher = options.publisher;
  // The publisher's incarnation travels in the frame header so the server can
  // fence a recycled publisher identity from a different boot.
  hello.publisher_boot = impl->options.publisher_boot;
  hello.publisher_ordinal = impl->options.publisher_ordinal;
  hello.sequence = 0;
  auto client = std::unique_ptr<EvidenceLinkClient>(new EvidenceLinkClient(std::move(impl)));
  const ByteBuffer hello_frame = encode_frame(hello, ByteBuffer{});
  const Status sent =
      write_all(handle, hello_frame.data(), hello_frame.size(), client->impl_->stop);
  if (!sent.ok()) {
    return sent;
  }

  InboundFrame response;
  bool closed = false;
  const Status status =
      read_frame(handle, kMaxFramePayloadBytes, client->impl_->stop,
                 client->impl_->options.receive_poll_ms, kClientIdlePolls, response, closed);
  if (!status.ok()) {
    return status;
  }
  if (response.header.kind == FrameKind::Error) {
    const Status reason = decode_error_frame(response.payload);
    ack_out = HelloAck{};
    ack_out.code = reason.code();
    ack_out.detail = reason.detail_text();
    return reason;
  }
  if (response.header.kind != FrameKind::HelloAck) {
    return Status(StatusCode::HandshakeRejected, "server did not answer the handshake");
  }
  HelloAck ack;
  const Status decoded = decode_hello_ack(response.payload, ack);
  if (!decoded.ok()) {
    return decoded;
  }
  ack_out = ack;
  if (!ack.accepted()) {
    close_socket(handle);
    client->impl_->handle = kInvalidSocket;
    return Status(ack.code, ack.detail.empty() ? "handshake rejected" : ack.detail);
  }
  if (ack.session_id == 0 || response.header.session_id != ack.session_id ||
      ack.epoch != options.epoch || !ack.server_boot.valid() || ack.server_ordinal == 0 ||
      !ack.policy_id.valid() || !ack.policy_generation.valid() || ack.max_payload == 0 ||
      ack.max_payload > kMaxFramePayloadBytes) {
    ack_out.code = StatusCode::HandshakeRejected;
    return Status(StatusCode::HandshakeRejected,
                  "the acknowledgement does not carry the authority of a governor");
  }
  client->impl_->session = ack.session_id;
  client->impl_->max_payload = ack.max_payload;
  return client;
}

Result<EvidenceAck> EvidenceLinkClient::submit(const EvidenceSnapshot& snapshot) {
  if (impl_->handle == kInvalidSocket) {
    return Status(StatusCode::LinkClosed, "the link is closed");
  }
  const ByteBuffer payload = codec::encode_evidence(snapshot);
  if (payload.size() > impl_->max_payload) {
    return Status(StatusCode::FrameTooLarge, "the evidence exceeds the negotiated bound");
  }
  FrameHeader header;
  header.kind = FrameKind::Evidence;
  header.session_id = impl_->session;
  header.epoch = snapshot.epoch;
  header.publisher = impl_->options.publisher;
  header.publisher_boot = impl_->options.publisher_boot;
  header.publisher_ordinal = impl_->options.publisher_ordinal;
  header.sequence = ++impl_->sequence;
  // After a failed exchange the answer may still arrive. The next one would then
  // be taken for it, so the connection ends here.
  const auto give_up = [this](const Status& reason) {
    close();
    return reason;
  };
  const ByteBuffer frame = encode_frame(header, payload);
  const Status sent = write_all(impl_->handle, frame.data(), frame.size(), impl_->stop);
  InboundFrame response;
  bool closed = false;
  const Status status =
      read_frame(impl_->handle, kMaxFramePayloadBytes, impl_->stop, impl_->options.receive_poll_ms,
                 sent.ok() ? kClientIdlePolls : 0, response, closed);
  if (!status.ok()) {
    return give_up(sent.ok() ? status : sent);
  }
  if (response.header.kind == FrameKind::Error) {
    return give_up(decode_error_frame(response.payload));
  }
  if (response.header.kind != FrameKind::EvidenceAck) {
    return give_up(Status(StatusCode::FrameInvalid, "unexpected acknowledgement frame"));
  }
  EvidenceAck ack;
  const Status decoded = decode_evidence_ack(response.payload, ack);
  if (!decoded.ok()) {
    return give_up(decoded);
  }
  if (response.header.session_id != header.session_id ||
      response.header.sequence != header.sequence ||
      (ack.accepted() && (ack.snapshot != snapshot.id || ack.generation != snapshot.generation))) {
    return give_up(Status(StatusCode::FrameInvalid, "the acknowledgement is for other evidence"));
  }
  return ack;
}

Status EvidenceLinkClient::goodbye(bool request_shutdown) {
  if (impl_->handle == kInvalidSocket) {
    return Status::success();
  }
  FrameHeader header;
  header.kind = FrameKind::Goodbye;
  header.session_id = impl_->session;
  header.epoch = impl_->options.epoch;
  header.publisher = impl_->options.publisher;
  header.publisher_boot = impl_->options.publisher_boot;
  header.publisher_ordinal = impl_->options.publisher_ordinal;
  header.flags = request_shutdown ? kFrameFlagRequestShutdown : kFrameFlagNone;
  const ByteBuffer frame = encode_frame(header, ByteBuffer{});
  const Status sent = write_all(impl_->handle, frame.data(), frame.size(), impl_->stop);
  if (!sent.ok() || !request_shutdown) {
    return sent;
  }
  InboundFrame response;
  bool closed = false;
  const Status status =
      read_frame(impl_->handle, kMaxFramePayloadBytes, impl_->stop, impl_->options.receive_poll_ms,
                 kClientIdlePolls, response, closed);
  if (!status.ok()) {
    return status;
  }
  if (response.header.kind == FrameKind::Error) {
    return decode_error_frame(response.payload);
  }
  if (response.header.kind != FrameKind::Goodbye ||
      response.header.session_id != header.session_id) {
    return Status(StatusCode::FrameInvalid, "the server did not acknowledge the shutdown");
  }
  return status;
}

void EvidenceLinkClient::close() noexcept {
  if (impl_ != nullptr && impl_->handle != kInvalidSocket) {
    impl_->stop.store(true, std::memory_order_release);
#ifdef _WIN32
    shutdown(impl_->handle, SD_BOTH);
#else
    ::shutdown(impl_->handle, SHUT_RDWR);
#endif
    close_socket(impl_->handle);
    impl_->handle = kInvalidSocket;
  }
}

std::uint64_t EvidenceLinkClient::session_id() const noexcept { return impl_->session; }
SequenceNumber EvidenceLinkClient::next_sequence() const noexcept { return impl_->sequence + 1; }

// --- Raw helper used by adversarial tests -------------------------------------

struct RawLinkSession::Impl {
  SocketHandle handle{kInvalidSocket};
  std::atomic<bool> stop{false};
};

RawLinkSession::RawLinkSession(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
RawLinkSession::~RawLinkSession() { close(); }

Result<std::unique_ptr<RawLinkSession>> RawLinkSession::connect(const std::string& host,
                                                                std::uint16_t port) {
  if (!ensure_winsock()) {
    return Status(StatusCode::TransportError, "the socket subsystem could not be initialised");
  }
  sockaddr_in address {};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  if (!parse_address(host, address.sin_addr)) {
    return Status(StatusCode::InvalidArgument, "host is not a valid IPv4 literal");
  }
  SocketHandle handle = open_socket();
  if (handle == kInvalidSocket) {
    return socket_error("socket");
  }
  if (::connect(handle, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    close_socket(handle);
    return Status(StatusCode::TransportError, "raw connect failed");
  }
  if (!prepare_socket(handle)) {
    const Status failure = socket_error("socket setup");
    close_socket(handle);
    return failure;
  }
  auto impl = std::make_unique<Impl>();
  impl->handle = handle;
  return std::unique_ptr<RawLinkSession>(new RawLinkSession(std::move(impl)));
}

Status RawLinkSession::send_raw(const ByteBuffer& bytes) {
  if (impl_->handle == kInvalidSocket) {
    return Status(StatusCode::LinkClosed, "the raw session is closed");
  }
  return write_all(impl_->handle, bytes.data(), bytes.size(), impl_->stop);
}

Result<ByteBuffer> RawLinkSession::receive() {
  if (impl_->handle == kInvalidSocket) {
    return Status(StatusCode::LinkClosed, "the raw session is closed");
  }
  InboundFrame frame;
  bool closed = false;
  const Status status =
      read_frame(impl_->handle, kMaxFramePayloadBytes, impl_->stop, 200, 9, frame, closed);
  if (status.code() == StatusCode::IdleTimeout && !frame.started) {
    return Status(StatusCode::TransportError, "no frame arrived within the poll window");
  }
  if (!status.ok()) {
    return status;
  }
  return std::move(frame.payload);
}

void RawLinkSession::close() noexcept {
  if (impl_ != nullptr && impl_->handle != kInvalidSocket) {
    impl_->stop.store(true, std::memory_order_release);
#ifdef _WIN32
    shutdown(impl_->handle, SD_BOTH);
#else
    ::shutdown(impl_->handle, SHUT_RDWR);
#endif
    close_socket(impl_->handle);
    impl_->handle = kInvalidSocket;
  }
}

Status send_raw_frames(const std::string& host, std::uint16_t port,
                       const std::vector<ByteBuffer>& frames, std::vector<ByteBuffer>& responses,
                       std::size_t response_limit) {
  Result<std::unique_ptr<RawLinkSession>> session = RawLinkSession::connect(host, port);
  if (!session.ok()) {
    return session.status();
  }
  std::unique_ptr<RawLinkSession>& link = session.value();
  for (const ByteBuffer& frame : frames) {
    const Status sent = link->send_raw(frame);
    if (!sent.ok()) {
      link->close();
      return sent;
    }
  }
  for (std::size_t index = 0; index < response_limit; ++index) {
    Result<ByteBuffer> payload = link->receive();
    if (!payload.ok()) {
      link->close();
      // A closed or idle peer after the expected traffic is not an error for
      // this helper: the caller decides what the responses mean.
      return Status::success();
    }
    responses.push_back(payload.take());
  }
  link->close();
  return Status::success();
}

Status raw_send(const std::string& host, std::uint16_t port, const ByteBuffer& bytes,
                ByteBuffer* response_out, std::size_t response_limit) {
  std::vector<ByteBuffer> frames;
  frames.push_back(bytes);
  std::vector<ByteBuffer> responses;
  const Status status = send_raw_frames(host, port, frames, responses, response_limit);
  if (!status.ok()) {
    return status;
  }
  if (response_out != nullptr && !responses.empty()) {
    *response_out = responses.front();
  }
  return Status::success();
}

}  // namespace fairness_governor
