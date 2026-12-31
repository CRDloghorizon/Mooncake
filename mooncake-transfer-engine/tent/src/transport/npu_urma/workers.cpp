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

#include "tent/transport/npu_urma/workers.h"

#include <glog/logging.h>

#include <algorithm>
#include <chrono>
#include <unordered_set>
#include <utility>

#include "tent/transport/npu_urma/device_selection.h"
#include "tent/transport/npu_urma/edge_match.h"

namespace mooncake::tent::npu_urma {
namespace {

constexpr uint64_t kTimeoutScanIntervalNs = 1'000'000ULL;   // 1 ms
constexpr uint64_t kIdleWaitNs = 20'000ULL;                 // 20 us

bool coversRange(uint64_t base, uint64_t length, uint64_t address,
                 uint64_t size) {
    if (address < base) return false;
    const uint64_t offset = address - base;
    if (offset > length) return false;
    return size <= length - offset;
}

}  // namespace

NpuUrmaWorkers::NpuUrmaWorkers(std::shared_ptr<HcommAdapter> adapter,
                               std::vector<NpuUrmaContextPtr> contexts,
                               std::shared_ptr<Topology> topology,
                               SegmentManager* segment_manager,
                               NpuUrmaBufferManager* buffers,
                               RailMonitor* rails, QuotaManager* quota,
                               NpuUrmaParams params,
                               EndpointResolver endpoint_resolver,
                               EndpointRetirer endpoint_retirer)
    : adapter_(std::move(adapter)),
      contexts_(std::move(contexts)),
      topology_(std::move(topology)),
      segment_manager_(segment_manager),
      buffers_(buffers),
      rails_(rails),
      quota_(quota),
      params_(std::move(params)),
      endpoint_resolver_(std::move(endpoint_resolver)),
      endpoint_retirer_(std::move(endpoint_retirer)) {}

NpuUrmaWorkers::~NpuUrmaWorkers() { (void)stop(); }

Status NpuUrmaWorkers::start() {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (running_.load(std::memory_order_acquire)) return Status::OK();
    if (params_.worker_count == 0) {
        return Status::InvalidArgument("worker_count must be positive" LOC_MARK);
    }
    worker_states_.clear();
    worker_states_.reserve(params_.worker_count);
    for (uint32_t i = 0; i < params_.worker_count; ++i) {
        worker_states_.push_back(std::make_unique<WorkerState>());
    }
    running_.store(true, std::memory_order_release);
    accepting_.store(true, std::memory_order_release);
    for (uint32_t i = 0; i < params_.worker_count; ++i) {
        threads_.emplace_back(&NpuUrmaWorkers::workerLoop, this,
                              static_cast<size_t>(i));
    }
    return Status::OK();
}

Status NpuUrmaWorkers::stop() {
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (!running_.load(std::memory_order_acquire)) return Status::OK();
        accepting_.store(false, std::memory_order_release);
        running_.store(false, std::memory_order_release);
    }
    queue_cv_.notify_all();
    for (auto& thread : threads_) {
        if (thread.joinable()) thread.join();
    }
    threads_.clear();

    // Cancel everything that never reached the device.
    std::vector<PendingSlice> queued;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        for (auto& queue : queues_) {
            while (!queue.empty()) {
                queued.push_back(std::move(queue.front()));
                queue.pop_front();
            }
        }
        queued_count_ = 0;
    }
    for (const auto& pending : queued) {
        if (pending.slice) (void)pending.slice->requestCancellation();
    }

    // Fence and drain every endpoint this worker set touched. A failed fence
    // keeps its resources alive and fails the stop, so uninstall can retry.
    Status first_error = Status::OK();
    for (auto& state : worker_states_) {
        if (!state) continue;
        for (const auto& endpoint : state->touched_endpoints) {
            if (!endpoint) continue;
            (void)endpoint->retire();
            std::vector<Completed> drained;
            auto status = endpoint->quiesce(drained);
            if (!status.ok()) {
                if (first_error.ok()) first_error = status;
                LOG_EVERY_N(ERROR, 100)
                    << "NPU URMA endpoint fence failed during stop: "
                    << status.ToString();
                continue;
            }
            for (const auto& completed : drained) {
                handleCompletion(*state, completed);
            }
        }

        // Anything still pending never produced a completion. The endpoints
        // above are already fenced, so resolving them cannot release memory
        // a device can still touch.
        std::vector<std::shared_ptr<Inflight>> remaining;
        for (auto& entry : state->inflight) remaining.push_back(entry.second);
        state->inflight.clear();
        for (const auto& inflight : remaining) {
            resolveInflight(inflight, FAILED, false);
        }
        state->completion.clear();
        state->touched_endpoints.clear();
    }
    worker_states_.clear();
    return first_error;
}

