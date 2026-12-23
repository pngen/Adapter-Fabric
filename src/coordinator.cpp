// Adapter Fabric — coordinator implementation.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include "adapter_fabric/coordinator.hpp"
#include "adapter_fabric/checksum.hpp"
#include "adapter_fabric/adapter.hpp"
#include "adapter_fabric/invalidation.hpp"
#include "adapter_fabric/persistence.hpp"
#include "adapter_fabric/explain.hpp"
#include <algorithm>
#include <chrono>
#include <optional>
#include <sstream>
#include <variant>

namespace adapter_fabric {

namespace {
template <typename IdT>
IdT must_parse(std::string_view s) {
  auto v = IdT::parse(s);
  if (auto* id = std::get_if<IdT>(&v)) return *id;
  throw Error(ErrorCode::invalid_identity, std::get<std::string>(v));
}
}  // namespace

CoordinatorServer::CoordinatorServer(std::uint16_t port, std::map<ResidencyLocation, std::uint64_t> limits)
    : port_(port), fabric_(std::move(limits)) {}

CoordinatorServer::~CoordinatorServer() { stop(); }

bool CoordinatorServer::start() {
  tcp_global_init();
  if (!accept_listener_.bind_listen(port_)) return false;
  running_ = true;
  accept_thread_ = std::thread(&CoordinatorServer::accept_loop, this);
  return true;
}

void CoordinatorServer::stop() {
  shutdown_ = true;
  running_ = false;
  accept_listener_.close();
  if (accept_thread_.joinable()) { try { accept_thread_.join(); } catch (...) {} }
  // Connection threads block in recv: wake every open connection so they can be joined.
  {
    std::lock_guard<std::mutex> lk(connections_mc_);
    for (auto& w : connections_) if (auto s = w.lock()) s->interrupt();
    connections_.clear();
  }
  for (auto& c : conn_threads_) if (c.thread.joinable()) { try { c.thread.join(); } catch (...) {} }
  conn_threads_.clear();
}

void CoordinatorServer::accept_loop() {
  while (!shutdown_) {
    TcpSocket conn = accept_listener_.accept();
    if (!conn.valid()) {
      if (shutdown_) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));  // one failed accept does not end the service
      continue;
    }
    auto sp = std::make_shared<TcpSocket>(std::move(conn));
    {
      std::lock_guard<std::mutex> lk(connections_mc_);
      std::erase_if(connections_, [](const std::weak_ptr<TcpSocket>& w) { return w.expired(); });
      connections_.push_back(sp);
    }
    std::erase_if(conn_threads_, [](ConnThread& c) { if (!*c.done) return false; c.thread.join(); return true; });
    auto done = std::make_shared<std::atomic<bool>>(false);
    conn_threads_.push_back({std::thread([this, sp, done] { handle_connection(sp); *done = true; }), done});
  }
}

