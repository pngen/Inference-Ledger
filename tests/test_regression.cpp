// test_regression.cpp
// Regression tests for coordinator authority and lifecycle defects, driven
// over real loopback TCP connections.
// Apache License 2.0. Copyright 2026 Summon Software Labs.
#include "framework.hpp"
#include "inference-ledger/coordinator.hpp"
#include "inference-ledger/identity.hpp"
#include "inference-ledger/ledger.hpp"
#include "inference-ledger/ledger_entry.hpp"
#include "inference-ledger/protocol.hpp"
#include "support.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

using namespace iledger;
using iledger::test::make;

namespace {

const LedgerId kLedger{0x494C4544474552ULL, 0x0000000000000001ULL};
const TenantId kTenant{0x99, 0x1};
const WorkerId kWorker{0xAA, 0x1};
const WorkerBootId kBoot1{0x1001, 0x1};
const WorkerBootId kBoot2{0x1002, 0x1};
const DispatchId kDispatch{0x5001, 0x1};

// A worker connection driven by the test, one message and reply at a time.
struct Client {
  FramedSocket sock;
  CoordinatorEpoch epoch{};
  AccountingGeneration ag{};
  int rolls = 0;
};

bool connect_client(Client& c, std::uint16_t port) {
  std::string err;
  const bool ok = connect_tcp("127.0.0.1", port, c.sock, err);
  CHECK_MSG(ok, err);
  return ok;
}

void half_close(FramedSocket& s) {
#ifdef _WIN32
  ::shutdown(s.native(), SD_SEND);
#else
  ::shutdown(s.native(), SHUT_WR);
#endif
}

bool send_register(Client& c, const WorkerId& w, const WorkerBootId& b) {
  Message m;
  m.type = MessageType::Register;
  m.reg.worker = w;
  m.reg.boot = b;
  std::string err;
  const bool ok = c.sock.send_message(m, err);
  CHECK_MSG(ok, err);
  return ok;
}

bool send_event(Client& c, const LedgerEntry& e) {
  Message m;
  m.type = MessageType::EventSubmit;
  m.event.entry = e;
  std::string err;
  const bool ok = c.sock.send_message(m, err);
  CHECK_MSG(ok, err);
  return ok;
}

// Reads the next reply of `type`, applying any authority Roll that precedes it.
bool recv_reply(Client& c, MessageType type, Message& out) {
  for (;;) {
    std::string err;
    if (!c.sock.recv_message(out, err)) {
      CHECK_MSG(false, "connection lost: " + err);
      return false;
    }
    if (out.type == MessageType::Roll) {
      c.epoch = out.roll.epoch;
      c.ag = out.roll.accounting_generation;
      ++c.rolls;
      continue;
    }
    CHECK(out.type == type);
    return out.type == type;
  }
}

RegisterAckMsg register_as(Client& c, const WorkerId& w, const WorkerBootId& b) {
  Message r;
  if (!send_register(c, w, b) || !recv_reply(c, MessageType::RegisterAck, r)) return {};
  if (r.reg_ack.ok) {
    c.epoch = r.reg_ack.epoch;
    c.ag = r.reg_ack.accounting_generation;
  }
  return r.reg_ack;
}

AppendStatus submit(Client& c, const LedgerEntry& e) {
  Message r;
  if (!send_event(c, e) || !recv_reply(c, MessageType::EventAck, r)) {
    return AppendStatus::Invalid;
  }
  return r.event_ack.status;
}

// A RequestStart / RequestEnd marker or a measured GPU execution interval.
LedgerEntry entry(std::uint64_t id, EventKind kind, const RequestId& req,
                  const AttemptId& attempt, RequestGeneration rg,
                  AttemptGeneration atg, const WorkerId& w,
                  const WorkerBootId& boot, CoordinatorEpoch epoch,
                  AccountingGeneration ag) {
  const bool work =
      kind != EventKind::RequestStart && kind != EventKind::RequestEnd;
  return make(LedgerEntryId{0x7E57, id}, req, attempt, kind,
              work ? ResourceKind::Compute : ResourceKind::Generic,
              work ? 0.25 : 0.0, work ? Unit::Seconds : Unit::Count,
              Provenance::Measured, work, 1000 + id, work ? 2000 + id : 0,
              kLedger, kTenant, w, boot, epoch, rg, atg, ag, kDispatch);
}

}  // namespace