size_t NpuUrmaWorkers::queuedCount() const {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    return queued_count_;
}

uint64_t NpuUrmaWorkers::nextCompletionToken() {
    return next_token_.fetch_add(1, std::memory_order_relaxed);
}

Status NpuUrmaWorkers::submit(const NpuUrmaTask::Ptr& task,
                              uint64_t device_mask) {
    return submitBatch({task}, device_mask);
}

Status NpuUrmaWorkers::submitBatch(
    const std::vector<NpuUrmaTask::Ptr>& tasks, uint64_t device_mask) {
    if (tasks.empty()) return Status::OK();
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (!accepting_.load(std::memory_order_acquire)) {
            return Status::InvalidArgument(
                "NPU URMA workers are not accepting work" LOC_MARK);
        }
    }

    std::unordered_set<const NpuUrmaTask*> unique_tasks;
    std::vector<PendingSlice> pending;
    for (const auto& task : tasks) {
        if (!task) {
            return Status::InvalidArgument("null task" LOC_MARK);
        }
        if (!unique_tasks.insert(task.get()).second) {
            return Status::InvalidArgument("duplicate task" LOC_MARK);
        }
        const auto slices = task->slices();
        if (slices.empty()) {
            return Status::InvalidArgument("task has no slice" LOC_MARK);
        }
        const int priority =
            std::clamp<int>(task->request().priority, PRIO_HIGH, PRIO_LOW);
        for (const auto& slice : slices) {
            if (!slice || slice->snapshot().state != NpuUrmaSliceState::kInitial) {
                return Status::InvalidArgument(
                    "task slice is not in its initial state" LOC_MARK);
            }
            PendingSlice entry;
            entry.task = task;
            entry.slice = slice;
            entry.device_mask = device_mask;
            entry.priority = priority;
            entry.target_id = task->request().target_id;
            entry.opcode = task->request().opcode;
            pending.push_back(std::move(entry));
        }
    }

    // Queue only after every slice validated, so a rejected batch leaves no
    // partially queued work behind.
    for (const auto& entry : pending) {
        if (!entry.slice->markQueued()) {
            return Status::InvalidArgument(
                "task slice cannot be queued" LOC_MARK);
        }
    }
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        for (auto& entry : pending) {
            queues_[static_cast<size_t>(entry.priority)].push_back(
                std::move(entry));
            ++queued_count_;
        }
    }
    queue_cv_.notify_all();
    return Status::OK();
}

Status NpuUrmaWorkers::cancel(const NpuUrmaTask::Ptr& task) {
    if (!task) return Status::InvalidArgument("null task" LOC_MARK);
    (void)task->requestCancellation();
    return Status::OK();
}

bool NpuUrmaWorkers::popPending(PendingSlice& pending) {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    for (auto& queue : queues_) {
        if (queue.empty()) continue;
        pending = std::move(queue.front());
        queue.pop_front();
        --queued_count_;
        return true;
    }
    return false;
}

void NpuUrmaWorkers::enqueueRetry(const PendingSlice& pending) {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    queues_[static_cast<size_t>(pending.priority)].push_back(pending);
    ++queued_count_;
}

void NpuUrmaWorkers::deferPending(const PendingSlice& pending) {
    enqueueRetry(pending);
}

