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

#include "tent/transport/npu_urma/buffers.h"

#include <glog/logging.h>

#include <algorithm>
#include <mutex>
#include <utility>

#include "tent/thirdparty/nlohmann/json.h"

namespace mooncake::tent::npu_urma {
namespace {

using json = nlohmann::json;

}  // namespace

Status encodeBufferMetadata(const NpuUrmaBufferMetadata& metadata,
                            std::string& encoded) {
    if (metadata.schema_version != NpuUrmaBufferMetadata::kSchemaVersion) {
        return Status::InvalidArgument(
            "unsupported NPU URMA buffer metadata schema" LOC_MARK);
    }
    if (metadata.length == 0) {
        return Status::InvalidArgument(
            "NPU URMA buffer metadata needs a non-empty range" LOC_MARK);
    }
    json value = {{"schema_version", metadata.schema_version},
                  {"generation", metadata.generation},
                  {"base", metadata.base},
                  {"length", metadata.length},
                  {"location", metadata.location},
                  {"permission", static_cast<int>(metadata.permission)}};
    encoded = value.dump();
    return Status::OK();
}

Status decodeBufferMetadata(std::string_view encoded,
                            NpuUrmaBufferMetadata& metadata) {
    try {
        auto value = json::parse(encoded.begin(), encoded.end());
        if (!value.is_object()) {
            return Status::InvalidMetadataType(
                "NPU URMA buffer metadata is not an object" LOC_MARK);
        }
        metadata.schema_version = value.value("schema_version", 0u);
        if (metadata.schema_version !=
            NpuUrmaBufferMetadata::kSchemaVersion) {
            return Status::InvalidMetadataType(
                "unsupported NPU URMA buffer metadata schema" LOC_MARK);
        }
        metadata.generation = value.value("generation", uint64_t{0});
        metadata.base = value.value("base", uint64_t{0});
        metadata.length = value.value("length", uint64_t{0});
        metadata.location = value.value("location", std::string{});
        metadata.permission =
            static_cast<Permission>(value.value("permission", 0));
    } catch (const std::exception& e) {
        return Status::MalformedJson(
            std::string("malformed NPU URMA buffer metadata: ") + e.what() +
            LOC_MARK);
    }
    return Status::OK();
}

bool NpuUrmaBufferManager::AddressRange::contains(uint64_t address,
                                                  size_t size) const {
    if (address < base) return false;
    const uint64_t offset = address - base;
    if (offset > length) return false;
    return size <= length - offset;
}

NpuUrmaBufferManager::NpuUrmaBufferManager(
    std::shared_ptr<HcommAdapter> adapter,
    std::vector<NpuUrmaContextPtr> contexts)
    : adapter_(std::move(adapter)), contexts_(std::move(contexts)) {
    for (const auto& context : contexts_) {
        if (context) context_by_topology_id_[context->topologyId()] = context;
    }
}

NpuUrmaBufferManager::~NpuUrmaBufferManager() {
    auto status = clear();
    if (!status.ok()) {
        // Releasing a memory handle whose channel was never fenced can let a
        // device keep DMA into memory the process already handed back.
        static auto* leaked = new std::vector<MemHandlePtr>();
        static auto* leaked_mutex = new std::mutex();
        std::scoped_lock lock(local_mutex_, *leaked_mutex);
        for (auto& handle : pending_handles_) {
            if (handle) leaked->push_back(std::move(handle));
        }
        pending_handles_.clear();
        LOG(ERROR) << "Preserve undrained NPU URMA memory registrations during "
                      "destruction: "
                   << status.ToString();
    }
}

NpuUrmaContextPtr NpuUrmaBufferManager::findContext(
    Topology::NicID topology_id) const {
    auto it = context_by_topology_id_.find(topology_id);
    if (it == context_by_topology_id_.end()) return nullptr;
    return it->second;
}

bool NpuUrmaBufferManager::isDeviceMemory(const BufferDesc& desc) {
    return memTypeFromLocation(desc.location) == Topology::MEM_ASCEND;
}

Status NpuUrmaBufferManager::addBuffer(BufferDesc& desc,
                                       const MemoryOptions& options) {
    return addBufferInternal(desc, options);
}

Status NpuUrmaBufferManager::addBuffers(std::vector<BufferDesc>& descs,
                                        const MemoryOptions& options) {
    // All-or-nothing: a partial registration would publish a buffer set the
    // upper layer believes is complete.
    std::vector<BufferDesc> registered;
    Status first_error = Status::OK();
    for (auto& desc : descs) {
        auto status = addBufferInternal(desc, options);
        if (!status.ok()) {
            first_error = status;
            break;
        }
        registered.push_back(desc);
    }
    if (first_error.ok()) return Status::OK();

    for (auto& desc : registered) {
        auto status = removeBuffer(desc);
        if (!status.ok()) {
            LOG(ERROR) << "NPU URMA buffer rollback failed for range "
                       << desc.addr << ": " << status.ToString();
        }
    }
    return first_error;
}

Status NpuUrmaBufferManager::addBufferInternal(BufferDesc& desc,
                                               const MemoryOptions& options) {
    if (desc.length == 0 || desc.addr == 0) {
        return Status::InvalidArgument(
            "NPU URMA buffer needs a non-empty range" LOC_MARK);
    }

    const uint64_t generation = next_generation_.fetch_add(1);
    const bool device_memory = isDeviceMemory(desc);
    const std::string tag = "tent:" + std::to_string(generation);

    if (options.perm == kLocalReadWrite) {
        LOG(WARNING) << "NPU URMA registers local-only buffer " << desc.addr
                     << " on the endpoint; hcomm exposes every registered "
                        "memory to peers and cannot restrict remote access";
    }

    LocalRecord record;
    record.options = options;
    record.generation = generation;

    for (const auto& context : contexts_) {
        if (!context || !context->active()) continue;
        MemHandlePtr handle;
        auto status = adapter_->registerMemory(context->handle(), desc.addr,
                                               desc.length, device_memory, tag,
                                               handle);
        if (!status.ok()) {
            // Roll back what this call already registered so the endpoint
            // never keeps a half-registered range.
            for (auto& entry : record.handles) {
                auto rollback = adapter_->unregisterMemory(entry.second);
                if (!rollback.ok()) {
                    std::unique_lock<std::shared_mutex> lock(local_mutex_);
                    pending_handles_.push_back(std::move(entry.second));
                    LOG(ERROR) << "NPU URMA registration rollback failed: "
                               << rollback.ToString();
                }
            }
            return status;
        }
        record.handles.emplace(context->topologyId(), std::move(handle));
    }

    if (record.handles.empty()) {
        return Status::DeviceNotFound(
            "no active NPU URMA context for registration" LOC_MARK);
    }

    NpuUrmaBufferMetadata metadata;
    metadata.generation = generation;
    metadata.base = desc.addr;
    metadata.length = desc.length;
    metadata.location = desc.location;
    metadata.permission = options.perm;
    std::string encoded;
    CHECK_STATUS(encodeBufferMetadata(metadata, encoded));

    {
        std::unique_lock<std::shared_mutex> lock(local_mutex_);
        AddressRange range{desc.addr, desc.length};
        if (local_buffers_.count(range) != 0) {
            // Overlapping registrations would make findLocal ambiguous.
            lock.unlock();
            for (auto& entry : record.handles) {
                (void)adapter_->unregisterMemory(entry.second);
            }
            return Status::InvalidArgument(
                "NPU URMA buffer range is already registered" LOC_MARK);
        }
        local_buffers_.emplace(range, std::move(record));
    }

    desc.transport_attrs[TransportType::NPU_URMA] = encoded;
    if (std::find(desc.transports.begin(), desc.transports.end(),
                  TransportType::NPU_URMA) == desc.transports.end()) {
        desc.transports.push_back(TransportType::NPU_URMA);
    }
    return Status::OK();
}

Status NpuUrmaBufferManager::unregisterRecord(LocalRecord& record) {
    Status first_error = Status::OK();
    for (auto& entry : record.handles) {
        if (!entry.second) continue;
        auto status = adapter_->unregisterMemory(entry.second);
        if (!status.ok()) {
            if (first_error.ok()) first_error = status;
            // Keep the handle owned so a later clear() can retry it.
            std::unique_lock<std::shared_mutex> lock(local_mutex_);
            pending_handles_.push_back(std::move(entry.second));
        }
    }
    record.handles.clear();
    return first_error;
}

Status NpuUrmaBufferManager::removeBuffer(BufferDesc& desc) {
    LocalRecord record;
    {
        std::unique_lock<std::shared_mutex> lock(local_mutex_);
        AddressRange range{desc.addr, desc.length};
        auto it = local_buffers_.find(range);
        if (it == local_buffers_.end()) {
            desc.transport_attrs.erase(TransportType::NPU_URMA);
            desc.transports.erase(
                std::remove(desc.transports.begin(), desc.transports.end(),
                            TransportType::NPU_URMA),
                desc.transports.end());
            return Status::OK();
        }
        record = std::move(it->second);
        local_buffers_.erase(it);
    }

    auto status = unregisterRecord(record);
    desc.transport_attrs.erase(TransportType::NPU_URMA);
    desc.transports.erase(
        std::remove(desc.transports.begin(), desc.transports.end(),
                    TransportType::NPU_URMA),
        desc.transports.end());
    return status;
}

Status NpuUrmaBufferManager::clear() {
    std::map<AddressRange, LocalRecord> records;
    std::vector<MemHandlePtr> pending;
    {
        std::unique_lock<std::shared_mutex> lock(local_mutex_);
        records.swap(local_buffers_);
        pending.swap(pending_handles_);
    }

    Status first_error = Status::OK();
    for (auto& entry : records) {
        auto status = unregisterRecord(entry.second);
        if (!status.ok() && first_error.ok()) first_error = status;
    }
    for (auto& handle : pending) {
        if (!handle) continue;
        auto status = adapter_->unregisterMemory(handle);
        if (!status.ok()) {
            if (first_error.ok()) first_error = status;
            std::unique_lock<std::shared_mutex> lock(local_mutex_);
            pending_handles_.push_back(std::move(handle));
        }
    }
    return first_error;
}

Status NpuUrmaBufferManager::findLocal(uint64_t address, size_t length,
                                       Topology::NicID local_topology_id,
                                       LocalMemRef& result) const {
    std::shared_lock<std::shared_mutex> lock(local_mutex_);
    for (const auto& entry : local_buffers_) {
        if (!entry.first.contains(address, length)) continue;
        auto handle = entry.second.handles.find(local_topology_id);
        if (handle == entry.second.handles.end()) {
            return Status::AddressNotRegistered(
                "buffer is not registered on this endpoint" LOC_MARK);
        }
        result.context = findContext(local_topology_id);
        result.handle = handle->second;
        result.generation = entry.second.generation;
        result.buffer_base = entry.first.base;
        result.buffer_length = entry.first.length;
        return Status::OK();
    }
    return Status::AddressNotRegistered(
        "no NPU URMA registration covers the range" LOC_MARK);
}

size_t NpuUrmaBufferManager::localBufferCount() const {
    std::shared_lock<std::shared_mutex> lock(local_mutex_);
    return local_buffers_.size();
}

}  // namespace mooncake::tent::npu_urma
