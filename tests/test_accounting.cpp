// test_accounting.cpp
// Request accounting, batch reconciliation, shared cost, pricing, residency,
// reuse, speculation, retries and aggregates.
// Apache License 2.0. Copyright 2026 Summon Software Labs.
#include "framework.hpp"
#include "inference-ledger/batch.hpp"
#include "inference-ledger/identity.hpp"
#include "inference-ledger/persistence.hpp"
#include "inference-ledger/pricing.hpp"
#include "inference-ledger/query.hpp"
#include "inference-ledger/request_account.hpp"
#include "support.hpp"

#include <stdexcept>

using namespace iledger;
using namespace iledger::test;

namespace {
const LedgerId LID{0x494C4544474552ULL, 1};
const TenantId TEN{0x99, 1};
const WorkerId W{0xAA, 1};
const WorkerBootId BOOT{0xB007, 1};
const CoordinatorEpoch EP(1);
const AccountingGeneration AG(1);
const RequestId REQ{0x1234, 1};
const AttemptId ATT{0x2001, 1};
const RequestGeneration RG(1);
const AttemptGeneration ATG(1);
const DispatchId DISP{0x3001, 1};

LedgerEntry ev(const LedgerEntryId& id, EventKind k, ResourceKind rk, double v,
               Unit u, bool has_end, std::uint64_t s, std::uint64_t e,
               const RequestId& req = REQ, const AttemptId& at = ATT,
               const RequestGeneration& rg = RG, const AttemptGeneration& atg = ATG) {
  return make(id, req, at, k, rk, v, u, Provenance::Measured, has_end, s, e,
              LID, TEN, W, BOOT, EP, rg, atg, AG, DISP);
}
}  // namespace

TEST(accounting_reconcile_basic) {
  std::vector<LedgerEntry> es = {
    ev(LedgerEntryId{1,1}, EventKind::RequestStart, ResourceKind::Generic, 0, Unit::Count, false, 1000000000ULL, 0),
    ev(LedgerEntryId{2,1}, EventKind::Reserve, ResourceKind::Memory, 1, Unit::Count, false, 1100000000ULL, 0),
    ev(LedgerEntryId{3,1}, EventKind::KvAllocate, ResourceKind::Kv, 4096, Unit::Bytes, false, 1200000000ULL, 0),
    ev(LedgerEntryId{4,1}, EventKind::TransferH2D, ResourceKind::Transfer, 1024, Unit::Bytes, true, 1300000000ULL, 1350000000ULL),
    ev(LedgerEntryId{5,1}, EventKind::Prefill, ResourceKind::Compute, 0.5, Unit::Seconds, true, 1400000000ULL, 1900000000ULL),
    ev(LedgerEntryId{6,1}, EventKind::Decode, ResourceKind::Compute, 32, Unit::Count, true, 2000000000ULL, 2400000000ULL),
    ev(LedgerEntryId{7,1}, EventKind::ModelResidency, ResourceKind::Residency, 1048576, Unit::Bytes, true, 1400000000ULL, 2400000000ULL),
    ev(LedgerEntryId{8,1}, EventKind::TransferD2H, ResourceKind::Transfer, 256, Unit::Bytes, false, 2500000000ULL, 0),
    ev(LedgerEntryId{9,1}, EventKind::Release, ResourceKind::Memory, 1, Unit::Count, false, 2600000000ULL, 0),
    ev(LedgerEntryId{10,1}, EventKind::RequestEnd, ResourceKind::Generic, 0, Unit::Count, false, 2700000000ULL, 0),
  };
  RequestAccount acc = reconcile_request(es, REQ);
  CHECK(acc.completed);
  CHECK_NEAR(acc.wall_latency_s.value, 1.7, 1e-9);
  CHECK_NEAR(acc.prefill_s.value, 0.5, 1e-9);
  CHECK_NEAR(acc.decode_s.value, 0.4, 1e-9);
  CHECK_EQ(acc.generated_tokens, 32u);
  CHECK_NEAR(acc.kv_allocated.value, 4096.0, 1e-9);
  CHECK_NEAR(acc.kv_peak.value, 4096.0, 1e-9);
  CHECK_NEAR(acc.h2d_bytes.value, 1024.0, 1e-9);
  CHECK_NEAR(acc.d2h_bytes.value, 256.0, 1e-9);
  CHECK_EQ(acc.reservations_acquired, 1u);
  CHECK_EQ(acc.reservations_released, 1u);
  CHECK_NEAR(acc.model_byte_seconds.value, 1048576.0, 1e-3);  // 1s * 1MiB
  CHECK(acc.reconcile.ok);
}