void NpuUrmaWorkers::workerLoop(size_t worker_index) {
    WorkerState& state = *worker_states_[worker_index];
    uint64_t last_timeout_scan = steadyNowNs();

    while (running_.load(std::memory_order_acquire)) {
        bool did_work = false;

        std::vector<Completed> completed;
        size_t drained_channels = 0;
        auto drain_status =
            state.completion.drain(adapter_, completed, drained_channels);
        if (!completed.empty()) {
            did_work = true;
            for (const auto& entry : completed) {
                handleCompletion(state, entry);
            }
        }
        if (!drain_status.ok()) {
            // #region debug-point D
            LOG_EVERY_N(ERROR, 1000)
                << "[DEBUG] sessionId=npu-urma-write-failure "
                << "runId=pre-fix hypothesisId=D "
                << "location=workers.cpp:drain msg=drain_failed data.worker="
                << worker_index << " data.status=" << drain_status.ToString();
            // #endregion
        }

        std::vector<PendingSlice> pending;
        for (uint32_t i = 0; i < params_.drain_batch; ++i) {
            PendingSlice entry;
            if (!popPending(entry)) break;
            did_work = true;
            pending.push_back(std::move(entry));
        }
        if (!pending.empty()) {
            processPendingBatch(state, worker_index, pending);
        }

        const uint64_t now = steadyNowNs();
        if (now - last_timeout_scan >= kTimeoutScanIntervalNs) {
            last_timeout_scan = now;
            scanTimeouts(state);
        }

        if (did_work) continue;

        std::unique_lock<std::mutex> lock(queue_mutex_);
        queue_cv_.wait_for(lock, std::chrono::nanoseconds(kIdleWaitNs), [&] {
            return !running_.load(std::memory_order_acquire) ||
                   queued_count_ > 0;
        });
    }
}

std::vector<NpuUrmaContextPtr> NpuUrmaWorkers::orderedLocalDevices(
    uint64_t device_mask) {
    std::vector<NpuUrmaContextPtr> result;
    for (const auto& context : contexts_) {
        if (!context || !context->active()) continue;
        if (device_mask != ~0ULL) {
            const Topology::NicID id = context->topologyId();
            if (id < 0 || id >= 64) continue;
            if (((device_mask >> id) & 1ULL) == 0) continue;
        }
        result.push_back(context);
    }
    std::stable_sort(result.begin(), result.end(),
                     [](const NpuUrmaContextPtr& a,
                        const NpuUrmaContextPtr& b) {
                         if (a->device().host_placement !=
                             b->device().host_placement) {
                             return preferDeviceEndpoint(a->device(),
                                                         b->device());
                         }
                         return a->inflightBytes() < b->inflightBytes();
                     });
    return result;
}

Status NpuUrmaWorkers::buildRoute(const PendingSlice& pending, Route& route) {
    if (segment_manager_ == nullptr) {
        return Status::InvalidArgument("missing segment manager" LOC_MARK);
    }
    const uint64_t remote_address = pending.slice->spec().remote_address;
    const uint64_t length = pending.slice->spec().length;

    return segment_manager_->withCachedSegment(
        pending.target_id, route.pin, [&](SegmentDesc* segment) -> Status {
            if (segment == nullptr) {
                return Status::InvalidEntry("missing segment" LOC_MARK);
            }
            if (segment->type != SegmentType::Memory) {
                return Status::InvalidMetadataType(
                    "remote segment is not memory-backed" LOC_MARK);
            }
            const auto& detail = std::get<MemorySegmentDesc>(segment->detail);

            route.remote_devices.clear();
            for (const auto& device : detail.devices) {
                auto it = device.transport_attrs.find(
                    TransportType::NPU_URMA);
                if (it == device.transport_attrs.end()) continue;
                DeviceMetadata metadata;
                if (!decodeDeviceMetadata(it->second, metadata).ok()) continue;
                route.remote_devices.push_back(std::move(metadata));
            }
            if (route.remote_devices.empty()) {
                // The peer may not have published this transport yet; let
                // withCachedSegment invalidate and refetch once.
                return Status::NeedsRefreshCache(
                    "peer publishes no NPU URMA endpoint" LOC_MARK);
            }

            bool covered = false;
            for (const auto& buffer : detail.buffers) {
                if (buffer.transport_attrs.count(TransportType::NPU_URMA) ==
                    0) {
                    continue;
                }
                if (coversRange(buffer.addr, buffer.length, remote_address,
                                length)) {
                    covered = true;
                    break;
                }
            }
            if (!covered) {
                return Status::AddressNotRegistered(
                    "remote range is not published by the peer" LOC_MARK);
            }
            return Status::OK();
        });
}

