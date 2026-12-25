// Fairness Governor - documented promises of the governor lifecycle.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <string>
#include <system_error>

#include "fairness_governor/persist/fsutil.hpp"
#include "fairness_governor/persist/store.hpp"
#include "fixtures.hpp"
#include "test_harness.hpp"

using namespace fairness_governor;
using namespace fgtest;

namespace {

GovernorConfig durable_config(const FairnessPolicy& policy, const std::string& store) {
  GovernorConfig config;
  config.policy = policy;
  config.epoch = policy.epoch;
  config.store_path = store;
  config.require_durability = true;
  return config;
}

std::unique_ptr<FairnessGovernor> open_or_fail(const GovernorConfig& config) {
  Result<std::unique_ptr<FairnessGovernor>> opened = FairnessGovernor::open(config);
  FG_CHECK_OK(opened.status());
  return opened.take();
}

std::unique_ptr<FairnessGovernor> open_in_memory(const FairnessPolicy& policy) {
  GovernorConfig config;
  config.policy = policy;
  config.epoch = policy.epoch;
  return open_or_fail(config);
}

std::string record_path(const std::string& directory, RecordKind kind) {
  Result<DurableStore> store = DurableStore::open(directory);
  FG_CHECK_OK(store.status());
  return store.value().record_path(kind);
}

/// Makes every save of one record fail for as long as the object lives: the
/// place of its temporary file is taken by a folder that is not empty.
class BlockedRecord {
 public:
  explicit BlockedRecord(const std::string& record) : folder_(record + ".tmp") {
    std::filesystem::create_directories(folder_ / "held");
  }
  BlockedRecord(const BlockedRecord&) = delete;
  BlockedRecord& operator=(const BlockedRecord&) = delete;
  ~BlockedRecord() {
    std::error_code ignored;
    std::filesystem::remove_all(folder_, ignored);
  }

 private:
  std::filesystem::path folder_;
};

EvidenceSnapshot two_subjects(std::uint64_t window, std::uint64_t epoch, std::uint64_t generation,
                              std::uint64_t first, std::uint64_t second) {
  EvidenceSnapshot evidence = make_evidence(window, epoch, 10, generation);
  evidence.sequence = generation;
  observe(evidence, 1, 1, first);
  observe(evidence, 2, 1, second);
  return evidence;
}

FairnessDecision evaluate_or_fail(const FairnessGovernor& governor,
                                  const EvaluationRequest& request) {
  Result<FairnessDecision> decision = governor.evaluate(request);
  FG_CHECK_OK(decision.status());
  return decision.take();
}

void commit_window(FairnessGovernor& governor, const EvidenceSnapshot& evidence) {
  FG_CHECK_OK(governor.ingest_evidence(evidence).status());
  FG_CHECK_OK(governor.commit(
      evaluate_or_fail(governor, make_request(governor.policy(), evidence))));
}

FairnessPolicy with_generation(FairnessPolicy policy, std::uint64_t generation,
                               std::uint64_t epoch) {
  policy.generation = FairnessPolicyGeneration::from_value(generation);
  policy.epoch = FabricEpoch::from_value(epoch);
  return policy;
}

}  // namespace

// --- The commit checks what justified the decision -----------------------------

FG_TEST(contract_governor, a_decision_on_superseded_evidence_is_not_committed) {
  const FairnessPolicy policy = flat_policy(2);
  const std::unique_ptr<FairnessGovernor> governor = open_in_memory(policy);
  const EvidenceSnapshot first = two_subjects(500, 1, 1, 0, 1000);
  FG_CHECK_OK(governor->ingest_evidence(first).status());
  const EvaluationRequest request = make_request(policy, first);
  const FairnessDecision decision = evaluate_or_fail(*governor, request);
  FG_CHECK(decision.is_authoritative_for(governor->live_authority(request)));

  // The producer corrects its report for the same window before the commit.
  const EvidenceSnapshot corrected = two_subjects(500, 1, 2, 600, 400);
  FG_CHECK_OK(governor->ingest_evidence(corrected).status());
  FG_CHECK(!decision.is_authoritative_for(governor->live_authority(request)));
  FG_CHECK_EQ(governor->commit(decision).code(), StatusCode::StaleEvidence);
  FG_CHECK_EQ(governor->accounting_generation(), 0u);

  FG_CHECK_OK(governor->commit(evaluate_or_fail(*governor, make_request(policy, corrected))));
  const FairnessAccounting accounting = governor->accounting();
  const SubjectAccounting* entry = accounting.find(SubjectId::from_value(1));
  FG_CHECK(entry != nullptr);
  FG_CHECK_EQ(entry->total_served_units, 600u);
}

