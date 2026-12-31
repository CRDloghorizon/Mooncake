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

#include "tent/transport/npu_urma/npu_urma_transport.h"

#include <glog/logging.h>

#include <algorithm>
#include <atomic>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "tent/runtime/segment_manager.h"
#include "tent/thirdparty/nlohmann/json.h"
#include "tent/transport/npu_urma/buffers.h"
#include "tent/transport/npu_urma/context.h"
#include "tent/transport/npu_urma/driver_probe.h"
#include "tent/transport/npu_urma/endpoint.h"
#include "tent/transport/npu_urma/endpoint_store.h"
#include "tent/transport/npu_urma/hcomm_adapter.h"
#include "tent/transport/npu_urma/params.h"
#include "tent/transport/npu_urma/quota.h"
#include "tent/transport/npu_urma/rail_monitor.h"
#include "tent/transport/npu_urma/slice.h"
#include "tent/transport/npu_urma/topology_attrs.h"
#include "tent/transport/npu_urma/workers.h"

namespace mooncake::tent {

struct NpuUrmaTransport::Impl {
    std::mutex lifecycle_mutex;
    std::shared_ptr<npu_urma::HcommAdapter> adapter;
    bool adapter_initialized{false};
    bool callback_installed{false};
    std::atomic<bool> installed{false};
    std::atomic<bool> shutting_down{false};
    // Bumped whenever the local buffer set changes. A channel only exchanges
    // memory when it is created, so endpoints are retired on every bump.
    std::atomic<uint64_t> buffer_generation{1};

    npu_urma::NpuUrmaParams params;
    std::string local_segment_name;
    std::shared_ptr<ControlService> metadata;
    std::shared_ptr<Topology> local_topology;
    std::shared_ptr<Config> conf;

    std::vector<npu_urma::NpuUrmaContextPtr> contexts;
    std::unordered_map<Topology::NicID, npu_urma::NpuUrmaContextPtr>
        context_by_topology_id;
    std::unique_ptr<npu_urma::NpuUrmaBufferManager> buffers;
    std::unique_ptr<npu_urma::NpuUrmaEndpointStore> endpoints;
    std::unique_ptr<npu_urma::RailMonitor> rails;
    std::unique_ptr<npu_urma::QuotaManager> quota;
    std::unique_ptr<npu_urma::NpuUrmaWorkers> workers;

    // Endpoints created by an inbound bootstrap. They are keyed by NIC path
    // because the passive side does not know the peer's segment id.
    std::mutex passive_mutex;
    std::unordered_map<std::string, std::shared_ptr<npu_urma::NpuUrmaEndpoint>>
        passive_endpoints;

    static std::string passiveKey(Topology::NicID local_id,
                                  const std::string& peer_path) {
        return std::to_string(local_id) + "|" + peer_path;
    }

    Status publishLocalDevices() {
        auto& manager = metadata->segmentManager();
        CHECK_STATUS(manager.updateLocal([this](SegmentDesc& segment) -> Status {
            if (segment.type != SegmentType::Memory) {
                return Status::InvalidMetadataType(
                    "Local segment is not memory-backed" LOC_MARK);
            }
            auto& detail = std::get<MemorySegmentDesc>(segment.detail);
            detail.transport_attrs[TransportType::NPU_URMA] =
                nlohmann::json{{"schema_version", 1},
                               {"protocol", "ub_ctp"},
                               {"notifications", false}}
                    .dump();
            std::unordered_set<std::string> existing;
            for (const auto& device : detail.devices) {
                existing.insert(device.name);
            }
            for (const auto& context : contexts) {
                if (!context || !context->active()) continue;
                if (!existing.insert(context->device().topology_name).second) {
                    continue;
                }
                DeviceDesc device;
                device.name = context->device().topology_name;
                device.lid = 0;
                device.gid.clear();
                device.transport_attrs[TransportType::NPU_URMA] =
                    npu_urma::encodeDeviceMetadata(context->topologyId(),
                                                   context->device());
                detail.devices.push_back(std::move(device));
            }
            return Status::OK();
        }));
        return manager.synchronizeLocal();
    }

