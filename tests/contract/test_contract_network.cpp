// Fairness Governor - promises of the evidence link and of the tools.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "fairness_governor/link/link.hpp"
#include "fixtures.hpp"
#include "test_harness.hpp"

using namespace fairness_governor;
using namespace fgtest;

namespace {

constexpr int kBudgetMs = 30000;

/// Waits until `condition` holds; the bound only ends a broken run.
[[nodiscard]] bool eventually(const std::function<bool()>& condition, int max_millis = kBudgetMs) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(max_millis);
  while (!condition()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return true;
}

/// One governor with a link server that serves on its own thread.
struct Link {
  std::unique_ptr<FairnessGovernor> governor;
  std::unique_ptr<EvidenceLinkServer> server;
  std::thread serving;

  explicit Link(const LinkServerOptions& options = {}, const std::string& store_path = {},
                bool serve_now = true) {
    GovernorConfig config;
    config.policy = flat_policy(2);
    config.epoch = config.policy.epoch;
    config.store_path = store_path;
    Result<std::unique_ptr<FairnessGovernor>> opened = FairnessGovernor::open(config);
    FG_CHECK_OK(opened.status());
    governor = opened.take();
    Result<std::unique_ptr<EvidenceLinkServer>> started =
        EvidenceLinkServer::start(*governor, options);
    FG_CHECK_OK(started.status());
    server = started.take();
    if (serve_now) {
      serve();
    }
  }
  Link(const Link&) = delete;
  Link& operator=(const Link&) = delete;
  ~Link() {
    server->request_stop();
    if (serving.joinable()) {
      serving.join();
    }
  }

  void serve() {
    serving = std::thread([raw = server.get()]() { raw->serve(); });
  }
};

using Client = Result<std::unique_ptr<EvidenceLinkClient>>;

[[nodiscard]] Client join_link(std::uint16_t port, HelloAck& ack, std::uint64_t publisher = 1,
                               std::uint64_t boot = 0xA1) {
  LinkClientOptions options;
  options.port = port;
  options.epoch = FabricEpoch::from_value(1);
  options.publisher = PublisherId::from_value(publisher);
  options.publisher_boot = BootId::from_value(boot);
  options.connect_attempts = 3;
  return EvidenceLinkClient::connect(options, ack);
}

[[nodiscard]] EvidenceSnapshot two_subjects(std::uint64_t window, std::uint64_t snapshot_id = 10,
                                            std::uint64_t snapshot_generation = 1) {
  EvidenceSnapshot evidence = make_evidence(window, 1, snapshot_id, snapshot_generation);
  observe(evidence, 1, 1, 10);
  observe(evidence, 2, 1, 20);
  return evidence;
}

[[nodiscard]] FrameHeader raw_header(FrameKind kind, std::uint64_t publisher,
                                     std::uint64_t sequence, std::uint64_t session = 0) {
  FrameHeader header;
  header.kind = kind;
  header.epoch = FabricEpoch::from_value(1);
  header.publisher = PublisherId::from_value(publisher);
  header.publisher_boot = BootId::from_value(0xB007);
  header.publisher_ordinal = 1;
  header.sequence = sequence;
  header.session_id = session;
  return header;
}

[[nodiscard]] std::unique_ptr<RawLinkSession> raw_session(std::uint16_t port) {
  Result<std::unique_ptr<RawLinkSession>> raw = RawLinkSession::connect("127.0.0.1", port);
  FG_CHECK_OK(raw.status());
  return raw.take();
}

/// Greets the server on a raw session and returns the granted session number.
[[nodiscard]] std::uint64_t greet(RawLinkSession& raw, std::uint64_t publisher) {
  FG_CHECK_OK(raw.send_raw(encode_frame(raw_header(FrameKind::Hello, publisher, 0), ByteBuffer{})));
  const Result<ByteBuffer> answer = raw.receive();
  FG_CHECK_OK(answer.status());
  HelloAck ack;
  FG_CHECK_OK(decode_hello_ack(answer.value(), ack));
  FG_CHECK_EQ(ack.code, StatusCode::Ok);
  return ack.session_id;
}

/// The code of the error frame the server sends next.
[[nodiscard]] StatusCode refusal(RawLinkSession& raw) {
  const Result<ByteBuffer> answer = raw.receive();
  FG_CHECK_OK(answer.status());
  ByteReader reader(answer.value().data(), answer.value().size());
  std::uint16_t code = 0;
  std::string detail;
  FG_CHECK(reader.u16(code) && reader.blob(detail, kMaxFrameDetailBytes) && reader.empty());
  return static_cast<StatusCode>(code);
}

#ifdef _WIN32
using TestSocket = SOCKET;
using TransferSize = int;
constexpr TestSocket kNoSocket = INVALID_SOCKET;
void close_test_socket(TestSocket handle) { closesocket(handle); }
#else
using TestSocket = int;
using TransferSize = std::size_t;
constexpr TestSocket kNoSocket = -1;
void close_test_socket(TestSocket handle) {
  ::shutdown(handle, SHUT_RDWR);
  ::close(handle);
}
#endif

/// A server that answers one client with whatever the script says.
class FakeServer {
 public:
  explicit FakeServer(std::function<void(FakeServer&)> script) {
#ifdef _WIN32
    WSADATA data {};
    FG_CHECK(WSAStartup(MAKEWORD(2, 2), &data) == 0);
#endif
    listener_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    FG_CHECK(listener_ != kNoSocket);
    sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    FG_CHECK(::bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    FG_CHECK(::listen(listener_, 4) == 0);
#ifdef _WIN32
    int length = sizeof(address);
#else
    socklen_t length = sizeof(address);
#endif
    FG_CHECK(::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) == 0);
    port_ = ntohs(address.sin_port);
    thread_ = std::thread([this, script = std::move(script)]() {
      peer_ = ::accept(listener_, nullptr, nullptr);
      if (peer_ != kNoSocket) {
        script(*this);
        close_test_socket(peer_);
      }
    });
  }
  FakeServer(const FakeServer&) = delete;
  FakeServer& operator=(const FakeServer&) = delete;
  ~FakeServer() {
    close_test_socket(listener_);
    thread_.join();
  }

