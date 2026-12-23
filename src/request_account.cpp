#include "inference-ledger/request_account.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <utility>

namespace iledger {

namespace {

constexpr double kNsPerSecond = 1000000000.0;

double sec(std::uint64_t ns) {
  return static_cast<double>(ns) / kNsPerSecond;
}

std::uint64_t to_count(double v) {
  if (!(v > 0.0)) return 0;
  const double r = std::round(v);
  return r >= 18446744073709551615.0 ? std::numeric_limits<std::uint64_t>::max()
                                     : static_cast<std::uint64_t>(r);
}

bool available(const LedgerEntry& e) {
  return e.quantity.provenance != Provenance::Unavailable;
}

// The seconds an entry's quantity states, if it states a time.
std::optional<double> stated_seconds(const LedgerEntry& e) {
  if (!available(e)) return std::nullopt;
  if (e.quantity.unit == Unit::Seconds) return e.quantity.value;
  if (e.quantity.unit == Unit::Nanoseconds) return e.quantity.value / kNsPerSecond;
  return std::nullopt;
}

// An entry's duration: its interval, or the time its quantity states.
std::optional<double> duration(const LedgerEntry& e) {
  if (e.has_end) return sec(e.duration_ns());
  return stated_seconds(e);
}

// One account value. Without any evidence it is unavailable, not zero, and
// evidence that was estimated or reconstructed stays marked as such.
struct Sum {
  double value = 0.0;
  bool any = false;
  Provenance provenance = Provenance::Derived;
  void add(double v, Provenance p) {
    value += v;
    any = true;
    if (p == Provenance::Estimated) provenance = p;
    else if (p == Provenance::Reconstructed && provenance == Provenance::Derived) provenance = p;
  }
  void add(const std::optional<double>& v, Provenance p) {
    if (v) add(*v, p);
  }
  void into(Quantity& q) const {
    q.value = value;
    q.provenance = any ? provenance : Provenance::Unavailable;
  }
};

// Active time per device. Time that several entries cover (an execution
// interval around its prefill and decode, two entries about one decode) is
// counted once.
struct Busy {
  std::map<DeviceId, std::vector<std::pair<std::uint64_t, std::uint64_t>>> spans;
  double without_interval = 0.0;
  bool any = false;

  void add(const LedgerEntry& e) {
    if (e.has_end) {
      any = true;
      if (e.end_ts_ns > e.start_ts_ns) spans[e.device].emplace_back(e.start_ts_ns, e.end_ts_ns);
    } else if (const auto s = stated_seconds(e)) {
      any = true;
      without_interval += *s;
    }
  }
  double seconds() const {
    std::uint64_t ns = 0;
    for (auto [device, v] : spans) {
      std::sort(v.begin(), v.end());
      std::uint64_t covered = 0;
      for (const auto& [s, e] : v) {
        const std::uint64_t from = std::max(s, covered);
        if (e > from) ns += e - from;
        covered = std::max(covered, e);
      }
    }
    return sec(ns) + without_interval;
  }
};

struct AttemptAttr {
  bool completed = false, failed = false, cancelled = false;
  std::uint64_t terminal_ns = 0;
  AttemptGeneration generation{};
  std::size_t first_entry = 0;
  Busy prefill, decode, gpu, cpu;
  double spec_rej_s = 0.0;
  std::uint64_t gen_tokens = 0;

