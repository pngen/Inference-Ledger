#include "inference-ledger/coordinator.hpp"

#include <chrono>
#include <optional>
#include <utility>

namespace iledger {

namespace {

constexpr int kSendTimeoutMs = 5000;

// A request's value in one of the AuthorityState maps, if it has one.
template <typename Map>
std::optional<typename Map::mapped_type> saved_value(const Map& m,
                                                     const RequestId& r) {
  const auto it = m.find(r);
  if (it == m.end()) return std::nullopt;
  return it->second;
}

template <typename Map>
void put_back(Map& m, const RequestId& r,
              const std::optional<typename Map::mapped_type>& v) {
  if (v) {
    m[r] = *v;
  } else {
    m.erase(r);
  }
}

}  // namespace

Coordinator::Coordinator(LedgerId ledger_id)
    : ledger_id_(ledger_id), ledger_(ledger_id) {
  authority_.epoch = CoordinatorEpoch(1);
  authority_.accounting_generation = AccountingGeneration(1);
  ledger_.attach_authority(&authority_);
}

Coordinator::~Coordinator() { stop(); }

bool Coordinator::start(std::uint16_t port, std::string& err) {
  if (accept_thread_.joinable()) { err = "already started"; return false; }
  if (!network_init(err)) return false;
  if (!server_.bind_and_listen("127.0.0.1", port, err)) return false;
  port_ = server_.port();  // differs from the one asked for when that is 0
  stop_requested_.store(false);
  running_.store(true);
  accept_thread_ = std::thread([this] { accept_loop(); });
  accounting_thread_ = std::thread([this] { accounting_loop(); });
  return true;
}

void Coordinator::stop() {
  {
    // Set under the queue lock: otherwise the accounting thread can test its
    // wait predicate, miss the flag and the notification, and block for good.
    std::lock_guard<std::mutex> lk(q_mu_);
    stop_requested_.store(true);
  }
  running_.store(false);
  server_.close();
  // Once the accept thread has finished, no connection is added.
  if (accept_thread_.joinable()) accept_thread_.join();
  // Close every open connection so blocking reads return, then wait for the
  // reader threads: they use this coordinator until they return.
  std::list<Reader> readers;
  {
    std::lock_guard<std::mutex> lk(conns_mu_);
    for (const auto& c : all_conns_) {
      if (c->sock) c->sock->interrupt();
    }
    readers.swap(readers_);
  }
  for (auto& r : readers) {
    if (r.thread.joinable()) r.thread.join();
  }
  q_cv_.notify_all();
  if (accounting_thread_.joinable()) accounting_thread_.join();
  std::lock_guard<std::mutex> lk(conns_mu_);
  all_conns_.clear();
}

void Coordinator::advance_epoch() { roll_authority(); }

void Coordinator::set_request_authority(const LedgerEntry& e) {
  std::lock_guard<std::mutex> lk(state_mu_);
  authority_.request_generation[e.request] = e.authority.request_generation;
  authority_.current_attempt[e.request] = e.authority.attempt;
  authority_.attempt_generation[e.request] = e.authority.attempt_generation;
  authority_.request_rolled[e.request] = false;
}

AuthorityState Coordinator::authority() const {
  std::lock_guard<std::mutex> lk(state_mu_);
  return authority_;
}

std::size_t Coordinator::connected_workers() const {
  std::lock_guard<std::mutex> lk(conns_mu_);
  std::size_t n = 0;
  for (const auto& c : all_conns_) {
    if (c->registered) ++n;
  }
  return n;
}

void Coordinator::enqueue_event(const LedgerEntry& e) {
  WorkItem w;
  w.kind = WorkItem::Kind::Event;
  w.entry = e;
  enqueue(std::move(w));
}

void Coordinator::enqueue(WorkItem w) {
  {
    std::lock_guard<std::mutex> lk(q_mu_);
    queue_.push_back(std::move(w));
  }
  q_cv_.notify_one();
}

void Coordinator::accept_loop() {
  while (running_.load()) {
    SOCKET raw = static_cast<SOCKET>(~0);
    std::string err;
    if (!server_.accept(raw, err)) {
      if (stop_requested_.load()) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      continue;
    }
    auto conn = std::make_shared<Conn>();
    conn->sock = std::make_shared<FramedSocket>();
    conn->sock->adopt(raw);
    // One accounting thread serves every worker: a worker that does not read
    // its acknowledgements must not hold it up for good.
    conn->sock->set_send_timeout(kSendTimeoutMs);
    std::lock_guard<std::mutex> lk(conns_mu_);
    readers_.remove_if([](Reader& r) { if (!*r.done) return false; r.thread.join(); return true; });
    all_conns_.push_back(conn);
    auto done = std::make_shared<std::atomic<bool>>(false);
    readers_.push_back({std::thread([this, conn, done] { read_loop(conn); *done = true; }), done});
  }
}

void Coordinator::read_loop(std::shared_ptr<Conn> conn) {
  while (running_.load()) {
    Message msg;
    std::string err;
    if (!conn->sock->recv_message(msg, err)) {
      // Disconnect or error. Whether that loses a registered worker is decided
      // by the accounting thread, after this connection's earlier messages
      // (its Register may still be queued).
      WorkItem w;
      w.kind = WorkItem::Kind::WorkerLost;
      w.conn = conn;
      enqueue(std::move(w));
      return;  // signal and consume; this thread is done with this connection
    }
    switch (msg.type) {
      case MessageType::Register: {
        WorkItem w;
        w.kind = WorkItem::Kind::Register;
        w.conn = conn;
        w.reg = msg.reg;
        enqueue(std::move(w));
        break;
      }
      case MessageType::EventSubmit: {
        WorkItem w;
        w.kind = WorkItem::Kind::Event;
        w.conn = conn;
        w.entry = msg.event.entry;
        enqueue(std::move(w));
        break;
      }
      case MessageType::Ping: {
        Message pong;
        pong.type = MessageType::Ping;
        std::string perr;
        conn->sock->send_message(pong, perr);
        break;
      }
      default:
        break;
    }
  }
}

void Coordinator::accounting_loop() {
  while (true) {
    WorkItem w;
    {
      std::unique_lock<std::mutex> lk(q_mu_);
      q_cv_.wait(lk, [this] { return !queue_.empty() || stop_requested_.load(); });
      if (stop_requested_.load() && queue_.empty()) return;
      w = std::move(queue_.front());
      queue_.pop_front();
    }
    if (w.kind == WorkItem::Kind::Register) {
      handle_registration(*w.conn, w.reg);
    } else if (w.kind == WorkItem::Kind::Event) {
      handle_event(w.conn.get(), w.entry);
    } else if (w.kind == WorkItem::Kind::WorkerLost) {
      handle_worker_lost(*w.conn);
    }
  }
}

void Coordinator::handle_registration(Conn& conn, const RegisterMsg& reg) {
  bool retired = false;  // refused
  bool other_worker = false;
  bool replaces_boot = false;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    const auto r = retired_boots_.find(reg.worker);
    // A connection speaks for one worker; the one it registered first would
    // never be reported lost.
    other_worker = conn.registered && conn.worker != reg.worker;
    retired = other_worker || reg.worker.is_zero() || reg.boot.is_zero() ||
              (r != retired_boots_.end() && r->second.count(reg.boot) != 0);
    if (!retired) {
      const auto cur = authority_.worker_boot.find(reg.worker);
      if (cur != authority_.worker_boot.end() && cur->second != reg.boot) {
        // A new boot of a known worker: the old boot is gone for good.
        retired_boots_[reg.worker].insert(cur->second);
        replaces_boot = true;
      }
      authority_.worker_boot[reg.worker] = reg.boot;
    }
  }
  if (replaces_boot) {
    // Connections still registered under the old boot no longer speak for
    // the worker. If one is open, the old boot's loss has not been handled
    // yet: roll now, before the new boot is acknowledged.
    bool old_boot_open = false;
    {
      std::lock_guard<std::mutex> lk(conns_mu_);
      for (const auto& c : all_conns_) {
        if (c->registered && c->worker == reg.worker) {
          c->registered = false;
          old_boot_open = true;
        }
      }
    }
    if (old_boot_open) roll_authority();
  }
  if (!retired) {
    std::lock_guard<std::mutex> lk(conns_mu_);
    conn.worker = reg.worker;
    conn.boot = reg.boot;
    conn.registered = true;
  }
  CoordinatorEpoch epoch;
  AccountingGeneration ag;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    epoch = authority_.epoch;
    ag = authority_.accounting_generation;
  }
  Message ack;
  ack.type = MessageType::RegisterAck;
  ack.reg_ack.ok = !retired;
  ack.reg_ack.epoch = epoch;
  ack.reg_ack.accounting_generation = ag;
  ack.reg_ack.reason = other_worker ? "the connection is registered for another worker"
                       : retired    ? "stale worker boot"
                                    : "registered";
  std::string err;
  if (!conn.sock->send_message(ack, err)) conn.sock->interrupt();
}