Status NpuUrmaWorkers::chooseAndResolveEndpoint(
    const PendingSlice& pending, const Route& route, size_t worker_index,
    std::shared_ptr<NpuUrmaEndpoint>& endpoint, NpuUrmaPostPath& path,
    ChannelPtr& channel) {
    for (const auto& local : orderedLocalDevices(pending.device_mask)) {
        const EdgeKey local_key = MakeEdgeKey(local->device());
        for (const auto& remote : route.remote_devices) {
            // Only a peer on the other end of the same wire can be reached
            // from this endpoint; anything else would build a channel that
            // never becomes ready.
            if (!EdgePairUsable(local_key, MakeEdgeKey(remote))) continue;

            // The generation is unknown before the endpoint exists, so rail
            // health is probed with a placeholder generation.
            const NpuUrmaPostPath probe{local->topologyId(),
                                        pending.target_id,
                                        remote.topology_id, 1};
            if (rails_ != nullptr && !rails_->available(probe)) continue;

            EndpointResolveRequest request;
            request.local_context = local;
            request.remote_segment_id = pending.target_id;
            request.remote_segment = route.pin.get();
            request.remote_topology_id = remote.topology_id;
            request.segment_generation = route.segment_generation;

            std::shared_ptr<NpuUrmaEndpoint> candidate;
            auto status = endpoint_resolver_(request, candidate);
            if (!status.ok() || !candidate || !candidate->ready()) {
                // #region debug-point A
                LOG_EVERY_N(ERROR, 100)
                    << "[DEBUG] sessionId=npu-urma-write-failure "
                    << "runId=pre-fix hypothesisId=A "
                    << "location=workers.cpp:endpoint_resolve "
                    << "msg=endpoint_resolve_failed data.local_nic="
                    << local->device().topology_name
                    << " data.remote_segment=" << pending.target_id
                    << " data.remote_topology=" << remote.topology_id
                    << " data.status=" << status.ToString();
                // #endregion
                if (candidate && candidate->failed() && endpoint_retirer_) {
                    endpoint_retirer_(candidate);
                }
                continue;
            }

            ChannelPtr selected = candidate->channel(worker_index);
            if (!selected) {
                if (endpoint_retirer_) endpoint_retirer_(candidate);
                continue;
            }

            endpoint = std::move(candidate);
            path = NpuUrmaPostPath{local->topologyId(), pending.target_id,
                                   remote.topology_id,
                                   endpoint->generation()};
            channel = std::move(selected);
            return Status::OK();
        }
    }
    return Status::DeviceNotFound("no usable NPU URMA path" LOC_MARK);
}

void NpuUrmaWorkers::processPendingBatch(
    WorkerState& state, size_t worker_index,
    const std::vector<PendingSlice>& pending) {
    std::vector<std::shared_ptr<Inflight>> batch;
    batch.reserve(pending.size());
    for (const auto& entry : pending) {
        std::shared_ptr<Inflight> prepared;
        if (!preparePending(worker_index, entry, prepared)) continue;
        if (!batch.empty() &&
            batch.back()->channel.get() != prepared->channel.get()) {
            postPendingBatch(state, batch);
        }
        batch.push_back(std::move(prepared));
    }
    postPendingBatch(state, batch);
}

