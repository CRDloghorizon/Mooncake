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

#include "tent/transport/npu_urma/context.h"

#include <glog/logging.h>

#include <chrono>
#include <mutex>
#include <vector>

namespace mooncake::tent::npu_urma {
namespace {

uint64_t steadyNowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

}  // namespace

NpuUrmaContext::NpuUrmaContext(Topology::NicID topology_id,
                               DiscoveredEndpoint device,
                               std::shared_ptr<HcommAdapter> adapter)
    : topology_id_(topology_id),
      device_(std::move(device)),
      adapter_(std::move(adapter)) {}

NpuUrmaContext::~NpuUrmaContext() {
    auto status = shutdown();
    if (!status.ok()) {
        // There is no caller left to retry. Leaking the endpoint is the only
        // safe failure mode: releasing it without a fence could let a device
        // keep DMA into memory the process already handed back. The OS and
        // the provider reclaim it at process exit.
        LOG(ERROR) << "Preserve undrained NPU URMA endpoint during "
                      "destruction: "
                   << status.ToString();
        static auto* leaked = new std::vector<ContextPtr>();
        static auto* leaked_mutex = new std::mutex();
        std::scoped_lock lock(lifecycle_mutex_, *leaked_mutex);
        if (handle_) leaked->push_back(std::move(handle_));
    }
}

Status NpuUrmaContext::initialize() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (state() != State::kUninitialized) {
        return Status::InvalidArgument("context already initialized" LOC_MARK);
    }
    if (!adapter_) {
        return Status::InvalidArgument("missing adapter" LOC_MARK);
    }

    ContextPtr handle;
    CHECK_STATUS(adapter_->openEndpoint(device_.spec(), handle));

    uint16_t port = 0;
    // A host endpoint listens only when it acts as the socket server; asking
    // for the port early keeps the handshake payload deterministic.
    auto status = adapter_->listenPort(handle, port);
    if (!status.ok()) {
        LOG(WARNING) << "NPU URMA endpoint " << device_.topology_name
                     << " has no listen port: " << status.ToString();
        port = 0;
    }

    handle_ = std::move(handle);
    port_ = port;
    state_.store(State::kActive, std::memory_order_release);
    return Status::OK();
}

Status NpuUrmaContext::shutdown() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    return shutdownLocked();
}

Status NpuUrmaContext::shutdownLocked() {
    if (state() == State::kClosed) return Status::OK();
    state_.store(State::kDraining, std::memory_order_release);
    if (!handle_) {
        state_.store(State::kClosed, std::memory_order_release);
        return Status::OK();
    }
    auto status = adapter_->closeEndpoint(handle_);
    if (!status.ok()) {
        // Keep the handle and stay in Draining so a retry can finish the
        // release; dropping it here would lose the only way to release it.
        return status;
    }
    state_.store(State::kClosed, std::memory_order_release);
    return Status::OK();
}

bool NpuUrmaContext::markUnavailable() noexcept {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (state() != State::kActive) {
        ++failure_epoch_;
        return false;
    }
    state_.store(State::kFailed, std::memory_order_release);
    last_failure_ns_.store(steadyNowNs(), std::memory_order_release);
    failure_cleanup_complete_ = false;
    ++failure_epoch_;
    return true;
}

void NpuUrmaContext::completeFailureCleanup() noexcept {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    failure_cleanup_complete_ = true;
}

bool NpuUrmaContext::recordPollSuccess(uint64_t cooldown_ns) noexcept {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (state() != State::kFailed) return state() == State::kActive;
    if (!failure_cleanup_complete_) return false;
    const uint64_t now = steadyNowNs();
    const uint64_t last_failure = last_failure_ns_.load(std::memory_order_acquire);
    if (now < last_failure || now - last_failure < cooldown_ns) return false;
    if (last_success_epoch_ == failure_epoch_) return false;
    last_success_epoch_ = failure_epoch_;
    state_.store(State::kActive, std::memory_order_release);
    recovery_count_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void NpuUrmaContext::addInflight(uint64_t bytes) noexcept {
    inflight_bytes_.fetch_add(bytes, std::memory_order_relaxed);
    outstanding_xfers_.fetch_add(1, std::memory_order_relaxed);
}

void NpuUrmaContext::removeInflight(uint64_t bytes) noexcept {
    uint64_t current = inflight_bytes_.load(std::memory_order_relaxed);
    while (true) {
        const uint64_t next = current > bytes ? current - bytes : 0;
        if (inflight_bytes_.compare_exchange_weak(current, next,
                                                 std::memory_order_relaxed)) {
            break;
        }
    }
    uint64_t xfers = outstanding_xfers_.load(std::memory_order_relaxed);
    while (true) {
        const uint64_t next = xfers > 0 ? xfers - 1 : 0;
        if (outstanding_xfers_.compare_exchange_weak(xfers, next,
                                                     std::memory_order_relaxed)) {
            break;
        }
    }
}

}  // namespace mooncake::tent::npu_urma