// A RequestStart re-pointed its request at the attempt it carried before the
// ledger had validated it. A replayed or new start of an older attempt, or a
// start the ledger rejected, therefore moved the request's authority to that
// attempt: the live attempt's events were rejected and the old attempt's
// accepted. A start may now only move authority forward, and only if stored.
TEST(regression_request_start_never_moves_authority_back) {
  Coordinator c(kLedger);
  std::string err;
  if (!c.start(38931, err)) { CHECK_MSG(false, err); return; }
  Client w;
  if (!connect_client(w, 38931)) return;
  CHECK(register_as(w, kWorker, kBoot1).ok);

  const RequestId R{0x1234, 0x10};
  const AttemptId A1{0x3001, 0x10};
  const AttemptId A2{0x3002, 0x10};
  const AttemptId A3{0x3003, 0x10};
  auto ev = [&](std::uint64_t id, EventKind k, const AttemptId& a,
                std::uint64_t atg) {
    return entry(id, k, R, a, RequestGeneration(1), AttemptGeneration(atg),
                 kWorker, kBoot1, w.epoch, w.ag);
  };
  CHECK(submit(w, ev(1, EventKind::RequestStart, A1, 1)) == AppendStatus::Accepted);
  CHECK(submit(w, ev(2, EventKind::GpuExecution, A1, 1)) == AppendStatus::Accepted);
  // Retry under a fresh attempt and attempt generation.
  CHECK(submit(w, ev(3, EventKind::RequestStart, A2, 2)) == AppendStatus::Accepted);
  // A replayed duplicate of the first attempt's start, and a new one.
  CHECK(submit(w, ev(1, EventKind::RequestStart, A1, 1)) == AppendStatus::Stale);
  CHECK(submit(w, ev(4, EventKind::RequestStart, A1, 1)) == AppendStatus::Stale);
  CHECK(!c.ledger().find(LedgerEntryId{0x7E57, 4}).has_value());
  // A start for a newer attempt that the ledger rejects (wrong accounting
  // generation).
  LedgerEntry rejected = ev(5, EventKind::RequestStart, A3, 3);
  rejected.authority.accounting_generation = w.ag.next();
  rejected.source.accounting_generation = w.ag.next();
  CHECK(submit(w, rejected) == AppendStatus::Stale);
  // The live attempt is still A2.
  CHECK(submit(w, ev(6, EventKind::GpuExecution, A2, 2)) == AppendStatus::Accepted);
  CHECK(submit(w, ev(7, EventKind::GpuExecution, A1, 1)) == AppendStatus::Stale);
  const AuthorityState a = c.authority();
  CHECK(a.current_attempt.at(R) == A2);
  CHECK(a.attempt_generation.at(R) == AttemptGeneration(2));
  CHECK(!a.request_rolled.at(R));
  c.stop();
}

// Registration replaced the worker's boot unconditionally, so a replayed
// registration of a boot the worker had already replaced took its authority
// back: from then on the old boot's events were accepted and the live boot's
// rejected.
TEST(regression_replaced_worker_boot_cannot_register_again) {
  Coordinator c(kLedger);
  std::string err;
  if (!c.start(38932, err)) { CHECK_MSG(false, err); return; }
  Client old_boot;
  Client new_boot;
  Client replay;
  if (!connect_client(old_boot, 38932) || !connect_client(new_boot, 38932) ||
      !connect_client(replay, 38932)) {
    return;
  }
  CHECK(register_as(old_boot, kWorker, kBoot1).ok);
  CHECK(register_as(new_boot, kWorker, kBoot2).ok);
  CHECK(!register_as(replay, kWorker, kBoot1).ok);
  CHECK(c.authority().worker_boot.at(kWorker) == kBoot2);

  const RequestId R{0x1234, 0x20};
  const AttemptId A{0x3001, 0x20};
  CHECK(submit(new_boot, entry(10, EventKind::RequestStart, R, A, RequestGeneration(1),
                               AttemptGeneration(1), kWorker, kBoot2, new_boot.epoch,
                               new_boot.ag)) == AppendStatus::Accepted);
  CHECK(submit(replay, entry(11, EventKind::GpuExecution, R, A, RequestGeneration(1),
                             AttemptGeneration(1), kWorker, kBoot1, new_boot.epoch,
                             new_boot.ag)) == AppendStatus::Stale);
  c.stop();
}

