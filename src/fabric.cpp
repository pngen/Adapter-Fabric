// Adapter Fabric — fabric implementation.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include "adapter_fabric/fabric.hpp"
#include <algorithm>

namespace adapter_fabric {

namespace {
// Locations without a configured limit get the same default as Fabric().
std::map<ResidencyLocation, std::uint64_t> with_default_limits(std::map<ResidencyLocation, std::uint64_t> limits) {
  for (auto loc : {ResidencyLocation::device_memory, ResidencyLocation::pinned_host,
                   ResidencyLocation::pageable_host, ResidencyLocation::process_local,
                   ResidencyLocation::node_local, ResidencyLocation::persistent_storage}) {
    limits.emplace(loc, 1ULL << 40);
  }
  return limits;
}
}  // namespace

Fabric::Fabric() {
  epoch_ = CoordinatorEpoch::none();
  next_adapter_gen_ = AdapterGeneration{1};
  next_composition_gen_ = CompositionGeneration{1};
  for (auto loc : {ResidencyLocation::device_memory, ResidencyLocation::pinned_host,
                   ResidencyLocation::pageable_host, ResidencyLocation::process_local,
                   ResidencyLocation::node_local, ResidencyLocation::persistent_storage}) {
    if (capacity_.limit(loc) == 0) capacity_.set_limit(loc, 1ULL << 40);
  }
}

Fabric::Fabric(std::map<ResidencyLocation, std::uint64_t> limits) : capacity_(with_default_limits(std::move(limits))) {
  epoch_ = CoordinatorEpoch::none();
  next_adapter_gen_ = AdapterGeneration{1};
  next_composition_gen_ = CompositionGeneration{1};
}

AdapterDescriptor Fabric::register_adapter(AdapterDescriptor d) {
  if (d.id.is_nil()) throw Error(ErrorCode::invalid_identity, "adapter id is nil");
  if (d.base_model.is_nil()) throw Error(ErrorCode::invalid_identity, "base model id is nil");
  if (d.base_model_revision.is_nil()) throw Error(ErrorCode::invalid_identity, "base model revision id is nil");
  if (d.artifact_digest.empty()) throw Error(ErrorCode::invalid_argument, "adapter has no artifact digest");
  if (d.memory_bytes == 0) throw Error(ErrorCode::invalid_argument, "adapter declares zero memory footprint");
  if (d.format_version == 0) throw Error(ErrorCode::invalid_argument, "adapter has no format version");
  // What is loaded or active of the generation before this one is stale.
  if (has_adapter(d.id)) invalidate(d.id, InvalidationTrigger::adapter_revision_change, "a new generation was registered");
  d.generation = next_adapter_gen_;
  next_adapter_gen_ = next_adapter_gen_.next();
  adapters_[d.id.str()] = d;
  return d;
}

bool Fabric::has_adapter(AdapterId id) const { return adapters_.find(id.str()) != adapters_.end(); }
const AdapterDescriptor* Fabric::adapter(AdapterId id) const {
  auto it = adapters_.find(id.str());
  return it == adapters_.end() ? nullptr : &it->second;
}
std::vector<AdapterDescriptor> Fabric::adapters() const {
  std::vector<AdapterDescriptor> out;
  for (const auto& kv : adapters_) out.push_back(kv.second);
  return out;
}

CompatibilityReport Fabric::validate(AdapterId id, const CompatibilityTarget& target) const {
  const AdapterDescriptor* d = adapter(id);
  if (!d) throw Error(ErrorCode::not_found, "unknown adapter");
  return evaluate_compatibility(*d, target);
}

Composition Fabric::publish_composition(const std::vector<AdapterId>& ordered, std::string policy) {
  if (ordered.empty()) throw Error(ErrorCode::invalid_composition, "empty composition");
  const AdapterDescriptor* first = adapter(ordered[0]);
  if (!first) throw Error(ErrorCode::not_found, "unknown adapter in composition");
  CompositionBuilder b(first->base_model, first->base_model_revision, std::move(policy), next_composition_gen_);
  for (const auto& id : ordered) {
    const AdapterDescriptor* d = adapter(id);
    if (!d) throw Error(ErrorCode::not_found, "unknown adapter in composition");
    b.add(*d);
  }
  Composition c = b.build();
  compositions_[c.id.str()] = c;
  next_composition_gen_ = next_composition_gen_.next();
  return c;
}

const Composition* Fabric::composition(CompositionId id) const {
  auto it = compositions_.find(id.str());
  return it == compositions_.end() ? nullptr : &it->second;
}
std::vector<Composition> Fabric::compositions() const {
  std::vector<Composition> out;
  for (const auto& kv : compositions_) out.push_back(kv.second);
  return out;
}

void Fabric::register_worker(WorkerRecord rec) { workers_[rec.id.str()] = std::move(rec); }
const WorkerRecord* Fabric::worker(WorkerId id) const {
  auto it = workers_.find(id.str());
  return it == workers_.end() ? nullptr : &it->second;
}
std::vector<WorkerRecord> Fabric::workers() const {
  std::vector<WorkerRecord> out;
  for (const auto& kv : workers_) out.push_back(kv.second);
  return out;
}

AdapterInstanceId Fabric::create_instance(AdapterId adapter_id, WorkerId worker, WorkerBootId boot, DeviceId device, std::uint64_t bytes) {
  const AdapterDescriptor* d = adapter(adapter_id);
  if (!d) throw Error(ErrorCode::not_found, "unknown adapter");
  if (d->validation != ValidationState::valid) throw Error(ErrorCode::precondition_error, "adapter artifact is not validated");
  AdapterInstanceId inst = AdapterInstanceId::generate();
  ResidencyRecord rec;
  rec.instance = inst;
  rec.adapter_id = adapter_id;
  rec.adapter_generation = d->generation;
  rec.residency_generation = ResidencyGeneration{1};
  rec.location = ResidencyLocation::device_memory;
  rec.bytes = bytes;
  rec.worker = worker;
  rec.boot = boot;
  rec.epoch = epoch_;
  rec.device = device;
  residencies_[inst.str()] = rec;
  // What is ready or active stays authoritative until the new instance is
  // committed by complete_load().
  const auto cur = authority_.find(adapter_id.str());
  if (cur == authority_.end() || !has_instance(cur->second.instance) ||
      (!cur->second.has_authority && cur->second.lifecycle.state() != LifecycleState::ready)) {
    authority_[adapter_id.str()] = loading_record(rec, d->base_model_revision);
  }
  return inst;
}

AdapterAuthorityRecord Fabric::loading_record(const ResidencyRecord& rec, ModelRevisionId base) const {
  AdapterAuthorityRecord ar;
  ar.adapter = rec.adapter_id;
  ar.instance = rec.instance;
  ar.lifecycle = Lifecycle(LifecycleState::loading);
  ar.residency_generation = rec.residency_generation;
  ar.fence.adapter = rec.adapter_id; ar.fence.epoch = rec.epoch;
  ar.fence.adapter_generation = rec.adapter_generation; ar.fence.base_model_revision = base;
  ar.fence.worker = rec.worker; ar.fence.boot = rec.boot; ar.fence.device = rec.device;
  ar.fence.residency_generation = rec.residency_generation;
  ar.fence.composition_generation = CompositionGeneration{1};
  ar.fence.artifact_generation = ArtifactGeneration{1};
  return ar;
}

LoadCommit Fabric::complete_load(AdapterInstanceId inst, bool loaded, std::string reason) {
  LoadCommit out;
  auto it = residencies_.find(inst.str());
  if (it == residencies_.end()) { out.reason = "instance evicted while loading"; return out; }
  ResidencyRecord& rec = it->second;
  const WorkerRecord* w = worker(rec.worker);
  if (loaded && rec.stale) { loaded = false; reason = "adapter invalidated while loading"; }
  if (loaded && (!w || !w->connected || w->boot != rec.boot)) { loaded = false; reason = "worker lost while loading"; }
  auto cur = authority_.find(rec.adapter_id.str());
  if (!loaded) {
    // Nothing of a failed load stays; an instance that was ready before does.
    if (cur != authority_.end() && cur->second.instance == inst) authority_.erase(cur);
    release_capacity(rec);
    residencies_.erase(it);
    out.reason = std::move(reason);
    return out;
  }
  rec.ready = true;
  if (cur != authority_.end() && cur->second.has_authority) {
    out.superseded = cur->second.fence.worker;
    end_activation(cur->second, LifecycleState::ready);
  }
  AdapterAuthorityRecord ar = loading_record(rec, adapter(rec.adapter_id)->base_model_revision);
  ar.lifecycle.set_state(LifecycleState::ready);
  authority_[rec.adapter_id.str()] = ar;
  out.committed = true;
  out.reason = "loaded";
  return out;
}

bool Fabric::resident_on(AdapterId adapter, WorkerId worker) const {
  for (const auto& kv : residencies_)
    if (kv.second.adapter_id == adapter && kv.second.worker == worker) return true;
  return false;
}

std::vector<WorkerId> Fabric::holders(AdapterId adapter) const {
  std::vector<WorkerId> out;
  for (const auto& kv : residencies_)
    if (kv.second.adapter_id == adapter && std::find(out.begin(), out.end(), kv.second.worker) == out.end())
      out.push_back(kv.second.worker);
  return out;
}

bool Fabric::has_instance(AdapterInstanceId inst) const { return residencies_.find(inst.str()) != residencies_.end(); }
const AdapterAuthorityRecord* Fabric::authority_record(AdapterId adapter) const {
  auto it = authority_.find(adapter.str());
  return it == authority_.end() ? nullptr : &it->second;
}
ResidencyRecord* Fabric::residency(AdapterInstanceId inst) {
  auto it = residencies_.find(inst.str());
  return it == residencies_.end() ? nullptr : &it->second;
}

AuthorityCheck Fabric::check_fence(const AuthorityFence& fence) const {
  const AdapterDescriptor* d = adapter(fence.adapter);
  if (!d || fence.adapter.is_nil()) return AuthorityCheck{AuthorityVerdict::unknown, "unknown or nil adapter"};
  if (fence.epoch != epoch_) return AuthorityCheck{AuthorityVerdict::stale_epoch, "coordinator epoch mismatch"};
  if (fence.adapter_generation != d->generation) return AuthorityCheck{AuthorityVerdict::stale_adapter_generation, "adapter generation mismatch"};
  if (fence.base_model_revision != d->base_model_revision) return AuthorityCheck{AuthorityVerdict::stale_base_model, "base model revision mismatch"};
  const WorkerRecord* w = worker(fence.worker);
  if (!w) return AuthorityCheck{AuthorityVerdict::stale_worker, "unknown worker"};
  if (!w->connected) return AuthorityCheck{AuthorityVerdict::stale_worker, "worker not connected"};
  if (fence.worker.is_nil() || fence.boot.is_nil() || fence.attempt.is_nil())
    return AuthorityCheck{AuthorityVerdict::unknown, "incomplete fence"};
  if (fence.boot != w->boot) return AuthorityCheck{AuthorityVerdict::stale_boot, "worker boot mismatch"};
  if (!fence.node.is_nil() && !w->node.is_nil() && fence.node != w->node)
    return AuthorityCheck{AuthorityVerdict::stale_worker, "node mismatch"};
  if (retired_attempts_.count(fence.adapter.str() + "/" + fence.attempt.str()) != 0)
    return AuthorityCheck{AuthorityVerdict::stale_attempt, "the attempt's activation has ended"};
  auto ai = current_attempt_.find(fence.adapter.str());
  if (ai != current_attempt_.end() && ai->second != fence.attempt) return AuthorityCheck{AuthorityVerdict::stale_attempt, "attempt mismatch"};
  const AdapterAuthorityRecord* ar = authority_record(fence.adapter);
  const ResidencyGeneration rgen = ar ? ar->fence.residency_generation : ResidencyGeneration{1};
  CompositionGeneration cgen{1};
  if (!fence.composition.is_nil()) {
    const Composition* c = composition(fence.composition);
    if (!c) return AuthorityCheck{AuthorityVerdict::stale_composition_generation, "unknown composition"};
    bool member = false;
    for (const auto& m : c->members) {
      const AdapterDescriptor* md = adapter(m.adapter_id);
      if (!md || md->generation != m.generation)
        return AuthorityCheck{AuthorityVerdict::stale_composition_generation, "the composition has a stale member"};
      if (m.adapter_id == fence.adapter) member = true;
    }
    if (!member) return AuthorityCheck{AuthorityVerdict::stale_composition_generation, "adapter is not a member of the composition"};
    cgen = c->generation;
  }
  const ArtifactGeneration agen = ar ? ar->fence.artifact_generation : ArtifactGeneration{1};
  if (fence.residency_generation != rgen) return AuthorityCheck{AuthorityVerdict::stale_residency_generation, "residency generation mismatch"};
  if (fence.composition_generation != cgen) return AuthorityCheck{AuthorityVerdict::stale_composition_generation, "composition generation mismatch"};
  if (fence.artifact_generation != agen) return AuthorityCheck{AuthorityVerdict::stale_artifact_generation, "artifact generation mismatch"};
  return AuthorityCheck{AuthorityVerdict::authorized, "fence current"};
}

AuthorityCheck Fabric::check_resident(const AuthorityFence& fence, bool require_ready) const {
  const AdapterAuthorityRecord* ar = authority_record(fence.adapter);
  const auto it = ar ? residencies_.find(ar->instance.str()) : residencies_.end();
  if (it == residencies_.end()) return AuthorityCheck{AuthorityVerdict::unknown, "adapter is not loaded"};
  const ResidencyRecord& r = it->second;
  if (r.stale || ar->lifecycle.state() == LifecycleState::invalidated)
    return AuthorityCheck{AuthorityVerdict::stale_residency_generation, "activation invalidated; reload required"};
  if (r.adapter_generation != fence.adapter_generation)
    return AuthorityCheck{AuthorityVerdict::stale_adapter_generation, "another adapter generation is loaded"};
  if (r.worker != fence.worker) return AuthorityCheck{AuthorityVerdict::stale_worker, "adapter is loaded on another worker"};
  if (r.boot != fence.boot) return AuthorityCheck{AuthorityVerdict::stale_boot, "adapter was loaded under another worker boot"};
  if (!r.device.is_nil() && r.device != fence.device)
    return AuthorityCheck{AuthorityVerdict::stale_worker, "adapter is loaded on another device"};
  if (require_ready && !r.ready) return AuthorityCheck{AuthorityVerdict::unknown, "adapter is not ready"};
  return AuthorityCheck{AuthorityVerdict::authorized, "resident"};
}

AuthorityCheck Fabric::bind_authority(AdapterId id, const AuthorityFence& fence) {
  if (fence.adapter != id) return AuthorityCheck{AuthorityVerdict::unknown, "fence names another adapter"};
  AuthorityCheck check = check_fence(fence);
  if (!check.authorized()) return check;
  if (active_fence_ && active_fence_->adapter != id) {
    throw Error(ErrorCode::authority_conflict, "another adapter holds exclusive execution authority");
  }
  auto it = authority_.find(id.str());
  if (it == authority_.end()) throw Error(ErrorCode::not_found, "no authority record for adapter");
  // Authority is only given to what is loaded where the fence says, and an
  // invalidated activation is not bound again until the adapter is reloaded.
  if (AuthorityCheck resident = check_resident(fence, false); !resident.authorized()) return resident;
  it->second.fence = fence;
  it->second.has_authority = true;
  it->second.active = true;
  it->second.lifecycle.set_state(LifecycleState::active);
  current_attempt_[id.str()] = fence.attempt;
  active_fence_ = fence;
  return check;
}


AuthorityCheck Fabric::reuse_safe(const AuthorityFence& fence) const {
  AuthorityCheck check = check_fence(fence);
  if (!check.authorized()) return check;
  const AdapterAuthorityRecord* ar = authority_record(fence.adapter);
  if (!ar || !ar->has_authority) return AuthorityCheck{AuthorityVerdict::unknown, "no authority for reuse"};
  if (check_resident(fence, true).authorized()) return AuthorityCheck{AuthorityVerdict::authorized, "reuse permitted: current and resident"};
  return AuthorityCheck{AuthorityVerdict::unknown, "reuse denied: not resident/ready"};
}

bool Fabric::exclusive_conflict(AdapterId id) const { return active_fence_ && active_fence_->adapter != id; }

void Fabric::end_activation(AdapterAuthorityRecord& ar, LifecycleState to) {
  const std::string key = ar.adapter.str();
  // The ended activation's attempt never activates again; a new activation brings its own.
  if (auto at = current_attempt_.find(key); at != current_attempt_.end()) {
    retired_attempts_.insert(key + "/" + at->second.str());
    current_attempt_.erase(at);
  }
  if (active_fence_ && active_fence_->adapter == ar.adapter) active_fence_.reset();
  ar.active = false;
  ar.has_authority = false;
  ar.lifecycle.set_state(to);
}

void Fabric::release_authority(AdapterId id) {
  // Without an activation there is nothing to end: an invalidated adapter stays invalidated.
  auto it = authority_.find(id.str());
  if (it != authority_.end() && it->second.has_authority) end_activation(it->second, LifecycleState::ready);
}

void Fabric::release_capacity(ResidencyRecord& rec) {
  if (!rec.capacity_held) return;
  capacity_.release(ResidencyLocation::device_memory, rec.bytes, rec.instance.str());
  rec.capacity_held = false;
}

InvalidationRecord Fabric::invalidate(AdapterId id, InvalidationTrigger trigger, std::string reason) {
  InvalidationRecord rec;
  rec.trigger = trigger;
  rec.adapter = id;
  rec.reason = std::move(reason);
  rec.epoch = epoch_;
  const AdapterDescriptor* d = adapter(id);
  if (d) rec.prior_generation = d->generation;
  invalidation_log_.push_back(rec);
  if (auto it = authority_.find(id.str()); it != authority_.end()) end_activation(it->second, LifecycleState::invalidated);
  for (auto& kv : residencies_)
    if (kv.second.adapter_id == id) { kv.second.ready = false; kv.second.stale = true; }
  return rec;
}

bool Fabric::evict(AdapterInstanceId inst, std::string& reason) {
  auto it = residencies_.find(inst.str());
  if (it == residencies_.end()) { reason = "no such instance"; return false; }
  if (it->second.active_refs > 0) { reason = "active references"; return false; }
  if (it->second.pin_count > 0 || it->second.protected_) { reason = "protected or pinned"; return false; }
  // The instance that holds execution authority is not evicted.
  auto ar = authority_.find(it->second.adapter_id.str());
  if (ar != authority_.end() && ar->second.instance == inst) {
    if (ar->second.has_authority) { reason = "active"; return false; }
    ar->second.lifecycle.set_state(LifecycleState::evicted);
  }
  residencies_.erase(it);
  reason = "evicted";
  return true;
}

void Fabric::pin(AdapterInstanceId inst) {
  auto it = residencies_.find(inst.str());
  if (it == residencies_.end()) throw Error(ErrorCode::not_found, "no such instance");
  it->second.pin_count += 1;
  it->second.protected_ = true;
}

void Fabric::unpin(AdapterInstanceId inst) {
  auto it = residencies_.find(inst.str());
  if (it == residencies_.end()) throw Error(ErrorCode::not_found, "no such instance");
  if (it->second.pin_count > 0) it->second.pin_count -= 1;
  if (it->second.pin_count == 0) it->second.protected_ = false;
}

FabricSnapshot Fabric::snapshot() const {
  FabricSnapshot s;
  s.epoch = epoch_;
  s.next_adapter_generation = next_adapter_gen_;
  s.next_composition_generation = next_composition_gen_;
  for (const auto& kv : adapters_) s.adapters.push_back(kv.second);
  for (const auto& kv : compositions_) s.compositions.push_back(kv.second);
  for (const auto& kv : workers_) s.workers.push_back(kv.second);
  return s;
}

void Fabric::recover(const FabricSnapshot& s) {
  // The recovered coordinator is a new authority: fences issued before the restart are stale.
  // Nothing of the state before the recovery keeps authority or capacity.
  epoch_ = std::max(epoch_, s.epoch).next();
  next_adapter_gen_ = std::max({next_adapter_gen_, s.next_adapter_generation, AdapterGeneration{1}});
  next_composition_gen_ = std::max({next_composition_gen_, s.next_composition_generation, CompositionGeneration{1}});
  authority_.clear();
  for (auto& kv : residencies_) release_capacity(kv.second);
  residencies_.clear();
  current_attempt_.clear();
  retired_attempts_.clear();
  active_fence_.reset();
  adapters_.clear();
  for (const auto& a : s.adapters) adapters_[a.id.str()] = a;
  compositions_.clear();
  for (const auto& c : s.compositions) compositions_[c.id.str()] = c;
  workers_.clear();
  // A recovered worker is not connected until it registers again.
  for (const auto& w : s.workers) {
    WorkerRecord rec = w;
    rec.connected = false;
    workers_[w.id.str()] = rec;
  }
}

void Fabric::on_worker_down(WorkerId id) {
  for (auto& kv : authority_) {
    if (kv.second.fence.worker == id) end_activation(kv.second, LifecycleState::invalidated);
  }
  for (auto& kv : residencies_) {
    if (kv.second.worker == id) { kv.second.ready = false; kv.second.stale = true; release_capacity(kv.second); }
  }
  auto it = workers_.find(id.str());
  if (it != workers_.end()) it->second.connected = false;
  if (active_fence_ && active_fence_->worker == id) active_fence_.reset();
}

void Fabric::on_worker_restart(WorkerId id, WorkerBootId new_boot) {
  for (auto& kv : authority_) {
    if (kv.second.fence.worker == id && kv.second.fence.boot != new_boot) end_activation(kv.second, LifecycleState::invalidated);
  }
  for (auto& kv : residencies_) {
    if (kv.second.worker == id && kv.second.boot != new_boot) {
      kv.second.ready = false;
      kv.second.stale = true;
      kv.second.migration = MigrationState::none;
      release_capacity(kv.second);
    }
  }
  if (active_fence_ && active_fence_->worker == id && active_fence_->boot != new_boot) active_fence_.reset();
}

}  // namespace adapter_fabric