TEST(accounting_reconcile_retry) {
  const AttemptId ATT2{0x2002, 1};
  const AttemptGeneration ATG2(2);
  std::vector<LedgerEntry> es = {
    ev(LedgerEntryId{1,1}, EventKind::RequestStart, ResourceKind::Generic, 0, Unit::Count, false, 1000000000ULL, 0, REQ, ATT, RG, ATG),
    ev(LedgerEntryId{2,1}, EventKind::Prefill, ResourceKind::Compute, 0.1, Unit::Seconds, true, 1100000000ULL, 1200000000ULL, REQ, ATT, RG, ATG),
    ev(LedgerEntryId{3,1}, EventKind::Failure, ResourceKind::Generic, 0, Unit::Count, false, 1300000000ULL, 0, REQ, ATT, RG, ATG),
    ev(LedgerEntryId{4,1}, EventKind::Retry, ResourceKind::Generic, 1, Unit::Count, false, 1400000000ULL, 0, REQ, ATT, RG, ATG),
    ev(LedgerEntryId{5,1}, EventKind::RequestStart, ResourceKind::Generic, 0, Unit::Count, false, 1500000000ULL, 0, REQ, ATT2, RG, ATG2),
    ev(LedgerEntryId{6,1}, EventKind::Prefill, ResourceKind::Compute, 0.1, Unit::Seconds, true, 1600000000ULL, 1700000000ULL, REQ, ATT2, RG, ATG2),
    ev(LedgerEntryId{7,1}, EventKind::Decode, ResourceKind::Compute, 16, Unit::Count, true, 1800000000ULL, 1900000000ULL, REQ, ATT2, RG, ATG2),
    ev(LedgerEntryId{8,1}, EventKind::RequestEnd, ResourceKind::Generic, 0, Unit::Count, false, 2000000000ULL, 0, REQ, ATT2, RG, ATG2),
  };
  RequestAccount acc = reconcile_request(es, REQ);
  CHECK(acc.completed);
  CHECK_EQ(acc.retries, 1u);
  CHECK_EQ(acc.attempt_count, 2u);
  CHECK_NEAR(acc.failed_attempt_work.value, 0.1, 1e-9);
  CHECK_NEAR(acc.execution_s.value, 0.2, 1e-9);
  CHECK_EQ(acc.generated_tokens, 16u);
}

TEST(accounting_reconcile_speculation) {
  std::vector<LedgerEntry> es = {
    ev(LedgerEntryId{1,1}, EventKind::RequestStart, ResourceKind::Generic, 0, Unit::Count, false, 1000000000ULL, 0),
    ev(LedgerEntryId{2,1}, EventKind::SpeculationProposed, ResourceKind::Compute, 12, Unit::Count, false, 1100000000ULL, 0),
    ev(LedgerEntryId{3,1}, EventKind::SpeculationAccepted, ResourceKind::Compute, 8, Unit::Count, false, 1200000000ULL, 0),
    ev(LedgerEntryId{4,1}, EventKind::SpeculationRejected, ResourceKind::Compute, 4, Unit::Count, true, 1300000000ULL, 1400000000ULL),
    ev(LedgerEntryId{5,1}, EventKind::Decode, ResourceKind::Compute, 24, Unit::Count, true, 1500000000ULL, 1700000000ULL),
    ev(LedgerEntryId{6,1}, EventKind::RequestEnd, ResourceKind::Generic, 0, Unit::Count, false, 1800000000ULL, 0),
  };
  RequestAccount acc = reconcile_request(es, REQ);
  CHECK_EQ(acc.spec_proposed, 12u);
  CHECK_EQ(acc.spec_accepted, 8u);
  CHECK_EQ(acc.spec_rejected, 4u);
  CHECK_EQ(acc.generated_tokens, 32u);  // 8 accepted spec + 24 decode
  CHECK_NEAR(acc.spec_wasted_work_s.value, 0.1, 1e-9);  // 100 ms rejected spec
}