  [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

  /// Reads one frame; false when the client has closed the connection.
  [[nodiscard]] bool read(FrameHeader& header) {
    ByteBuffer bytes(kFrameHeaderSize, 0);
    if (!read_bytes(bytes) ||
        !decode_frame_header(bytes.data(), bytes.size(), header, kMaxFramePayloadBytes).ok()) {
      return false;
    }
    ByteBuffer payload(header.payload_length, 0);
    return read_bytes(payload);
  }

  void answer(FrameKind kind, const ByteBuffer& payload, std::uint64_t sequence) {
    const ByteBuffer frame = encode_frame(raw_header(kind, 0, sequence, 77), payload);
    (void)::send(peer_, reinterpret_cast<const char*>(frame.data()),
                 static_cast<TransferSize>(frame.size()), 0);
  }

  /// Reads the greeting and grants a proper session.
  void grant() {
    FrameHeader hello;
    (void)read(hello);
    HelloAck ack;
    ack.session_id = 77;
    ack.epoch = FabricEpoch::from_value(1);
    ack.server_boot = BootId::from_value(5);
    ack.server_ordinal = 1;
    ack.policy_id = FairnessPolicyId::from_value(1);
    ack.policy_generation = FairnessPolicyGeneration::from_value(1);
    answer(FrameKind::HelloAck, encode_hello_ack(ack), 0);
  }

 private:
  [[nodiscard]] bool read_bytes(ByteBuffer& out) {
    std::size_t offset = 0;
    while (offset < out.size()) {
      const auto received = ::recv(peer_, reinterpret_cast<char*>(out.data() + offset),
                                   static_cast<TransferSize>(out.size() - offset), 0);
      if (received <= 0) {
        return false;
      }
      offset += static_cast<std::size_t>(received);
    }
    return true;
  }

  TestSocket listener_{kNoSocket};
  TestSocket peer_{kNoSocket};
  std::uint16_t port_{0};
  std::thread thread_;
};

[[nodiscard]] ByteBuffer error_payload(StatusCode code) {
  ByteBuffer payload;
  ByteWriter writer(payload);
  writer.u16(static_cast<std::uint16_t>(code));
  writer.blob("from the fake server");
  return payload;
}

/// The policy of these scenarios has two flat subjects in epoch 1, like Link.
[[nodiscard]] std::string scenario_text(const std::string& evidence) {
  return
      "version 1\n"
      "epoch 1\n"
      "policy 1 1 window_units=1000 fair_band=8 correction_threshold=64"
      " max_correction=100000 max_correction_bps=5000 max_modifier_bps=1000"
      " max_age_windows=1000\n"
      "group 1 1 weight=1\n"
      "subject 1 1 group=1 weight=1\n"
      "subject 2 1 group=1 weight=1\n" +
      evidence;
}

[[nodiscard]] std::string evidence_lines(int id, int window, int sequence) {
  return "evidence " + std::to_string(id) + " 1 window=" + std::to_string(window) +
         " window_gen=1 epoch=1 sequence=" + std::to_string(sequence) +
         " producer=farm\nobs 1 1 served=10\nobs 2 1 served=20\n";
}

/// A scratch folder that disappears with the case.
struct Folder {
  std::string path;
  explicit Folder(const std::string& tag) : path(make_temp_directory(tag)) {
    FG_CHECK(!path.empty());
  }
  Folder(const Folder&) = delete;
  Folder& operator=(const Folder&) = delete;
  ~Folder() { remove_directory(path); }
  [[nodiscard]] std::string scenario(const std::string& evidence) const {
    const std::string file = path + "/scenario.fg";
    FG_CHECK(write_text(file, scenario_text(evidence)));
    return file;
  }
};

/// Runs a tool that must end by itself; one that keeps running is stopped.
[[nodiscard]] ChildResult run_tool(const std::string& name, const std::string& arguments) {
  ChildResult result;
  ChildProcess child;
  result.started = child.start(quote(tool_path(name)) + " " + arguments, result.error);
  FG_CHECK_MSG(result.started, result.error);
  const bool ended = child.wait_for(kBudgetMs / 2);
  result.output = child.drain_output();
  if (!ended) {
    child.terminate();
    fail(__FILE__, __LINE__, "the tool did not end: " + arguments + "\n" + result.output);
  }
  result.exit_code = child.exit_code();
  return result;
}

[[nodiscard]] std::string publisher_arguments(std::uint32_t port, const std::string& scenario) {
  return "--port " + std::to_string(port) + " --epoch 1 --publisher 5 --scenario " +
         quote(scenario);
}

/// Exit code of a tool whose standard output refuses every byte.
[[nodiscard]] int exit_code_without_output(const std::string& name, const std::string& arguments) {
#ifdef _WIN32
  const Folder folder("net-readonly");
  const std::filesystem::path file = folder.scenario("");
  SECURITY_ATTRIBUTES attributes {};
  attributes.nLength = sizeof(attributes);
  attributes.bInheritHandle = TRUE;
  const HANDLE unwritable = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                        &attributes, OPEN_EXISTING, 0, nullptr);
  FG_CHECK(unwritable != INVALID_HANDLE_VALUE);
  const std::string command = quote(tool_path(name)) + " " + arguments;
  std::vector<wchar_t> text(command.begin(), command.end());
  text.push_back(L'\0');
  STARTUPINFOW startup {};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdInput = unwritable;
  startup.hStdOutput = unwritable;
  startup.hStdError = unwritable;
  PROCESS_INFORMATION info {};
  const BOOL created = CreateProcessW(nullptr, text.data(), nullptr, nullptr, TRUE, 0, nullptr,
                                      nullptr, &startup, &info);
  CloseHandle(unwritable);
  FG_CHECK(created != FALSE);
  WaitForSingleObject(info.hProcess, INFINITE);
  DWORD code = 0;
  GetExitCodeProcess(info.hProcess, &code);
  CloseHandle(info.hThread);
  CloseHandle(info.hProcess);
  return static_cast<int>(code);
#else
  return run_child(quote(tool_path(name)) + " " + arguments + " > /dev/full", true).exit_code;
#endif
}

}  // namespace

