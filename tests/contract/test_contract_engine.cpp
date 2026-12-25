// Fairness Governor - documented promises of the evaluator and its explanation.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "fairness_governor/eval/explain.hpp"
#include "fairness_governor/eval/governor.hpp"
#include "fairness_governor/persist/codec.hpp"
#include "fixtures.hpp"
#include "test_harness.hpp"

using namespace fairness_governor;
using namespace fgtest;

namespace {

FairnessGroup make_group(std::uint64_t id, std::uint64_t parent = 0) {
  FairnessGroup group;
  group.id = FairnessGroupId::from_value(id);
  group.generation = FairnessGroupGeneration::from_value(1);
  group.parent = FairnessGroupId::from_value(parent);
  return group;
}

/// Evaluates with a durable accounting snapshot of the caller.
FairnessDecision evaluate_on(const FairnessPolicy& policy, const EvidenceSnapshot& evidence,
                             const std::vector<SubjectAccounting>& entries) {
  FairnessAccounting accounting;
  accounting.policy_id = policy.id;
  accounting.policy_generation = policy.generation;
  accounting.epoch = policy.epoch;
  accounting.subjects = entries;
  EvaluationContext context;
  context.policy = &policy;
  context.accounting = &accounting;
  context.evidence = &evidence;
  context.request = make_request(policy, evidence);
  context.current_epoch = policy.epoch;
  context.current_window = evidence.window;
  Result<FairnessDecision> decision = evaluate_fairness(context);
  FG_CHECK_OK(decision.status());
  return decision.value();
}

FairnessDecision evaluate_fresh(const FairnessPolicy& policy, const EvidenceSnapshot& evidence) {
  return evaluate_on(policy, evidence, {});
}

SubjectAccounting carried(std::uint64_t subject, std::uint64_t deficit, std::uint64_t surplus) {
  SubjectAccounting entry;
  entry.id = SubjectId::from_value(subject);
  entry.generation = SubjectGeneration::from_value(1);
  entry.cumulative_deficit = deficit;
  entry.cumulative_surplus = surplus;
  return entry;
}

CorrectionBound bound_for(const FairnessDecision& decision, std::uint64_t subject,
                          CorrectionDirection direction) {
  for (const CorrectiveIntent& intent : decision.intents) {
    if (intent.subject == SubjectId::from_value(subject) && intent.direction == direction) {
      return intent.bound;
    }
  }
  ::fgtest::fail(__FILE__, __LINE__, "the plan has no such intent");
}

/// Two root groups: subjects 1 and 2 in the first, 3 and 4 in the second.
FairnessPolicy two_group_policy() {
  FairnessPolicy policy = flat_policy(4);
  policy.groups.push_back(make_group(2));
  policy.subjects[2].group = policy.groups[1].id;
  policy.subjects[3].group = policy.groups[1].id;
  return policy;
}

}  // namespace

FG_TEST(contract_engine, a_clipped_modifier_is_the_one_that_shapes_entitlement) {
  FairnessPolicy policy = flat_policy(2);
  policy.max_priority_modifier_bps = 1000;
  policy.subjects[0].priority_modifier_bps = 50000;
  EvidenceSnapshot evidence = make_evidence(10, 1);
  observe(evidence, 1, 1, 1050);
  observe(evidence, 2, 1, 1050);
  const FairnessDecision decision = evaluate_fresh(policy, evidence);
  FG_CHECK_EQ(find_state(decision, 1)->applied_modifier_bps, 1000);
  // Weights 1.1 to 1.0 over 2100 units.
  FG_CHECK_EQ(find_state(decision, 1)->entitlement_units, 1100u);
  FG_CHECK_EQ(find_state(decision, 2)->entitlement_units, 1000u);
}

FG_TEST(contract_engine, floors_that_are_not_enforced_leave_the_pure_weighted_share) {
  FairnessPolicy policy = flat_policy(2);
  policy.enforce_guarantee_floors = false;
  policy.subjects[0].guarantee_floor = 800;
  EvidenceSnapshot evidence = make_evidence(10, 1);
  observe(evidence, 1, 1, 500);
  observe(evidence, 2, 1, 500);
  const FairnessDecision decision = evaluate_fresh(policy, evidence);
  FG_CHECK_EQ(find_state(decision, 1)->entitlement_units, 500u);
  FG_CHECK_EQ(find_state(decision, 2)->entitlement_units, 500u);
  FG_CHECK_EQ(find_state(decision, 1)->guarantee_floor_units, 800u);
  FG_CHECK_EQ(decision.outcome, Outcome::Fair);
}

