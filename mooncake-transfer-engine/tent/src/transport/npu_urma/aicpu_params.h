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

inline constexpr uint32_t kAicpuOperationWrite = 0;
inline constexpr uint32_t kAicpuOperationRead = 1;

struct AicpuXferParams {
    uint64_t dst;
    uint64_t src;
    uint64_t len;
    uint32_t operation;
    uint32_t reserved;
};

// Matches the default worker drain_batch. The launcher chunks larger batches.
inline constexpr uint32_t kAicpuMaxBatchSize = 16;

struct AicpuBatchParams {
    uint64_t thread;
    uint64_t channel;
    uint64_t status_addr;
    uint32_t count;
    uint32_t reserved;
    AicpuXferParams xfers[kAicpuMaxBatchSize];
};

struct AicpuBatchResult {
    int32_t native_rc;
    uint32_t posted;
};

}  // namespace mooncake::tent::npu_urma

#endif  // MOONCAKE_TENT_TRANSPORT_NPU_URMA_AICPU_PARAMS_H_