TEST(accounting_reconcile_reuse) {
  std::vector<LedgerEntry> es = {
    ev(LedgerEntryId{1,1}, EventKind::RequestStart, ResourceKind::Generic, 0, Unit::Count, false, 1000000000ULL, 0),
    ev(LedgerEntryId{2,1}, EventKind::KvReuse, ResourceKind::Kv, 8192, Unit::Bytes, false, 1100000000ULL, 0),
    ev(LedgerEntryId{3,1}, EventKind::ReuseAvoided, ResourceKind::Compute, 0.2, Unit::Seconds, false, 1200000000ULL, 0),
    ev(LedgerEntryId{4,1}, EventKind::Decode, ResourceKind::Compute, 8, Unit::Count, true, 1300000000ULL, 1400000000ULL),
    ev(LedgerEntryId{5,1}, EventKind::RequestEnd, ResourceKind::Generic, 0, Unit::Count, false, 1500000000ULL, 0),
  };
  RequestAccount acc = reconcile_request(es, REQ);
  CHECK_NEAR(acc.kv_reuse.value, 8192.0, 1e-9);
  CHECK_NEAR(acc.reuse_avoided_work.value, 0.2, 1e-9);
  CHECK_NEAR(acc.reuse_credit(), 0.2, 1e-9);
}

TEST(batch_shared_equal_share) {
  std::vector<RequestId> members{RequestId{1,1}, RequestId{2,1}, RequestId{3,1}};
  SharedAllocation a = allocate_shared(100.0, members, {}, AttributionPolicy::EqualShare);
  CHECK(a.reconciles());
  for (const auto& m : a.members) CHECK_NEAR(m.share, 100.0 / 3.0, 1e-9);
}

TEST(batch_shared_proportional_tokens) {
  std::vector<RequestId> members{RequestId{1,1}, RequestId{2,1}, RequestId{3,1}};
  std::vector<RequestAccount> accounts(3);
  accounts[0].generated_tokens = 10; accounts[1].generated_tokens = 20; accounts[2].generated_tokens = 30;
  std::vector<double> w = member_weights_for_policy(accounts, AttributionPolicy::ProportionalTokens);
  SharedAllocation a = allocate_shared(60.0, members, w, AttributionPolicy::ProportionalTokens);
  CHECK(a.reconciles());
  CHECK_NEAR(a.members[0].share, 10.0, 1e-9);
  CHECK_NEAR(a.members[1].share, 20.0, 1e-9);
  CHECK_NEAR(a.members[2].share, 30.0, 1e-9);
}

TEST(batch_shared_proportional_bytes) {
  std::vector<RequestId> members{RequestId{1,1}, RequestId{2,1}};
  std::vector<RequestAccount> accounts(2);
  accounts[0].kv_allocated.value = 100; accounts[1].kv_allocated.value = 300;
  std::vector<double> w = member_weights_for_policy(accounts, AttributionPolicy::ProportionalBytes);
  SharedAllocation a = allocate_shared(400.0, members, w, AttributionPolicy::ProportionalBytes);
  CHECK_NEAR(a.members[0].share, 100.0, 1e-9);
  CHECK_NEAR(a.members[1].share, 300.0, 1e-9);
  CHECK(a.reconciles());
}

TEST(batch_shared_direct_ownership) {
  std::vector<RequestId> members{RequestId{1,1}, RequestId{2,1}};
  SharedAllocation a = allocate_shared(50.0, members, {}, AttributionPolicy::DirectOwnership, RequestId{2,1});
  CHECK_NEAR(a.members[0].share, 0.0, 1e-9);
  CHECK_NEAR(a.members[1].share, 50.0, 1e-9);
  CHECK(a.reconciles());
}