FG_TEST(contract_engine, a_plan_never_pushes_a_protected_group_below_its_floor) {
  FairnessPolicy policy = two_group_policy();
  policy.enforce_guarantee_floors = false;
  policy.groups[0].guarantee_floor = 900;
  policy.groups[0].protected_obligation = true;
  policy.groups[0].obligation_rank = 3;
  EvidenceSnapshot evidence = make_evidence(10, 1);
  observe(evidence, 1, 1, 500);
  observe(evidence, 2, 1, 500);
  observe(evidence, 3, 1, 0);
  observe(evidence, 4, 1, 0);
  const FairnessDecision decision = evaluate_fresh(policy, evidence);
  // The group was served 1000 units, so only 100 may leave it.
  FG_CHECK_EQ(decision.correction.reduce_units, 100u);
  FG_CHECK_EQ(decision.correction.augment_units, 100u);
  FG_CHECK_EQ(decision.correction.reducible_pool_units, 100u);
  FG_CHECK_EQ(decision.correction.withheld_units, 400u);
  FG_CHECK(decision.correction.protected_obligation_blocked);
  FG_CHECK(decision.groups[0].withheld_correction);
  FG_CHECK(!decision.groups[1].withheld_correction);
  FG_CHECK_EQ(find_state(decision, 3)->outcome, Outcome::BlockedByStrongerObligation);
  FG_CHECK_EQ(bound_for(decision, 1, CorrectionDirection::Reduce),
              CorrectionBound::ProtectedObligation);
}

FG_TEST(contract_engine, random_forests_keep_every_protected_group_floor) {
  Rng rng(0x141CULL);
  std::uint32_t limited = 0;
  std::uint32_t inside = 0;
  for (int iteration = 0; iteration < 3000; ++iteration) {
    FairnessPolicy policy = flat_policy(12);
    policy.enforce_guarantee_floors = false;
    policy.fair_band_units = rng.below(4);
    for (std::uint64_t g = 2; g <= 6; ++g) {
      policy.groups.push_back(make_group(g, rng.chance(70) ? 1 + rng.below(g - 1) : 0));
    }
    for (FairnessGroup& group : policy.groups) {
      group.share_weight = 1 + static_cast<std::uint32_t>(rng.below(4));
      group.protected_obligation = rng.chance(60);
      group.obligation_rank = group.protected_obligation ? 1u : 0u;
      group.guarantee_floor = group.protected_obligation ? rng.below(2500) : 0;
    }
    // Now and then the first group holds only other groups.
    const std::size_t first = rng.chance(30) ? 1 : 0;
    for (std::size_t s = 0; s < policy.subjects.size(); ++s) {
      policy.subjects[s].group = policy.groups[first + s % (policy.groups.size() - first)].id;
      policy.subjects[s].max_reduce_units = rng.below(1500);
      policy.subjects[s].max_augment_units = rng.below(1500);
    }
    policy.max_correction_units = rng.chance(30) ? rng.below(800) : 1ULL << 30;
    EvidenceSnapshot evidence = make_evidence(10, 1);
    for (std::uint64_t s = 1; s <= 12; ++s) {
      observe(evidence, s, 1, rng.chance(30) ? 0 : rng.below(1000));
    }
    const FairnessDecision decision = evaluate_fresh(policy, evidence);
    FG_CHECK_EQ(decision.correction.augment_units, decision.correction.reduce_units);

    // What every group gains and gives up, through all levels of the forest.
    std::vector<std::uint64_t> gained(policy.groups.size(), 0);
    std::vector<std::uint64_t> given(policy.groups.size(), 0);
    for (const SubjectFairnessState& state : decision.subjects) {
      FairnessGroupId cursor = state.group;
      while (cursor.valid()) {
        const std::size_t index = static_cast<std::size_t>(cursor.value() - 1);
        gained[index] += state.proposed_augment_units;
        given[index] += state.proposed_reduce_units;
        cursor = policy.groups[index].parent;
      }
    }
    for (std::size_t g = 0; g < policy.groups.size(); ++g) {
      const FairnessGroup& group = policy.groups[g];
      const std::uint64_t served = decision.groups[g].served_units;
      if (group.protected_obligation && given[g] > gained[g]) {
        FG_CHECK_MSG(served + gained[g] >= group.guarantee_floor + given[g],
                     "a protected group fell below its floor");
      }
      limited += decision.groups[g].withheld_correction ? 1u : 0u;
      // Members of a group at its floor may still help each other.
      if (group.protected_obligation && served <= group.guarantee_floor && given[g] > 0) {
        ++inside;
      }
    }
  }
  FG_CHECK(limited > 100u);
  FG_CHECK(inside > 100u);
}

