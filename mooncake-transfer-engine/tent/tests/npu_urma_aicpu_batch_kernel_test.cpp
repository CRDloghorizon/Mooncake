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

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "hcomm_primitives.h"
#include "../src/transport/npu_urma/aicpu_params.h"

namespace mooncake::tent::npu_urma {
namespace {

constexpr int32_t kHcclNotSupport = 5;

enum class CallType {
    kStart,
    kBatch,
    kWrite,
    kRead,
    kFence,
    kDrain,
    kEnd,
};

struct Call {
    explicit Call(CallType call_type) : type(call_type) {}

    CallType type;
    ThreadHandle thread{0};
    ChannelHandle channel{0};
    const HcommBatchTransferDesc* descs{nullptr};
    uint32_t count{0};
    void* dst{nullptr};
    const void* src{nullptr};
    uint64_t len{0};
    std::string tag;
};

struct FakeHcommState {
    std::vector<Call> calls;
    int32_t start_rc{0};
    int32_t batch_rc{0};
    int32_t write_rc{0};
    int32_t read_rc{0};
    int32_t fence_rc{0};
    int32_t drain_rc{0};
    int32_t end_rc{0};
};

FakeHcommState fake_hcomm;

void* address(uint64_t value) {
    return reinterpret_cast<void*>(static_cast<uintptr_t>(value));
}

HcommBatchTransferDesc makeDescriptor(HcommTransferType type, uint64_t dst,
                                      uint64_t src, uint64_t len) {
    HcommBatchTransferDesc desc{};
    desc.transType = type;
    if (type == HCOMM_TRANSFER_TYPE_WRITE) {
        desc.transferInfo.write.dst = address(dst);
        desc.transferInfo.write.src = address(src);
        desc.transferInfo.write.len = len;
    } else {
        desc.transferInfo.read.dst = address(dst);
        desc.transferInfo.read.src = address(src);
        desc.transferInfo.read.len = len;
    }
    return desc;
}

AicpuBatchParams makeParams(const HcommBatchTransferDesc* descs,
                            uint32_t count, AicpuBatchResult& result) {
    AicpuBatchParams param{};
    param.thread = 17;
    param.channel = 23;
    param.status_addr = reinterpret_cast<uint64_t>(&result);
    param.desc_addr = reinterpret_cast<uint64_t>(descs);
    param.count = count;
    return param;
}

class NpuUrmaAicpuBatchKernelTest : public testing::Test {
   protected:
    void SetUp() override { fake_hcomm = FakeHcommState{}; }
};

}  // namespace
}  // namespace mooncake::tent::npu_urma

using mooncake::tent::npu_urma::AicpuBatchParams;
using mooncake::tent::npu_urma::AicpuBatchResult;
using mooncake::tent::npu_urma::AicpuParams;
using mooncake::tent::npu_urma::Call;
using mooncake::tent::npu_urma::CallType;
using mooncake::tent::npu_urma::fake_hcomm;
using mooncake::tent::npu_urma::kHcclNotSupport;

extern "C" uint32_t TentNpuUrmaAicpuPost(AicpuBatchParams* param);
extern "C" uint32_t TentNpuUrmaAicpuFence(AicpuParams* param);

extern "C" int32_t HcommBatchModeStart(const char* batchTag) {
    Call call{CallType::kStart};
    call.tag = batchTag;
    fake_hcomm.calls.push_back(call);
    return fake_hcomm.start_rc;
}

extern "C" int32_t HcommBatchTransferOnThread(
    ThreadHandle thread, ChannelHandle channel,
    const HcommBatchTransferDesc* transferDescs, uint32_t transferDescNum) {
    Call call{CallType::kBatch};
    call.thread = thread;
    call.channel = channel;
    call.descs = transferDescs;
    call.count = transferDescNum;
    fake_hcomm.calls.push_back(call);
    return fake_hcomm.batch_rc;
}

extern "C" int32_t HcommWriteOnThread(ThreadHandle thread,
                                      ChannelHandle channel, void* dst,
                                      const void* src, uint64_t len) {
    Call call{CallType::kWrite};
    call.thread = thread;
    call.channel = channel;
    call.dst = dst;
    call.src = src;
    call.len = len;
    fake_hcomm.calls.push_back(call);
    return fake_hcomm.write_rc;
}

extern "C" int32_t HcommReadOnThread(ThreadHandle thread,
                                     ChannelHandle channel, void* dst,
                                     const void* src, uint64_t len) {
    Call call{CallType::kRead};
    call.thread = thread;
    call.channel = channel;
    call.dst = dst;
    call.src = src;
    call.len = len;
    fake_hcomm.calls.push_back(call);
    return fake_hcomm.read_rc;
}