FG_TEST(contract_governor, a_decision_without_evidence_does_not_use_up_the_window) {
  const FairnessPolicy policy = flat_policy(2);
  const std::unique_ptr<FairnessGovernor> governor = open_in_memory(policy);
  const EvidenceSnapshot absent = make_evidence(900, 1);
  const FairnessDecision decision = evaluate_or_fail(*governor, make_request(policy, absent));
  FG_CHECK_EQ(decision.outcome, Outcome::Unknown);
  FG_CHECK_EQ(governor->commit(decision).code(), StatusCode::EvidenceMissing);
  FG_CHECK(!governor->last_committed_window().valid());
  // The windows before it can still be reported.
  commit_window(*governor, two_subjects(500, 1, 1, 400, 600));
  FG_CHECK_EQ(governor->last_committed_window().value(), 500u);
}

FG_TEST(contract_governor, a_stale_decision_does_not_use_up_the_window) {
  const FairnessPolicy policy = flat_policy(2);
  const std::unique_ptr<FairnessGovernor> governor = open_in_memory(policy);
  const FairnessPolicy next = with_generation(policy, 2, 1);
  FG_CHECK_OK(governor->install_policy(next));
  const EvidenceSnapshot evidence = two_subjects(500, 1, 1, 0, 1000);
  FG_CHECK_OK(governor->ingest_evidence(evidence).status());
  // The request still names the superseded policy generation.
  const FairnessDecision stale = evaluate_or_fail(*governor, make_request(policy, evidence));
  FG_CHECK_EQ(stale.outcome, Outcome::Stale);
  FG_CHECK_EQ(governor->commit(stale).code(), StatusCode::AuthorityMismatch);
  FG_CHECK_EQ(governor->accounting_generation(), 0u);
  FG_CHECK_OK(governor->commit(evaluate_or_fail(*governor, make_request(next, evidence))));
  FG_CHECK_EQ(governor->accounting().subjects.size(), 2u);
}

// --- A refused change changes nothing ------------------------------------------

FG_TEST(contract_governor, a_failed_epoch_advance_keeps_evidence_and_fences) {
  const FairnessPolicy policy = flat_policy(2);
  const std::string directory = make_temp_directory("contract-epoch-fails");
  const std::string record = record_path(directory, RecordKind::Accounting);
  const std::unique_ptr<FairnessGovernor> governor =
      open_or_fail(durable_config(policy, directory));
  const EvidenceSnapshot evidence = two_subjects(500, 1, 7, 400, 600);
  FG_CHECK_OK(governor->ingest_evidence(evidence).status());
  {
    const BlockedRecord blocked(record);
    FG_CHECK(!governor->advance_epoch(FabricEpoch::from_value(2)).ok());
  }
  FG_CHECK_EQ(governor->epoch().value(), 1u);
  FG_CHECK_EQ(governor->staged_snapshot_count(), 1u);
  // The epoch is still the same, so an older sequence stays refused.
  FG_CHECK_EQ(governor->ingest_evidence(two_subjects(501, 1, 6, 1, 1)).code(),
              StatusCode::SequenceViolation);
  FG_CHECK_OK(governor->commit(evaluate_or_fail(*governor, make_request(policy, evidence))));
  FG_CHECK_OK(governor->shutdown());
  remove_directory(directory);
}

FG_TEST(contract_governor, a_failed_policy_installation_keeps_evidence) {
  const FairnessPolicy policy = flat_policy(2);
  const std::string directory = make_temp_directory("contract-install-fails");
  const std::string record = record_path(directory, RecordKind::Policy);
  const std::unique_ptr<FairnessGovernor> governor =
      open_or_fail(durable_config(policy, directory));
  const EvidenceSnapshot evidence = two_subjects(500, 1, 1, 400, 600);
  FG_CHECK_OK(governor->ingest_evidence(evidence).status());
  {
    const BlockedRecord blocked(record);
    FG_CHECK(!governor->install_policy(with_generation(policy, 2, 2)).ok());
  }
  FG_CHECK_EQ(governor->epoch().value(), 1u);
  FG_CHECK_EQ(governor->policy_generation().value(), 1u);
  FG_CHECK_EQ(governor->staged_snapshot_count(), 1u);
  FG_CHECK_OK(governor->commit(evaluate_or_fail(*governor, make_request(policy, evidence))));
  FG_CHECK_OK(governor->shutdown());
  remove_directory(directory);
}