FG_TEST(contract_engine, a_subject_is_never_augmented_and_reduced_in_one_plan) {
  // Subject 1 is owed 300 and was served 300 above its entitlement: it is paid.
  const FairnessPolicy policy = flat_policy(2);
  EvidenceSnapshot evidence = make_evidence(10, 1);
  observe(evidence, 1, 1, 800);
  observe(evidence, 2, 1, 200);
  const FairnessDecision decision =
      evaluate_on(policy, evidence, {carried(1, 300, 0), carried(2, 0, 300)});
  FG_CHECK_EQ(find_state(decision, 1)->cumulative_deficit_after, 0u);
  FG_CHECK_EQ(find_state(decision, 2)->cumulative_surplus_after, 0u);
  FG_CHECK_EQ(decision.intents.size(), 0u);
  FG_CHECK_EQ(decision.correction.demand_units, 0u);
  FG_CHECK_EQ(find_state(decision, 1)->outcome, Outcome::OverServed);
  FG_CHECK_EQ(find_state(decision, 2)->outcome, Outcome::UnderServed);
  FG_CHECK_EQ(find_state(decision, 2)->reason, ReasonCode::WeightedShareDeficit);
}

FG_TEST(contract_engine, demand_is_the_deficit_left_after_credit) {
  const FairnessPolicy policy = flat_policy(2);
  EvidenceSnapshot evidence = make_evidence(10, 1);
  observe(evidence, 1, 1, 0);
  observe(evidence, 2, 1, 1000);
  const FairnessDecision decision = evaluate_on(policy, evidence, {carried(1, 0, 400)});
  // 500 short, 400 of it covered by credit.
  FG_CHECK_EQ(find_state(decision, 1)->deficit_units, 500u);
  FG_CHECK_EQ(find_state(decision, 1)->cumulative_deficit_after, 100u);
  FG_CHECK_EQ(decision.correction.demand_units, 100u);
  FG_CHECK_EQ(find_state(decision, 1)->proposed_augment_units, 100u);
}

FG_TEST(contract_engine, a_missing_peer_does_not_make_a_subject_over_served) {
  const FairnessPolicy policy = flat_policy(3);
  EvidenceSnapshot evidence = make_evidence(10, 1);
  observe(evidence, 1, 1, 300);
  observe(evidence, 2, 1, 300);
  const FairnessDecision decision = evaluate_fresh(policy, evidence);
  FG_CHECK_EQ(find_state(decision, 1)->entitlement_units, 300u);
  FG_CHECK_EQ(find_state(decision, 1)->outcome, Outcome::Fair);
  FG_CHECK_EQ(find_state(decision, 2)->outcome, Outcome::Fair);
  FG_CHECK_EQ(find_state(decision, 3)->outcome, Outcome::Unknown);
  FG_CHECK_EQ(decision.outcome, Outcome::Unknown);
}

FG_TEST(contract_engine, a_group_without_evidence_holds_no_share_back) {
  const FairnessPolicy policy = two_group_policy();
  EvidenceSnapshot evidence = make_evidence(10, 1);
  observe(evidence, 1, 1, 600);
  observe(evidence, 2, 1, 400);
  const FairnessDecision decision = evaluate_fresh(policy, evidence);
  FG_CHECK_EQ(find_state(decision, 1)->entitlement_units, 500u);
  FG_CHECK_EQ(find_state(decision, 2)->entitlement_units, 500u);
  FG_CHECK_EQ(decision.groups[0].entitlement_units, 1000u);
  FG_CHECK_EQ(decision.groups[1].entitlement_units, 0u);
}

FG_TEST(contract_engine, an_incomplete_population_never_plans_anything) {
  const FairnessPolicy policy = flat_policy(3);
  EvidenceSnapshot evidence = make_evidence(10, 1);
  observe(evidence, 1, 1, 900);
  observe(evidence, 2, 1, 0);
  const FairnessDecision decision = evaluate_fresh(policy, evidence);
  FG_CHECK_EQ(decision.counts.unknown, 1u);
  FG_CHECK_EQ(decision.intents.size(), 0u);
  FG_CHECK_EQ(decision.correction.authorized_budget_units, 0u);
  FG_CHECK(decision.correction.authority_missing);
  FG_CHECK_EQ(find_state(decision, 2)->outcome, Outcome::UnderServed);
  FG_CHECK_EQ(find_state(decision, 2)->reason, ReasonCode::NoCorrectionAvailable);
}

