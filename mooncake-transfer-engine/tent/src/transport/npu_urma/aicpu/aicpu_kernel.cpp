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

#include "../aicpu_params.h"

#include "hcomm_primitives.h"

extern "C" {
__attribute__((weak)) int32_t HcommWriteOnThread(
    ThreadHandle thread, ChannelHandle channel, void* dst, const void* src,
    uint64_t len);
__attribute__((weak)) int32_t HcommReadOnThread(
    ThreadHandle thread, ChannelHandle channel, void* dst, const void* src,
    uint64_t len);
__attribute__((weak)) int32_t HcommChannelDrainOnThread(
    ThreadHandle thread, ChannelHandle channel);
__attribute__((weak)) int32_t HcommChannelFenceOnThread(
    ThreadHandle thread, ChannelHandle channel);
}

namespace mooncake::tent::npu_urma {

constexpr int32_t kNotSupport = 5;

uint32_t finish(AicpuParams* param, int32_t rc) {
    if (param == nullptr || param->status_addr == 0) return 1;
    *reinterpret_cast<int32_t*>(static_cast<uintptr_t>(param->status_addr)) = rc;
    return 0;
}

}  // namespace mooncake::tent::npu_urma

using mooncake::tent::npu_urma::AicpuBatchParams;
using mooncake::tent::npu_urma::AicpuBatchResult;
using mooncake::tent::npu_urma::AicpuParams;
using mooncake::tent::npu_urma::AicpuXferParams;

extern "C" uint32_t TentNpuUrmaAicpuPost(AicpuBatchParams* param,
                                         AicpuXferParams* xfers) {
    using namespace mooncake::tent::npu_urma;
    if (param == nullptr || param->status_addr == 0) return 1;
    auto* result = reinterpret_cast<AicpuBatchResult*>(
        static_cast<uintptr_t>(param->status_addr));
    result->native_rc = 0;
    result->posted = 0;
    if (param->count != 0 && xfers == nullptr) {
        result->native_rc = 1;
        return 0;
    }

    int32_t rc = 0;
    uint32_t posted = 0;
    for (uint32_t i = 0; i < param->count; ++i) {
        const auto& xfer = xfers[i];
        if (xfer.operation == kAicpuOperationWrite) {
            rc = HcommWriteOnThread == nullptr
                     ? kNotSupport
                     : HcommWriteOnThread(
                           static_cast<ThreadHandle>(param->thread),
                           static_cast<ChannelHandle>(param->channel),
                           reinterpret_cast<void*>(
                               static_cast<uintptr_t>(xfer.dst)),
                           reinterpret_cast<const void*>(
                               static_cast<uintptr_t>(xfer.src)),
                           xfer.len);
        } else if (xfer.operation == kAicpuOperationRead) {
            rc = HcommReadOnThread == nullptr
                     ? kNotSupport
                     : HcommReadOnThread(
                           static_cast<ThreadHandle>(param->thread),
                           static_cast<ChannelHandle>(param->channel),
                           reinterpret_cast<void*>(
                               static_cast<uintptr_t>(xfer.dst)),
                           reinterpret_cast<const void*>(
                               static_cast<uintptr_t>(xfer.src)),
                           xfer.len);
        } else {
            rc = 1;
        }
        if (rc != 0) break;
        ++posted;
    }
    result->native_rc = rc;
    result->posted = posted;
    return 0;
}

extern "C" uint32_t TentNpuUrmaAicpuDrain(AicpuParams* param) {
    if (param == nullptr) return 1;
    const int32_t rc = HcommChannelDrainOnThread == nullptr
                           ? mooncake::tent::npu_urma::kNotSupport
                           : HcommChannelDrainOnThread(
                                 static_cast<ThreadHandle>(param->thread),
                                 static_cast<ChannelHandle>(param->channel));
    return mooncake::tent::npu_urma::finish(param, rc);
}

extern "C" uint32_t TentNpuUrmaAicpuFence(AicpuParams* param) {
    if (param == nullptr) return 1;
    const int32_t rc = HcommChannelFenceOnThread == nullptr
                           ? mooncake::tent::npu_urma::kNotSupport
                           : HcommChannelFenceOnThread(
                                 static_cast<ThreadHandle>(param->thread),
                                 static_cast<ChannelHandle>(param->channel));
    return mooncake::tent::npu_urma::finish(param, rc);
}