  bool open() const { return !completed && !failed && !cancelled; }
  double exec_s() const { return gpu.seconds() + cpu.seconds(); }
};

}  // namespace

void RequestAccount::set_units() {
  wall_latency_s.unit = Unit::Seconds;
  queue_time_s.unit = Unit::Seconds;
  execution_s.unit = Unit::Seconds;
  prefill_s.unit = Unit::Seconds;
  decode_s.unit = Unit::Seconds;
  gpu_active_s.unit = Unit::Seconds;
  cpu_active_s.unit = Unit::Seconds;
  batch_wait_s.unit = Unit::Seconds;
  h2d_bytes.unit = Unit::Bytes;
  d2h_bytes.unit = Unit::Bytes;
  inter_node_bytes.unit = Unit::Bytes;
  transfer_duration_s.unit = Unit::Seconds;
  kv_allocated.unit = Unit::Bytes;
  kv_peak.unit = Unit::Bytes;
  kv_reuse.unit = Unit::Bytes;
  tensor_allocated.unit = Unit::Bytes;
  tensor_peak.unit = Unit::Bytes;
  tensor_reuse.unit = Unit::Bytes;
  model_byte_seconds.unit = Unit::ByteSeconds;
  adapter_byte_seconds.unit = Unit::ByteSeconds;
  tensor_byte_seconds.unit = Unit::ByteSeconds;
  allocation_peak.unit = Unit::Bytes;
  failed_attempt_work.unit = Unit::Seconds;
  cancelled_work.unit = Unit::Seconds;
  failed_cpu_work.unit = Unit::Seconds;
  cancelled_cpu_work.unit = Unit::Seconds;
  recomputed_work.unit = Unit::Seconds;
  reuse_avoided_work.unit = Unit::Seconds;
  reused_work.unit = Unit::Seconds;
  spec_wasted_work_s.unit = Unit::Seconds;
  energy_joules.unit = Unit::EnergyJoule;
}

double RequestAccount::cost_per_token() const {
  // The physical account carries no monetary cost; cost is produced by the
  // pricing layer. This returns 0.0 to keep the physical account honest.
  return 0.0;
}

RequestAccount reconcile_request(const std::vector<LedgerEntry>& entries,
                                 const RequestId& request) {
  RequestAccount acc;
  acc.request = request;
  acc.set_units();

  std::map<AttemptId, AttemptAttr> attempts;
  std::set<LedgerEntryId> seen;
  std::vector<std::string> problems;
  std::size_t used = 0, foreign = 0, unusable = 0;

  bool has_start = false;
  std::uint64_t start_ns = 0;
  Sum queue, batch, h2d, d2h, node, trans_dur;
  Sum kv_alloc, kv_reuse, t_alloc, t_reuse;
  Sum model_bs, adapter_bs, recompute, reuse_avoid, energy;
  std::uint64_t res_acq = 0, res_rel = 0;
  std::uint64_t spec_prop = 0, spec_acc = 0, spec_rej = 0;
  std::uint64_t retries = 0;
  std::uint64_t k_hits = 0, k_misses = 0, g_hits = 0, g_misses = 0;
  std::uint64_t c_reads = 0, c_writes = 0;
  bool any_spec_time = false;

  // Allocations and releases in time order, for the peaks.
  struct Step {
    std::uint64_t ts;
    bool tensor;
    double delta;
  };
  std::vector<Step> steps;

  for (const auto& e : entries) {
    if (e.request != request) {
      ++foreign;
      continue;
    }
    if (!seen.insert(e.id).second) {
      ++acc.reconcile.duplicate_ignored;
      continue;
    }
    if (used++ == 0) {
      acc.tenant = e.tenant;
      acc.workload = e.workload;
      acc.model = e.model;
      acc.model_revision = e.model_revision;
    }
    const double val = e.quantity.value;
    const Unit u = e.quantity.unit;
    const Provenance prov = e.quantity.provenance;
    const auto d = duration(e);

    // A value in a unit the account value does not have is not converted by
    // guessing: it is left out and reported.
    auto bytes = [&]() -> std::optional<double> {
      if (!available(e)) return std::nullopt;
      if (u == Unit::Bytes) return val;
      ++unusable;
      return std::nullopt;
    };
    auto count = [&]() -> std::uint64_t {
      if (!available(e)) return 0;
      if (u == Unit::Count) return to_count(val);
      ++unusable;
      return 0;
    };
    auto byte_seconds = [&]() -> std::optional<double> {
      if (available(e) && u == Unit::ByteSeconds) return val;
      const auto b = bytes();
      if (!b || !d) return std::nullopt;
      return *b * *d;
    };

    const auto [slot, fresh] = attempts.try_emplace(e.attempt);
    AttemptAttr& att = slot->second;
    if (fresh) att.first_entry = used;
    att.generation = std::max(att.generation, e.authority.attempt_generation);

    switch (e.event_kind) {
      case EventKind::RequestStart: {
        // The request begins with its first attempt.
        const std::uint64_t ts = e.has_end ? e.end_ts_ns : e.start_ts_ns;
        start_ns = has_start ? std::min(start_ns, ts) : ts;
        has_start = true;
        break;
      }
      case EventKind::RequestEnd:
        att.completed = true;
        att.terminal_ns = std::max(att.terminal_ns, e.start_ts_ns);
        break;
      case EventKind::Queue:
        queue.add(d, prov);
        break;
      case EventKind::BatchWait:
        batch.add(d, prov);
        break;
      case EventKind::Prefill:
        att.prefill.add(e);
        att.gpu.add(e);
        break;
      case EventKind::Decode:
        att.decode.add(e);
        att.gpu.add(e);
        if (u == Unit::Count) att.gen_tokens += count();
        break;
      case EventKind::GpuExecution:
        att.gpu.add(e);
        break;
      case EventKind::CpuExecution:
        att.cpu.add(e);
        break;
      case EventKind::SpeculationProposed:
        spec_prop += count();
        break;
      case EventKind::SpeculationAccepted: {
        const std::uint64_t n = count();
        spec_acc += n;
        att.gen_tokens += n;
        break;
      }
      case EventKind::SpeculationRejected:
        if (u == Unit::Count) spec_rej += count();
        if (d) {
          att.spec_rej_s += *d;
          any_spec_time = true;
        }
        break;
      case EventKind::KvAllocate:
        if (const auto b = bytes()) {
          kv_alloc.add(*b, prov);
          steps.push_back({e.start_ts_ns, false, *b});
        }
        break;
      case EventKind::KvRelease:
        if (const auto b = bytes()) steps.push_back({e.start_ts_ns, false, -*b});
        break;
      case EventKind::KvReuse:
        kv_reuse.add(bytes(), prov);
        break;
      case EventKind::TensorAllocate:
        if (const auto b = bytes()) {
          t_alloc.add(*b, prov);
          steps.push_back({e.start_ts_ns, true, *b});
        }
        break;
      case EventKind::TensorRelease:
        if (const auto b = bytes()) steps.push_back({e.start_ts_ns, true, -*b});
        break;
      case EventKind::TensorReuse:
        t_reuse.add(bytes(), prov);
        break;
      case EventKind::ModelResidency:
        model_bs.add(byte_seconds(), prov);
        break;
      case EventKind::AdapterResidency:
        adapter_bs.add(byte_seconds(), prov);
        break;
      case EventKind::KernelHit:
        k_hits += count();
        break;
      case EventKind::KernelMiss:
        k_misses += count();
        break;
      case EventKind::GraphHit:
        g_hits += count();
        break;
      case EventKind::GraphMiss:
        g_misses += count();
        break;
      case EventKind::TransferH2D:
        h2d.add(bytes(), prov);
        if (e.has_end) trans_dur.add(d, prov);
        break;
      case EventKind::TransferD2H:
        d2h.add(bytes(), prov);
        if (e.has_end) trans_dur.add(d, prov);
        break;
      case EventKind::TransferInterNode:
        node.add(bytes(), prov);
        if (e.has_end) trans_dur.add(d, prov);
        break;
      case EventKind::CacheRead:
        c_reads += count();
        break;
      case EventKind::CacheWrite:
        c_writes += count();
        break;
      case EventKind::Reserve:
        ++res_acq;
        break;
      case EventKind::Release:
        ++res_rel;
        break;
      case EventKind::Retry:
        retries += count();
        break;
      case EventKind::Failure:
        att.failed = true;
        break;
      case EventKind::Cancellation:
        att.cancelled = true;
        break;
      case EventKind::Recompute:
        recompute.add(d, prov);
        break;
      case EventKind::ReuseAvoided:
        if (const auto s = stated_seconds(e)) reuse_avoid.add(*s, prov);
        else if (available(e)) ++unusable;
        break;
      case EventKind::Energy:
        if (!available(e)) break;
        if (u == Unit::EnergyWh) energy.add(val * 3600.0, prov);
        else if (u == Unit::EnergyJoule) energy.add(val, prov);
        else ++unusable;
        break;
      case EventKind::CostAdjustment:
        // handled by the pricing layer, not the physical account.
        break;
    }
  }

  // The attempt whose work is the request's: the one that completed it, or,
  // while the request is still running, the latest attempt. Every other
  // attempt was superseded and its work is waste, whether or not a failure
  // was reported (a lost worker reports none).
  const AttemptAttr* chosen = nullptr;
  for (const auto& [id, a] : attempts) {
    if (a.completed && !a.failed && !a.cancelled &&
        (!chosen || a.terminal_ns >= chosen->terminal_ns)) {
      chosen = &a;
    }
  }
  acc.completed = chosen != nullptr;
  if (!acc.completed && !attempts.empty()) {
    const AttemptAttr* latest = nullptr;
    bool any_cancelled = false;
    for (const auto& [id, a] : attempts) {
      if (a.cancelled && !a.failed) any_cancelled = true;
      if (!latest || std::pair(latest->generation, latest->first_entry) <
                         std::pair(a.generation, a.first_entry)) {
        latest = &a;
      }
    }
    if (latest->open()) {
      chosen = latest;
    } else {
      acc.cancelled = any_cancelled;
      acc.failed = !any_cancelled;
    }
  }
  acc.terminal_outcome = attempts.empty() ? "unknown"
                         : acc.completed  ? "completed"
                         : acc.cancelled  ? "cancelled"
                         : acc.failed     ? "failed"
                                          : "incomplete";

  auto put_busy = [](const Busy& b, Quantity& q) {
    q.value = b.seconds();
    q.provenance = b.any ? Provenance::Derived : Provenance::Unavailable;
  };
  if (chosen) {
    put_busy(chosen->prefill, acc.prefill_s);
    put_busy(chosen->decode, acc.decode_s);
    put_busy(chosen->gpu, acc.gpu_active_s);
    put_busy(chosen->cpu, acc.cpu_active_s);
    acc.execution_s.value = acc.gpu_active_s.value + acc.cpu_active_s.value;
    acc.execution_s.provenance = chosen->gpu.any || chosen->cpu.any
                                     ? Provenance::Derived : Provenance::Unavailable;
    acc.generated_tokens = chosen->gen_tokens;
  }

  // Every other attempt's work goes to exactly one bucket.
  Sum failed_work, failed_cpu, cancelled_work, cancelled_cpu;
  double spec_wasted = 0.0;
  for (const auto& [id, a] : attempts) {
    spec_wasted += a.spec_rej_s;
    if (&a == chosen) continue;
    const bool was_cancelled = a.cancelled && !a.failed;
    (was_cancelled ? cancelled_work : failed_work).add(a.exec_s(), Provenance::Derived);
    (was_cancelled ? cancelled_cpu : failed_cpu).add(a.cpu.seconds(), Provenance::Derived);
  }
  failed_work.into(acc.failed_attempt_work);
  failed_cpu.into(acc.failed_cpu_work);
  cancelled_work.into(acc.cancelled_work);
  cancelled_cpu.into(acc.cancelled_cpu_work);
  acc.spec_wasted_work_s.value = spec_wasted;
  acc.spec_wasted_work_s.provenance = any_spec_time ? Provenance::Derived : Provenance::Unavailable;

  if (has_start && acc.completed) {
    if (chosen->terminal_ns >= start_ns) {
      acc.wall_latency_s.value = sec(chosen->terminal_ns - start_ns);
      acc.wall_latency_s.provenance = Provenance::Derived;
    } else {
      problems.push_back("the request ends before it starts");
    }
  }

  std::stable_sort(steps.begin(), steps.end(),
                   [](const Step& a, const Step& b) { return a.ts < b.ts; });
  double kv_live = 0.0, t_live = 0.0, kv_peak = 0.0, t_peak = 0.0, peak = 0.0;
  bool over_release = false;
  for (const auto& s : steps) {
    double& live = s.tensor ? t_live : kv_live;
    live += s.delta;
    if (live < 0.0) {
      over_release = true;
      live = 0.0;
    }
    kv_peak = std::max(kv_peak, kv_live);
    t_peak = std::max(t_peak, t_live);
    peak = std::max(peak, kv_live + t_live);  // KV and tensors are live together
  }
  auto put_peak = [](double v, bool any, Quantity& q) {
    q.value = v;
    q.provenance = any ? Provenance::Derived : Provenance::Unavailable;
  };
  put_peak(kv_peak, kv_alloc.any, acc.kv_peak);
  put_peak(t_peak, t_alloc.any, acc.tensor_peak);
  put_peak(peak, kv_alloc.any || t_alloc.any, acc.allocation_peak);

  queue.into(acc.queue_time_s);
  batch.into(acc.batch_wait_s);
  h2d.into(acc.h2d_bytes);
  d2h.into(acc.d2h_bytes);
  node.into(acc.inter_node_bytes);
  trans_dur.into(acc.transfer_duration_s);
  kv_alloc.into(acc.kv_allocated);
  kv_reuse.into(acc.kv_reuse);
  t_alloc.into(acc.tensor_allocated);
  t_reuse.into(acc.tensor_reuse);
  model_bs.into(acc.model_byte_seconds);
  adapter_bs.into(acc.adapter_byte_seconds);
  recompute.into(acc.recomputed_work);
  reuse_avoid.into(acc.reuse_avoided_work);
  energy.into(acc.energy_joules);
  // tensor_byte_seconds and reused_work have no event kind: they stay
  // unavailable, as set by set_units().
  acc.reservations_acquired = res_acq;
  acc.reservations_released = res_rel;
  acc.spec_proposed = spec_prop;
  acc.spec_accepted = spec_acc;
  acc.spec_rejected = spec_rej;
  acc.retries = retries;
  acc.kernel_hits = k_hits;
  acc.kernel_misses = k_misses;
  acc.graph_hits = g_hits;
  acc.graph_misses = g_misses;
  acc.cache_reads = c_reads;
  acc.cache_writes = c_writes;

  if (used == 0) problems.push_back("no entries of the request");
  if (foreign != 0) problems.push_back(std::to_string(foreign) + " entries of other requests left out");
  if (unusable != 0) problems.push_back(std::to_string(unusable) + " values left out for their unit");
  if (over_release) problems.push_back("more bytes released than allocated");
  if (res_rel > res_acq) problems.push_back("more reservations released than acquired");
  if (spec_prop != 0 && (spec_acc > spec_prop || spec_rej > spec_prop - spec_acc))
    problems.push_back("more speculative tokens decided than proposed");

  acc.attempt_count = attempts.size();
  acc.reconcile.ok = problems.empty();
  acc.reconcile.reason = "reconciled " + std::to_string(used) +
                         " entries across " + std::to_string(attempts.size()) +
                         " attempt(s)";
  for (const auto& p : problems) acc.reconcile.reason += "; " + p;
  acc.reconcile.entries = used;
  acc.reconcile.attempts = attempts.size();
  acc.reconcile.declared_useful_work = acc.execution_s.value;
  acc.reconcile.declared_wasted_work =
      acc.failed_attempt_work.value + acc.cancelled_work.value + spec_wasted;
  return acc;
}

}  // namespace iledger
