// Fairness Governor - documented promises of the durable store, the codecs and
// the scenario format.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "fairness_governor/persist/codec.hpp"
#include "fairness_governor/persist/fsutil.hpp"
#include "fairness_governor/persist/store.hpp"
#include "fairness_governor/scenario.hpp"
#include "fixtures.hpp"
#include "test_harness.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace fairness_governor;
using namespace fgtest;

namespace {

constexpr RecordKind kKind = RecordKind::Accounting;

Incarnation writer() { return Incarnation{BootId::from_value(0x1234), 1}; }

ByteBuffer numbers(std::uint64_t first, std::uint64_t second) {
  ByteBuffer payload;
  ByteWriter out(payload);
  out.u64(first);
  out.u64(second);
  return payload;
}

DurableStore open_store(const std::string& directory) {
  Result<DurableStore> opened = DurableStore::open(directory);
  FG_CHECK_OK(opened.status());
  return opened.take();
}

ByteBuffer file_bytes(const std::string& path) {
  Result<ByteBuffer> bytes = fsutil::read_file(path, kMaxDurablePayloadBytes);
  FG_CHECK_OK(bytes.status());
  return bytes.take();
}

/// Commits generation 1, then interrupts the commit of generation 2.
void interrupt_second_commit(DurableStore& store, const StoreFaultInjection& fault) {
  FG_CHECK_OK(store.commit(kKind, 0, 1, numbers(1, 1), writer()));
  store.set_fault_injection(fault);
  FG_CHECK(!store.commit(kKind, 1, 2, numbers(2, 2), writer()).ok());
  store.set_fault_injection(StoreFaultInjection{});
}

/// The position at which two encodings of one length differ.
std::size_t first_difference(const ByteBuffer& a, const ByteBuffer& b) {
  FG_CHECK_EQ(a.size(), b.size());
  for (std::size_t index = 0; index < a.size(); ++index) {
    if (a[index] != b[index]) {
      return index;
    }
  }
  fail(__FILE__, __LINE__, "the encodings do not differ");
}

bool decodes(const ByteBuffer& bytes) {
  FairnessPolicy decoded;
  return codec::decode_policy(bytes, decoded).ok();
}

bool decodes(const FairnessAccounting& accounting) {
  FairnessAccounting decoded;
  return codec::decode_accounting(codec::encode_accounting(accounting), decoded).ok();
}

bool parses(const std::string& text) { return parse_scenario(text).ok(); }

const std::string kPolicyText =
    "version 1\nepoch 1\npolicy 1 1 fair_band=1\ngroup 1 1\nsubject 1 1 group=1\n";

}  // namespace

// --- Recovery ----------------------------------------------------------------

FG_TEST(contract_storage, a_restore_that_fails_succeeds_at_the_next_recovery) {
  const std::string directory = make_temp_directory("contract-restore");
  DurableStore store = open_store(directory);
  StoreFaultInjection fault;
  fault.torn_replace = true;
  interrupt_second_commit(store, fault);
  {
    // Another program holds the torn record, so Windows refuses the restore.
    std::ifstream reader(store.record_path(kKind), std::ios::binary);
    FG_CHECK(reader.is_open());
    RecoveryNotes notes;
    (void)store.recover(kKind, notes);
  }
  RecoveryNotes notes;
  FG_CHECK_OK(store.recover(kKind, notes));
  const LoadedRecord loaded = store.load(kKind);
  FG_CHECK(loaded.ok());
  FG_CHECK_EQ(loaded.generation, 1u);
  FG_CHECK(loaded.payload == numbers(1, 1));
  remove_directory(directory);
}

FG_TEST(contract_storage, a_record_of_a_newer_format_is_not_rolled_back) {
  const std::string directory = make_temp_directory("contract-newer");
  DurableStore store = open_store(directory);
  StoreFaultInjection fault;
  fault.fail_after_replace = true;
  interrupt_second_commit(store, fault);
  const std::string path = store.record_path(kKind);
  ByteBuffer newer = file_bytes(path);
  newer[4] = 2;
  FG_CHECK_OK(fsutil::write_file(path, newer));
  RecoveryNotes notes;
  (void)store.recover(kKind, notes);
  FG_CHECK(!notes.backup_recovered);
  FG_CHECK(file_bytes(path) == newer);
  FG_CHECK_EQ(store.load(kKind).code, StatusCode::UnsupportedFormat);
  remove_directory(directory);
}