// --- Evidence and its confirmation -------------------------------------------

FG_TEST(contract_network, a_window_that_was_not_saved_is_not_confirmed_and_can_be_repeated) {
  const Folder folder("net-save");
  LinkServerOptions options;
  options.evaluate_on_ingest = true;
  const std::string store = folder.path + "/store";
  Link link(options, store);
  HelloAck hello;
  Client client = join_link(link.server->port(), hello);
  FG_CHECK_OK(client.status());

  // A folder stands where the accounting record belongs, so it cannot be saved.
  const std::string obstacle =
      store + "/fairness_" + record_kind_name(RecordKind::Accounting) + ".rec";
  FG_CHECK(!std::filesystem::exists(obstacle));
  FG_CHECK(std::filesystem::create_directories(obstacle + "/occupied"));
  const Result<EvidenceAck> refused = client.value()->submit(two_subjects(500));
  FG_CHECK_OK(refused.status());
  FG_CHECK(!refused.value().accepted());
  FG_CHECK(!link.governor->last_committed_window().valid());

  FG_CHECK(std::filesystem::remove_all(obstacle) > 0);
  const Result<EvidenceAck> repeated = client.value()->submit(two_subjects(500));
  FG_CHECK_OK(repeated.status());
  FG_CHECK_MSG(repeated.value().accepted(), repeated.value().detail);
  FG_CHECK_EQ(link.governor->last_committed_window().value(), 500u);
  FG_CHECK_EQ(link.server->stats().windows_committed, 1u);
}