bool NpuUrmaWorkers::preparePending(size_t worker_index,
                                    const PendingSlice& pending,
                                    std::shared_ptr<Inflight>& prepared) {
    Route route;
    auto status = buildRoute(pending, route);
    if (!status.ok()) {
        // #region debug-point A
        LOG(ERROR) << "[DEBUG] sessionId=npu-urma-write-failure "
                   << "runId=pre-fix hypothesisId=A "
                   << "location=workers.cpp:build_route msg=route_build_failed "
                   << "data.target_id=" << pending.target_id
                   << " data.status=" << status.ToString();
        // #endregion
        failUnposted(pending, status.IsAddressNotRegistered() ? INVALID
                                                               : FAILED,
                     false);
        return false;
    }

    std::shared_ptr<NpuUrmaEndpoint> endpoint;
    NpuUrmaPostPath path;
    ChannelPtr channel;
    status = chooseAndResolveEndpoint(pending, route, worker_index, endpoint,
                                      path, channel);
    if (!status.ok()) {
        // #region debug-point C
        LOG(ERROR) << "[DEBUG] sessionId=npu-urma-write-failure "
                   << "runId=pre-fix hypothesisId=C "
                   << "location=workers.cpp:choose_endpoint "
                   << "msg=endpoint_selection_failed data.target_id="
                   << pending.target_id << " data.status=" << status.ToString();
        // #endregion
        failUnposted(pending, FAILED, status.IsTooManyRequests());
        return false;
    }

    const auto& spec = pending.slice->spec();
    const uint64_t local_address =
        reinterpret_cast<uint64_t>(spec.local_address);
    LocalMemRef local_mem;
    status = buffers_->findLocal(local_address, spec.length,
                                 path.local_topology_id, local_mem);
    if (!status.ok()) {
        // #region debug-point A
        LOG(ERROR) << "[DEBUG] sessionId=npu-urma-write-failure "
                   << "runId=pre-fix hypothesisId=A "
                   << "location=workers.cpp:find_local "
                   << "msg=local_memory_lookup_failed data.local_address="
                   << local_address << " data.length=" << spec.length
                   << " data.local_topology=" << path.local_topology_id
                   << " data.status=" << status.ToString();
        // #endregion
        failUnposted(pending, status.IsAddressNotRegistered() ? INVALID
                                                               : FAILED,
                     false);
        return false;
    }

    std::optional<QuotaReservation> reservation;
    if (quota_ != nullptr) {
        reservation = quota_->tryAcquire(path, spec.length, 1);
        if (!reservation.has_value()) {
            deferPending(pending);
            return false;
        }
    }

    if (!endpoint->tryAcquireOutstanding(spec.length)) {
        if (reservation.has_value()) quota_->release(*reservation);
        deferPending(pending);
        return false;
    }

    auto attempt = pending.slice->beginAttempt(path);
    if (!attempt.has_value()) {
        endpoint->releaseOutstanding(spec.length);
        if (reservation.has_value()) quota_->release(*reservation);
        return false;
    }
    auto completion = pending.slice->completionToken(*attempt);
    if (!completion.has_value()) {
        endpoint->releaseOutstanding(spec.length);
        if (reservation.has_value()) quota_->release(*reservation);
        return false;
    }

    prepared = std::make_shared<Inflight>();
    prepared->completion_token = std::move(*completion);
    prepared->pending = pending;
    prepared->attempt = *attempt;
    prepared->path = path;
    prepared->endpoint = std::move(endpoint);
    prepared->channel = std::move(channel);
    prepared->local_context = std::move(local_mem.context);
    prepared->quota = std::move(reservation);
    prepared->token = nextCompletionToken();
    prepared->bytes = spec.length;
    return true;
}