    void retireEndpoint(const std::shared_ptr<npu_urma::NpuUrmaEndpoint>& e) {
        if (!e) return;
        if (endpoints) (void)endpoints->retire(e);
        std::lock_guard<std::mutex> lock(passive_mutex);
        for (auto it = passive_endpoints.begin();
             it != passive_endpoints.end();) {
            if (it->second == e) {
                it = passive_endpoints.erase(it);
            } else {
                ++it;
            }
        }
    }

    void onLocalBufferSetChanged() {
        buffer_generation.fetch_add(1, std::memory_order_release);
        if (endpoints) (void)endpoints->retireAll();
        std::lock_guard<std::mutex> lock(passive_mutex);
        for (auto& entry : passive_endpoints) {
            if (entry.second) (void)entry.second->retire();
        }
        passive_endpoints.clear();
    }

    Status resolveEndpoint(
        const npu_urma::NpuUrmaWorkers::EndpointResolveRequest& request,
        std::shared_ptr<npu_urma::NpuUrmaEndpoint>& endpoint) {
        if (!request.local_context || request.remote_segment == nullptr) {
            return Status::InvalidArgument(
                "endpoint resolve request is incomplete" LOC_MARK);
        }

        std::string peer_name;
        const auto& detail =
            std::get<MemorySegmentDesc>(request.remote_segment->detail);
        for (const auto& device : detail.devices) {
            auto it = device.transport_attrs.find(TransportType::NPU_URMA);
            if (it == device.transport_attrs.end()) continue;
            npu_urma::DeviceMetadata metadata;
            if (!npu_urma::decodeDeviceMetadata(it->second, metadata).ok()) {
                continue;
            }
            if (metadata.topology_id == request.remote_topology_id) {
                peer_name = device.name;
                break;
            }
        }
        if (peer_name.empty()) {
            return Status::InvalidEntry(
                "peer endpoint is not published in the remote segment" LOC_MARK);
        }

        // An inbound bootstrap may already have built this path.
        {
            std::lock_guard<std::mutex> lock(passive_mutex);
            auto it = passive_endpoints.find(
                passiveKey(request.local_context->topologyId(), peer_name));
            if (it != passive_endpoints.end() && it->second &&
                it->second->ready()) {
                endpoint = it->second;
                return Status::OK();
            }
        }

        npu_urma::NpuUrmaEndpointKey key;
        key.local_topology_id = request.local_context->topologyId();
        key.remote_segment_id = request.remote_segment_id;
        key.remote_topology_id = request.remote_topology_id;
        key.peer_nic_path = peer_name;

        std::shared_ptr<npu_urma::NpuUrmaEndpoint> candidate;
        CHECK_STATUS(
            endpoints->getOrCreate(key, request.local_context, candidate));
        if (candidate->ready()) {
            endpoint = std::move(candidate);
            return Status::OK();
        }

        NpuUrmaBootstrapDesc local_desc;
        auto status = candidate->makeBootstrapDesc(
            local_segment_name, request.local_context->device().topology_name,
            peer_name, buffer_generation.load(std::memory_order_acquire),
            local_desc);
        if (!status.ok()) return status;

        NpuUrmaBootstrapDesc peer_desc;
        status = ControlClient::bootstrapNpuUrma(
            request.remote_segment->rpc_server_addr, local_desc, peer_desc);
        // This incarnation can be shared with other workers. A caller-local
        // RPC failure must not retire a connection another caller is building.
        if (!status.ok()) return status;

        status = candidate->connect(peer_desc, params.handshake_timeout_ms);
        if (!status.ok()) {
            if (candidate->failed()) retireEndpoint(candidate);
            return status;
        }

        // The passive side returned after creating its server channels so this
        // active client could create its side. Complete the passive READY wait
        // with a second bootstrap now that the native handshake can finish.
        status = ControlClient::bootstrapNpuUrma(
            request.remote_segment->rpc_server_addr, local_desc, peer_desc);
        if (!status.ok()) {
            retireEndpoint(candidate);
            return status;
        }
        status = candidate->connect(peer_desc, params.handshake_timeout_ms);
        if (!status.ok()) {
            if (candidate->failed()) retireEndpoint(candidate);
            return status;
        }

        endpoint = std::move(candidate);
        return Status::OK();
    }