FG_TEST(contract_storage, a_damaged_backup_does_not_replace_the_record) {
  const std::string directory = make_temp_directory("contract-backup");
  DurableStore store = open_store(directory);
  StoreFaultInjection fault;
  fault.torn_replace = true;
  interrupt_second_commit(store, fault);
  const std::string path = store.record_path(kKind);
  const ByteBuffer torn = file_bytes(path);
  FG_CHECK_OK(fsutil::write_file(path + ".prev", numbers(3, 3)));
  RecoveryNotes notes;
  FG_CHECK(!store.recover(kKind, notes).ok());
  FG_CHECK(notes.corruption_detected);
  FG_CHECK(!notes.backup_recovered);
  FG_CHECK(file_bytes(path) == torn);
  FG_CHECK(fsutil::exists(path + ".prev"));
  remove_directory(directory);
}

FG_TEST(contract_storage, an_attempt_abandoned_after_its_journal_is_reported) {
  const std::string directory = make_temp_directory("contract-abandoned");
  DurableStore store = open_store(directory);
  StoreFaultInjection fault;
  fault.fail_after_journal_write = true;
  interrupt_second_commit(store, fault);
  RecoveryNotes notes;
  FG_CHECK_OK(store.recover(kKind, notes));
  FG_CHECK(notes.unfinished_attempt_discarded);
  FG_CHECK(notes.temp_discarded);
  FG_CHECK_EQ(store.load(kKind).generation, 1u);
  remove_directory(directory);
}

// --- Several writers and other programs ----------------------------------------