void CoordinatorServer::handle_connection(std::shared_ptr<TcpSocket> conn) {
  std::vector<std::uint8_t> buf;
  bool is_worker = false;
  std::shared_ptr<WorkerSlot> slot;
  while (!shutdown_ && conn->recv_frame(buf)) {
    Message msg;
    // A frame that does not decode ends the connection, and with it a worker's registration.
    try { msg = decode_message(buf); } catch (...) { break; }
    if (msg.type == MsgType::wk_register) {
      if (slot) break;  // a connection registers one worker, once
      auto fresh = std::make_shared<WorkerSlot>();
      fresh->sock = conn;
      NodeId node;
      // A malformed registration is refused; it must not take the coordinator down.
      try {
        fresh->id = must_parse<WorkerId>(msg.text);
        fresh->boot = must_parse<WorkerBootId>(msg.text2);
        if (!msg.text4.empty()) node = must_parse<NodeId>(msg.text4);
      } catch (const Error&) { break; }
      if (fresh->id.is_nil() || fresh->boot.is_nil()) break;
      fresh->address = msg.text3;
      fresh->connected = true;
      bool accepted = false;
      std::uint64_t epoch = 0;
      {
        // Registration and loss handling are serialized. A boot that was lost
        // or superseded never registers again: replaying it is stale.
        std::lock_guard<std::mutex> lk(workers_mc_);
        if (retired_boots_.count(fresh->id.str() + "/" + fresh->boot.str()) == 0) {
          accepted = true;
          auto prev = workers_.find(fresh->id.str());
          if (prev != workers_.end() && prev->second->boot != fresh->boot)
            retired_boots_.insert(prev->second->id.str() + "/" + prev->second->boot.str());
          workers_[fresh->id.str()] = fresh;
          std::lock_guard<std::mutex> sk(state_mc_);
          WorkerRecord rec; rec.id = fresh->id; rec.boot = fresh->boot; rec.address = fresh->address;
          rec.connected = true; rec.epoch = fabric_.epoch(); rec.node = node;
          fabric_.register_worker(rec);
          fabric_.on_worker_restart(fresh->id, fresh->boot);
          epoch = fabric_.epoch().value();
        }
      }
      if (!accepted) {
        Message nack; nack.type = MsgType::wk_register_ack; nack.ok = false; nack.text = "stale worker boot";
        conn->send_frame(encode_message(nack));
        break;
      }
      slot = fresh;
      Message ack; ack.type = MsgType::wk_register_ack; ack.ok = true; ack.a = epoch;
      ack.text = std::to_string(epoch);
      conn->send_frame(encode_message(ack));
      is_worker = true;
      continue;
    }
    if (is_worker) {
      if (msg.req_id != 0) {
        std::shared_ptr<Pending> pend;
        { std::lock_guard<std::mutex> lk(pending_mc_); auto it = pending_.find(msg.req_id); if (it != pending_.end()) pend = it->second; }
        // Only the connection the request was sent to can answer it.
        if (pend && pend->slot == slot) { std::lock_guard<std::mutex> lk(pend->m); pend->result = msg; pend->done = true; pend->cv.notify_one(); }
      }
      continue;
    }
    if (msg.type == MsgType::ctl_shutdown) {
      // Answer first: the shutdown closes this connection too.
      Message bye; bye.type = MsgType::ctl_result; bye.ok = true; bye.text = "shutdown";
      conn->send_frame(encode_message(bye));
      process_control(msg);
      break;
    }
    Message out = process_control(msg);
    if (!conn->send_frame(encode_message(out))) break;
  }
  if (slot) {
    {
      std::lock_guard<std::mutex> lk(workers_mc_);
      slot->connected = false;
      // Only the registered connection's loss takes the worker down; the close
      // of a connection that a newer registration replaced leaves it alone.
      auto it = workers_.find(slot->id.str());
      if (it != workers_.end() && it->second == slot) {
        retired_boots_.insert(slot->id.str() + "/" + slot->boot.str());
        workers_.erase(it);
        std::lock_guard<std::mutex> sk(state_mc_);
        fabric_.on_worker_down(slot->id);
      }
    }
    abort_pending_for_worker(slot);
  }
  // The peer sees the end even while somebody still holds the socket.
  conn->interrupt();
}

void CoordinatorServer::abort_pending_for_worker(const std::shared_ptr<WorkerSlot>& slot) {
  std::vector<std::shared_ptr<Pending>> failed;
  { std::lock_guard<std::mutex> lk(pending_mc_);
    for (auto& kv : pending_) { auto& pd = kv.second; if (pd->slot != slot) continue; std::lock_guard<std::mutex> pk(pd->m); if (!pd->done) { pd->done = true; pd->result.type = MsgType::wk_error; pd->result.ok = false; pd->result.text = "worker disconnected"; failed.push_back(pd); } }
  }
  for (auto& pd : failed) pd->cv.notify_all();
}

Message CoordinatorServer::forward_to_worker(std::uint64_t req_id, const std::string& worker_id, const Message& fwd) {
  std::shared_ptr<WorkerSlot> slot;
  { std::lock_guard<std::mutex> lk(workers_mc_); auto it = workers_.find(worker_id); if (it != workers_.end()) slot = it->second; }
  Message fail; fail.type = MsgType::wk_error; fail.ok = false; fail.text = "unknown or disconnected worker";
  if (!slot || !slot->connected || !slot->sock) return fail;
  auto pend = std::make_shared<Pending>();
  pend->slot = slot;
  { std::lock_guard<std::mutex> lk(pending_mc_); pending_[req_id] = pend; }
  Message f = fwd; f.req_id = req_id;
  // A connection that was lost before the request was registered no longer aborts it.
  if (!slot->connected || !slot->sock->send_frame(encode_message(f))) {
    std::lock_guard<std::mutex> lk(pending_mc_); pending_.erase(req_id);
    fail.text = "send to worker failed"; return fail;
  }
  std::unique_lock<std::mutex> lk(pend->m);
  pend->cv.wait(lk, [&]{ return pend->done; });
  Message result = std::move(pend->result);
  lk.unlock();
  { std::lock_guard<std::mutex> lk2(pending_mc_); pending_.erase(req_id); }
  return result;
}