FG_TEST(contract_engine, floors_that_exactly_fill_the_whole_are_not_overcommitted) {
  const std::vector<AllocationInput> children{{1, 1, 4, 0}, {2, 1, 3, 0}, {3, 1, 3, 0}};
  Result<AllocationResult> result = allocate_whole(children, 10);
  FG_CHECK_OK(result.status());
  FG_CHECK_EQ(result.value().allocations[0], 4u);
  FG_CHECK_EQ(result.value().allocations[1], 3u);
  FG_CHECK_EQ(result.value().allocations[2], 3u);
  FG_CHECK_EQ(result.value().overcommit_shortfall, 0u);
  FG_CHECK(!result.value().overcommit);
}

FG_TEST(contract_engine, a_tie_does_not_depend_on_the_order_of_the_policy) {
  // The two identities differ only in their highest bit.
  const std::uint64_t high = (std::uint64_t{1} << 63) | 5u;
  FairnessPolicy policy = flat_policy(2);
  policy.subjects[0].id = SubjectId::from_value(5);
  policy.subjects[1].id = SubjectId::from_value(high);
  EvidenceSnapshot evidence = make_evidence(10, 1);
  observe(evidence, 5, 1, 1);
  observe(evidence, high, 1, 0);
  const FairnessDecision first = evaluate_fresh(policy, evidence);
  std::swap(policy.subjects[0], policy.subjects[1]);
  const FairnessDecision second = evaluate_fresh(policy, evidence);
  FG_CHECK_EQ(find_state(first, 5)->entitlement_units, 1u);
  FG_CHECK_EQ(find_state(second, 5)->entitlement_units, 1u);
}

FG_TEST(contract_engine, a_window_at_the_floor_ends_the_below_floor_streak) {
  FairnessPolicy policy = flat_policy(1);
  policy.subjects[0].guarantee_floor = 100;
  policy.subjects[0].guarantee_starvation_windows = 3;
  EvidenceSnapshot evidence = make_evidence(10, 1);
  observe(evidence, 1, 1, 100, 0, 7);
  const FairnessDecision decision = evaluate_fresh(policy, evidence);
  FG_CHECK_EQ(find_state(decision, 1)->below_floor_streak, 0u);
  FG_CHECK_EQ(find_state(decision, 1)->outcome, Outcome::Fair);
}

FG_TEST(contract_engine, a_policy_bound_is_not_reported_as_a_stronger_obligation) {
  FairnessPolicy policy = flat_policy(2);
  policy.max_correction_units = 50;
  policy.subjects[0].guarantee_floor = 900;
  policy.subjects[0].obligation_rank = 9;
  policy.subjects[1].guarantee_floor = 700;
  policy.subjects[1].obligation_rank = 1;
  policy.subjects[1].protected_obligation = true;
  EvidenceSnapshot evidence = make_evidence(10, 1);
  observe(evidence, 1, 1, 0);
  observe(evidence, 2, 1, 1000);
  const FairnessDecision decision = evaluate_fresh(policy, evidence);
  // 300 units are reducible above the protected floor, the policy allows 50.
  FG_CHECK_EQ(decision.correction.reducible_pool_units, 300u);
  FG_CHECK_EQ(decision.correction.withheld_units, 600u);
  FG_CHECK_EQ(decision.correction.augment_units, 50u);
  FG_CHECK(!decision.correction.protected_obligation_blocked);
  FG_CHECK_EQ(find_state(decision, 1)->outcome, Outcome::CorrectionRequired);
  FG_CHECK_EQ(bound_for(decision, 1, CorrectionDirection::Augment),
              CorrectionBound::PolicyTotalBudget);
}