TEST(batch_reconcile_exact_no_drift) {
  for (int trial = 0; trial < 50; ++trial) {
    std::vector<RequestId> members;
    std::vector<double> w;
    for (int i = 0; i < 8; ++i) {
      members.push_back(RequestId{static_cast<std::uint64_t>(i), 1});
      w.push_back(static_cast<double>((i + 1) * 3));
    }
    const double total = 1234.5678;
    SharedAllocation a = allocate_shared(total, members, w, AttributionPolicy::Weighted);
    CHECK(a.reconciles());
  }
}

TEST(pricing_recompute_two_policies) {
  std::vector<LedgerEntry> es = {
    ev(LedgerEntryId{1,1}, EventKind::RequestStart, ResourceKind::Generic, 0, Unit::Count, false, 1000000000ULL, 0),
    ev(LedgerEntryId{2,1}, EventKind::Prefill, ResourceKind::Compute, 0.5, Unit::Seconds, true, 1400000000ULL, 1900000000ULL),
    ev(LedgerEntryId{3,1}, EventKind::Decode, ResourceKind::Compute, 32, Unit::Count, true, 2000000000ULL, 2400000000ULL),
    ev(LedgerEntryId{4,1}, EventKind::TransferH2D, ResourceKind::Transfer, 1024*1024, Unit::Bytes, false, 1300000000ULL, 0),
    ev(LedgerEntryId{5,1}, EventKind::RequestEnd, ResourceKind::Generic, 0, Unit::Count, false, 2500000000ULL, 0),
  };
  RequestAccount acc = reconcile_request(es, REQ);
  const double gpu_before = acc.gpu_active_s.value;

  PricingPolicy p1;
  p1.id = PricingPolicyId{1,1}; p1.generation = 1; p1.currency = "usd"; p1.name = "p1";
  p1.rates.gpu_per_second = 2.0; p1.rates.transfer_per_gib = 0.5;
  PricingPolicy p2 = p1; p2.id = PricingPolicyId{2,2}; p2.generation = 2;
  p2.rates.gpu_per_second = 4.0; p2.rates.transfer_per_gib = 1.5;

  CostResult c1 = apply_pricing(acc, p1);
  CostResult c2 = apply_pricing(acc, p2);
  CHECK(c1.reconciles());
  CHECK(c2.reconciles());
  CHECK_NEAR(c2.compute_cost, c1.compute_cost * 2.0, 1e-9);
  CHECK_NEAR(c2.transfer_cost, c1.transfer_cost * 3.0, 1e-9);
  CHECK_NEAR(acc.gpu_active_s.value, gpu_before, 1e-12);
  CHECK_EQ(c1.currency, "usd");
}

TEST(pricing_deterministic) {
  std::vector<LedgerEntry> es = {
    ev(LedgerEntryId{1,1}, EventKind::RequestStart, ResourceKind::Generic, 0, Unit::Count, false, 1000000000ULL, 0),
    ev(LedgerEntryId{2,1}, EventKind::Decode, ResourceKind::Compute, 8, Unit::Count, true, 1400000000ULL, 1600000000ULL),
    ev(LedgerEntryId{3,1}, EventKind::RequestEnd, ResourceKind::Generic, 0, Unit::Count, false, 1700000000ULL, 0),
  };
  RequestAccount acc = reconcile_request(es, REQ);
  PricingPolicy p;
  p.id = PricingPolicyId{1,1}; p.generation = 1; p.currency = "usd"; p.rates.gpu_per_second = 3.0;
  CostResult a = apply_pricing(acc, p);
  CostResult b = apply_pricing(acc, p);
  CHECK_NEAR(a.total(), b.total(), 1e-12);
  CHECK(a.reconciles() && b.reconciles());
  CHECK_NEAR(a.energy_kwh, 0.0, 1e-12);
}