FG_TEST(contract_governor, an_installed_policy_is_not_reported_as_refused) {
  const FairnessPolicy policy = flat_policy(2);
  const std::string directory = make_temp_directory("contract-install-reported");
  const std::string record = record_path(directory, RecordKind::Accounting);
  std::unique_ptr<FairnessGovernor> governor = open_or_fail(durable_config(policy, directory));
  bool reported = false;
  {
    // Only the accounting cannot be written; the policy record can.
    const BlockedRecord blocked(record);
    reported = governor->install_policy(with_generation(policy, 2, 3)).ok();
  }
  FG_CHECK_EQ(reported, governor->policy_generation().value() == 2u);
  FG_CHECK_OK(governor->shutdown());
  governor = open_or_fail(durable_config(policy, directory));
  FG_CHECK_EQ(reported, governor->policy_generation().value() == 2u);
  FG_CHECK_EQ(governor->epoch().value(), 3u);
  FG_CHECK_OK(governor->shutdown());
  remove_directory(directory);
}

// --- A new policy takes effect at once -----------------------------------------

FG_TEST(contract_governor, a_new_subject_generation_is_governed_without_a_restart) {
  const FairnessPolicy policy = flat_policy(2);
  const std::unique_ptr<FairnessGovernor> governor = open_in_memory(policy);
  commit_window(*governor, two_subjects(500, 1, 1, 0, 1000));
  FairnessPolicy next = with_generation(policy, 2, 1);
  next.subjects[0].generation = SubjectGeneration::from_value(2);
  FG_CHECK_OK(governor->install_policy(next));

  EvidenceSnapshot evidence = make_evidence(501, 1, 10, 2);
  evidence.sequence = 2;
  observe(evidence, 1, 2, 300);
  observe(evidence, 2, 1, 700);
  FG_CHECK_OK(governor->ingest_evidence(evidence).status());
  const FairnessDecision decision = evaluate_or_fail(*governor, make_request(next, evidence));
  FG_CHECK(find_state(decision, 1)->has_authority);
  FG_CHECK_OK(governor->commit(decision));
  const FairnessAccounting accounting = governor->accounting();
  const SubjectAccounting* entry = accounting.find(SubjectId::from_value(1));
  FG_CHECK(entry != nullptr);
  // The account of the earlier subject generation is not carried over.
  FG_CHECK_EQ(entry->generation.value(), 2u);
  FG_CHECK_EQ(entry->windows_observed, 1u);
  FG_CHECK_EQ(entry->cumulative_deficit, 200u);
}

FG_TEST(contract_governor, a_removed_subject_does_not_return_with_its_old_debt) {
  const FairnessPolicy policy = flat_policy(2);
  const std::unique_ptr<FairnessGovernor> governor = open_in_memory(policy);
  commit_window(*governor, two_subjects(500, 1, 1, 0, 1000));
  FairnessPolicy smaller = with_generation(policy, 2, 1);
  smaller.subjects.erase(smaller.subjects.begin());
  FG_CHECK_OK(governor->install_policy(smaller));
  FG_CHECK(governor->accounting().find(SubjectId::from_value(1)) == nullptr);
  const FairnessPolicy again = with_generation(policy, 3, 1);
  FG_CHECK_OK(governor->install_policy(again));
  const EvidenceSnapshot evidence = two_subjects(501, 1, 2, 500, 500);
  FG_CHECK_OK(governor->ingest_evidence(evidence).status());
  const FairnessDecision decision = evaluate_or_fail(*governor, make_request(again, evidence));
  FG_CHECK_EQ(find_state(decision, 1)->cumulative_deficit_after, 0u);
  FG_CHECK_EQ(find_state(decision, 1)->unserved_streak, 0u);
}

// --- Evidence identities, windows and sequences ---------------------------------

FG_TEST(contract_governor, a_superseded_window_generation_does_not_replace_a_newer_one) {
  const FairnessPolicy policy = flat_policy(2);
  const std::unique_ptr<FairnessGovernor> governor = open_in_memory(policy);
  EvidenceSnapshot current = two_subjects(500, 1, 1, 400, 600);
  current.window_generation = ServiceWindowGeneration::from_value(2);
  FG_CHECK_OK(governor->ingest_evidence(current).status());
  EvidenceSnapshot late = two_subjects(500, 1, 2, 0, 1000);
  late.window_generation = ServiceWindowGeneration::from_value(1);
  FG_CHECK_EQ(governor->ingest_evidence(late).code(), StatusCode::StaleGeneration);
  const FairnessDecision decision = evaluate_or_fail(*governor, make_request(policy, current));
  FG_CHECK_EQ(find_state(decision, 1)->served_units, 400u);
}

