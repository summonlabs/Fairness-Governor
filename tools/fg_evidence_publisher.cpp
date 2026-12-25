// Fairness Governor - evidence publisher (and adversarial transport driver).
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include <charconv>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "fairness_governor/core/entropy.hpp"
#include "fairness_governor/fairness_governor.hpp"

namespace {

using namespace fairness_governor;

[[nodiscard]] bool read_file(const std::string& path, std::string& out) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    return false;
  }
  std::ostringstream buffer;
  buffer << stream.rdbuf();
  out = buffer.str();
  return true;
}

/// Reads a whole decimal number: no sign, no blanks, nothing behind it.
template <class T>
[[nodiscard]] bool parse_number(const std::string& text, T& out) {
  const char* const end = text.data() + text.size();
  const auto result = std::from_chars(text.data(), end, out);
  return result.ec == std::errc{} && result.ptr == end;
}

/// Writes the rest of the output. A publisher whose report is lost did not succeed.
[[nodiscard]] int finish(int code) {
  std::cout.flush();
  return code == 0 && !std::cout ? 5 : code;
}

}  // namespace

int main(int argc, char** argv) {
  std::string host;
  std::string scenario_path;
  std::uint16_t port = 0;
  std::uint64_t epoch_value = 0;
  std::uint64_t publisher_value = 0;
  std::string mode;
  bool announce_split = false;
  for (int i = 1; i < argc; ++i) {
    const std::string argument = argv[i];
    bool number_ok = true;
    if (argument == "--host" && i + 1 < argc && host.empty()) {
      host = argv[++i];
    } else if (argument == "--port" && i + 1 < argc && port == 0) {
      number_ok = parse_number(argv[++i], port) && port != 0;
    } else if (argument == "--epoch" && i + 1 < argc && epoch_value == 0) {
      number_ok = parse_number(argv[++i], epoch_value) && epoch_value != 0;
    } else if (argument == "--publisher" && i + 1 < argc && publisher_value == 0) {
      number_ok = parse_number(argv[++i], publisher_value) && publisher_value != 0;
    } else if (argument == "--scenario" && i + 1 < argc && scenario_path.empty()) {
      scenario_path = argv[++i];
    } else if (argument == "--mode" && i + 1 < argc && mode.empty()) {
      mode = argv[++i];
      if (mode != "normal" && mode != "split" && mode != "short" && mode != "badsum" &&
          mode != "shutdown" && mode != "oversize") {
        std::cerr << "unknown mode: " << mode << "\n";
        return 2;
      }
    } else if (argument == "--announce-split") {
      announce_split = true;
    } else {
      std::cerr << "unknown, repeated or incomplete option: " << argument << "\n";
      return 2;
    }
    if (!number_ok) {
      std::cerr << argument << " requires a number in range: " << argv[i] << "\n";
      return 2;
    }
  }
  if (port == 0 || epoch_value == 0 || publisher_value == 0) {
    std::cerr << "usage: fg_evidence_publisher --port <n> --epoch <n> --publisher <n>"
                 " [--host <ipv4>] [--scenario <file>] [--mode normal|split|short|badsum|shutdown|oversize]\n";
    return 2;
  }

  Scenario scenario;
  if (!scenario_path.empty()) {
    std::string text;
    if (!read_file(scenario_path, text)) {
      std::cerr << "cannot read scenario: " << scenario_path << "\n";
      return 2;
    }
    Result<Scenario> parsed = parse_scenario(text);
    if (!parsed.ok()) {
      std::cerr << "scenario rejected: " << parsed.status().to_string() << "\n";
      return 2;
    }
    scenario = parsed.take();
  }

  const FabricEpoch epoch = FabricEpoch::from_value(epoch_value);
  const PublisherId publisher = PublisherId::from_value(publisher_value);

  if (mode == "short" || mode == "badsum" || mode == "oversize") {
    // Craft malformed traffic directly so the server sees bytes no client would
    // ever produce.
    const ByteBuffer payload = codec::encode_evidence(
        scenario.evidence.empty() ? EvidenceSnapshot{} : scenario.evidence.front());
    FrameHeader header;
    header.kind = FrameKind::Evidence;
    header.epoch = epoch;
    header.publisher = publisher;
    header.sequence = 1;
    ByteBuffer frame = encode_frame(header, payload);
    if (mode == "badsum") {
      frame[kFrameHeaderSize] ^= 0xFFu;
      frame[kFrameHeaderSize + 1] ^= 0x5Au;
    } else if (mode == "short") {
      frame.resize(frame.size() / 2);
    } else {
      store_le<std::uint32_t>(frame.data() + 12, kMaxFramePayloadBytes + 1);
    }
    Result<std::unique_ptr<RawLinkSession>> raw = RawLinkSession::connect(host, port);
    if (!raw.ok()) {
      std::cerr << "connect failed: " << raw.status().to_string() << "\n";
      return 3;
    }
    const Status sent = raw.value()->send_raw(frame);
    if (!sent.ok()) {
      std::cerr << "send failed: " << sent.to_string() << "\n";
      return 4;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    raw.value()->close();
    std::cout << "FG-PUB-RAW mode=" << mode << " bytes=" << frame.size() << "\n";
    return finish(0);
  }

  if (mode == "split") {
    // Handshake, write a partial frame header on that connection, then block. The
    // parent kills this process mid-frame, which is exactly the truncation the
    // server must reject.
    Result<std::unique_ptr<RawLinkSession>> raw = RawLinkSession::connect(host, port);
    if (!raw.ok()) {
      std::cerr << "connect failed: " << raw.status().to_string() << "\n";
      return 3;
    }
    FrameHeader header;
    header.kind = FrameKind::Hello;
    header.epoch = epoch;
    header.publisher = publisher;
    header.publisher_boot = make_boot_id();
    header.publisher_ordinal = 1;
    HelloAck granted;
    Status status = raw.value()->send_raw(encode_frame(header, ByteBuffer{}));
    if (status.ok()) {
      const Result<ByteBuffer> answer = raw.value()->receive();
      status = answer.ok() ? decode_hello_ack(answer.value(), granted) : answer.status();
    }
    if (status.ok() && !granted.accepted()) {
      status = Status(granted.code, granted.detail);
    }
    std::cout << "FG-PUB-HANDSHAKE status=" << to_string(status.code())
              << " session=" << granted.session_id << "\n";
    if (!status.ok()) {
      return finish(3);
    }
    header.kind = FrameKind::Evidence;
    header.session_id = granted.session_id;
    header.sequence = 1;
    ByteBuffer half = encode_frame(header, ByteBuffer{});
    half.resize(kFrameHeaderSize / 2);
    status = raw.value()->send_raw(half);
    if (!status.ok()) {
      std::cerr << "send failed: " << status.to_string() << "\n";
      return 4;
    }
    if (announce_split) {
      std::cout << "FG-PUB-SPLIT bytes=" << half.size() << "\n";
    }
    std::cout.flush();
    std::this_thread::sleep_for(std::chrono::hours(24));
    return 0;
  }

  LinkClientOptions options;
  options.host = host;
  options.port = port;
  options.epoch = epoch;
  options.publisher = publisher;
  HelloAck ack;
  Result<std::unique_ptr<EvidenceLinkClient>> connected =
      EvidenceLinkClient::connect(options, ack);
  if (!connected.ok()) {
    std::cout << "FG-PUB-HANDSHAKE status=" << to_string(connected.code()) << " detail=\""
              << connected.status().detail() << "\"\n";
    return finish(3);
  }
  std::cout << "FG-PUB-HANDSHAKE status=OK session=" << ack.session_id << "\n";
  std::cout.flush();
  std::unique_ptr<EvidenceLinkClient>& client = connected.value();

  if (mode == "shutdown") {
    const Status sent = client->goodbye(true);
    std::cout << "FG-PUB-GOODBYE status=" << to_string(sent.code()) << "\n";
    client->close();
    return finish(sent.ok() ? 0 : 4);
  }

  std::size_t accepted = 0;
  std::size_t rejected = 0;
  for (const EvidenceSnapshot& snapshot : scenario.evidence) {
    Result<EvidenceAck> submitted = client->submit(snapshot);
    if (!submitted.ok()) {
      ++rejected;
      std::cout << "FG-PUB-ACK status=" << to_string(submitted.code()) << " snapshot="
                << snapshot.id.value() << " generation=" << snapshot.generation.value()
                << " detail=\"" << submitted.status().detail() << "\"\n";
      continue;
    }
    const EvidenceAck& result = submitted.value();
    if (result.accepted()) {
      ++accepted;
    } else {
      ++rejected;
    }
    std::cout << "FG-PUB-ACK status=" << to_string(result.code)
              << " snapshot=" << result.snapshot.value()
              << " generation=" << result.generation.value()
              << " disposition=" << static_cast<int>(result.disposition) << " detail=\""
              << result.detail << "\"\n";
    std::cout.flush();
  }
  std::cout << "FG-PUB-DONE accepted=" << accepted << " rejected=" << rejected << "\n";
  std::cout.flush();
  (void)client->goodbye(false);
  client->close();
  return finish(rejected == 0 ? 0 : 4);
}
