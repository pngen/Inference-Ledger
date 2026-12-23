#include "inference-ledger/ledger_entry.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace iledger {
namespace {

// A small, easily-auditable 128-bit avalanche mixer used to derive a stable
// content identity. It is not a cryptographic primitive; it only needs to be
// deterministic and well-distributed to give idempotent replay a canonical id.
struct Mixer {
  std::uint64_t hi = 0xCBF29CE484222325ULL;
  std::uint64_t lo = 0x9E3779B97F4A7C15ULL;

  void feed(std::uint64_t v) {
    hi ^= v + 0x9E3779B97F4A7C15ULL + (hi << 6) + (hi >> 2);
    lo = (lo ^ (v * 0x100000001B3ULL)) * 0x9E3779B97F4A7C15ULL;
  }
  void feed_bytes(const std::uint8_t* p, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) feed(static_cast<std::uint64_t>(p[i]));
  }
  template <typename Tag>
  void feed_id(const Id128<Tag>& x) {
    feed(x.hi());
    feed(x.lo());
  }
};

}  // namespace

bool entry_content_is_valid(const LedgerEntry& e) {
  const auto in = [](auto v, auto first, auto last) { return v >= first && v <= last; };
  if (!in(e.event_kind, EventKind::RequestStart, EventKind::CostAdjustment)) return false;
  if (!in(e.resource_kind, ResourceKind::Compute, ResourceKind::Generic)) return false;
  if (e.quantity.unit > Unit::Dimensionless) return false;
  if (e.quantity.provenance > Provenance::Unavailable) return false;
  if (!e.quantity.is_finite()) return false;
  const bool physical = e.resource_kind != ResourceKind::Cost && e.resource_kind != ResourceKind::Generic;
  if (e.quantity.value < 0.0 && (physical || e.event_kind != EventKind::CostAdjustment)) return false;
  if (e.quantity.unit == Unit::Count && !e.quantity.is_integral()) return false;
  if (e.has_end && e.end_ts_ns < e.start_ts_ns) return false;
  return true;
}

LedgerEntryId derive_entry_id(const LedgerEntry& e) {
  Mixer m;
  m.feed_id(e.ledger);
  m.feed_id(e.tenant);
  m.feed_id(e.workload);
  m.feed_id(e.request);
  m.feed_id(e.model);
  m.feed_id(e.model_revision);
  m.feed(static_cast<std::uint64_t>(e.event_kind));
  m.feed(static_cast<std::uint64_t>(e.resource_kind));
  m.feed_id(e.source.worker);
  m.feed_id(e.source.boot);
  m.feed(e.source.accounting_generation.value());
  m.feed(e.authority.epoch.value());
  m.feed(e.authority.accounting_generation.value());
  m.feed(e.authority.request_generation.value());
  m.feed(e.authority.attempt_generation.value());
  m.feed_id(e.authority.attempt);
  m.feed_id(e.authority.worker_boot);
  m.feed_id(e.authority.dispatch);
  m.feed(e.has_adapter ? 1u : 0u);
  if (e.has_adapter) m.feed_id(e.adapter);
  m.feed_id(e.attempt);
  m.feed_id(e.dispatch);
  m.feed_id(e.worker);
  m.feed_id(e.node);
  m.feed_id(e.device);
  m.feed(e.start_ts_ns);
  m.feed(e.has_end ? 1u : 0u);
  m.feed(e.end_ts_ns);
  std::uint64_t qbits = 0;
  std::memcpy(&qbits, &e.quantity.value, sizeof(qbits));
  m.feed(qbits);
  m.feed(static_cast<std::uint64_t>(e.quantity.unit));
  m.feed(static_cast<std::uint64_t>(e.quantity.provenance));
  m.feed(e.has_accounting_policy ? 1u : 0u);
  if (e.has_accounting_policy) m.feed_id(e.accounting_policy);
  m.feed(e.has_pricing_policy ? 1u : 0u);
  if (e.has_pricing_policy) m.feed_id(e.pricing_policy);
  for (const auto& [key, value] : e.metadata) {
    m.feed(key.size());
    m.feed_bytes(reinterpret_cast<const std::uint8_t*>(key.data()), key.size());
    m.feed(value.size());
    m.feed_bytes(reinterpret_cast<const std::uint8_t*>(value.data()), value.size());
  }
  return LedgerEntryId{m.hi, m.lo};
}

}  // namespace iledger