FG_TEST(contract_governor, the_oldest_evidence_identity_is_forgotten_first) {
  GovernorConfig config;
  config.policy = flat_policy(2);
  config.epoch = config.policy.epoch;
  config.limits.max_staged_snapshots = 1;
  config.limits.max_history_windows = 4;
  const std::unique_ptr<FairnessGovernor> governor = open_or_fail(config);
  for (std::uint64_t i = 1; i <= 4; ++i) {
    EvidenceSnapshot other = two_subjects(500 + i, 1, i, 1, 1);
    other.id = EvidenceSnapshotId::from_value(100);
    FG_CHECK_OK(governor->ingest_evidence(other).status());
  }
  EvidenceSnapshot newest = two_subjects(505, 1, 1, 400, 600);
  newest.sequence = 5;
  FG_CHECK_OK(governor->ingest_evidence(newest).status());
  // The latest identity is the one a producer repeats after a lost answer.
  Result<IngestResult> repeated = governor->ingest_evidence(newest);
  FG_CHECK_OK(repeated.status());
  FG_CHECK_EQ(repeated.value().disposition, IngestResult::Disposition::DuplicateIgnored);
  EvidenceSnapshot changed = two_subjects(506, 1, 1, 1, 999);
  changed.sequence = 6;
  FG_CHECK_EQ(governor->ingest_evidence(changed).code(), StatusCode::EvidenceContradictory);
}

FG_TEST(contract_governor, the_configured_history_of_identities_is_kept) {
  const std::unique_ptr<FairnessGovernor> governor = open_in_memory(flat_policy(2));
  constexpr std::uint64_t kWindows = 300;  // below the default history of 1024 windows
  for (std::uint64_t i = 1; i <= kWindows; ++i) {
    FG_CHECK_OK(governor->ingest_evidence(two_subjects(500 + i, 1, i, 400, 600)).status());
  }
  EvidenceSnapshot reused = two_subjects(501 + kWindows, 1, 1, 0, 1000);
  reused.sequence = kWindows + 1;
  FG_CHECK_EQ(governor->ingest_evidence(reused).code(), StatusCode::EvidenceContradictory);
}

FG_TEST(contract_governor, an_active_publisher_keeps_its_sequence_fence) {
  const std::unique_ptr<FairnessGovernor> governor = open_in_memory(flat_policy(2));
  std::uint64_t generation = 0;
  const auto publish = [&governor, &generation](std::uint64_t instance, std::uint64_t sequence) {
    ++generation;
    EvidenceSnapshot evidence = two_subjects(500 + generation, 1, generation, 400, 600);
    evidence.producer.instance = instance;
    evidence.sequence = sequence;
    return governor->ingest_evidence(evidence).code();
  };
  // More publishers than the governor remembers appear once each, while one of
  // them keeps publishing. Wherever that one sorts, its fence must hold.
  const std::string name = make_evidence(1, 1).producer.name;
  const std::uint64_t first_in_order =
      fnv1a64(reinterpret_cast<const std::uint8_t*>(name.data()), name.size()) * 0x100000001B3ULL;
  for (const std::uint64_t active : {first_in_order, ~first_in_order}) {
    FG_CHECK_EQ(publish(active, 10), StatusCode::Ok);
    for (std::uint64_t i = 0; i < 1100; ++i) {
      FG_CHECK_EQ(publish(1 + i, 1), StatusCode::Ok);
      if (i % 100 == 0) {
        FG_CHECK_EQ(publish(active, 11 + i), StatusCode::Ok);
      }
    }
    FG_CHECK_EQ(publish(active, 5), StatusCode::SequenceViolation);
    governor->clear_staged();
  }
}

// --- Restart fences --------------------------------------------------------------

FG_TEST(contract_governor, opening_does_not_fall_back_to_an_older_epoch) {
  const FairnessPolicy policy = flat_policy(2);
  const std::string directory = make_temp_directory("contract-open-epoch");
  std::unique_ptr<FairnessGovernor> governor = open_or_fail(durable_config(policy, directory));
  FG_CHECK_OK(governor->install_policy(with_generation(policy, 3, 2)));
  FG_CHECK_OK(governor->shutdown());
  // The fabric is at epoch 5 now; the durable policy is newer, but of epoch 2.
  governor = open_or_fail(durable_config(with_generation(policy, 1, 5), directory));
  FG_CHECK_EQ(governor->policy_generation().value(), 3u);
  FG_CHECK_EQ(governor->epoch().value(), 5u);
  FG_CHECK_EQ(governor->ingest_evidence(two_subjects(500, 2, 1, 400, 600)).code(),
              StatusCode::StaleEpoch);
  FG_CHECK_OK(governor->shutdown());
  remove_directory(directory);
}

