// Adapter Fabric — regression tests for activation authority, eviction,
// recovery and load capacity accounting.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include "test.hpp"
#include "fixtures.hpp"
#include "adapter_fabric/coordinator.hpp"
#include "adapter_fabric/fabric.hpp"
#include "adapter_fabric/persistence.hpp"
#include "adapter_fabric/protocol.hpp"

using namespace adapter_fabric;
namespace fx = af_test_fixture;

namespace {

WorkerRecord make_worker() {
  WorkerRecord w;
  w.id = WorkerId::generate(); w.boot = WorkerBootId::generate(); w.connected = true; w.device = DeviceId::generate();
  return w;
}

AuthorityFence fence_for(const Fabric& f, const AdapterDescriptor& d, const WorkerRecord& w, DeviceId dev, AttemptId attempt) {
  AuthorityFence fence;
  fence.adapter = d.id; fence.adapter_generation = d.generation; fence.base_model_revision = d.base_model_revision;
  fence.epoch = f.epoch(); fence.worker = w.id; fence.boot = w.boot; fence.attempt = attempt; fence.device = dev;
  fence.residency_generation = ResidencyGeneration{1}; fence.composition_generation = CompositionGeneration{1};
  fence.artifact_generation = ArtifactGeneration{1};
  return fence;
}

}  // namespace

AF_TEST_CASE(regression_invalidated_activation_cannot_be_rebound) {
  Fabric f;
  auto bm = fx::base(); auto mr = fx::rev();
  AdapterDescriptor d = f.register_adapter(fx::make_lora("a", bm, mr));
  WorkerRecord w = make_worker(); f.register_worker(w);
  DeviceId dev = DeviceId::generate();
  f.create_instance(d.id, w.id, w.boot, dev, d.memory_bytes);
  AuthorityFence first = fence_for(f, d, w, dev, AttemptId::generate());
  AF_CHECK(f.bind_authority(d.id, first).authorized());
  f.invalidate(d.id, InvalidationTrigger::manual, "manual");
  // Replaying the invalidated activation does not restore its authority.
  AF_CHECK(!f.bind_authority(d.id, first).authorized());
  AF_CHECK(!f.authority_record(d.id)->active);
  // After a reload, a fresh activation attempt is accepted.
  f.create_instance(d.id, w.id, w.boot, dev, d.memory_bytes);
  AuthorityFence fresh = fence_for(f, d, w, dev, AttemptId::generate());
  AF_CHECK(f.bind_authority(d.id, fresh).authorized());
}

AF_TEST_CASE(regression_active_instance_not_evicted) {
  Fabric f;
  auto bm = fx::base(); auto mr = fx::rev();
  AdapterDescriptor d = f.register_adapter(fx::make_lora("a", bm, mr));
  WorkerRecord w = make_worker(); f.register_worker(w);
  DeviceId dev = DeviceId::generate();
  AdapterInstanceId inst = f.create_instance(d.id, w.id, w.boot, dev, d.memory_bytes);
  AF_CHECK(f.bind_authority(d.id, fence_for(f, d, w, dev, AttemptId::generate())).authorized());
  std::string reason;
  AF_CHECK(!f.evict(inst, reason));
  AF_CHECK(f.has_instance(inst));
}

AF_TEST_CASE(regression_recovery_does_not_restore_authority) {
  Fabric f1;
  auto bm = fx::base(); auto mr = fx::rev();
  AdapterDescriptor d = f1.register_adapter(fx::make_lora("a", bm, mr));
  WorkerRecord w = make_worker(); f1.register_worker(w);
  DeviceId dev = DeviceId::generate();
  f1.create_instance(d.id, w.id, w.boot, dev, d.memory_bytes);
  AuthorityFence before = fence_for(f1, d, w, dev, AttemptId::generate());
  AF_CHECK(f1.bind_authority(d.id, before).authorized());

  Fabric f2;
  f2.recover(deserialize_snapshot(serialize_snapshot(f1.snapshot())));
  // A fence issued before the restart is not current, and the worker is not
  // connected until it registers with the recovered coordinator.
  AF_CHECK(!f2.check_fence(before).authorized());
  f2.create_instance(d.id, w.id, w.boot, dev, d.memory_bytes);
  AF_CHECK(!f2.bind_authority(d.id, before).authorized());
  AF_CHECK(f2.worker(w.id) != nullptr && !f2.worker(w.id)->connected);
}

AF_TEST_CASE(regression_default_coordinator_capacity) {
  CoordinatorServer server(23990);  // never started: no listener
  AF_CHECK(server.fabric().capacity().limit(ResidencyLocation::device_memory) > 0);
}