FG_TEST(contract_engine, every_intent_names_the_bound_that_limited_it) {
  EvidenceSnapshot evidence = make_evidence(10, 1);
  observe(evidence, 1, 1, 0);
  observe(evidence, 2, 1, 1000);

  FairnessPolicy policy = flat_policy(2);
  policy.subjects[0].max_augment_units = 5;
  FG_CHECK_EQ(bound_for(evaluate_fresh(policy, evidence), 1, CorrectionDirection::Augment),
              CorrectionBound::SubjectAugmentCap);

  policy = flat_policy(2);
  policy.subjects[1].max_reduce_units = 7;
  FG_CHECK_EQ(bound_for(evaluate_fresh(policy, evidence), 2, CorrectionDirection::Reduce),
              CorrectionBound::SubjectReduceCap);

  policy = flat_policy(2);
  policy.max_correction_units = 100;
  FG_CHECK_EQ(bound_for(evaluate_fresh(policy, evidence), 1, CorrectionDirection::Augment),
              CorrectionBound::PolicyTotalBudget);

  policy = flat_policy(2);
  policy.max_correction_bps = 1000;
  FG_CHECK_EQ(bound_for(evaluate_fresh(policy, evidence), 2, CorrectionDirection::Reduce),
              CorrectionBound::PolicyBasisPoints);
}

FG_TEST(contract_engine, a_deficit_without_any_supply_names_the_missing_supply) {
  FairnessPolicy policy = flat_policy(2);
  policy.subjects[0].max_augment_units = 100;
  policy.subjects[1].max_reduce_units = 0;
  EvidenceSnapshot evidence = make_evidence(10, 1);
  observe(evidence, 1, 1, 0);
  observe(evidence, 2, 1, 1000);
  const FairnessDecision decision = evaluate_fresh(policy, evidence);
  FG_CHECK_EQ(find_state(decision, 1)->proposed_augment_units, 0u);
  FG_CHECK_EQ(find_state(decision, 1)->reason, ReasonCode::NoCorrectionAvailable);

  policy.subjects[1].max_reduce_units = 1000;
  policy.max_correction_units = 0;
  const FairnessDecision bounded = evaluate_fresh(policy, evidence);
  FG_CHECK_EQ(find_state(bounded, 1)->reason, ReasonCode::PolicyBoundReached);
}

FG_TEST(contract_engine, a_suppressed_correction_is_counted) {
  FairnessPolicy policy = flat_policy(2);
  policy.cooldown_windows = 5;
  SubjectAccounting entry = carried(1, 0, 0);
  entry.last_correction_window = ServiceWindowId::from_value(499);
  entry.last_correction_generation = InterventionGeneration::from_value(1);
  EvidenceSnapshot evidence = make_evidence(500, 1);
  observe(evidence, 1, 1, 0);
  observe(evidence, 2, 1, 1000);
  const FairnessDecision decision = evaluate_on(policy, evidence, {entry});
  FG_CHECK_EQ(find_state(decision, 1)->reason, ReasonCode::CorrectiveCooldown);
  FG_CHECK_EQ(decision.correction.cooldown_suppressed, 1u);
  FG_CHECK(explain(decision).find("cooldown_suppressed=1") != std::string::npos);
}

FG_TEST(contract_engine, an_epoch_mismatch_aborts_when_the_caller_refuses_a_stale_result) {
  const FairnessPolicy policy = flat_policy(1);
  EvidenceSnapshot evidence = make_evidence(10, 1);
  observe(evidence, 1, 1, 100);
  EvaluationRequest request = make_request(policy, evidence);
  request.epoch = FabricEpoch::from_value(9);
  FG_CHECK_OK(run_engine(policy, evidence, request, evidence.window).status());
  request.allow_stale_result = false;
  FG_CHECK_EQ(run_engine(policy, evidence, request, evidence.window).code(),
              StatusCode::StaleEpoch);
}

FG_TEST(contract_engine, a_priority_mismatch_shows_what_the_evidence_reported) {
  FairnessPolicy policy = flat_policy(1);
  policy.subjects[0].priority.id = PriorityRef::from_value(9);
  policy.subjects[0].priority.generation = Generation<PriorityRefTag>::from_value(2);
  EvidenceSnapshot evidence = make_evidence(10, 1);
  observe(evidence, 1, 1, 100);
  evidence.observations[0].priority.id = PriorityRef::from_value(9);
  evidence.observations[0].priority.generation = Generation<PriorityRefTag>::from_value(1);
  const FairnessDecision decision = evaluate_fresh(policy, evidence);
  FG_CHECK_EQ(find_state(decision, 1)->reason, ReasonCode::PriorityReferenceMismatch);
  FG_CHECK_EQ(find_state(decision, 1)->observed_priority.id.value(), 9u);
  const std::string text = explain(decision);
  FG_CHECK(text.find(" priority_ref=9:2") != std::string::npos);
  FG_CHECK(text.find(" observed_priority_ref=9:1") != std::string::npos);
}