FG_TEST(contract_governor, opening_refuses_a_newer_policy_of_an_older_epoch) {
  const FairnessPolicy policy = with_generation(flat_policy(2), 1, 4);
  const std::string directory = make_temp_directory("contract-open-policy");
  std::unique_ptr<FairnessGovernor> governor = open_or_fail(durable_config(policy, directory));
  FG_CHECK_OK(governor->shutdown());
  FG_CHECK_EQ(
      FairnessGovernor::open(durable_config(with_generation(policy, 2, 1), directory)).code(),
      StatusCode::StaleEpoch);
  // An epoch that only the accounting holds fences in the same way.
  governor = open_or_fail(durable_config(policy, directory));
  FG_CHECK_OK(governor->advance_epoch(FabricEpoch::from_value(9)));
  FG_CHECK_OK(governor->shutdown());
  FG_CHECK_EQ(
      FairnessGovernor::open(durable_config(with_generation(policy, 2, 8), directory)).code(),
      StatusCode::StaleEpoch);
  // The refused policies were not made durable.
  governor = open_or_fail(durable_config(policy, directory));
  FG_CHECK_EQ(governor->policy_generation().value(), 1u);
  FG_CHECK_EQ(governor->epoch().value(), 9u);
  FG_CHECK_OK(governor->shutdown());
  remove_directory(directory);
}

FG_TEST(contract_governor, accounting_is_not_adopted_by_another_policy) {
  const FairnessPolicy policy = flat_policy(2);
  const std::string directory = make_temp_directory("contract-open-foreign");
  const std::string record = record_path(directory, RecordKind::Policy);
  const std::unique_ptr<FairnessGovernor> governor =
      open_or_fail(durable_config(policy, directory));
  commit_window(*governor, two_subjects(500, 1, 1, 0, 1000));
  FG_CHECK_OK(governor->install_policy(with_generation(policy, 2, 1)));
  FG_CHECK_OK(governor->shutdown());
  FG_CHECK(std::filesystem::remove(record));
  // The policy record is lost: neither another policy nor an older generation
  // takes over the accounting without a word.
  FairnessPolicy other = policy;
  other.id = FairnessPolicyId::from_value(2);
  FG_CHECK_EQ(FairnessGovernor::open(durable_config(other, directory)).code(),
              StatusCode::Conflict);
  FG_CHECK_EQ(FairnessGovernor::open(durable_config(policy, directory)).code(),
              StatusCode::RecoveryRequired);
  FG_CHECK(!std::filesystem::exists(record));
  remove_directory(directory);
}

// --- Policy validation accepts what the engine handles ---------------------------

FG_TEST(contract_governor, a_group_may_hold_only_other_groups) {
  FairnessPolicy policy = flat_policy(2);
  for (std::uint64_t id = 2; id <= 3; ++id) {
    FairnessGroup team;
    team.id = FairnessGroupId::from_value(id);
    team.generation = FairnessGroupGeneration::from_value(1);
    team.parent = FairnessGroupId::from_value(1);
    team.share_weight = id == 2 ? 1 : 3;
    policy.groups.push_back(team);
    policy.subjects[id - 2].group = team.id;
  }
  FG_CHECK_EQ(validate_policy(policy).code, StatusCode::Ok);
  const std::unique_ptr<FairnessGovernor> governor = open_in_memory(policy);
  const EvidenceSnapshot evidence = two_subjects(500, 1, 1, 500, 500);
  FG_CHECK_OK(governor->ingest_evidence(evidence).status());
  const FairnessDecision decision = evaluate_or_fail(*governor, make_request(policy, evidence));
  FG_CHECK_EQ(find_state(decision, 1)->entitlement_units, 250u);
  FG_CHECK_EQ(find_state(decision, 2)->entitlement_units, 750u);
  FG_CHECK_OK(governor->commit(decision));

  // A branch without any subject would receive a share that nobody gets.
  FairnessGroup empty;
  empty.id = FairnessGroupId::from_value(4);
  empty.generation = FairnessGroupGeneration::from_value(1);
  empty.parent = FairnessGroupId::from_value(1);
  policy.groups.push_back(empty);
  FG_CHECK_EQ(validate_policy(policy).code, StatusCode::PolicyInvalid);
}