FG_TEST(contract_network, evidence_that_names_a_subject_twice_is_not_accepted) {
  Link link;
  HelloAck hello;
  Client client = join_link(link.server->port(), hello);
  FG_CHECK_OK(client.status());
  EvidenceSnapshot twice = two_subjects(500);
  observe(twice, 2, 1, 30);
  const Result<EvidenceAck> answer = client.value()->submit(twice);
  FG_CHECK_OK(answer.status());
  FG_CHECK(!answer.value().accepted());
  FG_CHECK_EQ(link.governor->staged_snapshot_count(), 0u);
}

FG_TEST(contract_network, evidence_without_authority_does_not_consume_its_window) {
  LinkServerOptions options;
  options.evaluate_on_ingest = true;
  Link link(options);
  HelloAck hello;
  Client client = join_link(link.server->port(), hello);
  FG_CHECK_OK(client.status());
  EvidenceSnapshot foreign = make_evidence(500, 1, 10);
  observe(foreign, 77, 1, 10);
  const Result<EvidenceAck> refused = client.value()->submit(foreign);
  FG_CHECK_OK(refused.status());
  FG_CHECK(!refused.value().accepted());
  FG_CHECK(!link.governor->last_committed_window().valid());

  // The proper report of that window still counts.
  const Result<EvidenceAck> proper = client.value()->submit(two_subjects(500, 10, 2));
  FG_CHECK_OK(proper.status());
  FG_CHECK_MSG(proper.value().accepted(), proper.value().detail);
  FG_CHECK_EQ(link.governor->last_committed_window().value(), 500u);
}

FG_TEST(contract_network, evidence_above_the_negotiated_bound_does_not_cost_the_connection) {
  LinkServerOptions options;
  options.max_payload = 512;
  Link link(options);
  HelloAck hello;
  Client client = join_link(link.server->port(), hello);
  FG_CHECK_OK(client.status());
  FG_CHECK_EQ(hello.max_payload, 512u);
  EvidenceSnapshot large = make_evidence(500, 1);
  for (std::uint64_t subject = 1; subject <= 64; ++subject) {
    observe(large, subject, 1, 1);
  }
  FG_CHECK_CODE(client.value()->submit(large), StatusCode::FrameTooLarge);
  const Result<EvidenceAck> small = client.value()->submit(two_subjects(500));
  FG_CHECK_OK(small.status());
  FG_CHECK(small.value().accepted());
}

FG_TEST(contract_network, a_stop_can_be_asked_for_with_any_frame) {
  Link link;
  const std::unique_ptr<RawLinkSession> raw = raw_session(link.server->port());
  FrameHeader header = raw_header(FrameKind::Evidence, 8, 1, greet(*raw, 8));
  header.flags = kFrameFlagRequestShutdown;
  FG_CHECK_OK(raw->send_raw(encode_frame(header, codec::encode_evidence(two_subjects(500)))));
  const Result<ByteBuffer> answer = raw->receive();
  FG_CHECK_OK(answer.status());
  EvidenceAck ack;
  FG_CHECK_OK(decode_evidence_ack(answer.value(), ack));
  FG_CHECK(ack.accepted());
  FG_CHECK(eventually([&link]() { return link.server->stopped(); }, 5000));
}

// --- Who is speaking ---------------------------------------------------------

FG_TEST(contract_network, a_frame_in_the_name_of_another_publisher_is_refused) {
  Link link;
  const std::unique_ptr<RawLinkSession> raw = raw_session(link.server->port());
  const FrameHeader header = raw_header(FrameKind::Evidence, 9, 1, greet(*raw, 8));
  FG_CHECK_OK(raw->send_raw(encode_frame(header, codec::encode_evidence(two_subjects(500)))));
  FG_CHECK_EQ(refusal(*raw), StatusCode::IncarnationMismatch);
  FG_CHECK_EQ(link.governor->staged_snapshot_count(), 0u);
}

FG_TEST(contract_network, a_publisher_identity_belongs_to_one_incarnation_at_a_time) {
  Link link;
  const std::uint16_t port = link.server->port();
  HelloAck hello;
  Client first = join_link(port, hello, 4, 1);
  FG_CHECK_OK(first.status());
  FG_CHECK_CODE(join_link(port, hello, 4, 2), StatusCode::IncarnationMismatch);
  FG_CHECK(!hello.accepted());
  // Neither the holder nor another publisher is disturbed.
  FG_CHECK_OK(first.value()->submit(two_subjects(500)).status());
  FG_CHECK_OK(join_link(port, hello, 6, 3).status());

  // Once the holder is gone another process takes over, for good.
  first.value()->close();
  FG_CHECK_OK(join_link(port, hello, 4, 2).status());
  FG_CHECK_CODE(join_link(port, hello, 4, 1), StatusCode::StaleIncarnation);
}