AF_TEST_CASE(regression_load_reserves_capacity_before_loading) {
  CoordinatorServer server(23991, {{ResidencyLocation::device_memory, 4096}});  // never started
  auto bm = fx::base(); auto mr = fx::rev();
  Message reg; reg.type = MsgType::ctl_register_adapter; reg.payload = serialize_adapter(fx::make_lora("big", bm, mr, 8192));
  Message r = server.process_control(reg);
  AF_CHECK(r.ok);
  if (!r.ok) return;
  AdapterDescriptor d = deserialize_adapter(r.payload);
  WorkerRecord w = make_worker(); server.fabric().register_worker(w);
  Message load; load.type = MsgType::ctl_load; load.text = d.id.str(); load.text2 = w.id.str();
  load.payload = encode_fence(fence_for(server.fabric(), d, w, DeviceId::generate(), AttemptId::generate()));
  AF_CHECK(!server.process_control(load).ok);
  // A load that does not fit creates nothing and holds nothing.
  AF_CHECK(server.fabric().authority_record(d.id) == nullptr);
  AF_CHECK(server.fabric().capacity().is_clean());
}

AF_TEST_CASE(regression_new_generation_needs_a_reload) {
  Fabric f;
  auto bm = fx::base(); auto mr = fx::rev();
  AdapterDescriptor d = f.register_adapter(fx::make_lora("a", bm, mr));
  WorkerRecord w = make_worker(); f.register_worker(w);
  DeviceId dev = DeviceId::generate();
  f.create_instance(d.id, w.id, w.boot, dev, d.memory_bytes);
  AF_CHECK(f.bind_authority(d.id, fence_for(f, d, w, dev, AttemptId::generate())).authorized());
  AdapterDescriptor d2 = f.register_adapter(d);
  AF_CHECK(d2.generation > d.generation);
  AF_CHECK(!f.authority_record(d.id)->active);
  // The bytes that are loaded are those of the generation before.
  AF_CHECK(!f.bind_authority(d.id, fence_for(f, d2, w, dev, AttemptId::generate())).authorized());
  f.create_instance(d.id, w.id, w.boot, dev, d.memory_bytes);
  AF_CHECK(f.bind_authority(d.id, fence_for(f, d2, w, dev, AttemptId::generate())).authorized());
}

AF_TEST_CASE(regression_authority_only_where_it_is_loaded) {
  Fabric f;
  auto bm = fx::base(); auto mr = fx::rev();
  AdapterDescriptor d = f.register_adapter(fx::make_lora("a", bm, mr));
  AdapterDescriptor other = f.register_adapter(fx::make_lora("b", bm, mr));
  WorkerRecord a = make_worker(), b = make_worker();
  f.register_worker(a); f.register_worker(b);
  DeviceId dev = DeviceId::generate();
  AdapterInstanceId inst = f.create_instance(d.id, a.id, a.boot, dev, d.memory_bytes);
  AF_CHECK(!f.bind_authority(d.id, fence_for(f, d, b, dev, AttemptId::generate())).authorized());
  AF_CHECK(!f.bind_authority(d.id, fence_for(f, d, a, DeviceId::generate(), AttemptId::generate())).authorized());
  f.create_instance(other.id, a.id, a.boot, dev, other.memory_bytes);
  AF_CHECK(!f.bind_authority(d.id, fence_for(f, other, a, dev, AttemptId::generate())).authorized());
  f.residency(inst)->ready = true;
  const AuthorityFence good = fence_for(f, d, a, dev, AttemptId::generate());
  AF_CHECK(f.bind_authority(d.id, good).authorized());
  AF_CHECK(f.reuse_safe(good).authorized());
  AuthorityFence elsewhere = good; elsewhere.worker = b.id; elsewhere.boot = b.boot;
  AF_CHECK(!f.reuse_safe(elsewhere).authorized());
}

AF_TEST_CASE(regression_ended_attempt_cannot_activate_again) {
  Fabric f;
  auto bm = fx::base(); auto mr = fx::rev();
  AdapterDescriptor d = f.register_adapter(fx::make_lora("a", bm, mr));
  WorkerRecord w = make_worker(); f.register_worker(w);
  DeviceId dev = DeviceId::generate();
  f.create_instance(d.id, w.id, w.boot, dev, d.memory_bytes);
  const AuthorityFence first = fence_for(f, d, w, dev, AttemptId::generate());
  AF_CHECK(f.bind_authority(d.id, first).authorized());
  f.release_authority(d.id);
  AF_CHECK(f.check_fence(first).verdict == AuthorityVerdict::stale_attempt);
  AF_CHECK(!f.bind_authority(d.id, first).authorized());
  AF_CHECK(f.bind_authority(d.id, fence_for(f, d, w, dev, AttemptId::generate())).authorized());
}