// A new boot of a worker whose old connection was still open was acknowledged
// under the old epoch and could carry on the old boot's attempt. When the old
// connection then closed, authority rolled underneath the new boot without
// telling it (the roll skipped every connection with the lost worker's id),
// so all of the new boot's later events were rejected.
TEST(regression_new_boot_rolls_old_boot_and_survives_its_close) {
  Coordinator c(kLedger);
  std::string err;
  if (!c.start(38933, err)) { CHECK_MSG(false, err); return; }
  Client old_boot;
  Client new_boot;
  if (!connect_client(old_boot, 38933) || !connect_client(new_boot, 38933)) return;

  const RequestId R{0x1234, 0x30};
  const AttemptId A1{0x3001, 0x30};
  const AttemptId A2{0x3002, 0x30};
  CHECK(register_as(old_boot, kWorker, kBoot1).ok);
  CHECK(submit(old_boot, entry(20, EventKind::RequestStart, R, A1, RequestGeneration(1),
                               AttemptGeneration(1), kWorker, kBoot1, old_boot.epoch,
                               old_boot.ag)) == AppendStatus::Accepted);
  CHECK(register_as(new_boot, kWorker, kBoot2).ok);
  CHECK(new_boot.epoch > old_boot.epoch);
  // The new boot cannot carry on the old boot's attempt; it restarts the
  // request under a fresh attempt.
  CHECK(submit(new_boot, entry(21, EventKind::GpuExecution, R, A1, RequestGeneration(1),
                               AttemptGeneration(1), kWorker, kBoot2, new_boot.epoch,
                               new_boot.ag)) == AppendStatus::Stale);
  CHECK(submit(new_boot, entry(22, EventKind::RequestStart, R, A2, RequestGeneration(2),
                               AttemptGeneration(2), kWorker, kBoot2, new_boot.epoch,
                               new_boot.ag)) == AppendStatus::Accepted);

  // The old boot's connection closes. Wait until the coordinator has handled
  // that close: it closes its end of the connection (or rolls authority).
  const CoordinatorEpoch before_close = c.authority().epoch;
  half_close(old_boot.sock);
  std::atomic<bool> closed{false};
  std::thread drain([&] {
    Message m;
    std::string e;
    while (old_boot.sock.recv_message(m, e)) {
    }
    closed.store(true);
  });
  while (!closed.load() && c.authority().epoch == before_close) {
    std::this_thread::yield();
  }
  CHECK(submit(new_boot, entry(23, EventKind::GpuExecution, R, A2, RequestGeneration(2),
                               AttemptGeneration(2), kWorker, kBoot2, new_boot.epoch,
                               new_boot.ag)) == AppendStatus::Accepted);
  CHECK(c.authority().epoch == before_close);
  CHECK(new_boot.epoch == c.authority().epoch);  // every roll reached it
  CHECK_EQ(c.connected_workers(), 1u);
  old_boot.sock.close();  // ends the drain if the coordinator kept its end open
  drain.join();
  c.stop();
}

// A connection's reader thread decided whether its close lost a registered
// worker before the accounting thread had handled that connection's Register,
// so a worker that registered, started a request and dropped straight away
// was not treated as lost: authority never rolled for its request.
TEST(regression_loss_right_after_registering_rolls_authority) {
  Coordinator c(kLedger);
  std::string err;
  if (!c.start(38934, err)) { CHECK_MSG(false, err); return; }
  Client w;
  if (!connect_client(w, 38934)) return;
  const AuthorityState initial = c.authority();
  const RequestId R{0x1234, 0x40};
  const AttemptId A{0x3001, 0x40};
  // Register, start a request and close, without waiting for any reply.
  send_register(w, kWorker, kBoot1);
  send_event(w, entry(30, EventKind::RequestStart, R, A, RequestGeneration(1),
                      AttemptGeneration(1), kWorker, kBoot1, initial.epoch,
                      initial.accounting_generation));
  half_close(w.sock);
  while (c.authority().epoch == initial.epoch) std::this_thread::yield();
  const AuthorityState a = c.authority();
  CHECK(a.epoch == initial.epoch.next());
  CHECK(a.request_rolled.count(R) == 1u && a.request_rolled.at(R));
  CHECK_EQ(c.connected_workers(), 0u);
  c.stop();
}

// enqueue_event() queues an event without a connection, and the accounting
// thread dereferenced that missing connection to acknowledge it.
TEST(regression_enqueued_event_without_connection) {
  Coordinator c(kLedger);
  std::string err;
  if (!c.start(38935, err)) { CHECK_MSG(false, err); return; }
  Client w;
  if (!connect_client(w, 38935)) return;
  CHECK(register_as(w, kWorker, kBoot1).ok);
  const RequestId R{0x1234, 0x50};
  const AttemptId A{0x3001, 0x50};
  c.enqueue_event(entry(40, EventKind::RequestStart, R, A, RequestGeneration(1),
                        AttemptGeneration(1), kWorker, kBoot1, w.epoch, w.ag));
  // The coordinator keeps serving its connections after handling it.
  CHECK(submit(w, entry(41, EventKind::GpuExecution, R, A, RequestGeneration(1),
                        AttemptGeneration(1), kWorker, kBoot1, w.epoch,
                        w.ag)) == AppendStatus::Accepted);
  CHECK_EQ(c.ledger().size(), 2u);
  c.stop();
}

// stop() returned without waiting for the connection reader threads (they
// were detached and kept using the coordinator after it was destroyed), and
// it set its stop flag without the queue lock, so the accounting thread could
// miss the wake-up and stop() never returned.
TEST(regression_stop_and_destroy_with_connected_workers) {
  for (int round = 0; round < 10; ++round) {
    auto c = std::make_unique<Coordinator>(kLedger);
    std::string err;
    if (!c->start(38936, err)) { CHECK_MSG(false, err); return; }
    Client w[8];
    for (std::uint64_t k = 0; k < 8; ++k) {
      if (!connect_client(w[k], 38936)) return;
      CHECK(register_as(w[k], WorkerId{0xC0, k + 1}, WorkerBootId{0xC1, k + 1}).ok);
    }
    c.reset();  // stop and destroy while the workers are still connected
  }
}