FG_TEST(contract_network, a_message_of_an_earlier_session_is_not_valid_after_a_restart) {
  std::uint64_t old_session = 0;
  {
    Link link;
    old_session = greet(*raw_session(link.server->port()), 8);
  }
  Link link;
  const std::unique_ptr<RawLinkSession> raw = raw_session(link.server->port());
  FG_CHECK(greet(*raw, 8) != 0);
  const FrameHeader header = raw_header(FrameKind::Evidence, 8, 1, old_session);
  FG_CHECK_OK(raw->send_raw(encode_frame(header, codec::encode_evidence(two_subjects(500)))));
  FG_CHECK_EQ(refusal(*raw), StatusCode::FrameInvalid);
  FG_CHECK_EQ(link.governor->staged_snapshot_count(), 0u);
}

FG_TEST(contract_network, a_greeting_with_extra_bytes_is_refused) {
  Link link;
  const std::unique_ptr<RawLinkSession> raw = raw_session(link.server->port());
  FG_CHECK_OK(
      raw->send_raw(encode_frame(raw_header(FrameKind::Hello, 8, 0), ByteBuffer{1, 2, 3})));
  FG_CHECK_EQ(refusal(*raw), StatusCode::FrameInvalid);
}

FG_TEST(contract_network, the_link_serves_loopback_addresses_only) {
  Result<std::unique_ptr<FairnessGovernor>> governor =
      FairnessGovernor::open_in_memory(flat_policy(2));
  FG_CHECK_OK(governor.status());
  LinkServerOptions options;
  options.bind_address = "192.0.2.1";  // reserved for documentation, on no machine
  FG_CHECK_CODE(EvidenceLinkServer::start(*governor.value(), options), StatusCode::InvalidArgument);
}

// --- Reasons -----------------------------------------------------------------

FG_TEST(contract_network, a_damaged_greeting_is_answered_with_the_reason) {
  Link link;
  const std::unique_ptr<RawLinkSession> raw = raw_session(link.server->port());
  ByteBuffer hello = encode_frame(raw_header(FrameKind::Hello, 8, 0), ByteBuffer{});
  hello[56] ^= 0x01u;
  FG_CHECK_OK(raw->send_raw(hello));
  FG_CHECK_EQ(refusal(*raw), StatusCode::ChecksumMismatch);
}

FG_TEST(contract_network, a_client_above_the_limit_learns_the_reason) {
  LinkServerOptions options;
  options.max_connections = 1;
  Link link(options);
  HelloAck hello;
  Client first = join_link(link.server->port(), hello, 1);
  FG_CHECK_OK(first.status());
  FG_CHECK_CODE(join_link(link.server->port(), hello, 2), StatusCode::LinkBusy);
  FG_CHECK(!hello.accepted());
  // The place of an ended session is free again.
  first.value()->close();
  FG_CHECK(eventually(
      [&link, &hello]() { return join_link(link.server->port(), hello, 2).ok(); }));
}

FG_TEST(contract_network, a_silent_publisher_is_told_and_counted) {
  LinkServerOptions options;
  options.receive_poll_ms = 20;
  options.idle_polls = 3;
  Link link(options);
  const std::unique_ptr<RawLinkSession> raw = raw_session(link.server->port());
  FG_CHECK(greet(*raw, 8) != 0);
  FG_CHECK_EQ(refusal(*raw), StatusCode::IdleTimeout);
  FG_CHECK_EQ(link.server->stats().connections_idle_dropped, 1u);
}

FG_TEST(contract_network, acknowledgements_are_bounded_and_carry_defined_values) {
  EvidenceAck ack;
  ack.code = StatusCode::IoError;
  ack.detail.assign(kMaxFrameDetailBytes + 100, 'x');
  EvidenceAck decoded;
  FG_CHECK_OK(decode_evidence_ack(encode_evidence_ack(ack), decoded));
  FG_CHECK_EQ(decoded.code, StatusCode::IoError);
  FG_CHECK(decoded.detail.size() == kMaxFrameDetailBytes);
  ack.detail.clear();
  ack.disposition = 2;
  FG_CHECK_CODE(decode_evidence_ack(encode_evidence_ack(ack), decoded), StatusCode::FrameInvalid);
  ack.disposition = 0;
  ack.code = static_cast<StatusCode>(11);  // between two defined codes
  FG_CHECK_CODE(decode_evidence_ack(encode_evidence_ack(ack), decoded), StatusCode::FrameInvalid);
  HelloAck hello;
  hello.code = static_cast<StatusCode>(11);
  HelloAck decoded_hello;
  FG_CHECK_CODE(decode_hello_ack(encode_hello_ack(hello), decoded_hello),
                StatusCode::FrameInvalid);
}

// --- Limits, ports and stopping ----------------------------------------------