AF_TEST_CASE(regression_release_does_not_revive_an_invalidated_adapter) {
  Fabric f;
  auto bm = fx::base(); auto mr = fx::rev();
  AdapterDescriptor d = f.register_adapter(fx::make_lora("a", bm, mr));
  WorkerRecord w = make_worker(); f.register_worker(w);
  DeviceId dev = DeviceId::generate();
  f.create_instance(d.id, w.id, w.boot, dev, d.memory_bytes);
  AF_CHECK(f.bind_authority(d.id, fence_for(f, d, w, dev, AttemptId::generate())).authorized());
  f.invalidate(d.id, InvalidationTrigger::manual, "manual");
  f.release_authority(d.id);
  AF_CHECK(!f.bind_authority(d.id, fence_for(f, d, w, dev, AttemptId::generate())).authorized());
}

AF_TEST_CASE(regression_composition_and_node_are_fenced) {
  Fabric f;
  auto bm = fx::base(); auto mr = fx::rev();
  AdapterDescriptor a = f.register_adapter(fx::make_lora("a", bm, mr));
  AdapterDescriptor b = fx::make_lora("b", bm, mr); b.targets[0].name = "v_proj"; b = f.register_adapter(b);
  AdapterDescriptor out = f.register_adapter(fx::make_lora("c", bm, mr));
  WorkerRecord w = make_worker(); w.node = NodeId::generate(); f.register_worker(w);
  DeviceId dev = DeviceId::generate();
  f.publish_composition({b.id}, "p");
  const Composition c = f.publish_composition({a.id, b.id}, "p");
  AuthorityFence fence = fence_for(f, a, w, dev, AttemptId::generate());
  fence.composition = c.id; fence.composition_generation = c.generation;
  AF_CHECK(f.check_fence(fence).authorized());
  AuthorityFence bad = fence; bad.composition = CompositionId::generate();
  AF_CHECK(!f.check_fence(bad).authorized());
  bad = fence; bad.composition_generation = CompositionGeneration{1};
  AF_CHECK(!f.check_fence(bad).authorized());
  bad = fence_for(f, out, w, dev, AttemptId::generate()); bad.composition = c.id; bad.composition_generation = c.generation;
  AF_CHECK(!f.check_fence(bad).authorized());
  bad = fence; bad.node = NodeId::generate();
  AF_CHECK(!f.check_fence(bad).authorized());
  bad.node = w.node;
  AF_CHECK(f.check_fence(bad).authorized());
  f.register_adapter(b);  // a member moves on: the composition is stale
  AF_CHECK(!f.check_fence(fence).authorized());
}

AF_TEST_CASE(regression_recovery_into_a_used_fabric) {
  Fabric saved;
  auto bm = fx::base(); auto mr = fx::rev();
  AdapterDescriptor d = saved.register_adapter(fx::make_lora("a", bm, mr));
  const auto snap = saved.snapshot();

  Fabric f;
  for (int i = 0; i < 5; ++i) f.advance_epoch();
  const CoordinatorEpoch before = f.epoch();
  AdapterDescriptor mine = f.register_adapter(fx::make_lora("b", bm, mr));
  WorkerRecord w = make_worker(); f.register_worker(w);
  DeviceId dev = DeviceId::generate();
  AdapterInstanceId inst = f.create_instance(mine.id, w.id, w.boot, dev, mine.memory_bytes);
  f.capacity().reserve(ResidencyLocation::device_memory, mine.memory_bytes, inst.str());
  f.residency(inst)->capacity_held = true;
  AF_CHECK(f.bind_authority(mine.id, fence_for(f, mine, w, dev, AttemptId::generate())).authorized());
  f.recover(deserialize_snapshot(serialize_snapshot(snap)));
  AF_CHECK_MSG(f.epoch() > before, "the epoch never goes back");
  AF_CHECK(f.authority_record(mine.id) == nullptr);
  AF_CHECK(!f.has_instance(inst));
  AF_CHECK(f.capacity().is_clean());
  AF_CHECK_MSG(!f.exclusive_conflict(d.id), "no activation of the time before the recovery is left");
}

AF_TEST_CASE(regression_capacity_after_a_lower_limit) {
  CapacityAccountant cap({{ResidencyLocation::device_memory, 1000}});
  cap.reserve(ResidencyLocation::device_memory, 800, "a");
  cap.set_limit(ResidencyLocation::device_memory, 500);
  AF_CHECK_THROWS(cap.reserve(ResidencyLocation::device_memory, 100, "b"));
  AF_CHECK_EQ(cap.used(ResidencyLocation::device_memory), 800);
}