FG_TEST(contract_engine, a_cut_list_of_notes_is_marked_and_hides_no_condition) {
  FairnessPolicy policy = flat_policy(2);
  policy.subjects[0].guarantee_floor = 5000;
  EvidenceSnapshot evidence = make_evidence(10, 1);
  observe(evidence, 1, 1, 100);
  observe(evidence, 2, 1, 100);
  for (std::uint64_t i = 0; i < 100; ++i) {
    observe(evidence, 1000 + i, 1, 1);
  }
  const FairnessDecision decision = evaluate_fresh(policy, evidence);
  bool overcommit = false;
  for (const DiagnosticNote& note : decision.notes) {
    overcommit = overcommit || note.reason == ReasonCode::OvercommitDetected;
  }
  FG_CHECK(overcommit);
  FG_CHECK_EQ(decision.notes.size(), std::size_t{64});
  FG_CHECK(decision.notes.back().detail.find("38 more subjects") != std::string::npos);

  // The producer's order does not change what is reported.
  std::reverse(evidence.observations.begin(), evidence.observations.end());
  FG_CHECK_EQ(explain(evaluate_fresh(policy, evidence)), explain(decision));
}

FG_TEST(contract_engine, a_label_cannot_forge_a_line_of_the_explanation) {
  FairnessPolicy policy = flat_policy(1);
  policy.subjects[0].label = "tenant\nsubject id=2:1 outcome=FAIR";
  policy.groups[0].label = "group\r\noutcome STALE";
  EvidenceSnapshot evidence = make_evidence(10, 1);
  observe(evidence, 1, 1, 100);
  const std::string text = explain(evaluate_fresh(policy, evidence));
  FG_CHECK(text.find("\nsubject id=2:1") == std::string::npos);
  FG_CHECK(text.find("\noutcome STALE") == std::string::npos);
  FG_CHECK(text.find("label=tenant\\x0asubject id=2:1") != std::string::npos);
}

FG_TEST(contract_engine, a_decision_of_another_incarnation_is_not_authoritative) {
  const FairnessPolicy policy = flat_policy(1);
  EvidenceSnapshot evidence = make_evidence(10, 1);
  observe(evidence, 1, 1, 100);
  const EvaluationRequest request = make_request(policy, evidence);
  Result<std::unique_ptr<FairnessGovernor>> first = FairnessGovernor::open_in_memory(policy);
  Result<std::unique_ptr<FairnessGovernor>> second = FairnessGovernor::open_in_memory(policy);
  FG_CHECK_OK(first.status());
  FG_CHECK_OK(second.status());
  FG_CHECK_OK(first.value()->ingest_evidence(evidence).status());
  Result<FairnessDecision> decision = first.value()->evaluate(request);
  FG_CHECK_OK(decision.status());
  FG_CHECK(decision.value().is_authoritative_for(first.value()->live_authority(request)));
  FG_CHECK(!decision.value().is_authoritative_for(second.value()->live_authority(request)));
}

FG_TEST(contract_engine, the_digest_covers_everything_the_explanation_shows) {
  FairnessPolicy policy = flat_policy(2);
  policy.max_correction_units = 100;
  EvidenceSnapshot evidence = make_evidence(10, 1);
  observe(evidence, 1, 1, 0);
  observe(evidence, 2, 1, 1000);
  observe(evidence, 9, 1, 1);
  const FairnessDecision decision = evaluate_fresh(policy, evidence);
  const std::uint64_t digest = codec::decision_digest(decision);
  FG_CHECK_EQ(digest, decision.content_digest);

  FairnessDecision changed = decision;
  changed.counts.fair += 1;
  FG_CHECK(codec::decision_digest(changed) != digest);
  changed = decision;
  changed.correction.bounded_by_policy_total = false;
  FG_CHECK(codec::decision_digest(changed) != digest);
  changed = decision;
  changed.intents[0].subject_generation = SubjectGeneration::from_value(7);
  FG_CHECK(codec::decision_digest(changed) != digest);
  changed = decision;
  changed.subjects[0].guarantee_floor_units += 1;
  FG_CHECK(codec::decision_digest(changed) != digest);
  changed = decision;
  changed.notes.clear();
  FG_CHECK(codec::decision_digest(changed) != digest);
}
