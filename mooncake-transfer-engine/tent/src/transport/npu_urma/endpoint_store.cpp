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

#include "tent/transport/npu_urma/endpoint_store.h"

#include <glog/logging.h>

#include <chrono>
#include <utility>

namespace mooncake::tent::npu_urma {

uint64_t NpuUrmaEndpointStore::steadyNowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

NpuUrmaEndpointStore::NpuUrmaEndpointStore(
    std::shared_ptr<HcommAdapter> adapter, size_t max_size,
    uint32_t channel_count, std::string channel_name_prefix, uint32_t sq_depth,
    uint32_t scq_depth, uint32_t qos, uint64_t quarantine_cooldown_ns)
    : adapter_(std::move(adapter)),
      max_size_(max_size),
      channel_count_(channel_count),
      channel_name_prefix_(std::move(channel_name_prefix)),
      sq_depth_(sq_depth),
      scq_depth_(scq_depth),
      qos_(qos),
      quarantine_cooldown_ns_(quarantine_cooldown_ns) {}

NpuUrmaEndpointStore::~NpuUrmaEndpointStore() {
    auto status = clear();
    if (!status.ok()) {
        // Standalone owners may ignore clear(). Preserve unsafe-to-destroy
        // endpoints for the process lifetime rather than letting their
        // destructors bypass a failed fence.
        static auto* leaked = new std::vector<std::shared_ptr<NpuUrmaEndpoint>>();
        static auto* leaked_mutex = new std::mutex();
        std::scoped_lock lock(mutex_, *leaked_mutex);
        for (auto& endpoint : pending_clear_) {
            if (endpoint) leaked->push_back(std::move(endpoint));
        }
        pending_clear_.clear();
        LOG(ERROR) << "Preserve undrained NPU URMA endpoints during store "
                      "destruction: "
                   << status.ToString();
    }
}

void NpuUrmaEndpointStore::quarantineLocked(const NpuUrmaEndpointKey& key) {
    quarantined_[key] = steadyNowNs() + quarantine_cooldown_ns_;
}

bool NpuUrmaEndpointStore::quarantinedLocked(const NpuUrmaEndpointKey& key) {
    auto it = quarantined_.find(key);
    if (it == quarantined_.end()) return false;
    if (steadyNowNs() >= it->second) {
        quarantined_.erase(it);
        return false;
    }
    return true;
}

Status NpuUrmaEndpointStore::get(const NpuUrmaEndpointKey& key,
                                 std::shared_ptr<NpuUrmaEndpoint>& endpoint) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = endpoints_.find(key);
    if (it == endpoints_.end() || !it->second.endpoint ||
        !it->second.endpoint->reusable()) {
        return Status::InvalidEntry("endpoint is not cached and ready" LOC_MARK);
    }
    endpoint = it->second.endpoint;
    return Status::OK();
}

Status NpuUrmaEndpointStore::getOrCreate(
    const NpuUrmaEndpointKey& key, const NpuUrmaContextPtr& context,
    std::shared_ptr<NpuUrmaEndpoint>& endpoint) {
    if (!key.valid()) {
        return Status::InvalidArgument("invalid endpoint key" LOC_MARK);
    }
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = endpoints_.find(key);
    if (it != endpoints_.end()) {
        if (it->second.endpoint) {
            const auto state = it->second.endpoint->state();
            if (state != NpuUrmaEndpoint::State::kFailed &&
                state != NpuUrmaEndpoint::State::kDestroying &&
                state != NpuUrmaEndpoint::State::kDestroyed) {
                // Another worker may still be connecting this incarnation.
                // Sharing it lets connect() serialize the callers instead of
                // retiring the live channel set from underneath its creator.
                endpoint = it->second.endpoint;
                return Status::OK();
            }
            // Only a failed or retiring incarnation is replaced.
            (void)it->second.endpoint->retire();
        }
        endpoints_.erase(it);
    }

    if (quarantinedLocked(key)) {
        return Status::TooManyRequests(
            "endpoint key is cooling down after a failure" LOC_MARK);
    }
    if (endpoints_.size() >= max_size_) {
        return Status::TooManyRequests("endpoint cache is full" LOC_MARK);
    }

    auto created = std::make_shared<NpuUrmaEndpoint>(
        key, context, adapter_, channel_count_, channel_name_prefix_,
        sq_depth_, scq_depth_, qos_);
    endpoints_.emplace(key, Entry{created, created->generation()});
    endpoint = std::move(created);
    return Status::OK();
}

