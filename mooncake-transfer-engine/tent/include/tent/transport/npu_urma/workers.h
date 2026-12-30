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

#ifndef MOONCAKE_TENT_TRANSPORT_NPU_URMA_WORKERS_H_
#define MOONCAKE_TENT_TRANSPORT_NPU_URMA_WORKERS_H_

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <vector>

#include "tent/common/status.h"
#include "tent/common/types.h"
#include "tent/runtime/segment_manager.h"
#include "tent/runtime/topology.h"
#include "tent/transport/npu_urma/buffers.h"
#include "tent/transport/npu_urma/completion.h"
#include "tent/transport/npu_urma/context.h"
#include "tent/transport/npu_urma/endpoint.h"
#include "tent/transport/npu_urma/hcomm_adapter.h"
#include "tent/transport/npu_urma/params.h"
#include "tent/transport/npu_urma/quota.h"
#include "tent/transport/npu_urma/rail_monitor.h"
#include "tent/transport/npu_urma/slice.h"
#include "tent/transport/npu_urma/topology_attrs.h"

namespace mooncake::tent::npu_urma {

// Posting and completion for the NPU URMA transport.
//
// hcomm gives no completion queue and forbids concurrent use of one
// ChannelHandle, so each worker thread owns one channel of every endpoint it
// posts on and drains exactly those channels. A worker therefore posts a
// batch, drains it, scans timeouts and repeats; there is no separate polling
// thread and no cross-thread channel access.
class NpuUrmaWorkers {
   public:
    struct EndpointResolveRequest {
        NpuUrmaContextPtr local_context;
        SegmentID remote_segment_id{LOCAL_SEGMENT_ID};
        const SegmentDesc* remote_segment{nullptr};
        Topology::NicID remote_topology_id{-1};
        uint64_t segment_generation{0};
    };

    using EndpointResolver = std::function<Status(
        const EndpointResolveRequest&, std::shared_ptr<NpuUrmaEndpoint>&)>;
    using EndpointRetirer =
        std::function<void(const std::shared_ptr<NpuUrmaEndpoint>&)>;

    NpuUrmaWorkers(std::shared_ptr<HcommAdapter> adapter,
                   std::vector<NpuUrmaContextPtr> contexts,
                   std::shared_ptr<Topology> topology,
                   SegmentManager* segment_manager,
                   NpuUrmaBufferManager* buffers, RailMonitor* rails,
                   QuotaManager* quota, NpuUrmaParams params,
                   EndpointResolver endpoint_resolver,
                   EndpointRetirer endpoint_retirer = {});
    ~NpuUrmaWorkers();

    NpuUrmaWorkers(const NpuUrmaWorkers&) = delete;
    NpuUrmaWorkers& operator=(const NpuUrmaWorkers&) = delete;

    Status start();
    Status stop();

    Status submitBatch(const std::vector<NpuUrmaTask::Ptr>& tasks,
                       uint64_t device_mask = ~0ULL);
    Status submit(const NpuUrmaTask::Ptr& task, uint64_t device_mask = ~0ULL);
    Status cancel(const NpuUrmaTask::Ptr& task);

    [[nodiscard]] bool running() const noexcept {
        return running_.load(std::memory_order_acquire);
    }
    [[nodiscard]] size_t queuedCount() const;
    [[nodiscard]] size_t inflightCount() const noexcept {
        return inflight_count_.load(std::memory_order_relaxed);
    }

   private:
    struct PendingSlice {
        NpuUrmaTask::Ptr task;
        NpuUrmaSlice::Ptr slice;
        uint64_t device_mask{~0ULL};
        int priority{PRIO_HIGH};
        SegmentID target_id{LOCAL_SEGMENT_ID};
        Request::OpCode opcode{Request::WRITE};
    };

    struct Inflight {
        NpuUrmaCompletionToken completion_token;
        PendingSlice pending;
        NpuUrmaAttemptToken attempt;
        NpuUrmaPostPath path;
        std::shared_ptr<NpuUrmaEndpoint> endpoint;
        ChannelPtr channel;
        NpuUrmaContextPtr local_context;
        std::optional<QuotaReservation> quota;
        uint64_t token{0};
        uint64_t bytes{0};
        uint64_t posted_ns{0};
        uint64_t deadline_ns{0};
        bool timed_out{false};
    };

    struct Route {
        SegmentDescRef pin;
        std::vector<DeviceMetadata> remote_devices;
        uint64_t segment_generation{0};
    };

    // Everything one worker thread touches; never shared with another thread.
    struct WorkerState {
        NpuUrmaCompletion completion;
        std::unordered_map<uint64_t, std::shared_ptr<Inflight>> inflight;
        std::vector<std::shared_ptr<NpuUrmaEndpoint>> touched_endpoints;
    };

    void workerLoop(size_t worker_index);
    bool popPending(PendingSlice& pending);
    void enqueueRetry(const PendingSlice& pending);
    void deferPending(const PendingSlice& pending);
    void processPendingBatch(WorkerState& state, size_t worker_index,
                             const std::vector<PendingSlice>& pending);
    bool preparePending(size_t worker_index, const PendingSlice& pending,
                        std::shared_ptr<Inflight>& prepared);
    void postPendingBatch(WorkerState& state,
                          std::vector<std::shared_ptr<Inflight>>& batch);
    void releaseUnposted(const std::shared_ptr<Inflight>& inflight);
    Status buildRoute(const PendingSlice& pending, Route& route);
    Status chooseAndResolveEndpoint(const PendingSlice& pending,
                                    const Route& route, size_t worker_index,
                                    std::shared_ptr<NpuUrmaEndpoint>& endpoint,
                                    NpuUrmaPostPath& path, ChannelPtr& channel);
    std::vector<NpuUrmaContextPtr> orderedLocalDevices(uint64_t device_mask);
    void handleCompletion(WorkerState& state, const Completed& completed);
    void releaseInflight(WorkerState& state,
                         const std::shared_ptr<Inflight>& inflight);
    void resolveInflight(WorkerState& state,
                         const std::shared_ptr<Inflight>& inflight,
                         TransferStatusEnum outcome, bool retryable);
    void scanTimeouts(WorkerState& state);
    void failUnposted(const PendingSlice& pending, TransferStatusEnum outcome,
                      bool retryable);
    uint64_t nextCompletionToken();

    const std::shared_ptr<HcommAdapter> adapter_;
    const std::vector<NpuUrmaContextPtr> contexts_;
    const std::shared_ptr<Topology> topology_;
    SegmentManager* const segment_manager_;
    NpuUrmaBufferManager* const buffers_;
    RailMonitor* const rails_;
    QuotaManager* const quota_;
    const NpuUrmaParams params_;
    const EndpointResolver endpoint_resolver_;
    const EndpointRetirer endpoint_retirer_;

    mutable std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::array<std::deque<PendingSlice>, PRIO_LOW + 1> queues_;
    size_t queued_count_{0};

    std::vector<std::unique_ptr<WorkerState>> worker_states_;
    std::vector<std::thread> threads_;
    std::atomic<bool> running_{false};
    std::atomic<bool> accepting_{false};
    std::atomic<size_t> inflight_count_{0};
    std::atomic<uint64_t> next_token_{1};
};

}  // namespace mooncake::tent::npu_urma

#endif  // MOONCAKE_TENT_TRANSPORT_NPU_URMA_WORKERS_H_
