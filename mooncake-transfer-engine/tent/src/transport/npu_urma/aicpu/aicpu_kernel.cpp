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
__attribute__((weak)) int32_t HcommBatchTransferOnThread(
    ThreadHandle thread, ChannelHandle channel,
    const HcommBatchTransferDesc* transferDescs, uint32_t transferDescNum);
__attribute__((weak)) int32_t HcommChannelFenceOnThread(
    ThreadHandle thread, ChannelHandle channel);
__attribute__((weak)) int32_t HcommChannelDrainOnThread(
    ThreadHandle thread, ChannelHandle channel);
__attribute__((weak)) int32_t HcommBatchModeStart(const char* batchTag);
__attribute__((weak)) int32_t HcommBatchModeEnd(const char* batchTag);
}

namespace mooncake::tent::npu_urma {

constexpr int32_t kNotSupport = 5;  // HCCL_E_NOT_SUPPORT

uint32_t finish(AicpuParams* param, int32_t rc) {
    if (param == nullptr || param->status_addr == 0) return 1;
    *reinterpret_cast<int32_t*>(static_cast<uintptr_t>(param->status_addr)) = rc;
    return 0;
}

}  // namespace mooncake::tent::npu_urma

using mooncake::tent::npu_urma::AicpuBatchParams;
using mooncake::tent::npu_urma::AicpuBatchResult;
using mooncake::tent::npu_urma::AicpuParams;

extern "C" uint32_t TentNpuUrmaAicpuPost(AicpuBatchParams* param) {
    using namespace mooncake::tent::npu_urma;
    if (param == nullptr || param->status_addr == 0) return 1;
    auto* result = reinterpret_cast<AicpuBatchResult*>(
        static_cast<uintptr_t>(param->status_addr));
    result->native_rc = 0;
    result->reserved = 0;
    if (param->desc_addr == 0 || param->count == 0 ||
        param->count > kAicpuMaxDescriptorsPerLaunch) {
        result->native_rc = 1;
        return 0;
    }

    constexpr const char* kBatchTag = "tent_npu_urma";
    const auto thread = static_cast<ThreadHandle>(param->thread);
    const auto channel = static_cast<ChannelHandle>(param->channel);
    const auto* descs = reinterpret_cast<const HcommBatchTransferDesc*>(
        static_cast<uintptr_t>(param->desc_addr));

    int32_t rc = HcommBatchModeStart == nullptr
                     ? kNotSupport
                     : HcommBatchModeStart(kBatchTag);
    if (rc != 0) {
        result->native_rc = rc;
        return 0;
    }

    rc = HcommBatchTransferOnThread == nullptr
             ? kNotSupport
             : HcommBatchTransferOnThread(thread, channel, descs, param->count);
    if (rc == kNotSupport) {
        rc = 0;
        for (uint32_t i = 0; i < param->count; ++i) {
            const auto& desc = descs[i];
            if (desc.transType == HCOMM_TRANSFER_TYPE_WRITE) {
                rc = HcommWriteOnThread == nullptr
                         ? kNotSupport
                         : HcommWriteOnThread(thread, channel,
                                              desc.transferInfo.write.dst,
                                              desc.transferInfo.write.src,
                                              desc.transferInfo.write.len);
            } else if (desc.transType == HCOMM_TRANSFER_TYPE_READ) {
                rc = HcommReadOnThread == nullptr
                         ? kNotSupport
                         : HcommReadOnThread(thread, channel,
                                             desc.transferInfo.read.dst,
                                             desc.transferInfo.read.src,
                                             desc.transferInfo.read.len);
            } else {
                rc = 1;
            }
            if (rc != 0) break;
        }
    }
    if (rc == 0) {
        rc = HcommChannelDrainOnThread == nullptr
                 ? kNotSupport
                 : HcommChannelDrainOnThread(thread, channel);
    }

    const int32_t end_rc = HcommBatchModeEnd == nullptr
                               ? kNotSupport
                               : HcommBatchModeEnd(kBatchTag);
    if (rc == 0) rc = end_rc;
    result->native_rc = rc;
    return 0;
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