Message CoordinatorServer::load_instance(const AuthorityFence& fence, const WorkerRecord& dest, DeviceId device, MsgType type, AdapterInstanceId& inst) {
  Message out; out.type = MsgType::ctl_result;
  std::uint64_t bytes = 0;
  {
    std::lock_guard<std::mutex> lk(state_mc_);
    const AdapterDescriptor* ad = fabric_.adapter(fence.adapter);
    bytes = ad ? ad->memory_bytes : 0;
    // Capacity is reserved before anything is loaded: a load that does not
    // fit fails with nothing created and nothing sent to the worker.
    if (bytes > fabric_.capacity().free(ResidencyLocation::device_memory)) {
      out.text = "capacity: device memory exhausted"; return out;
    }
    inst = fabric_.create_instance(fence.adapter, dest.id, dest.boot, device, bytes);
    fabric_.capacity().reserve(ResidencyLocation::device_memory, bytes, inst.str());
    fabric_.residency(inst)->capacity_held = true;
  }
  Message fwd; fwd.type = type; fwd.text = fence.adapter.str(); fwd.text2 = inst.str(); fwd.a = bytes; fwd.payload = encode_fence(fence);
  const Message ack = forward_to_worker(next_req_++, dest.id.str(), fwd);
  LoadCommit commit;
  bool drop = false;
  {
    std::lock_guard<std::mutex> lk(state_mc_);
    commit = fabric_.complete_load(inst, ack.ok, ack.text);
    drop = ack.ok && !commit.committed && !fabric_.resident_on(fence.adapter, dest.id);
  }
  Message cmd; cmd.text = fence.adapter.str();
  if (drop) { cmd.type = MsgType::wk_invalidate; forward_to_worker(next_req_++, dest.id.str(), cmd); }
  if (!commit.superseded.is_nil()) { cmd.type = MsgType::wk_deactivate; forward_to_worker(next_req_++, commit.superseded.str(), cmd); }
  out.ok = commit.committed; out.text = commit.reason; out.text2 = inst.str();
  return out;
}

void CoordinatorServer::drop_on_worker(const ResidencyRecord& rec) {
  bool last = false;
  { std::lock_guard<std::mutex> lk(state_mc_); last = !fabric_.resident_on(rec.adapter_id, rec.worker); }
  Message fwd; fwd.type = last ? MsgType::wk_invalidate : MsgType::wk_deactivate;
  fwd.text = last ? rec.adapter_id.str() : rec.instance.str();
  forward_to_worker(next_req_++, rec.worker.str(), fwd);
  if (!rec.capacity_held) return;
  std::lock_guard<std::mutex> lk(state_mc_);
  fabric_.capacity().release(ResidencyLocation::device_memory, rec.bytes, rec.instance.str());
}