    int onBootstrap(const NpuUrmaBootstrapDesc& request,
                    NpuUrmaBootstrapDesc& response) {
        if (request.protocol_version != 1) {
            response.reply_msg = "unsupported NPU URMA bootstrap version";
            return -1;
        }
        if (request.channel_num != params.channel_per_endpoint) {
            response.reply_msg = "channel count mismatch";
            return -1;
        }
        if (request.notify_num != 1) {
            response.reply_msg = "UB Drain requires notify_num=1";
            return -1;
        }

        npu_urma::NpuUrmaContextPtr local;
        for (const auto& context : contexts) {
            if (context && context->active() &&
                context->device().topology_name == request.peer_nic_path) {
                local = context;
                break;
            }
        }
        if (!local) {
            response.reply_msg =
                "unknown local endpoint: " + request.peer_nic_path;
            return -1;
        }

        const std::string key =
            passiveKey(local->topologyId(), request.local_nic_path);
        std::shared_ptr<npu_urma::NpuUrmaEndpoint> endpoint;
        std::shared_ptr<npu_urma::NpuUrmaEndpoint> retired;
        {
            std::lock_guard<std::mutex> lock(passive_mutex);
            auto it = passive_endpoints.find(key);
            if (it != passive_endpoints.end() && it->second) {
                const auto state = it->second->state();
                if (state != npu_urma::NpuUrmaEndpoint::State::kFailed &&
                    state != npu_urma::NpuUrmaEndpoint::State::kDestroying &&
                    state != npu_urma::NpuUrmaEndpoint::State::kDestroyed) {
                    endpoint = it->second;
                } else {
                    retired = std::move(it->second);
                    passive_endpoints.erase(it);
                }
            }
            if (!endpoint && !retired) {
                npu_urma::NpuUrmaEndpointKey endpoint_key;
                endpoint_key.local_topology_id = local->topologyId();
                endpoint_key.remote_segment_id = LOCAL_SEGMENT_ID;
                endpoint_key.remote_topology_id = -1;
                endpoint_key.peer_nic_path = request.local_nic_path;
                endpoint = std::make_shared<npu_urma::NpuUrmaEndpoint>(
                    endpoint_key, local, adapter, params.channel_per_endpoint,
                    params.channel_name_prefix, params.sq_depth,
                    params.scq_depth, params.qos);
                // Publish before connect so duplicate bootstrap requests share
                // this incarnation instead of creating duplicate channel names.
                passive_endpoints[key] = endpoint;
            }
        }
        if (retired) {
            // Destroy the failed incarnation before any new channel set may
            // reuse its channel names and listen port. Report the failure now
            // instead of creating a second endpoint in the same request.
            (void)retired->retire();
            std::vector<npu_urma::Completed> drained;
            auto status = retired->quiesce(drained);
            if (!status.ok()) {
                LOG(WARNING) << "NPU URMA failed passive endpoint cleanup: "
                             << status.ToString();
            }
            response.reply_msg =
                "passive NPU URMA endpoint failed; retry after reconnect";
            return -1;
        }

        LOG(INFO) << "NPU URMA bootstrap request: local="
                  << local->device().topology_name
                  << " peer=" << request.local_nic_path
                  << " state=" << static_cast<int>(endpoint->state())
                  << " ready=" << endpoint->ready();

        if (!endpoint->ready()) {
            // First create the server channels and reply without waiting, so
            // the active client can create its side. The repeated bootstrap
            // then waits for both native endpoints to become ready.
            const bool wait_for_ready =
                endpoint->state() == npu_urma::NpuUrmaEndpoint::State::kConnecting;
            auto status = endpoint->connect(
                request, params.handshake_timeout_ms, wait_for_ready);
            if (!status.ok()) {
                {
                    std::lock_guard<std::mutex> lock(passive_mutex);
                    auto it = passive_endpoints.find(key);
                    if (it != passive_endpoints.end() &&
                        it->second == endpoint) {
                        passive_endpoints.erase(it);
                    }
                }
                (void)endpoint->retire();
                response.reply_msg = status.ToString();
                return -1;
            }
            if (!wait_for_ready) {
                // hcomm advances the socket handshake only when both peers
                // keep calling HcommChannelGetStatus. Keep polling this side
                // while the active peer polls its own channels, otherwise the
                // repeated bootstrap below deadlocks waiting for READY.
                endpoint->startHandshakeDriver(params.handshake_timeout_ms);
            }
        }

        auto status = endpoint->makeBootstrapDesc(
            local_segment_name, local->device().topology_name,
            request.local_nic_path,
            buffer_generation.load(std::memory_order_acquire), response);
        if (!status.ok()) {
            response.reply_msg = status.ToString();
            return -1;
        }
        LOG(INFO) << "NPU URMA bootstrap reply: local="
                  << local->device().topology_name
                  << " peer=" << request.local_nic_path
                  << " state=" << static_cast<int>(endpoint->state())
                  << " ready=" << endpoint->ready();
        return 0;
    }