FG_TEST(contract_network, the_connection_limit_holds_for_clients_that_arrive_together) {
  LinkServerOptions options;
  options.max_connections = 1;
  Link link(options, {}, false);
  std::vector<std::unique_ptr<RawLinkSession>> waiting;
  for (int index = 0; index < 8; ++index) {
    waiting.push_back(raw_session(link.server->port()));
  }
  link.serve();
  FG_CHECK(eventually([&link]() {
    const LinkStats stats = link.server->stats();
    return stats.connections_accepted + stats.connections_rejected == 8;
  }));
  FG_CHECK_EQ(link.server->stats().connections_accepted, 1u);
}

FG_TEST(contract_network, a_child_process_does_not_keep_the_port) {
  const Folder folder("net-inherit");
  const std::string scenario = folder.scenario("");
  LinkServerOptions options;
  ChildProcess child;
  {
    Link link;
    options.port = link.server->port();
    std::string error;
    FG_CHECK_MSG(child.start(quote(tool_path("fg_evidence_link")) + " --scenario " +
                                 quote(scenario),
                             error),
                 error);
    const std::string output = wait_for_marker(child, "FG-LINK-READY", kBudgetMs);
    FG_CHECK_MSG(output.find("FG-LINK-READY") != std::string::npos, output);
  }
  FG_CHECK(child.running());
  const Link again(options);
  FG_CHECK_EQ(again.server->port(), options.port);
  child.terminate();
}

FG_TEST(contract_network, a_peer_that_never_reads_does_not_hold_the_shutdown) {
  Link link;
  const std::unique_ptr<RawLinkSession> raw = raw_session(link.server->port());
  const std::uint64_t session = greet(*raw, 8);
  const ByteBuffer evidence = codec::encode_evidence(two_subjects(500));
  std::atomic<bool> enough{false};
  std::thread sender([&raw, &evidence, &enough, session]() {
    for (std::uint64_t sequence = 1; !enough.load();) {
      ByteBuffer batch;
      for (int index = 0; index < 64; ++index) {
        const ByteBuffer frame =
            encode_frame(raw_header(FrameKind::Evidence, 8, sequence++, session), evidence);
        batch.insert(batch.end(), frame.begin(), frame.end());
      }
      if (!raw->send_raw(batch).ok()) {
        return;
      }
    }
  });
  // The answers fill the connection until the server cannot send another one.
  std::uint64_t seen = 0;
  for (int quiet = 0; quiet < 10;) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::uint64_t now = link.server->stats().frames_received;
    quiet = now == seen && now > 1 ? quiet + 1 : 0;
    seen = now;
  }
  const Status stopped = link.server->shutdown();
  enough.store(true);
  sender.join();
  FG_CHECK_OK(stopped);
}

// --- The client --------------------------------------------------------------

FG_TEST(contract_network, a_host_that_is_no_address_is_refused) {
  Link link;
  LinkClientOptions options;
  options.host = "evidence.example";
  options.port = link.server->port();
  options.epoch = FabricEpoch::from_value(1);
  options.publisher = PublisherId::from_value(1);
  HelloAck hello;
  FG_CHECK_CODE(EvidenceLinkClient::connect(options, hello), StatusCode::InvalidArgument);
}

FG_TEST(contract_network, a_late_answer_does_not_confirm_other_evidence) {
  std::atomic<int> evidence_frames{0};
  FakeServer server([&evidence_frames](FakeServer& self) {
    self.grant();
    FrameHeader header;
    while (self.read(header)) {
      ++evidence_frames;
      EvidenceAck ack;
      ack.snapshot = EvidenceSnapshotId::from_value(9);  // the one before
      ack.generation = EvidenceSnapshotGeneration::from_value(1);
      self.answer(FrameKind::EvidenceAck, encode_evidence_ack(ack), header.sequence - 1);
    }
  });
  HelloAck hello;
  Client client = join_link(server.port(), hello);
  FG_CHECK_OK(client.status());
  FG_CHECK_CODE(client.value()->submit(two_subjects(500)), StatusCode::FrameInvalid);
  // Nothing more goes over a connection whose answers no longer fit.
  FG_CHECK_CODE(client.value()->submit(two_subjects(501, 11)), StatusCode::LinkClosed);
  FG_CHECK_EQ(evidence_frames.load(), 1);
}

FG_TEST(contract_network, an_error_that_says_ok_is_a_failure) {
  FakeServer server([](FakeServer& self) {
    self.grant();
    FrameHeader header;
    if (self.read(header)) {
      self.answer(FrameKind::Error, error_payload(StatusCode::Ok), 0);
      (void)self.read(header);
    }
  });
  HelloAck hello;
  Client client = join_link(server.port(), hello);
  FG_CHECK_OK(client.status());
  FG_CHECK_CODE(client.value()->submit(two_subjects(500)), StatusCode::FrameInvalid);
}

