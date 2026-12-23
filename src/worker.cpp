// Adapter Fabric — worker service implementation.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include "adapter_fabric/worker.hpp"
#include "adapter_fabric/error.hpp"
#include "adapter_fabric/rng.hpp"

namespace adapter_fabric {

WorkerService::WorkerService(WorkerOptions opts) : opts_(std::move(opts)) {}

WorkerService::~WorkerService() { sock_.close(); }

bool WorkerService::connect_and_register() {
  Rng boot_rng(opts_.boot_seed);
  boot_ = WorkerBootId::generate(boot_rng);
  if (!sock_.connect(opts_.coordinator_host, opts_.coordinator_port)) return false;
  Message reg; reg.type = MsgType::wk_register;
  reg.text = opts_.id.str();
  reg.text2 = boot_.str();
  reg.text3 = opts_.name + "@" + opts_.coordinator_host + ":" + std::to_string(opts_.coordinator_port);
  reg.text4 = opts_.node.str();
  if (!sock_.send_frame(encode_message(reg))) return false;
  std::vector<std::uint8_t> buf;
  if (!sock_.recv_frame(buf)) return false;
  try {
    const Message ack = decode_message(buf);
    registered_ = ack.type == MsgType::wk_register_ack && ack.ok;
  } catch (const Error&) { registered_ = false; }
  return registered_;
}

void WorkerService::reply(const Message& req, MsgType type, bool ok, std::uint64_t bytes, const std::string& note) {
  Message m; m.type = type; m.req_id = req.req_id; m.ok = ok; m.a = bytes; m.text = note;
  sock_.send_frame(encode_message(m));
}

void WorkerService::stop() noexcept {
  stop_ = true;
  sock_.interrupt();  // run() is blocked in recv
}

void WorkerService::handle_command(const Message& msg) {
  switch (msg.type) {
    case MsgType::wk_load: {
      std::uint64_t bytes = msg.a;
      if (bytes == 0) bytes = 1;
      // ephemeral acceptance; a real backend would allocate here.
      local_residency_[msg.text] = {true, bytes};
      reply(msg, MsgType::wk_load_ack, true, bytes, "loaded");
      break;
    }
    case MsgType::wk_activate: {
      const auto it = local_residency_.find(msg.text);
      if (it == local_residency_.end()) reply(msg, MsgType::wk_activate_ack, false, 0, "adapter is not resident");
      else reply(msg, MsgType::wk_activate_ack, true, it->second.second, "activated");
      break;
    }
    case MsgType::wk_deactivate: {
      reply(msg, MsgType::wk_deactivate_ack, true, 0, "deactivated");
      break;
    }
    case MsgType::wk_migrate: {
      // This worker is the destination: it takes the adapter in.
      local_residency_[msg.text] = {true, msg.a == 0 ? 1 : msg.a};
      reply(msg, MsgType::wk_migrate_ack, true, msg.a, "migrated");
      break;
    }
    case MsgType::wk_invalidate: {
      local_residency_.erase(msg.text);
      reply(msg, MsgType::wk_invalidate_ack, true, 0, "invalidated");
      break;
    }
    case MsgType::wk_shutdown: { stop_ = true; break; }
    default: break;
  }
}

void WorkerService::run() {
  std::vector<std::uint8_t> buf;
  while (!stop_ && sock_.recv_frame(buf)) {
    Message msg;
    try { msg = decode_message(buf); } catch (...) { break; }
    handle_command(msg);
  }
}

}  // namespace adapter_fabric