    Status shutdownUnlocked() {
        installed.store(false, std::memory_order_release);
        shutting_down.store(true, std::memory_order_release);

        if (callback_installed && metadata) {
            metadata->setBootstrapNpuUrmaCallback({});
            callback_installed = false;
        }
        if (workers) {
            LOG(INFO) << "NPU URMA transport cleanup stage=workers_stop "
                      << "phase=begin";
            auto status = workers->stop();
            LOG(INFO) << "NPU URMA transport cleanup stage=workers_stop "
                      << "phase=end status=" << status.ToString();
            if (!status.ok()) return status;
            workers.reset();
        }
        {
            std::lock_guard<std::mutex> lock(passive_mutex);
            for (auto& entry : passive_endpoints) {
                if (!entry.second) continue;
                LOG(INFO) << "NPU URMA transport cleanup "
                          << "stage=passive_endpoint phase=begin peer="
                          << entry.first;
                (void)entry.second->retire();
                std::vector<npu_urma::Completed> drained;
                auto status = entry.second->quiesce(drained);
                LOG(INFO) << "NPU URMA transport cleanup "
                          << "stage=passive_endpoint phase=end peer="
                          << entry.first << " status=" << status.ToString();
                if (!status.ok()) return status;
            }
            passive_endpoints.clear();
        }
        if (endpoints) {
            LOG(INFO) << "NPU URMA transport cleanup stage=endpoint_store_clear "
                      << "phase=begin";
            auto status = endpoints->clear();
            LOG(INFO) << "NPU URMA transport cleanup stage=endpoint_store_clear "
                      << "phase=end status=" << status.ToString();
            if (!status.ok()) return status;
            endpoints.reset();
        }
        if (buffers) {
            LOG(INFO) << "NPU URMA transport cleanup stage=buffers_clear "
                      << "phase=begin";
            auto status = buffers->clear();
            LOG(INFO) << "NPU URMA transport cleanup stage=buffers_clear "
                      << "phase=end status=" << status.ToString();
            if (!status.ok()) return status;
            buffers.reset();
        }
        for (auto it = contexts.rbegin(); it != contexts.rend(); ++it) {
            if (!*it) continue;
            LOG(INFO) << "NPU URMA transport cleanup stage=context_shutdown "
                      << "phase=begin topology_id=" << (*it)->topologyId();
            auto status = (*it)->shutdown();
            LOG(INFO) << "NPU URMA transport cleanup stage=context_shutdown "
                      << "phase=end topology_id=" << (*it)->topologyId()
                      << " status=" << status.ToString();
            if (!status.ok()) return status;
        }
        contexts.clear();
        context_by_topology_id.clear();
        rails.reset();
        quota.reset();
        if (adapter_initialized) {
            LOG(INFO) << "NPU URMA transport cleanup stage=adapter_shutdown "
                      << "phase=begin";
            auto status = adapter->shutdown();
            LOG(INFO) << "NPU URMA transport cleanup stage=adapter_shutdown "
                      << "phase=end status=" << status.ToString();
            if (!status.ok()) return status;
            adapter_initialized = false;
        }
        metadata.reset();
        local_topology.reset();
        conf.reset();
        shutting_down.store(false, std::memory_order_release);
        LOG(INFO) << "NPU URMA transport cleanup phase=complete";
        return Status::OK();
    }

