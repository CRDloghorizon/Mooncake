// Copyright 2026 KVCache.AI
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

#ifndef MOONCAKE_TENT_TESTS_NPU_URMA_LOOPBACK_HCOMM_ADAPTER_H_
#define MOONCAKE_TENT_TESTS_NPU_URMA_LOOPBACK_HCOMM_ADAPTER_H_

#include <cstdint>
#include <memory>

#include "tent/transport/npu_urma/hcomm_adapter.h"

// Test-only in-process implementation of the thin hcomm adapter.
//
// It keeps the semantics the real adapter must preserve: createChannels only
// creates, driveChannels advances the handshake, post copies immediately and
// queues a token, poll drains the whole channel, and destroyChannels is
// per channel. Failure injection is driven by environment variables so tests
// can exercise the no-drain-guarantee and retry paths.
namespace mooncake {
namespace tent {
namespace npu_urma {

std::shared_ptr<HcommAdapter> createLoopbackHcommAdapter();

namespace mock {

inline constexpr const char* kLoopbackEnv = "MC_TENT_NPU_URMA_MOCK";
inline constexpr const char* kFailPostEnv = "MC_TENT_NPU_URMA_MOCK_FAIL_POST";
inline constexpr const char* kFailDrainEnv = "MC_TENT_NPU_URMA_MOCK_FAIL_DRAIN";
inline constexpr const char* kFailFenceEnv = "MC_TENT_NPU_URMA_MOCK_FAIL_FENCE";
inline constexpr const char* kFailDestroyEnv =
    "MC_TENT_NPU_URMA_MOCK_FAIL_DESTROY";
inline constexpr const char* kFailHandshakeEnv =
    "MC_TENT_NPU_URMA_MOCK_FAIL_HANDSHAKE";
inline constexpr const char* kPollLimitEnv =
    "MC_TENT_NPU_URMA_MOCK_POLL_LIMIT";
inline constexpr const char* kCompletionErrorEnv =
    "MC_TENT_NPU_URMA_MOCK_COMPLETION_ERROR";

struct LoopbackStats {
    uint64_t read_requests{0};
    uint64_t write_requests{0};
    uint64_t bytes{0};
    uint64_t post_calls{0};
    uint64_t max_post_batch{0};
    uint64_t poll_calls{0};
    uint64_t fence_calls{0};
};

bool loopbackRequested();
LoopbackStats loopbackStats();
void resetLoopbackStats();

}  // namespace mock
}  // namespace npu_urma
}  // namespace tent
}  // namespace mooncake

#endif  // MOONCAKE_TENT_TESTS_NPU_URMA_LOOPBACK_HCOMM_ADAPTER_H_
