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

#include <cstdint>

#include "acl/acl_rt.h"
#include "tent/common/status.h"

namespace mooncake::tent::npu_urma {

enum class AicpuOperation : uint8_t {
    kWrite,
    kRead,
    kDrain,
    kFence,
};

// Host-side launcher for the AICPU data plane. hcomm OnThread operations run
// only inside the device kernel; this class never calls them on the host.
class AicpuLauncher {
   public:
    AicpuLauncher() = default;
    ~AicpuLauncher();

    AicpuLauncher(const AicpuLauncher&) = delete;
    AicpuLauncher& operator=(const AicpuLauncher&) = delete;

    Status initialize(int32_t user_dev_id,
                      aclrtContext shared_context = nullptr);
    Status execute(AicpuOperation operation, uint64_t thread, uint64_t channel,
                   uint64_t local_addr, uint64_t remote_addr, uint64_t length,
                   int32_t& native_rc);
    void shutdown() noexcept;

   private:
    aclrtFuncHandle function(AicpuOperation operation) const noexcept;

    bool initialized_{false};
    int32_t user_dev_id_{-1};
    bool owns_context_{false};
    aclrtContext context_{nullptr};
    aclrtStream stream_{nullptr};
    aclrtBinHandle binary_{nullptr};
    aclrtFuncHandle write_{nullptr};
    aclrtFuncHandle read_{nullptr};
    aclrtFuncHandle drain_{nullptr};
    aclrtFuncHandle fence_{nullptr};
    void* status_{nullptr};
};

}  // namespace mooncake::tent::npu_urma

#endif  // MOONCAKE_TENT_TRANSPORT_NPU_URMA_AICPU_LAUNCHER_H_