    Status failInstall(Status failure) {
        // Install fails fast, so a failed rollback can leave native resources
        // owned by this object. Surface that instead of silently discarding
        // it, otherwise the leak only shows up as a later uninstall failure.
        auto cleanup = shutdownUnlocked();
        if (!cleanup.ok()) {
            LOG(WARNING) << "NPU URMA rollback after a failed install could "
                            "not release every native resource: "
                         << cleanup.ToString();
        }
        return failure;
    }
};

NpuUrmaTransport::NpuUrmaTransport(
    std::shared_ptr<npu_urma::HcommAdapter> adapter) {
    impl_ = std::make_unique<Impl>();
    impl_->adapter = adapter ? std::move(adapter)
                             : npu_urma::createDefaultHcommAdapter();
}

NpuUrmaTransport::~NpuUrmaTransport() {
    auto status = uninstall();
    if (!status.ok()) {
        // There is no caller left to retry an explicit uninstall. Leaking the
        // still-live ownership graph is the only safe failure mode:
        // destroying registered memory or channels after a failed fence would
        // permit DMA-after-free. The OS and the provider reclaim them at
        // process exit.
        LOG(ERROR) << "Preserve undrained NPU URMA resources during "
                      "destruction: "
                   << status.ToString();
        (void)impl_.release();
    }
}

Status NpuUrmaTransport::install(std::string& local_segment_name,
                                 std::shared_ptr<ControlService> metadata,
                                 std::shared_ptr<Topology> local_topology,
                                 std::shared_ptr<Config> conf) {
    std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
    if (impl_->installed.load(std::memory_order_acquire)) {
        return Status::InvalidArgument(
            "NPU URMA transport is already installed" LOC_MARK);
    }
    if (impl_->shutting_down.load(std::memory_order_acquire) ||
        impl_->workers || impl_->adapter_initialized) {
        return Status::InvalidArgument(
            "a previous uninstall has not drained" LOC_MARK);
    }
    if (local_segment_name.empty() || !metadata || !local_topology) {
        return Status::InvalidArgument(
            "NPU URMA install needs a segment name, control service and "
            "topology" LOC_MARK);
    }
    if (!impl_->adapter || !impl_->adapter->available()) {
        return Status::DeviceNotFound(
            "hcomm is not available in this build" LOC_MARK);
    }

    impl_->local_segment_name = local_segment_name;
    impl_->metadata = std::move(metadata);
    impl_->local_topology = std::move(local_topology);
    impl_->conf = std::move(conf);
    if (!impl_->conf) impl_->conf = std::make_shared<Config>();
    caps = Capabilities{};

    npu_urma::NpuUrmaParams parsed;
    auto status = npu_urma::NpuUrmaParams::FromConfig(*impl_->conf, parsed);
    if (!status.ok()) return impl_->failInstall(status);
    if (!parsed.enable) {
        return impl_->failInstall(Status::InvalidArgument(
            "transports/npu_urma/enable is false" LOC_MARK));
    }
    impl_->params = std::move(parsed);

    status = impl_->adapter->initialize();
    if (!status.ok()) return impl_->failInstall(status);
    impl_->adapter_initialized = true;

    // Discovery is repeated here on purpose: the topology layer publishes the
    // NIC entries, while the transport needs the full endpoint description.
    npu_urma::ProbeOptions probe_options;
    probe_options.device_filter = impl_->params.device_filter;
    probe_options.enable_host_endpoint = impl_->params.enable_host_endpoint;
    std::vector<npu_urma::DiscoveredEndpoint> discovered;
    npu_urma::ProbeReport report;
    status = npu_urma::ProbeEndpoints(probe_options, discovered, &report);
    if (!status.ok()) return impl_->failInstall(status);

    std::unordered_map<std::string, npu_urma::DiscoveredEndpoint>
        by_topology_name;
    for (auto& device : discovered) {
        by_topology_name.emplace(device.topology_name, std::move(device));
    }

    const size_t nic_count = impl_->local_topology->getNicCount();
    for (size_t i = 0; i < nic_count; ++i) {
        const Topology::NicID id = static_cast<Topology::NicID>(i);
        const Topology::NicEntry* nic = impl_->local_topology->getNicEntry(id);
        if (nic == nullptr || nic->type != Topology::NIC_NPU_URMA) continue;
        auto found = by_topology_name.find(nic->name);
        if (found == by_topology_name.end()) {
            VLOG(1) << "NPU URMA topology entry " << nic->name
                    << " has no discovered endpoint; skipping";
            continue;
        }
        auto context = std::make_shared<npu_urma::NpuUrmaContext>(
            id, found->second, impl_->adapter);
        status = context->initialize();
        if (!status.ok()) {
            // Keep the context in the graph so uninstall can retry the
            // release instead of leaking an endpoint nobody owns.
            impl_->contexts.push_back(std::move(context));
            return impl_->failInstall(status);
        }
        impl_->context_by_topology_id[id] = context;
        impl_->contexts.push_back(std::move(context));
    }

    if (impl_->contexts.empty()) {
        return impl_->failInstall(Status::DeviceNotFound(
            "no NPU URMA topology entry matched a discovered endpoint" LOC_MARK));
    }

    impl_->buffers = std::make_unique<npu_urma::NpuUrmaBufferManager>(
        impl_->adapter, impl_->contexts);
    impl_->endpoints = std::make_unique<npu_urma::NpuUrmaEndpointStore>(
        impl_->adapter, impl_->params.max_endpoints,
        impl_->params.channel_per_endpoint, impl_->params.channel_name_prefix,
        impl_->params.sq_depth, impl_->params.scq_depth, impl_->params.qos);

    npu_urma::RailMonitorConfig rail_config;
    rail_config.cooldown_ns =
        static_cast<uint64_t>(impl_->params.endpoint_cooldown_ms) * 1'000'000ULL;
    impl_->rails = std::make_unique<npu_urma::RailMonitor>(rail_config);

    auto saturatedProduct = [](uint64_t lhs, uint64_t rhs) {
        if (lhs != 0 && rhs > std::numeric_limits<uint64_t>::max() / lhs) {
            return std::numeric_limits<uint64_t>::max();
        }
        return lhs * rhs;
    };
    // Budget one full worker batch per configured channel instead of limiting
    // the entire rail to a single channel's batch.
    npu_urma::QuotaLimits path_limits;
    path_limits.max_outstanding_wrs = saturatedProduct(
        impl_->params.channel_per_endpoint, impl_->params.drain_batch);
    path_limits.max_inflight_bytes =
        saturatedProduct(path_limits.max_outstanding_wrs,
                         impl_->params.slice_size);
    impl_->quota =
        std::make_unique<npu_urma::QuotaManager>(path_limits, path_limits);
    for (const auto& context : impl_->contexts) {
        impl_->quota->setDeviceLimits(context->topologyId(), path_limits);
    }

    status = impl_->publishLocalDevices();
    if (!status.ok()) return impl_->failInstall(status);

    impl_->metadata->setBootstrapNpuUrmaCallback(
        [this](const NpuUrmaBootstrapDesc& request,
               NpuUrmaBootstrapDesc& response) {
            return impl_->onBootstrap(request, response);
        });
    impl_->callback_installed = true;

    auto resolver = [this](
                        const npu_urma::NpuUrmaWorkers::EndpointResolveRequest&
                            request,
                        std::shared_ptr<npu_urma::NpuUrmaEndpoint>& endpoint) {
        return impl_->resolveEndpoint(request, endpoint);
    };
    auto retirer = [this](
                       const std::shared_ptr<npu_urma::NpuUrmaEndpoint>& e) {
        impl_->retireEndpoint(e);
    };

    impl_->workers = std::make_unique<npu_urma::NpuUrmaWorkers>(
        impl_->adapter, impl_->contexts, impl_->local_topology,
        &impl_->metadata->segmentManager(), impl_->buffers.get(),
        impl_->rails.get(), impl_->quota.get(), impl_->params, resolver,
        retirer);
    status = impl_->workers->start();
    if (!status.ok()) return impl_->failInstall(status);

    bool has_device = false;
    for (const auto& context : impl_->contexts) {
        if (!context) continue;
        if (!context->device().host_placement) has_device = true;
    }
    caps.dram_to_dram = true;
    caps.gpu_to_gpu = has_device;
    // Host discovery publishes reciprocal host/device route entries. A mixed
    // request still needs a matching route before a channel can be created.
    caps.dram_to_gpu = false;
    caps.gpu_to_dram = has_device;

    impl_->installed.store(true, std::memory_order_release);
    return Status::OK();
}

Status NpuUrmaTransport::uninstall() {
    std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
    if (!impl_->installed.load(std::memory_order_acquire) &&
        !impl_->adapter_initialized && !impl_->workers) {
        return Status::OK();
    }
    return impl_->shutdownUnlocked();
}

Status NpuUrmaTransport::allocateSubBatch(SubBatchRef& batch,
                                          size_t max_size) {
    auto* npu_batch = new NpuUrmaSubBatch();
    npu_batch->max_size = max_size;
    batch = npu_batch;
    return Status::OK();
}

Status NpuUrmaTransport::freeSubBatch(SubBatchRef& batch) {
    auto* npu_batch = dynamic_cast<NpuUrmaSubBatch*>(batch);
    if (npu_batch == nullptr) {
        return Status::InvalidArgument("Invalid NPU URMA sub-batch" LOC_MARK);
    }
    delete npu_batch;
    batch = nullptr;
    return Status::OK();
}

Status NpuUrmaTransport::submitTransferTasks(
    SubBatchRef batch, const std::vector<Request>& request_list) {
    auto* npu_batch = dynamic_cast<NpuUrmaSubBatch*>(batch);
    if (npu_batch == nullptr) {
        return Status::InvalidArgument("Invalid NPU URMA sub-batch" LOC_MARK);
    }
    std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
    if (!impl_->installed.load(std::memory_order_acquire) ||
        !impl_->workers) {
        return Status::InvalidArgument(
            "NPU URMA transport is not installed" LOC_MARK);
    }
    if (request_list.size() >
        npu_batch->max_size - npu_batch->task_list.size()) {
        return Status::TooManyRequests(
            "Exceed NPU URMA batch capacity" LOC_MARK);
    }
    for (const auto& request : request_list) {
        const auto local_address = reinterpret_cast<uintptr_t>(request.source);
        if (!request.source || request.length == 0 ||
            request.length >
                std::numeric_limits<uint64_t>::max() - request.target_offset ||
            request.length >
                std::numeric_limits<uintptr_t>::max() - local_address) {
            return Status::InvalidArgument(
                "NPU URMA request range is empty or overflows" LOC_MARK);
        }
    }

    const auto notify_progress = npu_batch->notify_progress;
    const auto progress_batch_id = npu_batch->progress_batch_id;
    auto progress_armed = std::make_shared<std::atomic<bool>>(false);

    std::vector<npu_urma::NpuUrmaTask::Ptr> new_tasks;
    new_tasks.reserve(request_list.size());
    for (const auto& request : request_list) {
        const size_t slice_count =
            request.length / impl_->params.slice_size +
            (request.length % impl_->params.slice_size != 0 ? 1 : 0);
        if (slice_count > impl_->params.max_slices_per_task) {
            return Status::InvalidArgument(
                "NPU URMA request exceeds "
                "transports/npu_urma/max_slices_per_task" LOC_MARK);
        }
        auto task = npu_urma::NpuUrmaTask::create(
            request, [notify_progress, progress_batch_id,
                      progress_armed](const TransferStatus&) {
                if (progress_armed->load(std::memory_order_acquire) &&
                    notify_progress) {
                    notify_progress(progress_batch_id);
                }
            });
        size_t offset = 0;
        while (offset < request.length) {
            const size_t length =
                std::min(impl_->params.slice_size, request.length - offset);
            npu_urma::NpuUrmaSliceSpec spec;
            spec.local_address = static_cast<char*>(request.source) + offset;
            spec.remote_address = request.target_offset + offset;
            spec.length = length;
            spec.request_offset = offset;
            spec.max_retries = impl_->params.max_retries;
            if (!task->addSlice(spec)) {
                return Status::InternalError(
                    "Unable to construct NPU URMA slice" LOC_MARK);
            }
            offset += length;
        }
        (void)task->seal();
        new_tasks.push_back(std::move(task));
    }

    auto status =
        impl_->workers->submitBatch(new_tasks, npu_batch->device_mask);
    if (!status.ok()) return status;

    npu_batch->task_list.insert(npu_batch->task_list.end(), new_tasks.begin(),
                                new_tasks.end());
    progress_armed->store(true, std::memory_order_release);
    // A very small task can finish between worker publication and the batch
    // append above; its callback stays disarmed until the task is queryable.
    if (!new_tasks.empty() && notify_progress) {
        notify_progress(progress_batch_id);
    }
    return Status::OK();
}

Status NpuUrmaTransport::getTransferStatus(SubBatchRef batch, int task_id,
                                           TransferStatus& status) {
    auto* npu_batch = dynamic_cast<NpuUrmaSubBatch*>(batch);
    if (npu_batch == nullptr || task_id < 0 ||
        static_cast<size_t>(task_id) >= npu_batch->task_list.size()) {
        return Status::InvalidArgument("Invalid NPU URMA task ID" LOC_MARK);
    }
    status = npu_batch->task_list[task_id]->transferStatus();
    return Status::OK();
}

Status NpuUrmaTransport::cancelTransferTask(SubBatchRef batch, int task_id) {
    auto* npu_batch = dynamic_cast<NpuUrmaSubBatch*>(batch);
    if (npu_batch == nullptr || task_id < 0 ||
        static_cast<size_t>(task_id) >= npu_batch->task_list.size()) {
        return Status::InvalidArgument("Invalid NPU URMA task ID" LOC_MARK);
    }
    std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
    if (!impl_->workers) {
        return Status::InvalidArgument(
            "NPU URMA workers are not running" LOC_MARK);
    }
    return impl_->workers->cancel(npu_batch->task_list[task_id]);
}

Status NpuUrmaTransport::addMemoryBuffer(BufferDesc& desc,
                                        const MemoryOptions& options) {
    std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
    if (!impl_->buffers) {
        return Status::InvalidArgument(
            "NPU URMA transport is not installed" LOC_MARK);
    }
    auto status = impl_->buffers->addBuffer(desc, options);
    if (status.ok()) impl_->onLocalBufferSetChanged();
    return status;
}

Status NpuUrmaTransport::addMemoryBuffer(std::vector<BufferDesc>& desc_list,
                                         const MemoryOptions& options) {
    std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
    if (!impl_->buffers) {
        return Status::InvalidArgument(
            "NPU URMA transport is not installed" LOC_MARK);
    }
    auto status = impl_->buffers->addBuffers(desc_list, options);
    if (status.ok()) impl_->onLocalBufferSetChanged();
    return status;
}

Status NpuUrmaTransport::removeMemoryBuffer(BufferDesc& desc) {
    std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
    if (!impl_->buffers) {
        return Status::InvalidArgument(
            "NPU URMA transport is not installed" LOC_MARK);
    }
    auto status = impl_->buffers->removeBuffer(desc);
    if (status.ok()) impl_->onLocalBufferSetChanged();
    return status;
}

bool NpuUrmaTransport::warmupMemory(void* addr, size_t length) {
    std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
    if (!impl_->buffers || addr == nullptr || length == 0) return false;
    BufferDesc desc;
    desc.addr = reinterpret_cast<uint64_t>(addr);
    desc.length = length;
    desc.location = kWildcardLocation;
    MemoryOptions options;
    auto status = impl_->buffers->addBuffer(desc, options);
    if (!status.ok()) return false;
    status = impl_->buffers->removeBuffer(desc);
    if (!status.ok()) {
        LOG(ERROR) << "NPU URMA warmup could not release its registration: "
                   << status.ToString();
        return false;
    }
    return true;
}

double NpuUrmaTransport::getEstimatedBandwidth() const {
    std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
    if (!impl_->params.enable_bandwidth_estimation || !impl_->rails) {
        return -1.0;
    }
    return impl_->rails->aggregateBandwidth();
}

Status NpuUrmaTransport::getNicLoadStats(
    std::vector<NicLoadStats>& stats) const {
    std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
    if (!impl_->quota || !impl_->rails || !impl_->local_topology) {
        return Status::OK();
    }

    std::unordered_map<Topology::NicID, double> bandwidth_by_device;
    for (const auto& rail : impl_->rails->allStats()) {
        if (rail.paused || rail.ewma_bandwidth_bytes_per_second < 0.0) continue;
        auto [it, inserted] = bandwidth_by_device.emplace(
            rail.key.local_topology_id, rail.ewma_bandwidth_bytes_per_second);
        if (!inserted) {
            it->second =
                std::max(it->second, rail.ewma_bandwidth_bytes_per_second);
        }
    }

    for (const auto& device : impl_->quota->allDeviceStats()) {
        NicLoadStats entry;
        entry.device_name =
            impl_->local_topology->getNicName(device.local_topology_id);
        entry.inflight_bytes = device.usage.inflight_bytes;
        auto it = bandwidth_by_device.find(device.local_topology_id);
        entry.ewma_bandwidth_bps =
            it == bandwidth_by_device.end() ? 0.0 : it->second;
        stats.push_back(std::move(entry));
    }
    return Status::OK();
}

}  // namespace mooncake::tent