TEST(accounting_aggregates) {
  std::vector<LedgerEntry> es1 = {
    ev(LedgerEntryId{1,1}, EventKind::RequestStart, ResourceKind::Generic, 0, Unit::Count, false, 1000000000ULL, 0),
    ev(LedgerEntryId{2,1}, EventKind::Decode, ResourceKind::Compute, 10, Unit::Count, true, 1400000000ULL, 1600000000ULL),
    ev(LedgerEntryId{3,1}, EventKind::RequestEnd, ResourceKind::Generic, 0, Unit::Count, false, 1700000000ULL, 0),
  };
  std::vector<LedgerEntry> es2 = es1;
  for (auto& e : es2) e.request = RequestId{0x999,1};
  RequestAccount a1 = reconcile_request(es1, REQ);
  RequestAccount a2 = reconcile_request(es2, RequestId{0x999,1});
  std::vector<RequestAccount> all{a1, a2};
  Aggregate agg = aggregate_accounts(all);
  CHECK(agg.requests == 2u);
  CHECK_NEAR(agg.total_tokens, 20.0, 1e-9);
  CHECK_NEAR(agg.gpu_seconds_per_request, a1.gpu_active_s.value, 1e-9);
}

namespace {
constexpr std::uint64_t kMs = 1000000ULL;
int next_id = 1000;

// An event of attempt n at [s, e] milliseconds; e == 0 means no interval.
LedgerEntry at(int attempt, EventKind k, ResourceKind rk, double v, Unit u, std::uint64_t s,
               std::uint64_t e = 0) {
  return ev(LedgerEntryId{static_cast<std::uint64_t>(++next_id), 7}, k, rk, v, u, e != 0, s * kMs, e * kMs,
            REQ, AttemptId{0x2000 + static_cast<std::uint64_t>(attempt), 1}, RG,
            AttemptGeneration(static_cast<std::uint64_t>(attempt)));
}
LedgerEntry start(int a, std::uint64_t s) { return at(a, EventKind::RequestStart, ResourceKind::Generic, 0, Unit::Count, s); }
LedgerEntry finish(int a, std::uint64_t s) { return at(a, EventKind::RequestEnd, ResourceKind::Generic, 0, Unit::Count, s); }
LedgerEntry gpu(int a, std::uint64_t s, std::uint64_t e) {
  return at(a, EventKind::GpuExecution, ResourceKind::Compute, static_cast<double>(e - s) / 1000.0, Unit::Seconds, s, e);
}
}  // namespace

// A GPU interval and the prefill and decode inside it were added up, so the
// same device time was counted (and billed) twice.
TEST(regression_overlapping_events_count_time_once) {
  const RequestAccount a = reconcile_request({start(1, 1000), gpu(1, 1400, 2400),
      at(1, EventKind::Prefill, ResourceKind::Compute, 0.5, Unit::Seconds, 1400, 1900),
      at(1, EventKind::Decode, ResourceKind::Compute, 32, Unit::Count, 2000, 2400), finish(1, 2500)}, REQ);
  CHECK_NEAR(a.gpu_active_s.value, 1.0, 1e-9);
  CHECK_NEAR(a.execution_s.value, 1.0, 1e-9);
  CHECK_NEAR(a.prefill_s.value, 0.5, 1e-9);
  CHECK_NEAR(a.decode_s.value, 0.4, 1e-9);
  // Two devices are busy independently.
  LedgerEntry other = gpu(1, 1400, 2400);
  other.device = DeviceId{0x6001, 2};
  CHECK_NEAR(reconcile_request({start(1, 1000), gpu(1, 1400, 2400), other, finish(1, 2500)}, REQ).gpu_active_s.value, 2.0, 1e-9);
}

// The seconds an event states were ignored unless it also had an interval.
TEST(regression_execution_without_interval_uses_stated_seconds) {
  const RequestAccount a = reconcile_request({start(1, 1000),
      at(1, EventKind::Prefill, ResourceKind::Compute, 0.5, Unit::Seconds, 1400), finish(1, 2500)}, REQ);
  CHECK_NEAR(a.prefill_s.value, 0.5, 1e-9);
  CHECK_NEAR(a.gpu_active_s.value, 0.5, 1e-9);
}

// The work of an attempt whose worker was lost (it reports no failure) was in
// no bucket at all: consumed, but neither useful nor wasted.
TEST(regression_lost_attempt_work_is_waste) {
  const RequestAccount a = reconcile_request({start(1, 1000), gpu(1, 1100, 1200), start(2, 1500),
      gpu(2, 1600, 1800), finish(2, 2000)}, REQ);
  CHECK_NEAR(a.execution_s.value, 0.2, 1e-9);
  CHECK_NEAR(a.failed_attempt_work.value, 0.1, 1e-9);
}

