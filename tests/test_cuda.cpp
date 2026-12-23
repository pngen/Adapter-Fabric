// Adapter Fabric — real RTX 5090 CUDA proof.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include "test.hpp"
#include "adapter_fabric/cuda.hpp"
#include "adapter_fabric/proof.hpp"
#include <iostream>

AF_TEST_CASE(cuda_real_proof) {
  if (!adapter_fabric::cuda::available()) {
    std::cout << "  (CUDA not available; proof skipped)\n";
    std::cerr << "  SKIP: " << adapter_fabric::cuda::availability_reason() << "\n";
    return;
  }
  int r = adapter_fabric::run_cuda_proof();
  AF_CHECK_EQ(r, 0);
}

AF_TEST_CASE(cuda_undersized_weights_are_refused) {
  namespace cu = adapter_fabric::cuda;
  if (!cu::available()) return;
  auto in = cu::allocate(16 * 32 * 4), out = cu::allocate(16 * 32 * 4), up = cu::allocate(4 * 32 * 4), down = cu::allocate(16 * 4 * 4);
  AF_CHECK(cu::apply_lora(in, up, down, out, 16, 32, 4, 1.0f));
  AF_CHECK(!cu::apply_lora(in, up, down, out, 16, 32, 8, 1.0f));
  AF_CHECK(!cu::apply_lora(in, up, down, out, -1, 32, 4, 1.0f));
  cu::release(in); cu::release(out); cu::release(up); cu::release(down);
}

AF_TEST_MAIN
