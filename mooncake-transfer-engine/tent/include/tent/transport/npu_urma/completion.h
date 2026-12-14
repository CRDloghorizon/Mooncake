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

#ifndef MOONCAKE_TENT_TRANSPORT_NPU_URMA_COMPLETION_H_
#define MOONCAKE_TENT_TRANSPORT_NPU_URMA_COMPLETION_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "tent/common/status.h"
#include "tent/transport/npu_urma/hcomm_adapter.h"

namespace mooncake::tent::npu_urma {

// The channels one worker thread owns, plus the drain schedule for them.
//
// hcomm has no completion queue: a completion is produced by draining a whole
// channel, and a ChannelHandle must never be used by two threads at once.
// Each worker therefore owns a shard of channels and both posts and drains
// on the same thread; this class keeps the shard and its outstanding counts.
//
// The token FIFO itself lives in the adapter, because only the adapter can
// match a drain result with the submission order.
class NpuUrmaCompletion {
   public:
    NpuUrmaCompletion() = default;

    NpuUrmaCompletion(const NpuUrmaCompletion&) = delete;
    NpuUrmaCompletion& operator=(const NpuUrmaCompletion&) = delete;

    void addChannel(const ChannelPtr& channel);
    void removeChannel(const ChannelPtr& channel);
    void clear();

    void addOutstanding(const ChannelPtr& channel, size_t xfers);

    // Drains every channel that still has outstanding work, round-robin, and
    // appends the completed tokens in the order the adapter reports them.
    // A channel that fails to drain keeps its outstanding count: there is no
    // drain guarantee, so its tokens and buffers must stay alive.
    Status drain(const std::shared_ptr<HcommAdapter>& adapter,
                 std::vector<Completed>& completed,
                 size_t& drained_channels);

    [[nodiscard]] size_t outstanding() const;
    [[nodiscard]] std::vector<ChannelPtr> channels() const;
    [[nodiscard]] bool empty() const;

   private:
    struct Entry {
        ChannelPtr channel;
        size_t outstanding{0};
    };

    mutable std::mutex mutex_;
    std::vector<Entry> entries_;
    size_t cursor_{0};
};

}  // namespace mooncake::tent::npu_urma

#endif  // MOONCAKE_TENT_TRANSPORT_NPU_URMA_COMPLETION_H_