void NpuUrmaWorkers::postPendingBatch(
    WorkerState& state, std::vector<std::shared_ptr<Inflight>>& batch) {
    if (batch.empty()) return;

    ChannelPtr channel = batch.front()->channel;
    std::vector<Xfer> xfers;
    xfers.reserve(batch.size());
    for (const auto& inflight : batch) {
        const auto& pending = inflight->pending;
        const auto& spec = pending.slice->spec();
        Xfer xfer;
        xfer.op = pending.opcode == Request::WRITE ? Op::kWrite : Op::kRead;
        xfer.local_addr = reinterpret_cast<uint64_t>(spec.local_address);
        xfer.remote_addr = spec.remote_address;
        xfer.length = spec.length;
        xfer.token = inflight->token;
        xfers.push_back(xfer);
    }

    size_t posted = 0;
    // #region debug-point B
    LOG(INFO) << "[DEBUG] sessionId=npu-urma-write-failure "
              << "runId=pre-fix hypothesisId=B "
              << "location=workers.cpp:post_entry msg=post_enter "
              << "data.batch_size=" << xfers.size()
              << " data.first_token=" << xfers.front().token;
    // #endregion
    Status status = adapter_->post(channel, xfers, posted);
    if (status.ok() && posted != batch.size()) {
        status = Status::InternalError(
            "NPU URMA adapter accepted an incomplete batch without an error"
            LOC_MARK);
    }
    // #region debug-point B
    LOG(INFO) << "[DEBUG] sessionId=npu-urma-write-failure "
              << "runId=pre-fix hypothesisId=B "
              << "location=workers.cpp:post_result msg=post_return "
              << "data.batch_size=" << xfers.size()
              << " data.posted=" << posted
              << " data.status=" << status.ToString();
    // #endregion
    if (!status.ok()) {
        // #region debug-point B
        LOG_EVERY_N(ERROR, 100)
            << "[DEBUG] sessionId=npu-urma-write-failure "
            << "runId=pre-fix hypothesisId=B "
            << "location=workers.cpp:post_failed msg=post_failed "
            << "data.batch_size=" << xfers.size() << " data.posted=" << posted
            << " data.status=" << status.ToString();
        // #endregion
    }

    const bool retryable = status.IsTooManyRequests();
    const uint64_t now = steadyNowNs();
    for (size_t i = 0; i < batch.size(); ++i) {
        auto& inflight = batch[i];
        if (i < posted) {
            (void)inflight->completion_token.markPosted(now);
            inflight->posted_ns = now;
            inflight->deadline_ns =
                now + static_cast<uint64_t>(params_.slice_timeout_ms) *
                          1'000'000ULL;

            state.inflight.emplace(inflight->token, inflight);
            state.completion.addChannel(inflight->channel);
            state.completion.addOutstanding(inflight->channel, 1);
            if (std::find(state.touched_endpoints.begin(),
                          state.touched_endpoints.end(),
                          inflight->endpoint) ==
                state.touched_endpoints.end()) {
                state.touched_endpoints.push_back(inflight->endpoint);
            }
            if (inflight->local_context) {
                inflight->local_context->addInflight(inflight->bytes);
            }
            inflight_count_.fetch_add(1, std::memory_order_relaxed);
            if (rails_ != nullptr) {
                (void)rails_->recordEndpointRebuild(inflight->path);
            }
            continue;
        }

        releaseUnposted(inflight);
        if (rails_ != nullptr) rails_->recordError(inflight->path);
        auto resolution =
            inflight->completion_token.resolve(FAILED, 0, retryable);
        if (resolution == NpuUrmaAttemptResolution::kRetryScheduled) {
            enqueueRetry(inflight->pending);
        }
    }
    batch.clear();
}

void NpuUrmaWorkers::releaseUnposted(
    const std::shared_ptr<Inflight>& inflight) {
    if (!inflight) return;
    if (inflight->endpoint) {
        inflight->endpoint->releaseOutstanding(inflight->bytes);
    }
    if (inflight->quota.has_value() && quota_ != nullptr) {
        quota_->release(*inflight->quota);
        inflight->quota.reset();
    }
}

void NpuUrmaWorkers::handleCompletion(WorkerState& state,
                                      const Completed& completed) {
    auto it = state.inflight.find(completed.token);
    if (it == state.inflight.end()) return;  // stale or already resolved
    auto inflight = it->second;
    state.inflight.erase(it);

    const bool success = completed.native_status == 0;
    if (rails_ != nullptr && !inflight->timed_out) {
        if (success) {
            const uint64_t now = steadyNowNs();
            rails_->recordSuccess(inflight->path, inflight->bytes,
                                  now > inflight->posted_ns
                                      ? now - inflight->posted_ns
                                      : 0);
        } else {
            rails_->recordError(inflight->path);
        }
    }
    if (!success) {
        LOG_EVERY_N(ERROR, 100)
            << "NPU URMA device completion failed: token=" << completed.token
            << " native_status=" << completed.native_status
            << " local_nic=" << inflight->path.local_topology_id
            << " remote_segment=" << inflight->path.remote_segment_id;
    }
    releaseInflight(inflight);
    if (success) {
        (void)inflight->completion_token.resolve(COMPLETED, inflight->bytes,
                                                 false);
    } else {
        (void)inflight->completion_token.resolve(FAILED, 0, false);
    }
}

