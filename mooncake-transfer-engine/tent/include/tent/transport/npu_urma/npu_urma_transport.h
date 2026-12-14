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

#ifndef MOONCAKE_TENT_TRANSPORT_NPU_URMA_NPU_URMA_TRANSPORT_H_
#define MOONCAKE_TENT_TRANSPORT_NPU_URMA_NPU_URMA_TRANSPORT_H_

#include <memory>
#include <vector>

#include "tent/runtime/control_plane.h"
#include "tent/runtime/transport.h"

namespace mooncake::tent {

namespace npu_urma {
class HcommAdapter;
struct NpuUrmaTask;
}  // namespace npu_urma

struct NpuUrmaSubBatch final : public Transport::SubBatch {
    std::vector<std::shared_ptr<npu_urma::NpuUrmaTask>> task_list;
    size_t max_size{0};

    size_t size() const override { return task_list.size(); }
};

// TENT-native NPU URMA transport. It owns its task/slice scheduler, endpoint
// store and hcomm resources; the native boundary is the thin HcommAdapter.
class NpuUrmaTransport final : public Transport {
   public:
    explicit NpuUrmaTransport(
        std::shared_ptr<npu_urma::HcommAdapter> adapter = nullptr);
    ~NpuUrmaTransport() override;

    NpuUrmaTransport(const NpuUrmaTransport&) = delete;
    NpuUrmaTransport& operator=(const NpuUrmaTransport&) = delete;

    Status install(std::string& local_segment_name,
                   std::shared_ptr<ControlService> metadata,
                   std::shared_ptr<Topology> local_topology,
                   std::shared_ptr<Config> conf = nullptr) override;
    Status uninstall() override;

    Status allocateSubBatch(SubBatchRef& batch, size_t max_size) override;
    Status freeSubBatch(SubBatchRef& batch) override;
    Status submitTransferTasks(
        SubBatchRef batch, const std::vector<Request>& request_list) override;
    Status getTransferStatus(SubBatchRef batch, int task_id,
                             TransferStatus& status) override;

    bool supportsCancellation() const override { return true; }
    Status cancelTransferTask(SubBatchRef batch, int task_id) override;

    Status addMemoryBuffer(BufferDesc& desc,
                           const MemoryOptions& options) override;
    Status addMemoryBuffer(std::vector<BufferDesc>& desc_list,
                           const MemoryOptions& options) override;
    Status removeMemoryBuffer(BufferDesc& desc) override;
    bool warmupMemory(void* addr, size_t length) override;

    const char* getName() const override { return "npu_urma"; }
    double getEstimatedBandwidth() const override;
    Status getNicLoadStats(std::vector<NicLoadStats>& stats) const override;
    bool supportNotification() const override { return false; }

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace mooncake::tent

#endif  // MOONCAKE_TENT_TRANSPORT_NPU_URMA_NPU_URMA_TRANSPORT_H_
