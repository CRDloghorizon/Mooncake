//
// Copyright (c) 2026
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

#ifndef MOONCAKE_TENT_TRANSPORT_NPU_URMA_AICPU_LAUNCHER_H_
#define MOONCAKE_TENT_TRANSPORT_NPU_URMA_AICPU_LAUNCHER_H_

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <vector>

#include "acl/acl_rt.h"
#include "aicpu_params.h"
#include "hcomm_primitives.h"
#include "tent/common/status.h"
#include "tent/transport/npu_urma/hcomm_adapter.h"

namespace mooncake::tent::npu_urma {

enum class AicpuOperation : uint8_t {
    kFence,
};

struct AicpuKernel;
struct AicpuRequest;

// Host-side launcher for the AICPU data plane. hcomm OnThread operations run
// only inside the device kernel; this class never calls them on the host.
class AicpuLauncher {
   public:
    AicpuLauncher();
    ~AicpuLauncher();

    AicpuLauncher(const AicpuLauncher&) = delete;
    AicpuLauncher& operator=(const AicpuLauncher&) = delete;

    Status initialize(int32_t user_dev_id,
                      aclrtContext shared_context = nullptr);
    Status execute(AicpuOperation operation, uint64_t thread, uint64_t channel,
                   int32_t& native_rc);
    Status executeBatch(uint64_t thread, uint64_t channel,
                        const std::vector<HcommBatchTransferDesc>& descs,
                        const std::vector<uint64_t>& tokens, size_t& posted);
    Status poll(std::vector<Completed>& completed);
    void shutdown() noexcept;

   private:
    aclrtFuncHandle function(AicpuOperation operation) const noexcept;
    Status launch(aclrtFuncHandle func, void* param, size_t param_size);

    bool initialized_{false};
    int32_t user_dev_id_{-1};
    bool owns_context_{false};
    aclrtContext context_{nullptr};
    aclrtStream stream_{nullptr};
    // Shared per device, ACL context and JSON path; stream/status stay local.
    std::shared_ptr<AicpuKernel> kernel_;
    void* status_{nullptr};
    void* device_one_{nullptr};
    // The launcher owns requests until their ordered completion, then retains
    // their ACL allocations for reuse.
    std::deque<std::unique_ptr<AicpuRequest>> pending_;
    std::vector<std::unique_ptr<AicpuRequest>> free_requests_;
    bool force_complete_{false};
};

}  // namespace mooncake::tent::npu_urma

#endif  // MOONCAKE_TENT_TRANSPORT_NPU_URMA_AICPU_LAUNCHER_H_