extern "C" int32_t HcommChannelFenceOnThread(ThreadHandle thread,
                                              ChannelHandle channel) {
    Call call{CallType::kFence};
    call.thread = thread;
    call.channel = channel;
    fake_hcomm.calls.push_back(call);
    return fake_hcomm.fence_rc;
}

extern "C" int32_t HcommChannelDrainOnThread(ThreadHandle thread,
                                              ChannelHandle channel) {
    Call call{CallType::kDrain};
    call.thread = thread;
    call.channel = channel;
    fake_hcomm.calls.push_back(call);
    return fake_hcomm.drain_rc;
}

extern "C" int32_t HcommBatchModeEnd(const char* batchTag) {
    Call call{CallType::kEnd};
    call.tag = batchTag;
    fake_hcomm.calls.push_back(call);
    return fake_hcomm.end_rc;
}

namespace mooncake::tent::npu_urma {
namespace {

TEST_F(NpuUrmaAicpuBatchKernelTest, SubmitsOneNativeBatchWithDrain) {
    std::array<HcommBatchTransferDesc, kAicpuMaxDescriptorsPerLaunch> descs{};
    for (uint32_t i = 0; i < descs.size(); ++i) {
        descs[i] = makeDescriptor(i % 2 == 0 ? HCOMM_TRANSFER_TYPE_WRITE
                                             : HCOMM_TRANSFER_TYPE_READ,
                                  0x1000 + i, 0x2000 + i, 4096 + i);
    }
    AicpuBatchResult result{-1, 1};
    auto param = makeParams(descs.data(), descs.size(), result);

    EXPECT_EQ(TentNpuUrmaAicpuPost(&param), 0U);
    EXPECT_EQ(result.native_rc, 0);
    EXPECT_EQ(result.reserved, 0U);
    ASSERT_EQ(fake_hcomm.calls.size(), 4U);
    EXPECT_EQ(fake_hcomm.calls[0].type, CallType::kStart);
    EXPECT_EQ(fake_hcomm.calls[0].tag, "tent_npu_urma");
    EXPECT_EQ(fake_hcomm.calls[1].type, CallType::kBatch);
    EXPECT_EQ(fake_hcomm.calls[1].thread, param.thread);
    EXPECT_EQ(fake_hcomm.calls[1].channel, param.channel);
    EXPECT_EQ(fake_hcomm.calls[1].descs, descs.data());
    EXPECT_EQ(fake_hcomm.calls[1].count, descs.size());
    EXPECT_EQ(fake_hcomm.calls[2].type, CallType::kDrain);
    EXPECT_EQ(fake_hcomm.calls[2].thread, param.thread);
    EXPECT_EQ(fake_hcomm.calls[2].channel, param.channel);
    EXPECT_EQ(fake_hcomm.calls[3].type, CallType::kEnd);
    EXPECT_EQ(fake_hcomm.calls[3].tag, "tent_npu_urma");
}

TEST_F(NpuUrmaAicpuBatchKernelTest, FallsBackInDescriptorOrder) {
    std::array<HcommBatchTransferDesc, 3> descs{
        makeDescriptor(HCOMM_TRANSFER_TYPE_WRITE, 0x1000, 0x2000, 11),
        makeDescriptor(HCOMM_TRANSFER_TYPE_READ, 0x3000, 0x4000, 22),
        makeDescriptor(HCOMM_TRANSFER_TYPE_WRITE, 0x5000, 0x6000, 33),
    };
    AicpuBatchResult result{};
    auto param = makeParams(descs.data(), descs.size(), result);
    fake_hcomm.batch_rc = kHcclNotSupport;

    EXPECT_EQ(TentNpuUrmaAicpuPost(&param), 0U);
    EXPECT_EQ(result.native_rc, 0);
    const std::array<CallType, 7> expected{
        CallType::kStart, CallType::kBatch, CallType::kWrite, CallType::kRead,
        CallType::kWrite, CallType::kDrain, CallType::kEnd,
    };
    ASSERT_EQ(fake_hcomm.calls.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(fake_hcomm.calls[i].type, expected[i]);
    }
    for (size_t i = 0; i < descs.size(); ++i) {
        const auto& call = fake_hcomm.calls[i + 2];
        EXPECT_EQ(call.thread, param.thread);
        EXPECT_EQ(call.channel, param.channel);
        EXPECT_EQ(call.dst, address(0x1000 + i * 0x2000));
        EXPECT_EQ(call.src, address(0x2000 + i * 0x2000));
        EXPECT_EQ(call.len, (i + 1) * 11);
    }
}

TEST_F(NpuUrmaAicpuBatchKernelTest, BatchErrorSkipsFallbackAndDrain) {
    HcommBatchTransferDesc desc =
        makeDescriptor(HCOMM_TRANSFER_TYPE_WRITE, 0x1000, 0x2000, 11);
    AicpuBatchResult result{};
    auto param = makeParams(&desc, 1, result);
    fake_hcomm.batch_rc = 41;
    fake_hcomm.drain_rc = 42;
    fake_hcomm.end_rc = 43;

    EXPECT_EQ(TentNpuUrmaAicpuPost(&param), 0U);
    EXPECT_EQ(result.native_rc, fake_hcomm.batch_rc);
    const std::array<CallType, 3> expected{
        CallType::kStart, CallType::kBatch, CallType::kEnd,
    };
    ASSERT_EQ(fake_hcomm.calls.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(fake_hcomm.calls[i].type, expected[i]);
    }
}

TEST_F(NpuUrmaAicpuBatchKernelTest, DrainErrorIsFirstResult) {
    HcommBatchTransferDesc desc =
        makeDescriptor(HCOMM_TRANSFER_TYPE_READ, 0x1000, 0x2000, 11);
    AicpuBatchResult result{};
    auto param = makeParams(&desc, 1, result);
    fake_hcomm.drain_rc = 51;
    fake_hcomm.end_rc = 52;

    EXPECT_EQ(TentNpuUrmaAicpuPost(&param), 0U);
    EXPECT_EQ(result.native_rc, fake_hcomm.drain_rc);
    const std::array<CallType, 4> expected{
        CallType::kStart, CallType::kBatch, CallType::kDrain, CallType::kEnd,
    };
    ASSERT_EQ(fake_hcomm.calls.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(fake_hcomm.calls[i].type, expected[i]);
    }
}

TEST_F(NpuUrmaAicpuBatchKernelTest, BatchModeEndErrorIsReported) {
    HcommBatchTransferDesc desc =
        makeDescriptor(HCOMM_TRANSFER_TYPE_WRITE, 0x1000, 0x2000, 11);
    AicpuBatchResult result{};
    auto param = makeParams(&desc, 1, result);
    fake_hcomm.end_rc = 61;

    EXPECT_EQ(TentNpuUrmaAicpuPost(&param), 0U);
    EXPECT_EQ(result.native_rc, fake_hcomm.end_rc);
    ASSERT_EQ(fake_hcomm.calls.size(), 4U);
    EXPECT_EQ(fake_hcomm.calls.back().type, CallType::kEnd);
}

TEST_F(NpuUrmaAicpuBatchKernelTest, RejectsInvalidDescriptorsAndCounts) {
    HcommBatchTransferDesc desc =
        makeDescriptor(HCOMM_TRANSFER_TYPE_WRITE, 0x1000, 0x2000, 11);
    AicpuBatchResult result{-1, 1};
    auto param = makeParams(&desc, 0, result);

    EXPECT_EQ(TentNpuUrmaAicpuPost(&param), 0U);
    EXPECT_EQ(result.native_rc, 1);
    param.count = kAicpuMaxDescriptorsPerLaunch + 1;
    EXPECT_EQ(TentNpuUrmaAicpuPost(&param), 0U);
    EXPECT_EQ(result.native_rc, 1);
    param.count = 1;
    param.desc_addr = 0;
    EXPECT_EQ(TentNpuUrmaAicpuPost(&param), 0U);
    EXPECT_EQ(result.native_rc, 1);
    EXPECT_TRUE(fake_hcomm.calls.empty());
    EXPECT_EQ(TentNpuUrmaAicpuPost(nullptr), 1U);
    param.status_addr = 0;
    EXPECT_EQ(TentNpuUrmaAicpuPost(&param), 1U);
}

TEST_F(NpuUrmaAicpuBatchKernelTest, FenceEntryRemainsAvailable) {
    int32_t native_rc = -1;
    AicpuParams param{};
    param.thread = 17;
    param.channel = 23;
    param.status_addr = reinterpret_cast<uint64_t>(&native_rc);
    fake_hcomm.fence_rc = 71;

    EXPECT_EQ(TentNpuUrmaAicpuFence(&param), 0U);
    EXPECT_EQ(native_rc, fake_hcomm.fence_rc);
    ASSERT_EQ(fake_hcomm.calls.size(), 1U);
    EXPECT_EQ(fake_hcomm.calls[0].type, CallType::kFence);
}

}  // namespace
}  // namespace mooncake::tent::npu_urma
