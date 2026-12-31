//
// Copyright (c) 2026
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef MOONCAKE_TENT_TRANSPORT_NPU_URMA_AICPU_PARAMS_H_
#define MOONCAKE_TENT_TRANSPORT_NPU_URMA_AICPU_PARAMS_H_

#include <cstddef>
#include <cstdint>

namespace mooncake::tent::npu_urma {

struct AicpuParams {
    uint64_t thread;
    uint64_t channel;
    uint64_t dst;
    uint64_t src;
    uint64_t len;
    uint64_t status_addr;
};

inline constexpr uint32_t kAicpuMaxDescriptorsPerLaunch = 128;

struct AicpuBatchParams {
    uint64_t thread;
    uint64_t channel;
    uint64_t status_addr;
    // Device address of a const HcommBatchTransferDesc array.
    uint64_t desc_addr;
    uint32_t count;
    uint32_t reserved;
};

struct AicpuBatchResult {
    int32_t native_rc;
    uint32_t reserved;
};

static_assert(sizeof(AicpuParams) == 48, "unexpected AicpuParams layout");
static_assert(offsetof(AicpuParams, thread) == 0, "unexpected thread offset");
static_assert(offsetof(AicpuParams, channel) == 8, "unexpected channel offset");
static_assert(offsetof(AicpuParams, dst) == 16, "unexpected dst offset");
static_assert(offsetof(AicpuParams, src) == 24, "unexpected src offset");
static_assert(offsetof(AicpuParams, len) == 32, "unexpected len offset");
static_assert(offsetof(AicpuParams, status_addr) == 40,
              "unexpected status_addr offset");
static_assert(sizeof(AicpuBatchParams) == 40,
              "unexpected AicpuBatchParams layout");
static_assert(offsetof(AicpuBatchParams, thread) == 0,
              "unexpected thread offset");
static_assert(offsetof(AicpuBatchParams, channel) == 8,
              "unexpected channel offset");
static_assert(offsetof(AicpuBatchParams, status_addr) == 16,
              "unexpected status_addr offset");
static_assert(offsetof(AicpuBatchParams, desc_addr) == 24,
              "unexpected desc_addr offset");
static_assert(offsetof(AicpuBatchParams, count) == 32,
              "unexpected count offset");
static_assert(offsetof(AicpuBatchParams, reserved) == 36,
              "unexpected reserved offset");
static_assert(sizeof(AicpuBatchResult) == 8,
              "unexpected AicpuBatchResult layout");
static_assert(offsetof(AicpuBatchResult, native_rc) == 0,
              "unexpected native_rc offset");
static_assert(offsetof(AicpuBatchResult, reserved) == 4,
              "unexpected reserved offset");

}  // namespace mooncake::tent::npu_urma

#endif  // MOONCAKE_TENT_TRANSPORT_NPU_URMA_AICPU_PARAMS_H_