FG_TEST(contract_network, a_refused_greeting_keeps_the_reason_of_the_server) {
  FakeServer server([](FakeServer& self) {
    FrameHeader header;
    if (self.read(header)) {
      self.answer(FrameKind::Error, error_payload(StatusCode::ShuttingDown), 0);
      (void)self.read(header);
    }
  });
  HelloAck hello;
  FG_CHECK_CODE(join_link(server.port(), hello), StatusCode::ShuttingDown);
  FG_CHECK(!hello.accepted());
}

FG_TEST(contract_network, a_greeting_answer_without_authority_is_refused) {
  FakeServer server([](FakeServer& self) {
    FrameHeader header;
    if (self.read(header)) {
      self.answer(FrameKind::HelloAck, encode_hello_ack(HelloAck{}), 0);
      (void)self.read(header);
    }
  });
  HelloAck hello;
  FG_CHECK_CODE(join_link(server.port(), hello), StatusCode::HandshakeRejected);
  FG_CHECK(!hello.accepted());
}

FG_TEST(contract_network, a_shutdown_counts_only_when_the_server_acknowledged_it) {
  {
    FakeServer server([](FakeServer& self) {
      self.grant();
      FrameHeader header;
      if (self.read(header)) {
        self.answer(FrameKind::Error, error_payload(StatusCode::StaleEpoch), 0);
        (void)self.read(header);
      }
    });
    HelloAck hello;
    Client client = join_link(server.port(), hello);
    FG_CHECK_OK(client.status());
    FG_CHECK_CODE(client.value()->goodbye(true), StatusCode::StaleEpoch);
  }
  Link link;
  HelloAck hello;
  Client client = join_link(link.server->port(), hello);
  FG_CHECK_OK(client.status());
  FG_CHECK_OK(client.value()->goodbye(true));
  FG_CHECK(eventually([&link]() { return link.server->stopped(); }));
}

// --- The tools ---------------------------------------------------------------

FG_TEST(contract_network, the_publisher_reports_refused_evidence_in_its_exit_code) {
  const Folder folder("net-exit");
  const std::string scenario = folder.scenario(evidence_lines(20, 900, 1));
  LinkServerOptions options;
  options.evaluate_on_ingest = true;
  Link link(options);
  const std::string arguments = publisher_arguments(link.server->port(), scenario);
  const ChildResult first = run_tool("fg_evidence_publisher", arguments);
  FG_CHECK_MSG(first.exit_code == 0, first.output);
  // The window is committed now, so the same evidence is refused.
  const ChildResult second = run_tool("fg_evidence_publisher", arguments);
  FG_CHECK_MSG(second.output.find("rejected=1") != std::string::npos, second.output);
  FG_CHECK(second.exit_code != 0);
}

FG_TEST(contract_network, the_publisher_refuses_a_wrong_command_line) {
  const Folder folder("net-args");
  const std::string scenario = folder.scenario(evidence_lines(20, 900, 1));
  Link link;
  const std::uint32_t port = link.server->port();
  const std::string good = publisher_arguments(port, scenario);
  FG_CHECK_EQ(run_tool("fg_evidence_publisher", good + " --mode shutdwn").exit_code, 2);
  FG_CHECK_EQ(run_tool("fg_evidence_publisher", good + " --epoch 1").exit_code, 2);
  // 65536 more would be cut to the port of the running server.
  const std::string beyond = publisher_arguments(port + 65536u, scenario);
  FG_CHECK_EQ(run_tool("fg_evidence_publisher", beyond).exit_code, 2);
  const std::string trailing = "--port " + std::to_string(port) +
                               " --epoch 1x --publisher 5 --scenario " + quote(scenario);
  FG_CHECK_EQ(run_tool("fg_evidence_publisher", trailing).exit_code, 2);
  FG_CHECK_EQ(link.governor->staged_snapshot_count(), 0u);
}

FG_TEST(contract_network, the_publisher_sends_the_damage_its_modes_name) {
  const Folder folder("net-modes");
  const std::string scenario = folder.scenario(evidence_lines(20, 900, 1));
  Link link;
  const std::string arguments = publisher_arguments(link.server->port(), scenario);
  FG_CHECK_EQ(run_tool("fg_evidence_publisher", arguments + " --mode oversize").exit_code, 0);
  FG_CHECK(eventually([&link]() { return link.server->stats().frames_rejected == 1; }));
  FG_CHECK_EQ(link.server->stats().oversized_frames, 1u);

  // split: the half frame belongs to a greeted connection that stays open.
  ChildProcess split;
  std::string error;
  FG_CHECK_MSG(split.start(quote(tool_path("fg_evidence_publisher")) + " " + arguments +
                               " --mode split --announce-split",
                           error),
               error);
  const std::string output = wait_for_marker(split, "FG-PUB-SPLIT", kBudgetMs);
  FG_CHECK_MSG(output.find("FG-PUB-SPLIT") != std::string::npos, output);
  split.terminate();
  FG_CHECK(eventually([&link]() { return link.server->stats().frames_rejected == 2; }));
  const LinkStats stats = link.server->stats();
  FG_CHECK_EQ(stats.connections_accepted, 2u);
  FG_CHECK_EQ(stats.handshakes_completed, 1u);
}