Status NpuUrmaEndpointStore::retire(const NpuUrmaEndpointKey& key,
                                    uint64_t generation) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = endpoints_.find(key);
    if (it == endpoints_.end()) return Status::OK();
    if (generation != 0 && it->second.generation != generation) {
        // A newer incarnation already replaced the failed one.
        return Status::OK();
    }
    auto endpoint = it->second.endpoint;
    endpoints_.erase(it);
    quarantineLocked(key);
    if (!endpoint) return Status::OK();
    return endpoint->retire();
}

Status NpuUrmaEndpointStore::retire(
    const std::shared_ptr<NpuUrmaEndpoint>& endpoint) {
    if (!endpoint) return Status::OK();
    return retire(endpoint->key(), endpoint->generation());
}

Status NpuUrmaEndpointStore::retireLocalDevice(
    Topology::NicID local_topology_id) {
    std::vector<std::shared_ptr<NpuUrmaEndpoint>> retired;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = endpoints_.begin(); it != endpoints_.end();) {
            if (it->first.local_topology_id == local_topology_id) {
                quarantineLocked(it->first);
                if (it->second.endpoint) retired.push_back(it->second.endpoint);
                it = endpoints_.erase(it);
            } else {
                ++it;
            }
        }
    }
    Status first_error = Status::OK();
    for (const auto& endpoint : retired) {
        auto status = endpoint->retire();
        if (!status.ok() && first_error.ok()) first_error = status;
    }
    return first_error;
}

Status NpuUrmaEndpointStore::clear() {
    std::vector<std::shared_ptr<NpuUrmaEndpoint>> endpoints;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        endpoints.reserve(endpoints_.size() + pending_clear_.size());
        for (auto& entry : endpoints_) {
            if (entry.second.endpoint) {
                endpoints.push_back(std::move(entry.second.endpoint));
            }
        }
        endpoints_.clear();
        for (auto& endpoint : pending_clear_) {
            if (endpoint) endpoints.push_back(std::move(endpoint));
        }
        pending_clear_.clear();
    }

    Status first_error = Status::OK();
    std::vector<std::shared_ptr<NpuUrmaEndpoint>> remaining;
    for (auto& endpoint : endpoints) {
        (void)endpoint->retire();
        std::vector<Completed> drained;
        auto status = endpoint->quiesce(drained);
        if (!status.ok()) {
            if (first_error.ok()) first_error = status;
            // Keep the endpoint owned so a later clear() can retry.
            remaining.push_back(std::move(endpoint));
        }
    }

    if (!remaining.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& endpoint : remaining) {
            pending_clear_.push_back(std::move(endpoint));
        }
    }
    return first_error;
}

Status NpuUrmaEndpointStore::retireAll() {
    std::vector<std::shared_ptr<NpuUrmaEndpoint>> retired;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        retired.reserve(endpoints_.size());
        for (auto& entry : endpoints_) {
            if (entry.second.endpoint) {
                retired.push_back(std::move(entry.second.endpoint));
            }
        }
        endpoints_.clear();
    }
    Status first_error = Status::OK();
    for (const auto& endpoint : retired) {
        auto status = endpoint->retire();
        if (!status.ok() && first_error.ok()) first_error = status;
    }
    return first_error;
}

size_t NpuUrmaEndpointStore::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return endpoints_.size();
}

}  // namespace mooncake::tent::npu_urma