AppendResult Coordinator::append_request_start(const LedgerEntry& e) {
  // A RequestStart adopts the request authority it carries, but only
  // forward: never back to an older request or attempt generation, nor to
  // another attempt of the current one. A start the ledger does not store
  // leaves the request's authority and rolled flag exactly as they were.
  const RequestId& r = e.request;
  const auto prior_rg = saved_value(authority_.request_generation, r);
  const auto prior_attempt = saved_value(authority_.current_attempt, r);
  const auto prior_atg = saved_value(authority_.attempt_generation, r);
  const auto prior_rolled = saved_value(authority_.request_rolled, r);
  if (prior_rg) {
    const AuthorityEnvelope& a = e.authority;
    const AttemptGeneration cur_atg = prior_atg.value_or(AttemptGeneration{});
    const bool newer =
        a.request_generation > *prior_rg ||
        (a.request_generation == *prior_rg && a.attempt_generation > cur_atg);
    const bool same = a.request_generation == *prior_rg &&
                      a.attempt_generation == cur_atg &&
                      a.attempt == prior_attempt.value_or(AttemptId{});
    // After a roll the attempt that was running is lost: only a newer one
    // brings fresh authority.
    if (!newer && !(same && !prior_rolled.value_or(false))) {
      return {AppendStatus::Stale,
              authority_verdict_name(AuthorityVerdict::StaleGeneration)};
    }
  }
  authority_.request_generation[r] = e.authority.request_generation;
  authority_.current_attempt[r] = e.authority.attempt;
  authority_.attempt_generation[r] = e.authority.attempt_generation;
  authority_.request_rolled[r] = false;
  const AppendResult ar = ledger_.append(e);
  if (ar.status != AppendStatus::Accepted) {
    put_back(authority_.request_generation, r, prior_rg);
    put_back(authority_.current_attempt, r, prior_attempt);
    put_back(authority_.attempt_generation, r, prior_atg);
    put_back(authority_.request_rolled, r, prior_rolled);
  }
  return ar;
}