FG_TEST(contract_network, the_publisher_reports_a_server_it_cannot_reach) {
  const Folder folder("net-reach");
  const std::string scenario = folder.scenario(evidence_lines(20, 900, 1));
  std::uint16_t port = 0;
  {
    const Link link({}, {}, false);
    port = link.server->port();
  }
  const ChildResult result =
      run_tool("fg_evidence_publisher", publisher_arguments(port, scenario) + " --mode badsum");
  FG_CHECK_MSG(result.exit_code != 0, result.output);
}

FG_TEST(contract_network, the_link_tool_refuses_a_wrong_command_line) {
  const Folder folder("net-link-args");
  const std::string scenario = folder.scenario("");
  const std::string store = folder.path + "/store";
  const std::string good = "--scenario " + quote(scenario) + " --store " + quote(store);
  // 65536 would be cut to 0, which means any free port.
  FG_CHECK_EQ(run_tool("fg_evidence_link", good + " --port 65536").exit_code, 2);
  FG_CHECK_EQ(run_tool("fg_evidence_link", good + " --port 0x").exit_code, 2);
  FG_CHECK(!std::filesystem::exists(store));
}

FG_TEST(contract_network, the_governor_tool_refuses_what_it_cannot_do_before_it_stores) {
  const Folder folder("net-cli-args");
  const std::string scenario = quote(folder.scenario(evidence_lines(20, 900, 1)));
  const std::string store = folder.path + "/store";
  // Neither a request nor --latest: refused without creating a store.
  const std::string evaluate = "evaluate " + scenario;
  FG_CHECK_EQ(run_tool("fg_governor_cli", evaluate + " --store " + quote(store)).exit_code, 2);
  FG_CHECK(!std::filesystem::exists(store));
  // A durable commit needs a place.
  const ChildResult commit = run_tool("fg_governor_cli", evaluate + " --latest --commit");
  FG_CHECK_EQ(commit.exit_code, 2);
  FG_CHECK(commit.output.find("committed accounting") == std::string::npos);
  FG_CHECK_EQ(run_tool("fg_governor_cli", "check " + scenario + " --commit").exit_code, 2);
}

FG_TEST(contract_network, latest_means_the_newest_window_whatever_the_order) {
  const Folder folder("net-cli-latest");
  const std::string scenario = folder.scenario(
      evidence_lines(20, 400, 1) + evidence_lines(22, 900, 2) + evidence_lines(21, 500, 3) +
      "request policy=1:1 evidence=20:1 window=400:1 epoch=1\n");
  const ChildResult result =
      run_tool("fg_governor_cli", "evaluate " + quote(scenario) + " --latest --commit --store " +
                                      quote(folder.path + "/store"));
  FG_CHECK_MSG(result.exit_code == 0, result.output);
  FG_CHECK_MSG(result.output.find("last_window=900") != std::string::npos, result.output);
}

FG_TEST(contract_network, the_tools_fail_when_their_output_is_lost) {
  const Folder folder("net-output");
  const std::string scenario = quote(folder.scenario(evidence_lines(20, 900, 1)));
  FG_CHECK(exit_code_without_output("fg_governor_cli", "version") != 0);
  FG_CHECK(exit_code_without_output("fg_governor_cli", "evaluate " + scenario + " --latest") != 0);
  Link link;
  FG_CHECK(exit_code_without_output("fg_evidence_publisher",
                                    "--port " + std::to_string(link.server->port()) +
                                        " --epoch 1 --publisher 5 --scenario " + scenario) != 0);
}

FG_TEST(contract_network, the_benchmark_refuses_a_wrong_command_line) {
  const std::string benchmark = "../bench/fg_bench";
  if (!std::filesystem::exists(tool_path(benchmark))) {
    return;  // built without FG_BUILD_BENCH
  }
  FG_CHECK_EQ(run_tool(benchmark, "--iterations 1x --quick").exit_code, 2);
  FG_CHECK_EQ(run_tool(benchmark, "--quik --iterations 1").exit_code, 2);
}