void NpuUrmaWorkers::releaseInflight(
    const std::shared_ptr<Inflight>& inflight) {
    if (!inflight) return;
    if (inflight->endpoint) {
        inflight->endpoint->releaseOutstanding(inflight->bytes);
    }
    if (inflight->quota.has_value() && quota_ != nullptr) {
        quota_->release(*inflight->quota);
        inflight->quota.reset();
    }
    if (buffers_ != nullptr && inflight->path.local_topology_id >= 0) {
        // The context inflight counter is authoritative for path selection.
        for (const auto& context : contexts_) {
            if (context &&
                context->topologyId() == inflight->path.local_topology_id) {
                context->removeInflight(inflight->bytes);
                break;
            }
        }
    }
    inflight_count_.fetch_sub(1, std::memory_order_relaxed);
}

void NpuUrmaWorkers::resolveInflight(
    const std::shared_ptr<Inflight>& inflight, TransferStatusEnum outcome,
    bool retryable) {
    if (!inflight) return;
    releaseInflight(inflight);
    auto resolution = inflight->completion_token.resolve(outcome, 0, retryable);
    if (resolution == NpuUrmaAttemptResolution::kRetryScheduled) {
        enqueueRetry(inflight->pending);
    }
}

void NpuUrmaWorkers::scanTimeouts(WorkerState& state) {
    const uint64_t now = steadyNowNs();
    std::unordered_set<NpuUrmaEndpoint*> timed_out_endpoints;
    for (const auto& entry : state.inflight) {
        if (entry.second->deadline_ns != 0 && entry.second->deadline_ns <= now) {
            entry.second->timed_out = true;
            timed_out_endpoints.insert(entry.second->endpoint.get());
        }
    }
    if (timed_out_endpoints.empty()) return;

    for (NpuUrmaEndpoint* raw : timed_out_endpoints) {
        std::shared_ptr<NpuUrmaEndpoint> endpoint;
        for (const auto& candidate : state.touched_endpoints) {
            if (candidate.get() == raw) {
                endpoint = candidate;
                break;
            }
        }
        if (!endpoint) continue;

        if (rails_ != nullptr) {
            for (const auto& entry : state.inflight) {
                if (entry.second->endpoint.get() == raw) {
                    rails_->recordTimeout(entry.second->path);
                }
            }
        }

        // A timeout never releases buffers: fence and drain first. Only after
        // a successful fence may the remaining work be resolved.
        (void)endpoint->retire();
        std::vector<Completed> drained;
        auto status = endpoint->quiesce(drained);
        if (!status.ok()) {
            LOG_EVERY_N(ERROR, 100)
                << "NPU URMA timeout fence failed; keeping buffers alive: "
                << status.ToString();
            continue;
        }

        for (const auto& completed : drained) {
            handleCompletion(state, completed);
        }

        std::vector<std::shared_ptr<Inflight>> remaining;
        for (const auto& entry : state.inflight) {
            if (entry.second->endpoint.get() == raw) {
                remaining.push_back(entry.second);
            }
        }
        for (const auto& inflight : remaining) {
            state.inflight.erase(inflight->token);
            state.completion.removeChannel(inflight->channel);
            resolveInflight(inflight, TIMEOUT, false);
        }

        state.touched_endpoints.erase(
            std::remove(state.touched_endpoints.begin(),
                        state.touched_endpoints.end(), endpoint),
            state.touched_endpoints.end());
    }
}

void NpuUrmaWorkers::failUnposted(const PendingSlice& pending,
                                  TransferStatusEnum outcome, bool retryable) {
    if (!pending.slice) return;
    auto resolution =
        pending.slice->resolveBeforePost(outcome, 0, retryable);
    if (resolution == NpuUrmaAttemptResolution::kRetryScheduled) {
        enqueueRetry(pending);
    }
}

}  // namespace mooncake::tent::npu_urma