void Coordinator::handle_event(Conn* conn, const LedgerEntry& e) {
  AppendResult ar;
  // A connection submits for the worker it is registered as, and for no other.
  if (conn != nullptr && (!conn->registered || conn->worker != e.worker)) {
    ar = {AppendStatus::Stale, authority_verdict_name(AuthorityVerdict::UnknownWorker)};
  } else {
    std::lock_guard<std::mutex> lk(state_mu_);
    if (e.event_kind == EventKind::RequestStart) {
      ar = append_request_start(e);
    } else {
      ar = ledger_.append(e);
    }
    if (ar.status == AppendStatus::Accepted) {
      if (e.event_kind == EventKind::RequestStart) in_flight_.insert(e.request);
      else if (e.event_kind == EventKind::RequestEnd) in_flight_.erase(e.request);
    }
  }
  if (conn == nullptr) return;  // queued by enqueue_event(): nobody to ack
  Message ack;
  ack.type = MessageType::EventAck;
  ack.event_ack.status = ar.status;
  ack.event_ack.reason = ar.reason;
  std::string err;
  if (!conn->sock->send_message(ack, err)) conn->sock->interrupt();
}

void Coordinator::handle_worker_lost(Conn& conn) {
  // Only the loss of a worker's current registration rolls authority. A
  // connection that never registered, or whose boot a newer registration
  // has replaced (that registration rolled), is just closed.
  bool current = false;
  if (conn.registered) {
    std::lock_guard<std::mutex> lk(state_mu_);
    const auto it = authority_.worker_boot.find(conn.worker);
    current = it != authority_.worker_boot.end() && it->second == conn.boot;
  }
  {
    std::lock_guard<std::mutex> lk(conns_mu_);
    conn.registered = false;
    if (conn.sock) conn.sock->interrupt();
    // Its reader is done; the socket is closed with the last reference.
    std::erase_if(all_conns_, [&](const std::shared_ptr<Conn>& c) { return c.get() == &conn; });
  }
  if (current) roll_authority();
}

void Coordinator::roll_authority() {
  // Roll authority so any in-flight event from the lost worker's old boot is
  // rejected as stale. Mark all in-flight requests as rolled until a fresh
  // RequestStart adopts new authority.
  CoordinatorEpoch epoch;
  AccountingGeneration ag;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    for (const auto& req : in_flight_) authority_.request_rolled[req] = true;
    epoch = authority_.epoch = authority_.epoch.next();
    ag = authority_.accounting_generation = authority_.accounting_generation.next();
  }
  // Gather every registered connection (another connection of the same
  // worker included) under the connection lock, release, then send.
  std::vector<std::shared_ptr<FramedSocket>> targets;
  {
    std::lock_guard<std::mutex> lk(conns_mu_);
    for (const auto& c : all_conns_) {
      if (!c->registered) continue;
      targets.push_back(c->sock);
    }
  }
  Message roll;
  roll.type = MessageType::Roll;
  roll.roll.epoch = epoch;
  roll.roll.accounting_generation = ag;
  for (const auto& t : targets) {
    std::string err;
    // A worker that was not told would go on under the old authority.
    if (!t->send_message(roll, err)) t->interrupt();
  }
}

}  // namespace iledger
