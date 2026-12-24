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

#ifndef MOONCAKE_TENT_TRANSPORT_NPU_URMA_ENDPOINT_STORE_H_
#define MOONCAKE_TENT_TRANSPORT_NPU_URMA_ENDPOINT_STORE_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "tent/common/status.h"
#include "tent/runtime/topology.h"
#include "tent/transport/npu_urma/endpoint.h"

namespace mooncake::tent::npu_urma {

// Generation-aware endpoint cache.
//
// A failed endpoint is never reconnected: it is retired and its key is
// quarantined for a short cooldown, so a later getOrCreate() builds a fresh
// incarnation instead of hot-looping on the same broken path.
class NpuUrmaEndpointStore {
   public:
    NpuUrmaEndpointStore(std::shared_ptr<HcommAdapter> adapter,
                         size_t max_size, uint32_t channel_count,
                         std::string channel_name_prefix, uint32_t sq_depth,
                         uint32_t scq_depth, uint32_t qos,
                         uint64_t quarantine_cooldown_ns = 250'000'000ULL);

    NpuUrmaEndpointStore(const NpuUrmaEndpointStore&) = delete;
    NpuUrmaEndpointStore& operator=(const NpuUrmaEndpointStore&) = delete;
    ~NpuUrmaEndpointStore();

    Status get(const NpuUrmaEndpointKey& key,
               std::shared_ptr<NpuUrmaEndpoint>& endpoint);
    // Returns the existing ready or connecting incarnation, or creates one
    // that the caller must still connect(). Concurrent connect() calls on a
    // shared incarnation are serialized by the endpoint. The key is
    // quarantined while the cooldown of a previous failure is running.
    Status getOrCreate(const NpuUrmaEndpointKey& key,
                       const NpuUrmaContextPtr& context,
                       std::shared_ptr<NpuUrmaEndpoint>& endpoint);

    // Retires only the incarnation identified by `generation`, so a late
    // failure cannot retire the replacement.
    Status retire(const NpuUrmaEndpointKey& key, uint64_t generation);
    Status retire(const std::shared_ptr<NpuUrmaEndpoint>& endpoint);
    Status retireLocalDevice(Topology::NicID local_topology_id);

    // Retires and quiesces every endpoint. On failure the remaining
    // endpoints stay owned by the store so uninstall can retry.
    Status clear();

    // Retires every cached endpoint. Channels stay alive until their owner
    // quiesces them, so in-flight work keeps draining; a later getOrCreate()
    // builds a fresh incarnation. Used when the local buffer set changes,
    // because a channel only exchanges memory at creation time.
    Status retireAll();

    [[nodiscard]] size_t size() const;

   private:
    struct Entry {
        std::shared_ptr<NpuUrmaEndpoint> endpoint;
        uint64_t generation{0};
    };

    static uint64_t steadyNowNs();
    void quarantineLocked(const NpuUrmaEndpointKey& key);
    // Expires a stale quarantine entry as a side effect, so it is not const.
    [[nodiscard]] bool quarantinedLocked(const NpuUrmaEndpointKey& key);

    const std::shared_ptr<HcommAdapter> adapter_;
    const size_t max_size_;
    const uint32_t channel_count_;
    const std::string channel_name_prefix_;
    const uint32_t sq_depth_;
    const uint32_t scq_depth_;
    const uint32_t qos_;
    const uint64_t quarantine_cooldown_ns_;

    mutable std::mutex mutex_;
    std::unordered_map<NpuUrmaEndpointKey, Entry, NpuUrmaEndpointKeyHash>
        endpoints_;
    std::unordered_map<NpuUrmaEndpointKey, uint64_t, NpuUrmaEndpointKeyHash>
        quarantined_;
    std::vector<std::shared_ptr<NpuUrmaEndpoint>> pending_clear_;
};

}  // namespace mooncake::tent::npu_urma

#endif  // MOONCAKE_TENT_TRANSPORT_NPU_URMA_ENDPOINT_STORE_H_
