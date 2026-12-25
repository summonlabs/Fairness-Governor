// Fairness Governor - crash-safe, integrity-checked durable store.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include "fairness_governor/persist/store.hpp"

#include <algorithm>
#include <array>
#include <string>
#include <utility>

#include "fairness_governor/core/checked.hpp"
#include "fairness_governor/core/limits.hpp"
#include "fairness_governor/persist/fsutil.hpp"
#include "fairness_governor/version.hpp"

namespace fairness_governor {
namespace {

constexpr std::uint32_t kRecordMagic = 0x43524746u;  // 'F','G','R','C'
constexpr std::uint16_t kHeaderChecksumOffset = 56;
constexpr std::uint16_t kPayloadChecksumOffset = 48;

[[nodiscard]] std::string companion_path(const std::string& base, const char* suffix) {
  return base + suffix;
}

[[nodiscard]] std::string lock_path(const std::string& directory) {
  return directory + "/fairness.lock";
}

/// True for damage an interrupted replace can leave behind. A record that could
/// not be read, or that belongs to another format, is not such damage.
[[nodiscard]] bool torn(const LoadedRecord& record) noexcept {
  return record.code == StatusCode::Truncated || record.code == StatusCode::ChecksumMismatch ||
         record.code == StatusCode::CorruptRecord;
}

[[nodiscard]] LoadedRecord load_path(const std::string& path, RecordKind kind) {
  LoadedRecord record;
  record.kind = kind;
  if (!fsutil::exists(path)) {
    record.present = false;
    record.code = StatusCode::NotFound;
    record.detail = "no committed record";
    return record;
  }
  record.present = true;
  Result<ByteBuffer> bytes =
      fsutil::read_file(path, kRecordHeaderSize + kMaxDurablePayloadBytes);
  if (!bytes.ok()) {
    record.code = bytes.code();
    record.detail = std::string(bytes.status().detail());
    return record;
  }
  Status decoded = decode_record(bytes.value(), kind, record.generation, record.writer_boot,
                                 record.writer_ordinal, record.payload);
  if (!decoded.ok()) {
    record.code = decoded.code();
    record.detail = std::string(decoded.detail());
    return record;
  }
  record.code = StatusCode::Ok;
  record.detail.clear();
  return record;
}

}  // namespace

ByteBuffer encode_record(RecordKind kind, std::uint64_t generation, const Incarnation& writer,
                         const ByteBuffer& payload) {
  std::array<std::uint8_t, kRecordHeaderSize> header{};
  store_le<std::uint32_t>(header.data() + 0, kRecordMagic);
  store_le<std::uint16_t>(header.data() + 4, kFormatVersion);
  store_le<std::uint16_t>(header.data() + 6, static_cast<std::uint16_t>(kind));
  store_le<std::uint32_t>(header.data() + 8, 0);   // flags
  store_le<std::uint32_t>(header.data() + 12, 0);  // reserved
  store_le<std::uint64_t>(header.data() + 16, generation);
  store_le<std::uint64_t>(header.data() + 24, writer.boot.value());
  store_le<std::uint64_t>(header.data() + 32, writer.ordinal);
  store_le<std::uint64_t>(header.data() + 40, static_cast<std::uint64_t>(payload.size()));
  store_le<std::uint64_t>(header.data() + kPayloadChecksumOffset,
                          checksum64(payload.data(), payload.size()));
  store_le<std::uint64_t>(header.data() + kHeaderChecksumOffset, 0);
  store_le<std::uint64_t>(header.data() + kHeaderChecksumOffset,
                          checksum64(header.data(), kRecordHeaderSize));
  ByteBuffer record;
  record.reserve(header.size() + payload.size());
  record.insert(record.end(), header.begin(), header.end());
  record.insert(record.end(), payload.begin(), payload.end());
  return record;
}

Status decode_record(const ByteBuffer& bytes, RecordKind expected_kind,
                     std::uint64_t& generation_out, BootId& writer_boot_out,
                     std::uint64_t& writer_ordinal_out, ByteBuffer& payload_out) {
  if (bytes.size() < kRecordHeaderSize) {
    return Status(StatusCode::Truncated, "record is shorter than its header");
  }
  if (bytes.size() > kRecordHeaderSize + kMaxDurablePayloadBytes) {
    return Status(StatusCode::OversizedPayload, "record exceeds the durable bound");
  }
  const std::uint8_t* header = bytes.data();
  if (load_le<std::uint32_t>(header + 0) != kRecordMagic) {
    return Status(StatusCode::CorruptRecord, "record magic mismatch");
  }
  const std::uint16_t version = load_le<std::uint16_t>(header + 4);
  if (version != kFormatVersion) {
    return Status(StatusCode::UnsupportedFormat, "unsupported record format version");
  }
  const std::uint16_t kind = load_le<std::uint16_t>(header + 6);
  if (kind != static_cast<std::uint16_t>(expected_kind)) {
    return Status(StatusCode::CorruptRecord, "record kind mismatch");
  }
  if (load_le<std::uint32_t>(header + 8) != 0 || load_le<std::uint32_t>(header + 12) != 0) {
    return Status(StatusCode::CorruptRecord, "record reserved fields must be zero");
  }
  const std::uint64_t header_checksum = load_le<std::uint64_t>(header + kHeaderChecksumOffset);
  ByteBuffer header_copy(header, header + kRecordHeaderSize);
  store_le<std::uint64_t>(header_copy.data() + kHeaderChecksumOffset, 0);
  if (checksum64(header_copy.data(), header_copy.size()) != header_checksum) {
    return Status(StatusCode::ChecksumMismatch, "record header checksum mismatch");
  }
  const std::uint64_t payload_length = load_le<std::uint64_t>(header + 40);
  if (payload_length > kMaxDurablePayloadBytes) {
    return Status(StatusCode::OversizedPayload, "record payload length exceeds the bound");
  }
  if (bytes.size() != kRecordHeaderSize + payload_length) {
    return Status(StatusCode::Truncated, "record payload length does not match the file size");
  }
  const std::uint64_t payload_checksum = load_le<std::uint64_t>(header + kPayloadChecksumOffset);
  if (checksum64(bytes.data() + kRecordHeaderSize, static_cast<std::size_t>(payload_length)) !=
      payload_checksum) {
    return Status(StatusCode::ChecksumMismatch, "record payload checksum mismatch");
  }
  if (load_le<std::uint64_t>(header + 16) == 0) {
    return Status(StatusCode::CorruptRecord, "record generation must be >= 1");
  }
  generation_out = load_le<std::uint64_t>(header + 16);
  writer_boot_out = BootId::from_value(load_le<std::uint64_t>(header + 24));
  writer_ordinal_out = load_le<std::uint64_t>(header + 32);
  payload_out.assign(bytes.begin() + static_cast<std::ptrdiff_t>(kRecordHeaderSize), bytes.end());
  return Status::success();
}

Result<DurableStore> DurableStore::open(std::string directory) {
  const Status created = fsutil::ensure_directory(directory);
  if (!created.ok()) {
    return created;
  }
  return DurableStore(std::move(directory));
}

std::string DurableStore::record_path(RecordKind kind) const {
  return directory_ + "/fairness_" + record_kind_name(kind) + ".rec";
}

Status DurableStore::recover(RecordKind kind, RecoveryNotes& notes) const {
  const std::string base = record_path(kind);
  const std::string temp = companion_path(base, ".tmp");
  const std::string journal = companion_path(base, ".jnl");
  const std::string backup = companion_path(base, ".prev");

  if (!fsutil::exists(journal) && !fsutil::exists(backup) && !fsutil::exists(temp)) {
    return Status::success();
  }
  // Those files may belong to a commit another governor is making right now:
  // only what is still there once that commit has ended was left behind.
  const Result<fsutil::FileLock> lock = fsutil::FileLock::acquire(lock_path(directory_));
  if (!lock.ok()) {
    return lock.status();
  }
  const bool journal_present = fsutil::exists(journal);
  const bool backup_present = fsutil::exists(backup);
  const bool temp_present = fsutil::exists(temp);

  if (journal_present) {
    const LoadedRecord main_record = load(kind);
    if (main_record.present && !main_record.ok() && !torn(main_record)) {
      // The committed record may be intact: neither it nor its backup is touched.
      return Status(main_record.code, main_record.detail);
    }
    if (main_record.present && main_record.ok()) {
      // The committed record stands: either the replace completed before the
      // crash, or the attempt never reached it and its temporary is still here.
      notes.journal_cleared = true;
      notes.temp_discarded = temp_present;
      notes.unfinished_attempt_discarded = temp_present;
      fsutil::remove_file(journal);
      fsutil::remove_file(backup);
      fsutil::remove_file(temp);
      return Status::success();
    }
    if (backup_present) {
      const LoadedRecord backup_record = load_path(backup, kind);
      if (!backup_record.ok()) {
        notes.corruption_detected = true;
        return Status(backup_record.code, "the backup record is not usable");
      }
      const Status restored = fsutil::replace_file(backup, base);
      if (!restored.ok()) {
        // The journal and the backup stay, so that the next recovery succeeds.
        notes.corruption_detected = true;
        return restored;
      }
      fsutil::sync_directory(base);
      fsutil::remove_file(journal);
      fsutil::remove_file(temp);
      notes.journal_cleared = true;
      notes.backup_recovered = true;
      return Status::success();
    }
    notes.journal_cleared = true;
    // Nothing usable to fall back to: the attempt is abandoned and reported.
    notes.unfinished_attempt_discarded = true;
    notes.corruption_detected = main_record.present;
    fsutil::remove_file(journal);
    fsutil::remove_file(temp);
    return Status::success();
  }

  if (temp_present) {
    // A temporary file with no journal is an abandoned attempt. It is never
    // adopted as committed state.
    notes.temp_discarded = true;
    notes.unfinished_attempt_discarded = true;
    fsutil::remove_file(temp);
  }
  // The backup is only superfluous next to a usable record; next to a damaged
  // one it is the last good copy and stays for the operator.
  if (backup_present && load(kind).ok()) {
    fsutil::remove_file(backup);
  }
  return Status::success();
}

LoadedRecord DurableStore::load(RecordKind kind) const {
  return load_path(record_path(kind), kind);
}

Status DurableStore::commit(RecordKind kind, std::uint64_t expected_generation,
                            std::uint64_t next_generation, const ByteBuffer& payload,
                            const Incarnation& writer) {
  if (faults_.oversize_payload) {
    return Status(StatusCode::OversizedPayload, "injected oversized payload");
  }
  if (payload.size() > kMaxDurablePayloadBytes) {
    return Status(StatusCode::OversizedPayload, "payload exceeds the durable bound");
  }
  if (!writer.boot.valid() || writer.ordinal == 0) {
    return Status(StatusCode::InvalidArgument, "durable commit requires a live incarnation");
  }
  if (next_generation <= expected_generation) {
    return Status(StatusCode::CommitRejected, "next generation must advance");
  }

  const std::string base = record_path(kind);
  const std::string temp = companion_path(base, ".tmp");
  const std::string journal = companion_path(base, ".jnl");
  const std::string backup = companion_path(base, ".prev");

  // Comparing the generation and replacing the record is one step: two
  // governors on one store must never both be told that they committed it.
  const Result<fsutil::FileLock> lock = fsutil::FileLock::acquire(lock_path(directory_));
  if (!lock.ok()) {
    return lock.status();
  }

  const bool main_present = fsutil::exists(base);
  if (main_present) {
    const LoadedRecord current = load(kind);
    if (!current.ok()) {
      return Status(StatusCode::CommitRejected,
                    "existing durable record is not valid; recovery is required");
    }
    if (current.generation != expected_generation) {
      return Status(StatusCode::CommitRejected, "durable generation advanced under this commit");
    }
  } else if (expected_generation != 0) {
    return Status(StatusCode::CommitRejected, "no durable record exists for this generation");
  }

  ByteBuffer encoded = encode_record(kind, next_generation, writer, payload);
  if (faults_.fail_before_temp_write) {
    return Status(StatusCode::IoError, "injected failure before the temporary write");
  }
  if (faults_.truncate_temp && encoded.size() > kRecordHeaderSize) {
    encoded.resize(kRecordHeaderSize + 1);
  }
  if (faults_.corrupt_payload && encoded.size() > kRecordHeaderSize) {
    encoded[kRecordHeaderSize] ^= 0xFFu;
  }
  Status written = fsutil::write_file(temp, encoded);
  if (!written.ok()) {
    fsutil::remove_file(temp);
    return written;
  }
  if (faults_.fail_after_temp_write) {
    return Status(StatusCode::IoError, "injected failure after the temporary write");
  }

  {
    ByteBuffer journal_bytes;
    ByteWriter writer_state(journal_bytes);
    writer_state.u64(next_generation);
    writer_state.u64(checksum64(payload.data(), payload.size()));
    writer_state.u64(writer.boot.value());
    writer_state.u64(writer.ordinal);
    const Status journalled = fsutil::write_file(journal, journal_bytes);
    if (!journalled.ok()) {
      fsutil::remove_file(temp);
      return journalled;
    }
  }
  if (faults_.fail_after_journal_write) {
    return Status(StatusCode::IoError, "injected failure after the journal write");
  }

  if (main_present) {
    const Status snapshotted = fsutil::copy_file(base, backup, kRecordHeaderSize + kMaxDurablePayloadBytes);
    if (!snapshotted.ok()) {
      fsutil::remove_file(journal);
      fsutil::remove_file(temp);
      return snapshotted;
    }
  }

  if (faults_.torn_replace) {
    // Models a replace that is not atomic: half of the new record lands in the
    // committed path. Recovery must fall back to the backup.
    ByteBuffer torn = encoded;
    if (torn.size() > kRecordHeaderSize + 1) {
      torn.resize(kRecordHeaderSize + 1);
    }
    const Status partial = fsutil::write_file(base, torn);
    if (!partial.ok()) {
      return partial;
    }
    fsutil::remove_file(temp);
    return Status(StatusCode::IoError, "injected torn replace");
  }

  const Status replaced = fsutil::replace_file(temp, base);
  if (!replaced.ok()) {
    fsutil::remove_file(journal);
    fsutil::remove_file(temp);
    return replaced;
  }
  fsutil::sync_directory(base);
  if (faults_.fail_after_replace) {
    // The record is durable; the caller learns it through the error and the
    // recovery notes, which is exactly the ambiguous-outcome case.
    return Status(StatusCode::IoError, "injected failure after the replace");
  }

  fsutil::remove_file(journal);
  fsutil::remove_file(backup);
  return Status::success();
}

}  // namespace fairness_governor