// A request without a final event was reported as failed, with no work.
TEST(regression_running_request_is_not_failed) {
  const RequestAccount a = reconcile_request({start(1, 1000), gpu(1, 1100, 1200)}, REQ);
  CHECK(!a.completed && !a.failed && !a.cancelled);
  CHECK_EQ(a.terminal_outcome, "incomplete");
  CHECK_NEAR(a.execution_s.value, 0.1, 1e-9);
  CHECK_NEAR(a.failed_attempt_work.value, 0.0, 1e-9);
}

// Every attempt's start moved the request's start, so a retried request lost
// the time its first attempts had taken.
TEST(regression_wall_latency_covers_every_attempt) {
  const RequestAccount a = reconcile_request({start(1, 1000), gpu(1, 1100, 1200),
      at(1, EventKind::Failure, ResourceKind::Generic, 0, Unit::Count, 1300), start(2, 1500), finish(2, 2000)}, REQ);
  CHECK_NEAR(a.wall_latency_s.value, 1.0, 1e-9);
}

// The work of an attempt that was cancelled and then failed was counted twice.
TEST(regression_failed_and_cancelled_attempt_counted_once) {
  const RequestAccount a = reconcile_request({start(1, 1000), gpu(1, 1100, 1200),
      at(1, EventKind::Cancellation, ResourceKind::Generic, 0, Unit::Count, 1300),
      at(1, EventKind::Failure, ResourceKind::Generic, 0, Unit::Count, 1310), start(2, 1500), finish(2, 2000)}, REQ);
  CHECK_NEAR(a.failed_attempt_work.value + a.cancelled_work.value, 0.1, 1e-9);
}

// Values nobody measured were reported as a derived zero.
TEST(regression_missing_measurements_stay_missing) {
  const RequestAccount a = reconcile_request({start(1, 1000), finish(1, 2000)}, REQ);
  for (const Quantity* q : {&a.gpu_active_s, &a.cpu_active_s, &a.kv_allocated, &a.kv_peak, &a.h2d_bytes,
                            &a.model_byte_seconds, &a.reused_work, &a.queue_time_s}) {
    CHECK(q->provenance == Provenance::Unavailable);
  }
  CHECK(a.wall_latency_s.provenance == Provenance::Derived);
  // A value that is itself marked unavailable is not evidence.
  LedgerEntry kv = at(1, EventKind::KvAllocate, ResourceKind::Kv, 4096, Unit::Bytes, 1100);
  kv.quantity.provenance = Provenance::Unavailable;
  CHECK_NEAR(reconcile_request({start(1, 1000), kv, finish(1, 2000)}, REQ).kv_allocated.value, 0.0, 1e-9);
}

// An estimate became a derived value once it was in an account.
TEST(regression_estimate_stays_an_estimate) {
  LedgerEntry avoided = at(1, EventKind::ReuseAvoided, ResourceKind::Compute, 0.2, Unit::Seconds, 1100);
  avoided.quantity.provenance = Provenance::Estimated;
  const RequestAccount a = reconcile_request({start(1, 1000), avoided, finish(1, 2000)}, REQ);
  CHECK(a.reuse_avoided_work.provenance == Provenance::Estimated);
  CHECK_NEAR(a.reuse_avoided_work.value, 0.2, 1e-9);
}

// Values were added up whatever their unit was: 512 avoided tokens became 512
// seconds of GPU credit, and nanoseconds became seconds.
TEST(regression_units_are_not_mixed) {
  const RequestAccount a = reconcile_request({start(1, 1000),
      at(1, EventKind::ReuseAvoided, ResourceKind::Compute, 2e8, Unit::Nanoseconds, 1100),
      at(1, EventKind::ReuseAvoided, ResourceKind::Compute, 512, Unit::Count, 1100),
      at(1, EventKind::KvAllocate, ResourceKind::Kv, 3, Unit::Count, 1100),
      at(1, EventKind::KvAllocate, ResourceKind::Kv, 4096, Unit::Bytes, 1100), finish(1, 2000)}, REQ);
  CHECK_NEAR(a.reuse_avoided_work.value, 0.2, 1e-9);
  CHECK_NEAR(a.kv_allocated.value, 4096.0, 1e-9);
  CHECK(!a.reconcile.ok);  // two values were left out
}