FG_TEST(contract_storage, two_governors_never_commit_the_same_generation) {
  const std::string directory = make_temp_directory("contract-writers");
  constexpr std::uint64_t kWriters = 3;
  constexpr std::uint64_t kRounds = 60;
  std::mutex mutex;
  // Which payload was confirmed for a generation, and which ones were read.
  std::map<std::uint64_t, ByteBuffer> confirmed;
  std::vector<std::pair<std::uint64_t, ByteBuffer>> seen;
  std::uint64_t confirmed_twice = 0;
  std::uint64_t other_failures = 0;
  std::vector<std::thread> threads;
  std::vector<DurableStore> stores;
  for (std::uint64_t index = 0; index < kWriters; ++index) {
    stores.push_back(open_store(directory));
  }
  for (std::uint64_t index = 0; index < kWriters; ++index) {
    threads.emplace_back([&, index] {
      DurableStore& store = stores[static_cast<std::size_t>(index)];
      for (std::uint64_t round = 0; round < kRounds; ++round) {
        RecoveryNotes notes;
        const bool recovered = store.recover(kKind, notes).ok();
        const LoadedRecord current = store.load(kKind);
        const std::uint64_t generation = current.present ? current.generation : 0;
        const ByteBuffer payload = numbers(index, round);
        const Status status =
            store.commit(kKind, generation, generation + 1, payload, writer());
        const std::lock_guard<std::mutex> guard(mutex);
        if (current.present && current.ok()) {
          seen.emplace_back(generation, current.payload);
        }
        if (status.ok()) {
          confirmed_twice += confirmed.emplace(generation + 1, payload).second ? 0u : 1u;
        } else if (status.code() != StatusCode::CommitRejected) {
          ++other_failures;
        }
        if (!recovered || (current.present && !current.ok())) {
          ++other_failures;
        }
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  const LoadedRecord last = stores[0].load(kKind);
  FG_CHECK(last.ok());
  seen.emplace_back(last.generation, last.payload);
  FG_CHECK_EQ(confirmed_twice, 0u);
  FG_CHECK_EQ(confirmed.size(), last.generation);
  for (const auto& [generation, payload] : seen) {
    const auto owner = confirmed.find(generation);
    FG_CHECK(owner != confirmed.end() && owner->second == payload);
  }
  FG_CHECK_EQ(other_failures, 0u);
  remove_directory(directory);
}

FG_TEST(contract_storage, a_commit_waits_for_a_scan_of_its_journal) {
  const std::string directory = make_temp_directory("contract-scan");
  DurableStore store = open_store(directory);
  FG_CHECK_OK(store.commit(kKind, 0, 1, numbers(1, 1), writer()));
  const std::string path = store.record_path(kKind);
  FG_CHECK_OK(fsutil::write_file(path + ".jnl", numbers(0, 0)));
  std::ifstream scan(path + ".jnl", std::ios::binary);
  FG_CHECK(scan.is_open());
  std::atomic<bool> finished{false};
  bool committed = false;
  std::thread committer([&] {
    committed = store.commit(kKind, 1, 2, numbers(2, 2), writer()).ok();
    finished.store(true);
  });
  // The scan ends shortly after the commit has reached its journal.
  while (!finished.load() && !fsutil::exists(path + ".tmp")) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  scan.close();
  committer.join();
  FG_CHECK(committed);
  FG_CHECK_EQ(store.load(kKind).generation, 2u);
  remove_directory(directory);
}

#if defined(_WIN32)

FG_TEST(contract_storage, a_record_that_is_in_use_is_not_rolled_back) {
  const std::string directory = make_temp_directory("contract-in-use");
  DurableStore store = open_store(directory);
  StoreFaultInjection fault;
  fault.fail_after_replace = true;
  interrupt_second_commit(store, fault);
  HANDLE holder = CreateFileA(store.record_path(kKind).c_str(), GENERIC_READ, 0, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  FG_CHECK(holder != INVALID_HANDLE_VALUE);
  std::thread release([holder] {
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CloseHandle(holder);
  });
  RecoveryNotes notes;
  (void)store.recover(kKind, notes);
  release.join();
  FG_CHECK_OK(store.recover(kKind, notes));
  FG_CHECK(!notes.backup_recovered);
  const LoadedRecord loaded = store.load(kKind);
  FG_CHECK(loaded.ok());
  FG_CHECK_EQ(loaded.generation, 2u);
  remove_directory(directory);
}

FG_TEST(contract_storage, a_record_that_cannot_be_examined_is_not_missing) {
  const std::string directory = make_temp_directory("contract-unexaminable");
  DurableStore store = open_store(directory);
  FG_CHECK_OK(store.commit(kKind, 0, 1, numbers(1, 1), writer()));
  HANDLE holder =
      CreateFileA(store.record_path(kKind).c_str(), DELETE,
                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                  FILE_ATTRIBUTE_NORMAL, nullptr);
  FG_CHECK(holder != INVALID_HANDLE_VALUE);
  // While the file is marked, Windows refuses every access to it.
  FILE_DISPOSITION_INFO mark{};
  mark.DeleteFile = TRUE;
  const bool marked =
      SetFileInformationByHandle(holder, FileDispositionInfo, &mark, sizeof(mark)) != 0;
  const LoadedRecord hidden = store.load(kKind);
  mark.DeleteFile = FALSE;
  const bool unmarked =
      SetFileInformationByHandle(holder, FileDispositionInfo, &mark, sizeof(mark)) != 0;
  CloseHandle(holder);
  FG_CHECK(marked && unmarked);
  FG_CHECK(hidden.present);
  FG_CHECK_EQ(hidden.code, StatusCode::IoError);
  FG_CHECK_EQ(store.load(kKind).generation, 1u);
  remove_directory(directory);
}

FG_TEST(contract_storage, stores_named_in_the_system_code_page_stay_apart) {
  const std::string directory = make_temp_directory("contract-names");
  // Two names as a command line delivers them; neither byte is valid UTF-8.
  Result<DurableStore> first = DurableStore::open(directory + "/store-\xE4");
  Result<DurableStore> second = DurableStore::open(directory + "/store-\xF6");
  if (first.ok() && second.ok()) {
    FG_CHECK_OK(first.value().commit(kKind, 0, 1, numbers(1, 1), writer()));
    FG_CHECK(!second.value().load(kKind).present);
  }
  remove_directory(directory);
}

#endif

// --- Codecs --------------------------------------------------------------------

FG_TEST(contract_storage, a_record_without_a_generation_is_rejected) {
  std::uint64_t generation = 0;
  std::uint64_t ordinal = 0;
  BootId boot;
  ByteBuffer payload;
  FG_CHECK_EQ(decode_record(encode_record(kKind, 0, writer(), numbers(1, 1)), kKind, generation,
                            boot, ordinal, payload)
                  .code(),
              StatusCode::CorruptRecord);
}

FG_TEST(contract_storage, undefined_policy_flags_are_rejected) {
  FairnessPolicy policy = flat_policy(1);
  policy.groups[0].obligation_rank = 1;
  policy.subjects[0].obligation_rank = 1;
  const ByteBuffer plain = codec::encode_policy(policy);
  FG_CHECK(decodes(plain));

  FairnessPolicy floors = policy;
  floors.enforce_guarantee_floors = !floors.enforce_guarantee_floors;
  FairnessPolicy group = policy;
  group.groups[0].protected_obligation = true;
  FairnessPolicy subject = policy;
  subject.subjects[0].protected_obligation = true;
  for (const FairnessPolicy& variant : {floors, group, subject}) {
    ByteBuffer damaged = plain;
    damaged[first_difference(plain, codec::encode_policy(variant))] = 2;
    FG_CHECK(!decodes(damaged));
  }
}

FG_TEST(contract_storage, accounting_without_identities_is_rejected) {
  FairnessAccounting good;
  good.policy_id = FairnessPolicyId::from_value(1);
  good.policy_generation = FairnessPolicyGeneration::from_value(1);
  good.epoch = FabricEpoch::from_value(1);
  FG_CHECK(decodes(good));
  good.generation = 1;
  good.last_window = ServiceWindowId::from_value(5);
  good.last_window_generation = ServiceWindowGeneration::from_value(1);
  SubjectAccounting entry;
  entry.id = SubjectId::from_value(1);
  entry.generation = SubjectGeneration::from_value(1);
  good.subjects.push_back(entry);
  FG_CHECK(decodes(good));

  FairnessAccounting no_policy = good;
  no_policy.policy_id = FairnessPolicyId::none();
  FG_CHECK(!decodes(no_policy));
  FairnessAccounting no_epoch = good;
  no_epoch.epoch = FabricEpoch{};
  FG_CHECK(!decodes(no_epoch));
  FairnessAccounting half_window = good;
  half_window.last_window_generation = ServiceWindowGeneration{};
  FG_CHECK(!decodes(half_window));
  FairnessAccounting no_subject = good;
  no_subject.subjects[0].id = SubjectId::none();
  FG_CHECK(!decodes(no_subject));
  FairnessAccounting no_generation = good;
  no_generation.subjects[0].generation = SubjectGeneration{};
  FG_CHECK(!decodes(no_generation));
}

FG_TEST(contract_storage, an_altered_decision_is_not_committed) {
  const FairnessPolicy policy = starvation_policy();
  Result<std::unique_ptr<FairnessGovernor>> opened = FairnessGovernor::open_in_memory(policy);
  FG_CHECK_OK(opened.status());
  EvidenceSnapshot evidence = make_evidence(500, 1);
  observe(evidence, 1, 1, 0, 3);
  observe(evidence, 2, 1, 800);
  FG_CHECK_OK(opened.value()->ingest_evidence(evidence).status());
  const Result<FairnessDecision> evaluated =
      opened.value()->evaluate(make_request(policy, evidence));
  FG_CHECK_OK(evaluated.status());
  FG_CHECK(!evaluated.value().intents.empty());

  FairnessDecision other_subject = evaluated.value();
  other_subject.intents[0].subject_generation = SubjectGeneration::from_value(9);
  FG_CHECK_EQ(opened.value()->commit(other_subject).code(), StatusCode::Conflict);
  FairnessDecision other_obligation = evaluated.value();
  other_obligation.subjects[0].is_protected_obligation = false;
  FG_CHECK_EQ(opened.value()->commit(other_obligation).code(), StatusCode::Conflict);
  FairnessDecision other_counts = evaluated.value();
  ++other_counts.counts.fair;
  FG_CHECK_EQ(opened.value()->commit(other_counts).code(), StatusCode::Conflict);

  FG_CHECK_OK(opened.value()->commit(evaluated.value()));
  FG_CHECK_OK(opened.value()->shutdown());
}

// --- Scenario files --------------------------------------------------------------

FG_TEST(contract_storage, a_scenario_policy_attribute_appears_once) {
  FG_CHECK(parses(kPolicyText));
  FG_CHECK(!parses(
      "version 1\nepoch 1\npolicy 1 1 fair_band=4 fair_band=8 correction_threshold=9\n"
      "group 1 1\nsubject 1 1 group=1\n"));
}

FG_TEST(contract_storage, a_scenario_directive_does_not_replace_an_earlier_one) {
  FG_CHECK(!parses("version 1\nepoch 1\nepoch 2\npolicy 1 1\ngroup 1 1\nsubject 1 1 group=1\n"));
  FG_CHECK(!parses("version 1\nepoch 1\npolicy 1 1 max_correction=5\npolicy 1 2\ngroup 1 1\n"
                   "subject 1 1 group=1\n"));
  const std::string request = "request policy=1:1 evidence=1:1 window=1:1 epoch=1\n";
  FG_CHECK(parses(kPolicyText + request));
  FG_CHECK(!parses(kPolicyText + request + "request policy=1:1\n"));
}

FG_TEST(contract_storage, a_scenario_label_does_not_hide_attributes) {
  const std::string evidence = "evidence 5 1 window=9 window_gen=1 epoch=1\n";
  FG_CHECK(parses(kPolicyText + evidence + "obs 1 1 served=100\n"));
  FG_CHECK(!parses(kPolicyText + evidence + "obs 1 1 served=100 label=x unserved=7\n"));
  FG_CHECK(!parses(kPolicyText + "request policy=1:1 label=x epoch=1\n"));
  FG_CHECK(!parses("version 1\nepoch 1\npolicy 1 1 label=x max_correction=5\ngroup 1 1\n"
                   "subject 1 1 group=1\n"));
}

FG_TEST(contract_storage, a_scenario_observation_states_its_service) {
  FG_CHECK(!parses(kPolicyText + "evidence 5 1 window=9 window_gen=1 epoch=1\nobs 1 1\n"));
  FG_CHECK(parses(kPolicyText +
                  "evidence 5 1 window=9 window_gen=1 epoch=1\nobs 1 1 served=0 unserved=3\n"));
}

FG_TEST(contract_storage, a_scenario_without_content_is_rejected) {
  FG_CHECK(!parses("version 1\nepoch 1\n"));
  FG_CHECK(!parses("version 1\nepoch 0\nevidence 5 1 window=9 window_gen=1 epoch=1\n"));
}