Message CoordinatorServer::process_control(const Message& req) {
  Message out;
  out.type = MsgType::ctl_result;
  auto err = [&](const std::string& m) { out.ok = false; out.text = m; return out; };
  try {
    switch (req.type) {
      case MsgType::ctl_register_adapter: {
        AdapterDescriptor d = deserialize_adapter(req.payload);
        AdapterDescriptor reg;
        { std::lock_guard<std::mutex> lk(state_mc_); reg = fabric_.register_adapter(std::move(d)); }
        out.ok = true; out.text = reg.id.str(); out.a = reg.generation.value();
        out.payload = serialize_adapter(reg);
        return out;
      }
      case MsgType::ctl_validate: {
        CompatibilityTarget t;
        t.base_model = must_parse<BaseModelId>(req.text2);
        t.base_model_revision = must_parse<ModelRevisionId>(req.text3);
        t.policy_generation = PolicyGeneration{1};
        t.runtime_capabilities["fp16"] = "supported";
        t.runtime_capabilities["sm_120"] = "supported";
        CompatibilityReport rep;
        { std::lock_guard<std::mutex> lk(state_mc_); rep = fabric_.validate(must_parse<AdapterId>(req.text), t); }
        out.ok = rep.compatible; out.text = rep.summary;
        const std::string js = to_json(rep); out.payload.assign(js.begin(), js.end());
        return out;
      }
      case MsgType::ctl_load: {
        AuthorityFence fence = decode_fence(req.payload);
        if (!req.text2.empty() && req.text2 != fence.worker.str()) return err("the fence names another worker");
        WorkerRecord dest;
        {
          std::lock_guard<std::mutex> lk(state_mc_);
          auto pre = fabric_.check_fence(fence);
          if (!pre.authorized()) return err(pre.reason);
          dest = *fabric_.worker(fence.worker);
        }
        AdapterInstanceId inst;
        return load_instance(fence, dest, fence.device, MsgType::wk_load, inst);
      }
      case MsgType::ctl_activate: {
        AuthorityFence fence = decode_fence(req.payload);
        if (!req.text2.empty() && req.text2 != fence.worker.str()) return err("the fence names another worker");
        // One activation at a time, and exclusivity is checked before the worker is told to activate.
        std::lock_guard<std::mutex> act(activation_mc_);
        {
          std::lock_guard<std::mutex> lk(state_mc_);
          auto pre = fabric_.check_fence(fence);
          if (!pre.authorized()) { out.ok = false; out.text = pre.reason; return out; }
          if (fabric_.exclusive_conflict(fence.adapter)) {
            out.ok = false; out.text = "authority_conflict: another adapter holds exclusive execution authority"; return out;
          }
          // Only what is loaded and ready on that worker can become active.
          auto resident = fabric_.check_resident(fence, true);
          if (!resident.authorized()) return err(resident.reason);
        }
        const std::string worker_id = fence.worker.str();
        Message fwd; fwd.type = MsgType::wk_activate; fwd.text = fence.adapter.str(); fwd.payload = encode_fence(fence);
        Message ack = forward_to_worker(next_req_++, worker_id, fwd);
        AuthorityCheck chk;
        if (ack.ok) { std::lock_guard<std::mutex> lk(state_mc_); chk = fabric_.bind_authority(fence.adapter, fence); }
        if (ack.ok && !chk.authorized()) {
          // Invalidated or lost meanwhile: the worker must not go on executing it.
          Message undo; undo.type = MsgType::wk_deactivate; undo.text = fence.adapter.str();
          forward_to_worker(next_req_++, worker_id, undo);
        }
        out.ok = ack.ok && chk.authorized();
        out.text = ack.ok ? chk.reason : ack.text;
        return out;
      }
      case MsgType::ctl_deactivate: {
        AdapterId id = must_parse<AdapterId>(req.text);
        // Not together with an activation: the acknowledgement ends the activation it was sent for.
        std::lock_guard<std::mutex> act(activation_mc_);
        std::string target = req.text2;
        {
          std::lock_guard<std::mutex> lk(state_mc_);
          const AdapterAuthorityRecord* ar = fabric_.authority_record(id);
          if (ar && ar->has_authority) {
            if (!target.empty() && target != ar->fence.worker.str()) return err("the adapter is active on another worker");
            target = ar->fence.worker.str();
          }
        }
        Message fwd; fwd.type = MsgType::wk_deactivate; fwd.text = id.str();
        Message ack = forward_to_worker(next_req_++, target, fwd);
        // A completed deactivation ends the activation's execution authority.
        if (ack.ok) { std::lock_guard<std::mutex> lk(state_mc_); fabric_.release_authority(id); }
        out.ok = ack.ok; out.text = ack.ok ? "deactivated" : ack.text;
        return out;
      }
      case MsgType::ctl_migrate: {
        AuthorityFence fence = decode_fence(req.payload);
        // The fence names the source; text2 the worker the adapter moves to.
        WorkerRecord dest;
        AdapterInstanceId source;
        {
          std::lock_guard<std::mutex> lk(state_mc_);
          auto pre = fabric_.check_fence(fence);
          if (pre.authorized()) pre = fabric_.check_resident(fence, true);
          if (!pre.authorized()) return err(pre.reason);
          const WorkerRecord* w = req.text2.empty() ? nullptr : fabric_.worker(must_parse<WorkerId>(req.text2));
          if (!w || !w->connected) return err("unknown or disconnected destination worker");
          dest = *w;
          source = fabric_.authority_record(fence.adapter)->instance;
          const ResidencyRecord& rec = *fabric_.residency(source);
          if (rec.pin_count > 0 || rec.protected_ || rec.active_refs > 0) return err("protected or pinned");
        }
        if (dest.id == fence.worker) { out.ok = true; out.text = "migrated"; out.text2 = source.str(); return out; }
        // The source keeps its state until the destination is ready.
        AdapterInstanceId inst;
        out = load_instance(fence, dest, dest.device, MsgType::wk_migrate, inst);
        if (!out.ok) return out;
        out.text = "migrated";
        std::optional<ResidencyRecord> gone;
        {
          std::lock_guard<std::mutex> lk(state_mc_);
          std::string reason;
          if (auto* rec = fabric_.residency(source)) { gone = *rec; if (!fabric_.evict(source, reason)) gone.reset(); }
        }
        if (gone) drop_on_worker(*gone);
        return out;
      }
      case MsgType::ctl_invalidate: {
        AdapterId id = must_parse<AdapterId>(req.text);
        InvalidationRecord rec;
        std::vector<std::string> targets;
        {
          std::lock_guard<std::mutex> lk(state_mc_);
          if (!fabric_.has_adapter(id)) return err("unknown adapter");
          rec = fabric_.invalidate(id, InvalidationTrigger::manual, req.text4.empty() ? "manual invalidation" : req.text4);
          for (const auto& w : fabric_.holders(id)) targets.push_back(w.str());
        }
        // Every worker that holds the adapter has to know, whichever one was named.
        if (!req.text2.empty() && std::find(targets.begin(), targets.end(), req.text2) == targets.end()) targets.push_back(req.text2);
        Message fwd; fwd.type = MsgType::wk_invalidate; fwd.text = id.str();
        for (const auto& w : targets) forward_to_worker(next_req_++, w, fwd);
        out.ok = true; out.text = "invalidated: " + rec.reason;
        return out;
      }
      case MsgType::ctl_evict: {
        AdapterInstanceId inst = must_parse<AdapterInstanceId>(req.text);
        std::string reason;
        ResidencyRecord gone;
        {
          std::lock_guard<std::mutex> lk(state_mc_);
          if (auto* rec = fabric_.residency(inst)) gone = *rec;
          if (!fabric_.evict(inst, reason)) return err(reason);  // refused: the worker is not told anything
        }
        drop_on_worker(gone);
        out.ok = true; out.text = reason;
        return out;
      }
      case MsgType::ctl_pin: { std::lock_guard<std::mutex> lk(state_mc_); fabric_.pin(must_parse<AdapterInstanceId>(req.text)); out.ok = true; out.text = "pinned"; return out; }
      case MsgType::ctl_unpin: { std::lock_guard<std::mutex> lk(state_mc_); fabric_.unpin(must_parse<AdapterInstanceId>(req.text)); out.ok = true; out.text = "unpinned"; return out; }
      case MsgType::ctl_snapshot: { std::vector<std::uint8_t> snap; { std::lock_guard<std::mutex> lk(state_mc_); snap = serialize_snapshot(fabric_.snapshot()); } out.payload = snap; out.ok = true; out.text = "snapshot"; return out; }
      case MsgType::ctl_list: { std::ostringstream os; { std::lock_guard<std::mutex> lk(state_mc_); auto ads = fabric_.adapters(); for (auto& a : ads) os << a.id.str() << " gen=" << a.generation.value() << " " << a.name << "\n"; } out.ok = true; out.text = os.str(); return out; }
      case MsgType::ctl_compose: {
        std::vector<AdapterId> ids; const std::string payload_str(req.payload.begin(), req.payload.end());
        std::istringstream is(payload_str); std::string s; while (std::getline(is, s, '\n')) if (!s.empty()) ids.push_back(must_parse<AdapterId>(s));
        Composition c; { std::lock_guard<std::mutex> lk(state_mc_); c = fabric_.publish_composition(ids, req.text4.empty() ? "default" : req.text4); }
        out.ok = c.is_valid; out.text = c.digest; out.text2 = c.id.str(); out.a = c.generation.value();
        return out;
      }
      case MsgType::ctl_epoch: { std::uint64_t e; { std::lock_guard<std::mutex> lk(state_mc_); e = fabric_.advance_epoch().value(); } out.ok = true; out.a = e; out.text = std::to_string(e); return out; }
      case MsgType::ctl_capacity: { std::ostringstream os; { std::lock_guard<std::mutex> lk(state_mc_); auto usage = fabric_.capacity().usage(); os << "device_memory=" << usage[ResidencyLocation::device_memory] << " pinned_host=" << usage[ResidencyLocation::pinned_host] << " pageable_host=" << usage[ResidencyLocation::pageable_host] << " process_local=" << usage[ResidencyLocation::process_local] << " node_local=" << usage[ResidencyLocation::node_local] << " persistent_storage=" << usage[ResidencyLocation::persistent_storage]; } out.ok = true; out.text = os.str(); return out; }
      case MsgType::ctl_shutdown: { out.ok = true; out.text = "shutdown"; shutdown_ = true; running_ = false; return out; }
      case MsgType::ping: { out.ok = true; out.type = MsgType::pong; return out; }
      default: return err("unhandled control message");
    }
  } catch (const Error& e) {
    out.ok = false; out.text = std::string(to_string(e.code())) + ": " + e.what();
    return out;
  } catch (const std::exception& e) {
    out.ok = false; out.text = std::string("exception: ") + e.what();
    return out;
  }
}

}  // namespace adapter_fabric