AF_TEST_CASE(regression_capacity_adjust_grows_a_reservation) {
  CapacityAccountant cap({{ResidencyLocation::device_memory, 1000}});
  cap.reserve(ResidencyLocation::device_memory, 100, "a");
  AF_CHECK_NOTHROW(cap.adjust(ResidencyLocation::device_memory, 50, "a"));
  AF_CHECK_EQ(cap.used(ResidencyLocation::device_memory), 150);
  AF_CHECK_THROWS(cap.adjust(ResidencyLocation::device_memory, 900, "a"));
  cap.adjust(ResidencyLocation::device_memory, -150, "a");
  AF_CHECK(cap.is_clean());
}

AF_TEST_CASE(regression_snapshot_state_must_be_possible) {
  Fabric f;
  auto bm = fx::base(); auto mr = fx::rev();
  AdapterDescriptor a = f.register_adapter(fx::make_lora("a", bm, mr));
  WorkerRecord w = make_worker(); f.register_worker(w);
  f.publish_composition({a.id}, "p");
  const FabricSnapshot good = f.snapshot();
  AF_CHECK_NOTHROW(deserialize_snapshot(serialize_snapshot(good)));
  auto refused = [&](auto change) {
    FabricSnapshot s = good;
    change(s);
    try { deserialize_snapshot(serialize_snapshot(s)); } catch (const Error&) { return true; }
    return false;
  };
  AF_CHECK(refused([](FabricSnapshot& s) { s.adapters[0].id = AdapterId::nil(); s.compositions.clear(); }));
  AF_CHECK(refused([](FabricSnapshot& s) { s.adapters[0].memory_bytes = 0; s.compositions.clear(); }));
  AF_CHECK(refused([](FabricSnapshot& s) { s.next_adapter_generation = s.adapters[0].generation; }));
  AF_CHECK(refused([](FabricSnapshot& s) { s.next_composition_generation = s.compositions[0].generation; }));
  AF_CHECK(refused([](FabricSnapshot& s) { s.epoch = CoordinatorEpoch{UINT64_MAX}; }));
  AF_CHECK(refused([](FabricSnapshot& s) { s.workers[0].id = WorkerId::nil(); }));
  AF_CHECK(refused([](FabricSnapshot& s) { s.adapters.clear(); }));
  AF_CHECK(refused([](FabricSnapshot& s) {
    auto& c = s.compositions[0]; c.members[0].kind = static_cast<AdapterKind>(77);
    c.digest = CompositionBuilder::compute_digest(c.members, c.policy);
  }));
  AF_CHECK(refused([&](FabricSnapshot& s) { s.adapters[0].base_model = fx::base(); }));
  // What cannot be read back is not written.
  FabricSnapshot big = good;
  big.adapters[0].targets[0].shape.assign(65, 1);
  AF_CHECK_THROWS(serialize_snapshot(big));
}

AF_TEST_CASE(regression_composition_size_does_not_wrap) {
  auto bm = fx::base(); auto mr = fx::rev();
  auto a = fx::make_lora("a", bm, mr, UINT64_MAX - 10);
  auto b = fx::make_lora("b", bm, mr, 100); b.targets[0].name = "v_proj";
  CompositionBuilder builder(bm, mr, "p", CompositionGeneration{1});
  builder.add(a); builder.add(b);
  AF_CHECK_THROWS(builder.build());
}

AF_TEST_CASE(regression_compatibility_reads_every_declared_factor) {
  auto bm = fx::base(); auto mr = fx::rev();
  const auto target = fx::target(bm, mr);
  auto d = fx::make_lora("a", bm, mr);
  d.constraints = {{"architecture", "llama"}, {"device_arch", "sm_120"}};
  d.policy_generation = PolicyGeneration{1};
  AF_CHECK(evaluate_compatibility(d, target).compatible);
  auto bad = d; bad.constraints[0].value = "mistral";
  AF_CHECK(!evaluate_compatibility(bad, target).compatible);
  bad = d; bad.policy_generation = PolicyGeneration{2};
  AF_CHECK(!evaluate_compatibility(bad, target).compatible);
  bad = d; bad.validation = ValidationState::invalid;
  AF_CHECK(!evaluate_compatibility(bad, target).compatible);
  bad = d; bad.targets[0].shape = {4096, 0};
  AF_CHECK(!evaluate_compatibility(bad, target).compatible);
}

AF_TEST_CASE(regression_unvalidated_adapter_is_not_loaded) {
  Fabric f;
  auto d = fx::make_lora("a", fx::base(), fx::rev());
  d.validation = ValidationState::invalid;
  d = f.register_adapter(d);
  WorkerRecord w = make_worker(); f.register_worker(w);
  AF_CHECK_THROWS(f.create_instance(d.id, w.id, w.boot, DeviceId::generate(), d.memory_bytes));
}

// `--only <case>` runs one case by itself.
int main(int argc, char** argv) {
  if (argc == 3 && std::string(argv[1]) == "--only")
    std::erase_if(af_test::registry(), [&](const af_test::TestCase& t) { return t.name != argv[2]; });
  return af_test::run_all();
}
