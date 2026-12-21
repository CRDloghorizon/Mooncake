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

using mooncake::tent::npu_urma::AicpuParams;

extern "C" uint32_t TentNpuUrmaAicpuWrite(AicpuParams* param) {
    if (param == nullptr) return 1;
    const int32_t rc = HcommWriteOnThread == nullptr
                           ? mooncake::tent::npu_urma::kNotSupport
                           : HcommWriteOnThread(
                                 static_cast<ThreadHandle>(param->thread),
                                 static_cast<ChannelHandle>(param->channel),
                                 reinterpret_cast<void*>(
                                     static_cast<uintptr_t>(param->dst)),
                                 reinterpret_cast<const void*>(
                                     static_cast<uintptr_t>(param->src)),
                                 param->len);
    return mooncake::tent::npu_urma::finish(param, rc);
}

extern "C" uint32_t TentNpuUrmaAicpuRead(AicpuParams* param) {
    if (param == nullptr) return 1;
    const int32_t rc = HcommReadOnThread == nullptr
                           ? mooncake::tent::npu_urma::kNotSupport
                           : HcommReadOnThread(
                                 static_cast<ThreadHandle>(param->thread),
                                 static_cast<ChannelHandle>(param->channel),
                                 reinterpret_cast<void*>(
                                     static_cast<uintptr_t>(param->dst)),
                                 reinterpret_cast<const void*>(
                                     static_cast<uintptr_t>(param->src)),
                                 param->len);
    return mooncake::tent::npu_urma::finish(param, rc);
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
