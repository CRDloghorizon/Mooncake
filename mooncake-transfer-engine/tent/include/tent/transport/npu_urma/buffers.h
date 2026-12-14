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

#ifndef MOONCAKE_TENT_TRANSPORT_NPU_URMA_BUFFERS_H_
#define MOONCAKE_TENT_TRANSPORT_NPU_URMA_BUFFERS_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "tent/common/status.h"
#include "tent/runtime/segment.h"
#include "tent/runtime/topology.h"
#include "tent/transport/npu_urma/context.h"
#include "tent/transport/npu_urma/hcomm_adapter.h"

namespace mooncake::tent::npu_urma {

// Published in BufferDesc::transport_attrs[TransportType::NPU_URMA].
//
// Remote memory handles are NOT part of this metadata: the built-in host CPU
// URMA channel exchanges every memory registered on the endpoint during its
// own handshake (exchangeAllMems), so a peer addresses a buffer by its
// published address alone.
struct NpuUrmaBufferMetadata {
    static constexpr uint32_t kSchemaVersion = 1;

    uint32_t schema_version{kSchemaVersion};
    uint64_t generation{0};
    uint64_t base{0};
    uint64_t length{0};
    std::string location;
    Permission permission{kLocalReadWrite};
};

Status encodeBufferMetadata(const NpuUrmaBufferMetadata& metadata,
                            std::string& encoded);
Status decodeBufferMetadata(std::string_view encoded,
                            NpuUrmaBufferMetadata& metadata);

struct LocalMemRef {
    NpuUrmaContextPtr context;
    MemHandlePtr handle;
    uint64_t generation{0};
    uint64_t buffer_base{0};
    uint64_t buffer_length{0};
};

// Owns local registrations only.
//
// hcomm exposes no per-buffer access flags, and exchangeAllMems publishes
// every memory registered on the endpoint, so a buffer marked kLocalReadWrite
// is still reachable from a peer. Such buffers are registered (they are
// needed as a local DMA source or destination) and the limitation is logged
// once per buffer instead of being silently ignored.
class NpuUrmaBufferManager final {
   public:
    NpuUrmaBufferManager(std::shared_ptr<HcommAdapter> adapter,
                         std::vector<NpuUrmaContextPtr> contexts);
    ~NpuUrmaBufferManager();

    NpuUrmaBufferManager(const NpuUrmaBufferManager&) = delete;
    NpuUrmaBufferManager& operator=(const NpuUrmaBufferManager&) = delete;

    Status addBuffer(BufferDesc& desc, const MemoryOptions& options);
    Status addBuffers(std::vector<BufferDesc>& descs,
                      const MemoryOptions& options);
    Status removeBuffer(BufferDesc& desc);
    Status clear();

    Status findLocal(uint64_t address, size_t length,
                     Topology::NicID local_topology_id,
                     LocalMemRef& result) const;

    [[nodiscard]] size_t localBufferCount() const;

   private:
    struct AddressRange {
        uint64_t base{0};
        uint64_t length{0};

        bool operator<(const AddressRange& rhs) const {
            return base < rhs.base || (base == rhs.base && length < rhs.length);
        }
        [[nodiscard]] bool contains(uint64_t address, size_t size) const;
    };

    struct LocalRecord {
        MemoryOptions options;
        uint64_t generation{0};
        std::unordered_map<Topology::NicID, MemHandlePtr> handles;
    };

    Status addBufferInternal(BufferDesc& desc, const MemoryOptions& options);
    Status unregisterRecord(LocalRecord& record);
    [[nodiscard]] NpuUrmaContextPtr findContext(
        Topology::NicID topology_id) const;
    static bool isDeviceMemory(const BufferDesc& desc);

    std::shared_ptr<HcommAdapter> adapter_;
    std::vector<NpuUrmaContextPtr> contexts_;
    std::unordered_map<Topology::NicID, NpuUrmaContextPtr>
        context_by_topology_id_;

    mutable std::shared_mutex local_mutex_;
    std::map<AddressRange, LocalRecord> local_buffers_;
    // Registrations whose first unregister attempt was refused stay owned
    // here so clear() can retry them before the manager is destroyed.
    std::vector<MemHandlePtr> pending_handles_;
    std::atomic<uint64_t> next_generation_{1};
};

}  // namespace mooncake::tent::npu_urma

#endif  // MOONCAKE_TENT_TRANSPORT_NPU_URMA_BUFFERS_H_
