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

#include "tent/transport/npu_urma/endpoint.h"

#include <glog/logging.h>

#include <algorithm>
#include <chrono>
#include <thread>
#include <utility>

#include "tent/transport/npu_urma/edge_match.h"

namespace mooncake::tent::npu_urma {
namespace {

// hcomm limits channelName to 191 bytes; keep the deterministic base well
// below that by hashing long path pairs.
constexpr size_t kMaxChannelNameBase = 120;

uint64_t fnv1a(const std::string& text) {
    uint64_t hash = 1469598103934665603ULL;
    for (unsigned char c : text) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    return hash;
}

std::string hex64(uint64_t value) {
    static const char kDigits[] = "0123456789abcdef";
    std::string text(16, '0');
    for (int i = 15; i >= 0; --i) {
        text[static_cast<size_t>(i)] = kDigits[value & 0x0F];
        value >>= 4;
    }
    return text;
}

std::string buildChannelNameBase(const std::string& prefix,
                                 const std::string& local_path,
                                 const std::string& peer_path) {
    // Both peers must derive the same name, so the pair is sorted first.
    std::string first = local_path;
    std::string second = peer_path;
    if (second < first) std::swap(first, second);
    std::string base = prefix + "-" + first + "_" + second;
    if (base.size() <= kMaxChannelNameBase) return base;
    return prefix + "-" + hex64(fnv1a(first + "\n" + second));
}

}  // namespace

size_t NpuUrmaEndpointKeyHash::operator()(
    const NpuUrmaEndpointKey& key) const noexcept {
    size_t seed = std::hash<int>{}(key.local_topology_id);
    auto combine = [&seed](size_t value) {
        seed ^= value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
    };
    combine(std::hash<SegmentID>{}(key.remote_segment_id));
    combine(std::hash<int>{}(key.remote_topology_id));
    combine(std::hash<std::string>{}(key.peer_nic_path));
    return seed;
}

uint64_t NpuUrmaEndpoint::allocateGeneration() noexcept {
    static std::atomic<uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

NpuUrmaEndpoint::NpuUrmaEndpoint(NpuUrmaEndpointKey key,
                                 NpuUrmaContextPtr context,
                                 std::shared_ptr<HcommAdapter> adapter,
                                 uint32_t channel_count,
                                 std::string channel_name_prefix,
                                 uint32_t sq_depth, uint32_t scq_depth,
                                 uint32_t qos)
    : key_(std::move(key)),
      context_(std::move(context)),
      adapter_(std::move(adapter)),
      channel_count_(channel_count),
      channel_name_prefix_(std::move(channel_name_prefix)),
      sq_depth_(sq_depth),
      scq_depth_(scq_depth),
      qos_(qos),
      generation_(allocateGeneration()),
      // The active RPC caller creates the client channel. The passive RPC
      // handler creates the server channel, matching the bootstrap direction.
      role_(key_.remote_topology_id < 0 ? kRoleServer : kRoleClient),
      channel_name_base_(buildChannelNameBase(
          channel_name_prefix_,
          context_ ? context_->device().topology_name : std::string(),
          key_.peer_nic_path)) {}

NpuUrmaEndpoint::~NpuUrmaEndpoint() {
    std::vector<Completed> drained;
    auto status = quiesce(drained);
    if (!status.ok() ||
        outstanding_xfers_.load(std::memory_order_relaxed) != 0) {
        // A caller that drops the final reference after a failed fence must
        // not let the channel destructors release an unfenced channel. A
        // process-lifetime quarantine is safer than DMA-after-free.
        static auto* leaked = new std::vector<ChannelPtr>();
        static auto* leaked_mutex = new std::mutex();
        std::scoped_lock lock(lifecycle_mutex_, *leaked_mutex);
        leaked->insert(leaked->end(),
                       std::make_move_iterator(channels_.begin()),
                       std::make_move_iterator(channels_.end()));
        channels_.clear();
        LOG(ERROR) << "Preserve undrained NPU URMA channels during endpoint "
                      "destruction: "
                   << status.ToString();
    }
}

std::string NpuUrmaEndpoint::channelName(size_t index) const {
    return channel_name_base_ + "#" + std::to_string(index);
}

Status NpuUrmaEndpoint::makeBootstrapDesc(const std::string& segment_name,
                                          const std::string& local_nic_path,
                                          const std::string& peer_nic_path,
                                          uint64_t segment_generation,
                                          NpuUrmaBootstrapDesc& output) const {
    if (!context_) {
        return Status::InvalidArgument("endpoint has no context" LOC_MARK);
    }
    const EndpointSpec spec = context_->device().spec();

    output = NpuUrmaBootstrapDesc{};
    output.protocol_version = 1;
    output.segment_name = segment_name;
    output.local_nic_path = local_nic_path;
    output.peer_nic_path = peer_nic_path;
    output.local_protocol = spec.protocol;
    output.local_addr_type = spec.addr_type;
    output.local_addr_hex = EidToHex(spec.addr);
    output.local_dst_eid = context_->device().dst_eid;
    output.local_plane = context_->device().plane;
    output.local_matching_id = context_->device().matching_id;
    output.local_loc_type = spec.loc_type;
    output.local_dev_phy_id = spec.dev_phy_id;
    output.local_super_dev_id = spec.super_dev_id;
    output.local_super_pod_idx = spec.super_pod_idx;
    output.local_server_idx = spec.server_idx;
    output.local_device_id = context_->device().user_dev_id;
    output.listen_port = context_->listenPort();
    output.role = role_;
    output.channel_name = channel_name_base_;
    output.channel_num = channel_count_;
    // UB Drain requires one notify resource on every channel.
    output.notify_num = 1;
    output.exchange_all_mems = true;
    output.endpoint_generation = generation_;
    output.segment_generation = segment_generation;
    output.capabilities = {"ub_ctp", "device_memory", "host_memory"};
    return Status::OK();
}

Status NpuUrmaEndpoint::failLocked(Status status) {
    lifecycle_status_ = status;
    state_.store(State::kFailed, std::memory_order_release);
    return status;
}

Status NpuUrmaEndpoint::startLocked(const NpuUrmaBootstrapDesc& peer) {
    if (state() != State::kUninitialized && state() != State::kHandshaking) {
        return Status::InvalidArgument(
            "endpoint is not connectable in its current state" LOC_MARK);
    }
    if (!context_ || !context_->active()) {
        return failLocked(
            Status::DeviceNotFound("local context is not active" LOC_MARK));
    }
    state_.store(State::kHandshaking, std::memory_order_release);

    if (peer.endpoint_generation == 0) {
        return failLocked(Status::InvalidArgument(
            "peer endpoint generation must be non-zero" LOC_MARK));
    }
    if (peer.channel_num != channel_count_) {
        return failLocked(Status::InvalidArgument(
            "peer channel count does not match the local count" LOC_MARK));
    }
    if (peer.channel_name != channel_name_base_) {
        return failLocked(Status::InvalidArgument(
            "peer channel name does not match the local name" LOC_MARK));
    }
    if (peer.notify_num != 1) {
        return failLocked(Status::InvalidArgument(
            "peer notify count does not provide UB Drain resources" LOC_MARK));
    }
    EndpointSpec remote;
    remote.protocol = peer.local_protocol;
    remote.addr_type = peer.local_addr_type;
    if (!HexToEid(peer.local_addr_hex, remote.addr)) {
        return failLocked(Status::InvalidArgument(
            "peer endpoint address is not a valid EID" LOC_MARK));
    }
    remote.loc_type = peer.local_loc_type;
    remote.dev_phy_id = peer.local_dev_phy_id;
    remote.super_dev_id = peer.local_super_dev_id;
    remote.super_pod_idx = peer.local_super_pod_idx;
    remote.server_idx = peer.local_server_idx;

    // The channel only comes up when both endpoints sit on the two ends of
    // the same wire, so the peer's edge must name this endpoint's address
    // and this endpoint's edge must name the peer's address.
    EdgeKey remote_key;
    remote_key.comm_id = peer.local_addr_hex;
    remote_key.dst_eid = peer.local_dst_eid;
    remote_key.plane = peer.local_plane;
    remote_key.device_placement = peer.local_loc_type == kLocTypeDevice;
    remote_key.local_id = peer.local_matching_id;
    const EdgeKey local_key = MakeEdgeKey(context_->device());
    if (!EdgePairUsable(local_key, remote_key)) {
        return failLocked(Status::InvalidArgument(
            "the peer endpoint is not the other end of this edge: local "
            "comm_id=" + local_key.comm_id + " dst_eid=" + local_key.dst_eid +
            ", peer comm_id=" + remote_key.comm_id +
            " dst_eid=" + remote_key.dst_eid + LOC_MARK));
    }

    // hcomm cannot build a channel from an endpoint to itself: the first
    // hardware run failed on a same-card, same-EID self-loopback. Reject it
    // up front instead of creating channels that never become ready.
    const EndpointSpec local_spec = context_->device().spec();
    if (peer.local_addr_hex == EidToHex(local_spec.addr) &&
        peer.local_addr_type == local_spec.addr_type &&
        peer.local_loc_type == local_spec.loc_type &&
        (local_spec.loc_type != kLocTypeDevice ||
         peer.local_dev_phy_id == local_spec.dev_phy_id)) {
        return failLocked(Status::InvalidArgument(
            "hcomm does not support a channel from an endpoint to itself" LOC_MARK));
    }

    // One line per endpoint incarnation: which edge was matched, on which
    // NIC, in which role. Path selection is otherwise invisible on hardware.
    LOG(INFO) << "NPU URMA path selected: local_nic="
              << context_->device().topology_name
              << " placement=" << (local_key.device_placement ? "device"
                                                              : "host")
              << " comm_id=" << local_key.comm_id
              << " dst_eid=" << local_key.dst_eid
              << " peer_nic=" << key_.peer_nic_path
              << " peer_placement="
              << (remote_key.device_placement ? "device" : "host")
              << " peer_comm_id=" << remote_key.comm_id
              << " peer_dst_eid=" << remote_key.dst_eid
              << " role=" << (role_ == kRoleServer ? "server" : "client")
              << " channels=" << channel_count_;

    std::vector<ChannelSpec> specs;
    specs.reserve(channel_count_);
    for (uint32_t i = 0; i < channel_count_; ++i) {
        ChannelSpec spec;
        spec.remote = remote;
        spec.role = role_;
        // The server listens on its own port; the client dials the peer's.
        spec.port = role_ == kRoleServer
                        ? context_->listenPort()
                        : static_cast<uint16_t>(peer.listen_port);
        spec.name = channelName(i);
        spec.sq_depth = sq_depth_;
        spec.scq_depth = scq_depth_;
        spec.qos = qos_;
        specs.push_back(std::move(spec));
    }

    // #region debug-point A:final-edge-and-role
    LOG(INFO) << "[DEBUG] sessionId=npu-urma-channel-create "
              << "runId=classic-perf hypothesisId=A,C "
              << "location=endpoint.cpp:before_create "
              << "msg=final_npu_urma_channel_spec data.local_nic="
              << context_->device().topology_name << " data.local_eid="
              << local_key.comm_id << " data.peer_nic=" << key_.peer_nic_path
              << " data.peer_eid=" << remote_key.comm_id
              << " data.local_dst_eid=" << local_key.dst_eid
              << " data.peer_dst_eid=" << remote_key.dst_eid
              << " data.role=" << (role_ == kRoleServer ? "server" : "client")
              << " data.port=" << specs.front().port
              << " data.local_listen_port=" << context_->listenPort()
              << " data.peer_listen_port=" << peer.listen_port
              << " data.channel_name_base=" << channel_name_base_
              << " data.channel_count=" << specs.size()
              << " data.sq_depth=" << sq_depth_
              << " data.scq_depth=" << scq_depth_ << " data.qos=" << qos_
              << " data.thread=" << std::this_thread::get_id();
    // #endregion
    std::vector<ChannelPtr> channels;
    auto status =
        adapter_->createChannels(context_->handle(), specs, channels);
    channels_ = std::move(channels);
    if (!status.ok()) return failLocked(status);

    channels_ready_ = false;
    state_.store(State::kConnecting, std::memory_order_release);
    peer_ = peer;
    peer_generation_.store(peer.endpoint_generation,
                           std::memory_order_release);
    lifecycle_status_ = Status::OK();
    return Status::OK();
}

Status NpuUrmaEndpoint::connect(const NpuUrmaBootstrapDesc& peer,
                                uint32_t timeout_ms, bool wait_for_ready) {
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        const State current = state();
        if (current == State::kReady) {
            // Workers that shared an in-progress incarnation arrive here one
            // at a time. The first caller has already completed the
            // connection.
            if (peer_.endpoint_generation == peer.endpoint_generation) {
                return Status::OK();
            }
            return Status::InvalidArgument(
                "endpoint is already connected to a different peer "
                "incarnation" LOC_MARK);
        }

        if (current == State::kConnecting) {
            if (peer_.endpoint_generation != peer.endpoint_generation) {
                return Status::InvalidArgument(
                    "endpoint is connecting to a different peer incarnation" LOC_MARK);
            }
        } else if (current == State::kFailed) {
            return lifecycle_status_.ok()
                       ? Status::InternalError("endpoint has failed" LOC_MARK)
                       : lifecycle_status_;
        } else {
            auto status = startLocked(peer);
            if (!status.ok()) return status;
        }
        if (!wait_for_ready) return Status::OK();
    }
    return waitUntilReady(timeout_ms);
}

Status NpuUrmaEndpoint::waitUntilReady(uint32_t timeout_ms) {
    // Only one caller may poll HcommChannelGetStatus for this endpoint at a
    // time. A second bootstrap RPC or a worker sharing this incarnation waits
    // here until the driver finishes and observes the resulting state.
    std::lock_guard<std::mutex> driver_lock(handshake_driver_mutex_);
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (true) {
        if (stop_handshake_.load(std::memory_order_acquire)) {
            return Status::InternalError(
                "NPU URMA handshake was stopped" LOC_MARK);
        }

        std::vector<ChannelStatus> statuses;
        {
            std::lock_guard<std::mutex> lock(lifecycle_mutex_);
            const State current = state();
            if (current == State::kReady) return Status::OK();
            if (current != State::kConnecting) {
                return lifecycle_status_.ok()
                           ? Status::InvalidArgument(
                                 "endpoint is not connecting" LOC_MARK)
                           : lifecycle_status_;
            }

            auto status = adapter_->driveChannels(channels_, statuses);
            if (!status.ok()) return failLocked(status);

            bool all_ready = !statuses.empty();
            for (const auto& channel_status : statuses) {
                if (channel_status.failed) {
                    return failLocked(Status::InternalError(
                        "hcomm channel handshake failed, native=" +
                        std::to_string(channel_status.native) + LOC_MARK));
                }
                if (!channel_status.ready) all_ready = false;
            }
            if (all_ready) {
                channels_ready_ = true;
                state_.store(State::kReady, std::memory_order_release);
                return Status::OK();
            }
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            std::lock_guard<std::mutex> lock(lifecycle_mutex_);
            if (state() == State::kReady) return Status::OK();
            if (state() != State::kConnecting) {
                return lifecycle_status_.ok()
                           ? Status::InvalidArgument(
                                 "endpoint is not connecting" LOC_MARK)
                           : lifecycle_status_;
            }
            return failLocked(Status::TimedOut(
                "hcomm channel handshake did not become ready" LOC_MARK));
        }
        // driveChannels itself advances the state machine; a short pause
        // keeps a slow peer from spinning a core.
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void NpuUrmaEndpoint::startHandshakeDriver(uint32_t timeout_ms) {
    if (state() != State::kConnecting) return;
    std::lock_guard<std::mutex> lock(handshake_thread_mutex_);
    if (handshake_thread_.joinable()) return;
    stop_handshake_.store(false, std::memory_order_release);
    handshake_thread_ = std::thread([this, timeout_ms]() {
        auto status = waitUntilReady(timeout_ms);
        if (!status.ok() && !stop_handshake_.load(std::memory_order_acquire)) {
            LOG(ERROR) << "NPU URMA background handshake failed: "
                       << status.ToString();
        }
    });
}

void NpuUrmaEndpoint::stopHandshakeDriver() {
    stop_handshake_.store(true, std::memory_order_release);
    std::thread thread;
    {
        std::lock_guard<std::mutex> lock(handshake_thread_mutex_);
        thread = std::move(handshake_thread_);
    }
    if (thread.joinable()) thread.join();
}

bool NpuUrmaEndpoint::tryAcquireOutstanding(uint64_t bytes) noexcept {
    if (state_.load(std::memory_order_acquire) != State::kReady) return false;
    outstanding_xfers_.fetch_add(1, std::memory_order_relaxed);
    outstanding_bytes_.fetch_add(bytes, std::memory_order_relaxed);
    // Re-check after the increment so a concurrent retire cannot admit work.
    if (state_.load(std::memory_order_acquire) != State::kReady) {
        releaseOutstanding(bytes);
        return false;
    }
    return true;
}

void NpuUrmaEndpoint::releaseOutstanding(uint64_t bytes) noexcept {
    uint64_t xfers = outstanding_xfers_.load(std::memory_order_relaxed);
    while (xfers > 0) {
        if (outstanding_xfers_.compare_exchange_weak(xfers, xfers - 1,
                                                     std::memory_order_relaxed)) {
            break;
        }
    }
    uint64_t current = outstanding_bytes_.load(std::memory_order_relaxed);
    while (true) {
        const uint64_t next = current > bytes ? current - bytes : 0;
        if (outstanding_bytes_.compare_exchange_weak(current, next,
                                                    std::memory_order_relaxed)) {
            break;
        }
    }
}

Status NpuUrmaEndpoint::retire() {
    stopHandshakeDriver();
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (state() == State::kDestroyed || state() == State::kDestroying) {
        return Status::OK();
    }
    state_.store(State::kDestroying, std::memory_order_release);
    return Status::OK();
}

Status NpuUrmaEndpoint::quiesce(std::vector<Completed>& completed) {
    stopHandshakeDriver();
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (state() == State::kDestroyed) return Status::OK();
    state_.store(State::kDestroying, std::memory_order_release);
    if (channels_.empty()) {
        state_.store(State::kDestroyed, std::memory_order_release);
        return Status::OK();
    }

    // A never-READY channel still holds the zeroed HcommAicpuChannelCtx
    // returned by HcommChannelCreate: hcomm only launches the device-side
    // channel-init kernel after every channel reports READY. Calling fence or
    // drain on it would dispatch an AICPU kernel that dereferences the
    // uninitialized handle. Nothing was posted either, so destroy directly.
    if (channels_ready_) {
        if (!native_quiesced_) {
            for (const auto& channel : channels_) {
                auto status = adapter_->fence(channel);
                if (!status.ok()) {
                    // No drain guarantee: keep every channel alive so the
                    // caller can retry, and never release buffers here.
                    lifecycle_status_ = status;
                    return status;
                }
            }
            native_quiesced_ = true;
        }

        for (const auto& channel : channels_) {
            auto status = adapter_->poll(channel, completed);
            if (!status.ok()) {
                lifecycle_status_ = status;
                return status;
            }
        }
    }

    std::vector<ChannelPtr> remaining = channels_;
    auto status = adapter_->destroyChannels(remaining);
    channels_ = std::move(remaining);
    if (!status.ok()) {
        lifecycle_status_ = status;
        return status;
    }

    channels_.clear();
    lifecycle_status_ = Status::OK();
    state_.store(State::kDestroyed, std::memory_order_release);
    return Status::OK();
}

bool NpuUrmaEndpoint::reusable() const noexcept {
    return state() == State::kReady;
}

size_t NpuUrmaEndpoint::channelCount() const {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    return channels_.size();
}

ChannelPtr NpuUrmaEndpoint::channel(size_t index) const {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (index >= channels_.size()) return nullptr;
    return channels_[index];
}

std::vector<ChannelPtr> NpuUrmaEndpoint::channels() const {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    return channels_;
}

Status NpuUrmaEndpoint::lifecycleStatus() const {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    return lifecycle_status_;
}

}  // namespace mooncake::tent::npu_urma
