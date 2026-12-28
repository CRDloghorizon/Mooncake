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

#ifndef MOONCAKE_TENT_TRANSPORT_NPU_URMA_ENDPOINT_H_
#define MOONCAKE_TENT_TRANSPORT_NPU_URMA_ENDPOINT_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "tent/common/status.h"
#include "tent/common/types.h"
#include "tent/runtime/control_plane.h"
#include "tent/runtime/topology.h"
#include "tent/transport/npu_urma/context.h"
#include "tent/transport/npu_urma/hcomm_adapter.h"

namespace mooncake::tent::npu_urma {

// One cache entry is a local-endpoint to remote-endpoint path. The peer NIC
// path is part of the identity because a remote topology id may be reused
// after the peer republishes its topology.
struct NpuUrmaEndpointKey {
    Topology::NicID local_topology_id{-1};
    SegmentID remote_segment_id{LOCAL_SEGMENT_ID};
    Topology::NicID remote_topology_id{-1};
    std::string peer_nic_path;

    bool operator==(const NpuUrmaEndpointKey&) const = default;

    [[nodiscard]] bool valid() const noexcept {
        return local_topology_id >= 0 && remote_topology_id >= 0 &&
               !peer_nic_path.empty();
    }
};

struct NpuUrmaEndpointKeyHash {
    size_t operator()(const NpuUrmaEndpointKey& key) const noexcept;
};

// One immutable incarnation of a channel set.
//
// Unlike UB there is no separate "prepare then bind": hcomm needs the peer
// EndpointDesc to create a channel, so a channel set can only be created
// after the bootstrap exchange. The socket role is derived from the endpoint
// key, so both peers compute a consistent server/client split without
// negotiating it.
class NpuUrmaEndpoint final
    : public std::enable_shared_from_this<NpuUrmaEndpoint> {
   public:
    enum class State : uint8_t {
        kUninitialized,
        kHandshaking,
        kConnecting,
        kReady,
        kFailed,
        kDestroying,
        kDestroyed,
    };

    NpuUrmaEndpoint(NpuUrmaEndpointKey key, NpuUrmaContextPtr context,
                    std::shared_ptr<HcommAdapter> adapter,
                    uint32_t channel_count, std::string channel_name_prefix,
                    uint32_t sq_depth = 0, uint32_t scq_depth = 0,
                    uint32_t qos = kQosUnset);
    ~NpuUrmaEndpoint();

    NpuUrmaEndpoint(const NpuUrmaEndpoint&) = delete;
    NpuUrmaEndpoint& operator=(const NpuUrmaEndpoint&) = delete;

    // Local half of the bootstrap. Must be called before connect().
    Status makeBootstrapDesc(const std::string& segment_name,
                             const std::string& local_nic_path,
                             const std::string& peer_nic_path,
                             uint64_t segment_generation,
                             NpuUrmaBootstrapDesc& output) const;

    // Creates the channels and normally drives the hcomm handshake until the
    // whole batch is ready. With wait_for_ready=false, returns in kConnecting
    // after creation so the peer can create its side before either waits.
    // Calls are serialized; once ready, another call for the same peer
    // incarnation returns OK without rebuilding the channels. An error
    // permanently fails this incarnation; a failed endpoint can only retire,
    // never reconnect.
    Status connect(const NpuUrmaBootstrapDesc& peer, uint32_t timeout_ms,
                   bool wait_for_ready = true);

    // Keeps driving the native handshake in the background after a
    // wait_for_ready=false connect. Both hcomm peers advance the socket state
    // machine only when HcommChannelGetStatus is polled, so the passive side
    // must keep polling while the active side polls its own channels.
    void startHandshakeDriver(uint32_t timeout_ms);

    // Admission to the posting path is synchronized with retirement: once
    // kDestroying is visible no new work can acquire the endpoint.
    [[nodiscard]] bool tryAcquireOutstanding(uint64_t bytes = 0) noexcept;
    void releaseOutstanding(uint64_t bytes = 0) noexcept;

    // Stops new posts immediately. Native resources stay intact until
    // quiesce() establishes the no-more-DMA fence. Idempotent.
    Status retire();

    // fence -> drain -> destroy. The returned completions still own their
    // logical tokens and must be dispatched by the caller. A failed fence
    // leaves every native resource alive so shutdown can be retried.
    Status quiesce(std::vector<Completed>& completed);

    [[nodiscard]] const NpuUrmaEndpointKey& key() const noexcept {
        return key_;
    }
    [[nodiscard]] const NpuUrmaContextPtr& context() const noexcept {
        return context_;
    }
    [[nodiscard]] uint64_t generation() const noexcept { return generation_; }
    [[nodiscard]] State state() const noexcept {
        return state_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool ready() const noexcept {
        return state() == State::kReady;
    }
    [[nodiscard]] bool failed() const noexcept {
        return state() == State::kFailed;
    }
    [[nodiscard]] bool reusable() const noexcept;
    [[nodiscard]] uint64_t peerGeneration() const noexcept {
        return peer_generation_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t outstandingXfers() const noexcept {
        return outstanding_xfers_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] uint64_t outstandingBytes() const noexcept {
        return outstanding_bytes_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] size_t channelCount() const;
    [[nodiscard]] ChannelPtr channel(size_t index) const;
    [[nodiscard]] std::vector<ChannelPtr> channels() const;
    [[nodiscard]] uint32_t role() const noexcept { return role_; }
    [[nodiscard]] Status lifecycleStatus() const;

   private:
    static uint64_t allocateGeneration() noexcept;
    Status failLocked(Status status);
    Status startLocked(const NpuUrmaBootstrapDesc& peer);
    Status waitUntilReady(uint32_t timeout_ms);
    void stopHandshakeDriver();
    [[nodiscard]] std::string channelName(size_t index) const;

    const NpuUrmaEndpointKey key_;
    const NpuUrmaContextPtr context_;
    const std::shared_ptr<HcommAdapter> adapter_;
    const uint32_t channel_count_;
    const std::string channel_name_prefix_;
    const uint32_t sq_depth_;
    const uint32_t scq_depth_;
    const uint32_t qos_;
    const uint64_t generation_;
    const uint32_t role_;
    const std::string channel_name_base_;

    mutable std::mutex lifecycle_mutex_;
    std::vector<ChannelPtr> channels_;
    NpuUrmaBootstrapDesc peer_;
    Status lifecycle_status_;
    // True only after HcommChannelGetStatus reported every channel READY,
    // which is also when hcomm launches the AICPU channel-init kernel that
    // fills the channel contexts with usable device handles. Before that the
    // contexts are zeroed and OnThread operations must not touch them.
    bool channels_ready_{false};
    bool native_quiesced_{false};
    // Serializes whoever polls HcommChannelGetStatus for this incarnation.
    std::mutex handshake_driver_mutex_;
    std::mutex handshake_thread_mutex_;
    std::thread handshake_thread_;
    std::atomic<bool> stop_handshake_{false};
    std::atomic<State> state_{State::kUninitialized};
    std::atomic<uint64_t> peer_generation_{0};
    std::atomic<uint64_t> outstanding_xfers_{0};
    std::atomic<uint64_t> outstanding_bytes_{0};
};

using NpuUrmaEndpointPtr = std::shared_ptr<NpuUrmaEndpoint>;

}  // namespace mooncake::tent::npu_urma

#endif  // MOONCAKE_TENT_TRANSPORT_NPU_URMA_ENDPOINT_H_