// Entries of another request, and entries given twice, were counted.
TEST(regression_foreign_and_repeated_entries_are_left_out) {
  LedgerEntry foreign = gpu(1, 1100, 1900);
  foreign.request = RequestId{0x999, 1};
  const LedgerEntry work = gpu(1, 1100, 1200);
  const LedgerEntry kv = at(1, EventKind::KvAllocate, ResourceKind::Kv, 4096, Unit::Bytes, 1100);
  const RequestAccount a = reconcile_request({start(1, 1000), foreign, work, kv, kv, finish(1, 2000)}, REQ);
  CHECK_NEAR(a.gpu_active_s.value, 0.1, 1e-9);
  CHECK_NEAR(a.kv_allocated.value, 4096.0, 1e-9);
  CHECK_EQ(a.reconcile.duplicate_ignored, 1u);
}

// The peak followed the order of arrival instead of time, and the allocation
// peak was the larger of KV and tensors although both are live together.
TEST(regression_peak_follows_time_and_adds_kv_and_tensors) {
  const RequestAccount a = reconcile_request({start(1, 1000),
      at(1, EventKind::KvAllocate, ResourceKind::Kv, 100, Unit::Bytes, 1100),
      at(1, EventKind::KvAllocate, ResourceKind::Kv, 100, Unit::Bytes, 1300),
      at(1, EventKind::KvRelease, ResourceKind::Kv, 100, Unit::Bytes, 1200),
      at(1, EventKind::TensorAllocate, ResourceKind::Tensor, 50, Unit::Bytes, 1150), finish(1, 2000)}, REQ);
  CHECK_NEAR(a.kv_peak.value, 100.0, 1e-9);
  CHECK_NEAR(a.tensor_peak.value, 50.0, 1e-9);
  CHECK_NEAR(a.allocation_peak.value, 150.0, 1e-9);
}

// Residency reported directly in byte-seconds was multiplied by its duration.
TEST(regression_residency_in_byte_seconds) {
  const RequestAccount a = reconcile_request({start(1, 1000),
      at(1, EventKind::ModelResidency, ResourceKind::Residency, 4096, Unit::ByteSeconds, 1000, 3000), finish(1, 3000)}, REQ);
  CHECK_NEAR(a.model_byte_seconds.value, 4096.0, 1e-9);
}

// Requests that belong to no batch were members of every batch.
TEST(regression_batch_has_only_its_members) {
  const BatchId b{0xB, 1};
  LedgerEntry in = gpu(1, 1100, 1200);
  in.metadata["batch"] = b.to_string();
  LedgerEntry outside = gpu(1, 1100, 1900);
  outside.request = RequestId{0x999, 1};
  const BatchAccount ba = reconcile_batch({start(1, 1000), in, finish(1, 2000), outside}, b);
  CHECK_EQ(ba.members.size(), 1u);
  CHECK_NEAR(ba.total_gpu_s, 0.1, 1e-9);
  CHECK(!ba.partial_completion);
}

// Without usable weights the cost was silently split into equal shares, a
// negative weight gave negative shares, and an owner that is no member got
// the cost of nobody: the total was not accounted for.
TEST(regression_shared_cost_is_never_split_by_another_policy) {
  const std::vector<RequestId> m{RequestId{1, 1}, RequestId{2, 1}};
  for (const std::vector<double>& w : {std::vector<double>{}, {0.0, 0.0}, {-1.0, 3.0}}) {
    const SharedAllocation a = allocate_shared(60.0, m, w, AttributionPolicy::ProportionalTokens);
    CHECK_NEAR(a.member_sum(), 0.0, 1e-9);
    CHECK_NEAR(a.unallocated_overhead, 60.0, 1e-9);
    CHECK(a.reconciles());
  }
  const SharedAllocation owner = allocate_shared(60.0, m, {}, AttributionPolicy::DirectOwnership, RequestId{3, 1});
  CHECK_NEAR(owner.unallocated_overhead, 60.0, 1e-9);
  CHECK(allocate_shared(60.0, {}, {}, AttributionPolicy::EqualShare).reconciles());
}

