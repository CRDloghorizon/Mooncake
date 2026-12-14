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

#ifndef MOONCAKE_TENT_TRANSPORT_NPU_URMA_CONTEXT_H_
#define MOONCAKE_TENT_TRANSPORT_NPU_URMA_CONTEXT_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>

#include "tent/common/status.h"
#include "tent/runtime/topology.h"
#include "tent/transport/npu_urma/driver_probe.h"
#include "tent/transport/npu_urma/hcomm_adapter.h"

namespace mooncake::tent::npu_urma {

// One hcomm endpoint (one UB CTP edge discovered by driver_probe).
//
// hcomm has no per-context completion queue, so a context owns only the
// endpoint handle, its listen port and the inflight accounting used by path
// selection. Device-generation validation is implicit: HcommEndpointCreate
// fails on generations that do not support a host CPU UB CTP endpoint.
class NpuUrmaContext final
    : public std::enable_shared_from_this<NpuUrmaContext> {
   public:
    enum class State : uint8_t {
        kUninitialized,
        kActive,
        kFailed,
        kDraining,
        kClosed,
    };

    NpuUrmaContext(Topology::NicID topology_id, DiscoveredEndpoint device,
                   std::shared_ptr<HcommAdapter> adapter);
    ~NpuUrmaContext();

    NpuUrmaContext(const NpuUrmaContext&) = delete;
    NpuUrmaContext& operator=(const NpuUrmaContext&) = delete;

    Status initialize();
    Status shutdown();

    // Returns true only for the Active -> Failed transition. Every later
    // failure advances the epoch so a stale success cannot reactivate it.
    [[nodiscard]] bool markUnavailable() noexcept;
    void completeFailureCleanup() noexcept;
    // A failed context becomes active again only after a successful poll in
    // the current epoch and after the error-free cooldown elapsed.
    [[nodiscard]] bool recordPollSuccess(uint64_t cooldown_ns) noexcept;

    [[nodiscard]] Topology::NicID topologyId() const noexcept {
        return topology_id_;
    }
    [[nodiscard]] const DiscoveredEndpoint& device() const noexcept {
        return device_;
    }
    [[nodiscard]] const ContextPtr& handle() const noexcept { return handle_; }
    [[nodiscard]] State state() const noexcept {
        return state_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool active() const noexcept {
        return state() == State::kActive;
    }
    [[nodiscard]] uint16_t listenPort() const noexcept { return port_; }

    void addInflight(uint64_t bytes) noexcept;
    void removeInflight(uint64_t bytes) noexcept;
    [[nodiscard]] uint64_t inflightBytes() const noexcept {
        return inflight_bytes_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] uint64_t outstandingXfers() const noexcept {
        return outstanding_xfers_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] uint64_t recoveryCount() const noexcept {
        return recovery_count_.load(std::memory_order_relaxed);
    }

   private:
    Status shutdownLocked();

    const Topology::NicID topology_id_;
    const DiscoveredEndpoint device_;
    std::shared_ptr<HcommAdapter> adapter_;
    ContextPtr handle_;
    uint16_t port_{0};

    mutable std::mutex lifecycle_mutex_;
    std::atomic<State> state_{State::kUninitialized};
    std::atomic<uint64_t> inflight_bytes_{0};
    std::atomic<uint64_t> outstanding_xfers_{0};
    std::atomic<uint64_t> last_failure_ns_{0};
    std::atomic<uint64_t> recovery_count_{0};
    uint64_t failure_epoch_{0};
    uint64_t last_success_epoch_{0};
    bool failure_cleanup_complete_{false};
};

using NpuUrmaContextPtr = std::shared_ptr<NpuUrmaContext>;

}  // namespace mooncake::tent::npu_urma

#endif  // MOONCAKE_TENT_TRANSPORT_NPU_URMA_CONTEXT_H_