// CPU seconds were billed at the GPU rate and again at the CPU rate.
TEST(regression_cpu_time_is_billed_once_at_its_rate) {
  const RequestAccount a = reconcile_request({start(1, 1000),
      at(1, EventKind::CpuExecution, ResourceKind::Compute, 0.1, Unit::Seconds, 1100, 1200),
      at(1, EventKind::Failure, ResourceKind::Generic, 0, Unit::Count, 1300), start(2, 1400),
      at(2, EventKind::CpuExecution, ResourceKind::Compute, 0.5, Unit::Seconds, 1500, 2000), finish(2, 2100)}, REQ);
  PricingPolicy p;
  p.rates.gpu_per_second = 100.0;
  p.rates.cpu_per_second = 2.0;
  const CostResult c = apply_pricing(a, p);
  CHECK_NEAR(c.total(), 1.2, 1e-9);
  CHECK(c.reconciles());
}

// Adding a policy replaced the stored one with the same id, so the rates a
// past cost was computed with were gone.
TEST(regression_stored_policy_generations_are_immutable) {
  PricingPolicyStore s;
  PricingPolicy p;
  p.id = PricingPolicyId{1, 1};
  p.generation = 1;
  p.rates.gpu_per_second = 2.0;
  s.add(p);
  p.generation = 2;
  p.rates.gpu_per_second = 4.0;
  s.add(p);
  CHECK_EQ(s.all().size(), 2u);
  CHECK_NEAR(s.find(p.id)->rates.gpu_per_second, 4.0, 1e-12);
  p.rates.gpu_per_second = 5.0;
  CHECK_THROWS(s.add(p));
  CHECK_NEAR(s.find(p.id)->rates.gpu_per_second, 4.0, 1e-12);
}

// Aggregates had no costs to add up: cost per token and per request were 0.
TEST(regression_aggregate_costs) {
  const RequestAccount a = reconcile_request({start(1, 1000),
      at(1, EventKind::Decode, ResourceKind::Compute, 10, Unit::Count, 1100, 1600), finish(1, 2000)}, REQ);
  PricingPolicy p;
  p.rates.gpu_per_second = 2.0;
  const CostResult c = apply_pricing(a, p);
  const Aggregate g = aggregate_accounts({a, a}, {c, c});
  CHECK_NEAR(g.total_cost, 2.0, 1e-9);
  CHECK_NEAR(g.cost_per_request, 1.0, 1e-9);
  CHECK_NEAR(g.cost_per_token, 0.1, 1e-9);
}

// The pricing-policy filter was ignored, and groups came in id order instead
// of first-seen order.
TEST(regression_query_filter_and_group_order) {
  LedgerEntry priced = gpu(1, 1100, 1200);
  priced.has_pricing_policy = true;
  priced.pricing_policy = PricingPolicyId{5, 5};
  LedgerEntry first = gpu(1, 1000, 1100);
  first.request = RequestId{0xFFFF, 1};
  const std::vector<LedgerEntry> es{first, priced};
  LedgerQuery q;
  q.pricing_policy = PricingPolicyId{5, 5};
  CHECK_EQ(query_ledger(es, q).size(), 1u);
  CHECK(group_by_request(es).front().first == first.request);
}

// Different events got the same derived id, and the ledger then rejected the
// second one: equal work on two devices, or in two units.
TEST(regression_derived_ids_tell_events_apart) {
  const LedgerEntry a = gpu(1, 1100, 1200);
  LedgerEntry device = a, unit = a, attempt = a;
  device.device = DeviceId{0x6001, 2};
  unit.quantity.unit = Unit::Count;
  attempt.attempt = attempt.authority.attempt = AttemptId{a.attempt.lo(), a.attempt.hi()};
  CHECK(derive_entry_id(a) == derive_entry_id(LedgerEntry(a)));
  CHECK(derive_entry_id(a) != derive_entry_id(device));
  CHECK(derive_entry_id(a) != derive_entry_id(unit));
  CHECK(derive_entry_id(a) != derive_entry_id(attempt));
}
