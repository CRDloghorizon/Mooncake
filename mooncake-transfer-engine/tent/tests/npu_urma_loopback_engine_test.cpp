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

// Runs two TENT engines in one process with only the NPU URMA transport
// enabled and the loopback hcomm adapter (USE_NPU_URMA_MOCK=ON,
// MC_TENT_NPU_URMA_MOCK=1). It checks that engine-level READ/WRITE goes
// through NpuUrmaTransport end to end.

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <thread>
#include <vector>

#include "loopback_hcomm_adapter.h"
#include "tent/common/config.h"
#include "tent/common/types.h"
#include "tent/transport/npu_urma/completion.h"
#include "tent/transport/npu_urma/driver_probe.h"
#include "tent/transport/npu_urma/edge_match.h"
#include "tent/transport/npu_urma/endpoint_store.h"
#include "tent/transfer_engine.h"

namespace mooncake {
namespace tent {
namespace {

constexpr size_t kBufferLength = 4 * 1024 * 1024;

std::shared_ptr<Config> makeNpuUrmaOnlyConfig() {
    auto config = std::make_shared<Config>();
    config->set("metadata_type", "p2p");
    config->set("metadata_servers", "P2PHANDSHAKE");
    config->set("transports/tcp/enable", false);
    config->set("transports/rdma/enable", false);
    config->set("transports/shm/enable", false);
    config->set("transports/io_uring/enable", false);
    config->set("transports/ub/enable", false);
    config->set("transports/ascend_direct/enable", false);
    config->set("transports/npu_urma/enable", true);
    config->set("transports/npu_urma/worker_count", 2);
    config->set("transports/npu_urma/channel_per_endpoint", 8);
    config->set("transports/npu_urma/max_endpoints", 64);
    // Small slices so one request is split across many transfers.
    config->set("transports/npu_urma/slice_size", 64 * 1024);
    return config;
}

// Polls `predicate` every millisecond until it holds or the timeout expires.
template <typename Predicate>
bool WaitUntil(Predicate predicate, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

// Polls one task until it leaves PENDING; the caller asserts the exact
// terminal status and transferred byte count afterwards.
bool WaitUntilTerminal(TransferEngine& engine, BatchID batch, int task_id,
                       TransferStatus& status, int timeout_ms = 20000) {
    return WaitUntil(
        [&] {
            if (!engine.getTransferStatus(batch, task_id, status).ok()) {
                return false;
            }
            return status.s != TransferStatusEnum::PENDING;
        },
        timeout_ms);
}

Status registerHostMemory(TransferEngine& engine, void* address, size_t size) {
    MemoryOptions options;
    options.location = "cpu:0";
    options.type = NPU_URMA;
    return engine.registerLocalMemory(address, size, options);
}

uint8_t pattern(size_t i, size_t seed) {
    return static_cast<uint8_t>((i * 7 + seed * 131 + (i >> 12)) & 0xff);
}

std::string routeEid(uint8_t byte6) {
    uint8_t raw[16]{};
    raw[0] = 1;
    raw[5] = byte6;
    return npu_urma::EidToHex(raw);
}

class NpuUrmaLoopbackEngineTest : public ::testing::Test {
   protected:
    void SetUp() override {
        if (!npu_urma::mock::loopbackRequested()) {
            GTEST_SKIP() << npu_urma::mock::kLoopbackEnv << " is not set";
        }
        npu_urma::mock::resetLoopbackStats();

        server_ = std::make_unique<TransferEngine>(makeNpuUrmaOnlyConfig());
        client_ = std::make_unique<TransferEngine>(makeNpuUrmaOnlyConfig());
        ASSERT_TRUE(server_->available());
        ASSERT_TRUE(client_->available());

        server_buffer_.assign(kBufferLength, 0);
        client_buffer_.assign(kBufferLength, 0);
        ASSERT_TRUE(
            registerHostMemory(*server_, server_buffer_.data(), kBufferLength)
                .ok());
        ASSERT_TRUE(
            registerHostMemory(*client_, client_buffer_.data(), kBufferLength)
                .ok());
        auto status = client_->openSegment(segment_, server_->getSegmentName());
        ASSERT_TRUE(status.ok()) << status.ToString();

        SegmentInfo info;
        ASSERT_TRUE(client_->getSegmentInfo(segment_, info).ok());
        ASSERT_EQ(info.type, SegmentInfo::Memory);
        ASSERT_EQ(info.buffers.size(), 1u);
        EXPECT_EQ(info.buffers[0].location.rfind("cpu", 0), 0u);
        ASSERT_EQ(info.buffers[0].length, kBufferLength);
        remote_base_ = info.buffers[0].base;
        ASSERT_NE(remote_base_, 0u);
    }

    void TearDown() override {
        if (client_) {
            if (segment_) (void)client_->closeSegment(segment_);
            (void)client_->unregisterLocalMemory(client_buffer_.data(),
                                                 kBufferLength);
        }
        if (server_) {
            (void)server_->unregisterLocalMemory(server_buffer_.data(),
                                                 kBufferLength);
        }
        client_.reset();
        server_.reset();
    }

    Request makeRequest(Request::OpCode op, size_t offset, size_t length,
                        TransportType hint) {
        Request request{};
        request.opcode = op;
        request.source = client_buffer_.data() + offset;
        request.target_id = segment_;
        request.target_offset = remote_base_ + offset;
        request.length = length;
        request.transport_hint = hint;
        return request;
    }

    int run(const std::vector<Request>& requests) {
        BatchID batch = client_->allocateBatch(requests.size());
        if (batch == 0) {
            ADD_FAILURE() << "allocateBatch failed";
            return -2;
        }
        auto status = client_->submitTransfer(batch, requests);
        if (!status.ok()) {
            ADD_FAILURE() << status.ToString();
            (void)client_->freeBatch(batch);
            return -2;
        }
        int result = 1;
        for (size_t i = 0; i < requests.size(); ++i) {
            TransferStatus task_status{};
            if (!WaitUntilTerminal(*client_, batch, static_cast<int>(i),
                                   task_status)) {
                ADD_FAILURE()
                    << "task " << i << " did not reach a terminal state";
                result = 0;
                break;
            }
            if (task_status.s != TransferStatusEnum::COMPLETED ||
                task_status.transferred_bytes != requests[i].length) {
                result = -1;
                break;
            }
        }
        (void)client_->freeBatch(batch);
        return result;
    }

    std::unique_ptr<TransferEngine> server_;
    std::unique_ptr<TransferEngine> client_;
    std::vector<uint8_t> server_buffer_;
    std::vector<uint8_t> client_buffer_;
    SegmentID segment_ = 0;
    uint64_t remote_base_ = 0;
};

TEST_F(NpuUrmaLoopbackEngineTest, WriteThenReadThroughNpuUrma) {
    for (size_t i = 0; i < kBufferLength; ++i) {
        client_buffer_[i] = pattern(i, 1);
    }
    ASSERT_EQ(run({makeRequest(Request::WRITE, 0, kBufferLength, NPU_URMA)}),
              1);
    for (size_t i = 0; i < kBufferLength; ++i) {
        ASSERT_EQ(server_buffer_[i], pattern(i, 1)) << "offset " << i;
    }

    for (size_t i = 0; i < kBufferLength; ++i) {
        server_buffer_[i] = pattern(i, 2);
    }
    std::fill(client_buffer_.begin(), client_buffer_.end(), 0);
    ASSERT_EQ(run({makeRequest(Request::READ, 0, kBufferLength, NPU_URMA)}),
              1);
    for (size_t i = 0; i < kBufferLength; ++i) {
        ASSERT_EQ(client_buffer_[i], pattern(i, 2)) << "offset " << i;
    }

    const auto stats = npu_urma::mock::loopbackStats();
    EXPECT_GT(stats.write_requests, 0u);
    EXPECT_GT(stats.read_requests, 0u);
    EXPECT_EQ(stats.bytes, 2 * kBufferLength);
}

// Without a transport hint the engine must still pick NPU URMA, since it is
// the only transport installed.
TEST_F(NpuUrmaLoopbackEngineTest, UnhintedBatchUsesNpuUrma) {
    std::vector<Request> requests;
    constexpr size_t kChunk = 256 * 1024 + 17;
    for (size_t offset = 0; offset + kChunk <= kBufferLength;
         offset += kChunk + 3) {
        for (size_t i = 0; i < kChunk; ++i) {
            client_buffer_[offset + i] = pattern(offset + i, 3);
        }
        requests.push_back(makeRequest(Request::WRITE, offset, kChunk, UNSPEC));
    }
    ASSERT_EQ(run(requests), 1);
    for (const auto& request : requests) {
        const size_t offset =
            static_cast<uint8_t*>(request.source) - client_buffer_.data();
        for (size_t i = 0; i < request.length; ++i) {
            ASSERT_EQ(server_buffer_[offset + i], pattern(offset + i, 3))
                << "offset " << offset + i;
        }
    }
    EXPECT_GT(npu_urma::mock::loopbackStats().write_requests, 0u);
}

TEST_F(NpuUrmaLoopbackEngineTest, RequestsSharePostBatchPerWorkerChannel) {
    constexpr size_t kRequestCount = 8;
    constexpr size_t kRequestLength = 16 * 1024;
    std::vector<Request> requests;
    for (size_t i = 0; i < kRequestCount; ++i) {
        const size_t offset = i * kRequestLength;
        for (size_t j = 0; j < kRequestLength; ++j) {
            client_buffer_[offset + j] = pattern(offset + j, 4);
        }
        requests.push_back(
            makeRequest(Request::WRITE, offset, kRequestLength, NPU_URMA));
    }

    ASSERT_EQ(run(requests), 1);
    const auto stats = npu_urma::mock::loopbackStats();
    EXPECT_EQ(stats.write_requests, kRequestCount);
    EXPECT_EQ(stats.bytes, kRequestCount * kRequestLength);
    EXPECT_LE(stats.post_calls, 2u);
    EXPECT_GE(stats.max_post_batch, kRequestCount / 2);

    for (size_t i = 0; i < kRequestCount * kRequestLength; ++i) {
        ASSERT_EQ(server_buffer_[i], pattern(i, 4)) << "offset " << i;
    }
}

TEST_F(NpuUrmaLoopbackEngineTest, DrainBatchIsNotCappedBySharedRailQuota) {
    constexpr size_t kRequestCount = 32;
    constexpr size_t kRequestLength = 16 * 1024;
    std::vector<Request> requests;
    for (size_t i = 0; i < kRequestCount; ++i) {
        const size_t offset = i * kRequestLength;
        for (size_t j = 0; j < kRequestLength; ++j) {
            client_buffer_[offset + j] = pattern(offset + j, 5);
        }
        requests.push_back(
            makeRequest(Request::WRITE, offset, kRequestLength, NPU_URMA));
    }

    ASSERT_EQ(run(requests), 1);
    const auto stats = npu_urma::mock::loopbackStats();
    EXPECT_EQ(stats.write_requests, kRequestCount);
    EXPECT_EQ(stats.max_post_batch, 16u);
    for (size_t i = 0; i < kRequestCount * kRequestLength; ++i) {
        ASSERT_EQ(server_buffer_[i], pattern(i, 5)) << "offset " << i;
    }
}

TEST_F(NpuUrmaLoopbackEngineTest, OutOfRangeTargetFails) {
    // The target range ends past the server's registered buffer. The engine
    // may reject it at submit time or fail the task; it must not complete.
    Request request = makeRequest(Request::WRITE, 0, 8192, NPU_URMA);
    request.target_offset = remote_base_ + kBufferLength - 4096;
    BatchID batch = client_->allocateBatch(1);
    if (client_->submitTransfer(batch, {request}).ok()) {
        TransferStatus status{};
        ASSERT_TRUE(WaitUntilTerminal(*client_, batch, 0, status, 5000));
        EXPECT_NE(status.s, TransferStatusEnum::COMPLETED);
        EXPECT_EQ(status.transferred_bytes, 0u);
    }
    (void)client_->freeBatch(batch);
    EXPECT_EQ(npu_urma::mock::loopbackStats().bytes, 0u);
}

TEST(NpuUrmaEndpointStoreTest, InProgressEndpointIsShared) {
    auto adapter = npu_urma::createLoopbackHcommAdapter();
    npu_urma::NpuUrmaEndpointStore store(adapter, 4, 2, "test", 0, 0,
                                         npu_urma::kQosUnset);
    npu_urma::NpuUrmaEndpointKey key;
    key.local_topology_id = 0;
    key.remote_segment_id = 42;
    key.remote_topology_id = 1;
    key.peer_nic_path = "host:peer";

    std::shared_ptr<npu_urma::NpuUrmaEndpoint> first;
    std::shared_ptr<npu_urma::NpuUrmaEndpoint> second;
    ASSERT_TRUE(store.getOrCreate(key, nullptr, first).ok());
    ASSERT_NE(first, nullptr);
    ASSERT_TRUE(store.getOrCreate(key, nullptr, second).ok());
    ASSERT_NE(second, nullptr);

    EXPECT_EQ(first, second);
    EXPECT_EQ(first->state(), npu_urma::NpuUrmaEndpoint::State::kUninitialized);
    EXPECT_EQ(store.size(), 1u);
}

struct ScopedEnvVar {
    ScopedEnvVar(const char* name, const char* value) : name_(name) {
        const char* old = std::getenv(name);
        if (old != nullptr) {
            had_old_ = true;
            old_ = old;
        }
        ::setenv(name, value, /*overwrite=*/1);
    }
    ~ScopedEnvVar() {
        if (had_old_) {
            ::setenv(name_.c_str(), old_.c_str(), /*overwrite=*/1);
        } else {
            ::unsetenv(name_.c_str());
        }
    }
    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

   private:
    std::string name_;
    std::string old_;
    bool had_old_{false};
};

TEST(NpuUrmaCompletionTest, PartialPollKeepsOutstanding) {
    ScopedEnvVar poll_limit(npu_urma::mock::kPollLimitEnv, "1");
    auto adapter = npu_urma::createLoopbackHcommAdapter();
    npu_urma::ContextPtr context;
    ASSERT_TRUE(adapter->openEndpoint(npu_urma::EndpointSpec{}, context).ok());
    npu_urma::ChannelSpec spec;
    spec.name = "partial-poll";
    std::vector<npu_urma::ChannelPtr> channels;
    ASSERT_TRUE(adapter->createChannels(context, {spec}, channels).ok());
    ASSERT_EQ(channels.size(), 1u);

    constexpr size_t kCount = 4;
    std::array<uint8_t, kCount> source{};
    std::array<uint8_t, kCount> target{};
    std::vector<npu_urma::Xfer> xfers;
    for (size_t i = 0; i < kCount; ++i) {
        xfers.push_back(npu_urma::Xfer{
            npu_urma::Op::kWrite,
            reinterpret_cast<uint64_t>(source.data() + i),
            reinterpret_cast<uint64_t>(target.data() + i), 1, i + 1});
    }
    size_t posted = 0;
    ASSERT_TRUE(adapter->post(channels[0], xfers, posted).ok());
    ASSERT_EQ(posted, kCount);

    npu_urma::NpuUrmaCompletion completion;
    completion.addChannel(channels[0]);
    completion.addOutstanding(channels[0], kCount);
    for (size_t i = 0; i < kCount; ++i) {
        std::vector<npu_urma::Completed> completed;
        size_t drained_channels = 0;
        ASSERT_TRUE(completion.drain(adapter, completed, drained_channels).ok());
        ASSERT_EQ(completed.size(), 1u);
        EXPECT_EQ(completed[0].token, i + 1);
        EXPECT_EQ(completion.outstanding(), kCount - i - 1);
    }
    std::vector<npu_urma::Completed> completed;
    size_t drained_channels = 0;
    ASSERT_TRUE(completion.drain(adapter, completed, drained_channels).ok());
    EXPECT_TRUE(completed.empty());
    EXPECT_EQ(completion.outstanding(), 0u);

    completion.clear();
    ASSERT_TRUE(adapter->destroyChannels(channels).ok());
    ASSERT_TRUE(adapter->closeEndpoint(context).ok());
}

TEST_F(NpuUrmaLoopbackEngineTest, DeviceCompletionErrorFailsTask) {
    ScopedEnvVar completion_error(npu_urma::mock::kCompletionErrorEnv, "1");
    Request request = makeRequest(Request::WRITE, 0, 8192, NPU_URMA);
    BatchID batch = client_->allocateBatch(1);
    ASSERT_NE(batch, 0u);
    ASSERT_TRUE(client_->submitTransfer(batch, {request}).ok());

    TransferStatus status{};
    ASSERT_TRUE(WaitUntilTerminal(*client_, batch, 0, status, 5000));
    EXPECT_EQ(status.s, TransferStatusEnum::FAILED);
    EXPECT_EQ(status.transferred_bytes, 0u);
    EXPECT_TRUE(client_->freeBatch(batch).ok());
}

struct NpuUrmaEndpointPair {
    std::shared_ptr<npu_urma::NpuUrmaEndpoint> local_endpoint;
    std::shared_ptr<npu_urma::NpuUrmaEndpoint> remote_endpoint;
    NpuUrmaBootstrapDesc local_desc;
    NpuUrmaBootstrapDesc remote_desc;
};

bool makeDeviceEndpointPair(
    const std::shared_ptr<npu_urma::HcommAdapter>& adapter,
    NpuUrmaEndpointPair& pair) {
    npu_urma::DiscoveredEndpoint local_device;
    local_device.user_dev_id = 0;
    local_device.phy_dev_id = 0;
    local_device.topology_name = "a:local";
    local_device.eid_hex = routeEid(0x00);
    if (!npu_urma::HexToEid(local_device.eid_hex, local_device.eid)) {
        return false;
    }
    local_device.dst_eid = routeEid(0x40);
    auto local_context =
        std::make_shared<npu_urma::NpuUrmaContext>(0, local_device, adapter);
    if (!local_context->initialize().ok()) return false;

    npu_urma::DiscoveredEndpoint remote_device;
    remote_device.user_dev_id = 0;
    remote_device.host_placement = true;
    remote_device.topology_name = "z:peer";
    remote_device.eid_hex = local_device.dst_eid;
    if (!npu_urma::HexToEid(remote_device.eid_hex, remote_device.eid)) {
        return false;
    }
    remote_device.dst_eid = local_device.eid_hex;
    auto remote_context =
        std::make_shared<npu_urma::NpuUrmaContext>(1, remote_device, adapter);
    if (!remote_context->initialize().ok()) return false;

    npu_urma::NpuUrmaEndpointKey local_key;
    local_key.local_topology_id = 0;
    local_key.remote_segment_id = 42;
    local_key.remote_topology_id = 1;
    local_key.peer_nic_path = remote_device.topology_name;
    pair.local_endpoint = std::make_shared<npu_urma::NpuUrmaEndpoint>(
        local_key, local_context, adapter, 2, "test", 0, 0,
        npu_urma::kQosUnset);

    npu_urma::NpuUrmaEndpointKey remote_key;
    remote_key.local_topology_id = 1;
    remote_key.remote_segment_id = LOCAL_SEGMENT_ID;
    remote_key.remote_topology_id = -1;
    remote_key.peer_nic_path = local_device.topology_name;
    pair.remote_endpoint = std::make_shared<npu_urma::NpuUrmaEndpoint>(
        remote_key, remote_context, adapter, 2, "test", 0, 0,
        npu_urma::kQosUnset);

    if (!pair.local_endpoint
             ->makeBootstrapDesc("local", local_device.topology_name,
                                 remote_device.topology_name, 1, pair.local_desc)
             .ok()) {
        return false;
    }
    if (!pair.remote_endpoint
             ->makeBootstrapDesc("remote", remote_device.topology_name,
                                 local_device.topology_name, 1, pair.remote_desc)
             .ok()) {
        return false;
    }
    return true;
}

TEST(NpuUrmaEndpointTest, FailedHandshakeQuiesceSkipsFenceAndDrain) {
    ScopedEnvVar fail_handshake(npu_urma::mock::kFailHandshakeEnv, "1");
    auto adapter = npu_urma::createLoopbackHcommAdapter();
    NpuUrmaEndpointPair pair;
    ASSERT_TRUE(makeDeviceEndpointPair(adapter, pair));

    const Status status =
        pair.local_endpoint->connect(pair.remote_desc, 50);
    ASSERT_FALSE(status.ok());
    EXPECT_TRUE(pair.local_endpoint->failed());

    // Handshake failed before any channel reported READY, so quiesce must not
    // call fence/drain on the uninitialized AICPU channel contexts.
    npu_urma::mock::resetLoopbackStats();
    std::vector<npu_urma::Completed> completed;
    EXPECT_TRUE(pair.local_endpoint->quiesce(completed).ok());
    EXPECT_EQ(pair.local_endpoint->state(),
              npu_urma::NpuUrmaEndpoint::State::kDestroyed);
    const auto stats = npu_urma::mock::loopbackStats();
    EXPECT_EQ(stats.fence_calls, 0u);
    EXPECT_EQ(stats.poll_calls, 0u);
}

TEST(NpuUrmaEndpointTest, MissingDrainNotifyIsRejectedBeforeChannelCreate) {
    auto adapter = npu_urma::createLoopbackHcommAdapter();
    NpuUrmaEndpointPair pair;
    ASSERT_TRUE(makeDeviceEndpointPair(adapter, pair));
    pair.remote_desc.notify_num = 0;

    const Status status = pair.local_endpoint->connect(pair.remote_desc, 50);
    EXPECT_FALSE(status.ok());
    EXPECT_TRUE(pair.local_endpoint->failed());
    EXPECT_EQ(pair.local_endpoint->channelCount(), 0u);
}

TEST(NpuUrmaEndpointTest, BackgroundHandshakeDriverCompletesPassiveEndpoint) {
    auto adapter = npu_urma::createLoopbackHcommAdapter();
    NpuUrmaEndpointPair pair;
    ASSERT_TRUE(makeDeviceEndpointPair(adapter, pair));

    ASSERT_TRUE(
        pair.remote_endpoint->connect(pair.local_desc, 1000, false).ok());
    EXPECT_EQ(pair.remote_endpoint->state(),
              npu_urma::NpuUrmaEndpoint::State::kConnecting);
    pair.remote_endpoint->startHandshakeDriver(1000);

    ASSERT_TRUE(pair.local_endpoint->connect(pair.remote_desc, 1000).ok());
    EXPECT_TRUE(pair.local_endpoint->ready());
    EXPECT_TRUE(
        WaitUntil([&] { return pair.remote_endpoint->ready(); }, 1000));

    std::vector<npu_urma::Completed> completed;
    EXPECT_TRUE(pair.local_endpoint->quiesce(completed).ok());
    EXPECT_TRUE(pair.remote_endpoint->quiesce(completed).ok());
}

TEST(NpuUrmaEndpointTest, TwoPhaseConnectIsReadyAndIdempotentForSamePeer) {
    auto adapter = npu_urma::createLoopbackHcommAdapter();
    npu_urma::DiscoveredEndpoint local_device;
    local_device.user_dev_id = 0;
    local_device.phy_dev_id = 0;
    local_device.topology_name = "a:local";
    local_device.eid_hex = routeEid(0x00);
    ASSERT_TRUE(npu_urma::HexToEid(local_device.eid_hex, local_device.eid));
    local_device.dst_eid = routeEid(0x40);
    auto local_context =
        std::make_shared<npu_urma::NpuUrmaContext>(0, local_device, adapter);
    ASSERT_TRUE(local_context->initialize().ok());

    npu_urma::DiscoveredEndpoint remote_device;
    remote_device.user_dev_id = 0;
    remote_device.host_placement = true;
    remote_device.topology_name = "z:peer";
    remote_device.eid_hex = local_device.dst_eid;
    ASSERT_TRUE(npu_urma::HexToEid(remote_device.eid_hex, remote_device.eid));
    remote_device.dst_eid = local_device.eid_hex;
    auto remote_context =
        std::make_shared<npu_urma::NpuUrmaContext>(1, remote_device, adapter);
    ASSERT_TRUE(remote_context->initialize().ok());

    npu_urma::NpuUrmaEndpointKey local_key;
    local_key.local_topology_id = 0;
    local_key.remote_segment_id = 42;
    local_key.remote_topology_id = 1;
    local_key.peer_nic_path = remote_device.topology_name;
    auto local_endpoint = std::make_shared<npu_urma::NpuUrmaEndpoint>(
        local_key, local_context, adapter, 2, "test", 0, 0,
        npu_urma::kQosUnset);

    npu_urma::NpuUrmaEndpointKey remote_key;
    remote_key.local_topology_id = 1;
    remote_key.remote_segment_id = LOCAL_SEGMENT_ID;
    remote_key.remote_topology_id = -1;
    remote_key.peer_nic_path = local_device.topology_name;
    auto remote_endpoint = std::make_shared<npu_urma::NpuUrmaEndpoint>(
        remote_key, remote_context, adapter, 2, "test", 0, 0,
        npu_urma::kQosUnset);

    EXPECT_EQ(local_endpoint->role(), npu_urma::kRoleClient);
    EXPECT_EQ(remote_endpoint->role(), npu_urma::kRoleServer);

    NpuUrmaBootstrapDesc local_desc;
    ASSERT_TRUE(local_endpoint
                    ->makeBootstrapDesc("local", local_device.topology_name,
                                        remote_device.topology_name, 1, local_desc)
                    .ok());
    NpuUrmaBootstrapDesc peer;
    ASSERT_TRUE(remote_endpoint
                    ->makeBootstrapDesc("remote", remote_device.topology_name,
                                        local_device.topology_name, 1, peer)
                    .ok());

    ASSERT_TRUE(remote_endpoint->connect(local_desc, 1000, false).ok());
    EXPECT_EQ(remote_endpoint->state(),
              npu_urma::NpuUrmaEndpoint::State::kConnecting);
    ASSERT_TRUE(local_endpoint->connect(peer, 1000).ok());
    ASSERT_TRUE(remote_endpoint->connect(local_desc, 1000).ok());
    EXPECT_TRUE(remote_endpoint->ready());
    EXPECT_TRUE(local_endpoint->connect(peer, 1000).ok())
        << "a caller sharing the completed incarnation must not reconnect it";
    EXPECT_EQ(local_endpoint->peerGeneration(), remote_endpoint->generation());

    NpuUrmaBootstrapDesc different_peer = peer;
    ++different_peer.endpoint_generation;
    EXPECT_FALSE(local_endpoint->connect(different_peer, 1000).ok());
    EXPECT_TRUE(local_endpoint->ready());
}

TEST(NpuUrmaDriverProbeTest, UrmaAdminLookupIncludesSystemPathsAndPath) {
    const auto& commands = npu_urma::UrmaAdminShowCommands();
    ASSERT_EQ(commands.size(), 5u);
    EXPECT_EQ(commands[0], "/usr/local/sbin/urma_admin show 2>/dev/null");
    EXPECT_EQ(commands[1], "/usr/local/bin/urma_admin show 2>/dev/null");
    EXPECT_EQ(commands[2], "/usr/sbin/urma_admin show 2>/dev/null");
    EXPECT_EQ(commands[3], "/usr/bin/urma_admin show 2>/dev/null");
    EXPECT_EQ(commands[4], "urma_admin show 2>/dev/null");
}

TEST(NpuUrmaDriverProbeTest, ParsesActiveHostRoutePgEid) {
    const std::string output =
        "num ubep_dev tp_type eid link\n"
        "--- ---------------- -------- ------------------------------- --------\n"
        "16 udmac1d1e5 UB eid0 "
        "0000:0000:007f:0500:0010:0000:df0a:6b03 ACTIVE\n";
    const auto entries = npu_urma::ParseUrmaAdminOutput(output);
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].device_name, "udmac1d1e5");
    ASSERT_EQ(entries[0].eid_hex.size(), 32u);
    EXPECT_EQ(entries[0].eid_hex, "00000000007f050000100000df0a6b03");
    EXPECT_TRUE(entries[0].is_port_group);
    EXPECT_TRUE(entries[0].link_up);
}

TEST(NpuUrmaDriverProbeTest, ResolveMeshDieIdFromTopo) {
    npu_urma::TopoData topo;
    npu_urma::TopoLink clos;
    clos.net_layer = 1;
    clos.local_a = 3;
    clos.local_a_ports = {"0/1"};
    topo.links.push_back(clos);

    npu_urma::TopoLink mesh;
    mesh.net_layer = 0;
    mesh.local_a = 1;
    mesh.local_b = 3;
    mesh.local_a_ports = {"0/2"};
    mesh.local_b_ports = {"1/7"};
    topo.links.push_back(mesh);

    int32_t mesh_die_id = -1;
    ASSERT_TRUE(
        npu_urma::ResolveMeshDieIdFromTopo(topo, 3, mesh_die_id));
    EXPECT_EQ(mesh_die_id, 1);
    ASSERT_TRUE(
        npu_urma::ResolveMeshDieIdFromTopo(topo, 1, mesh_die_id));
    EXPECT_EQ(mesh_die_id, 0);
    EXPECT_FALSE(
        npu_urma::ResolveMeshDieIdFromTopo(topo, 2, mesh_die_id));
}

TEST(NpuUrmaDriverProbeTest, ServerHostRouteUsesNonMeshDie) {
    const std::string die0 = routeEid(0x00);
    const std::string die1 = routeEid(0x40);
    std::map<unsigned int, std::vector<std::string>> groups;
    groups[0] = {die0};
    groups[1] = {die1};

    std::string selected;
    ASSERT_TRUE(npu_urma::SelectHostRemoteEid(groups, true, 0, selected));
    EXPECT_EQ(selected, die1);
    ASSERT_TRUE(npu_urma::SelectHostRemoteEid(groups, true, 1, selected));
    EXPECT_EQ(selected, die0);

    groups.erase(1);
    EXPECT_FALSE(npu_urma::SelectHostRemoteEid(groups, true, 0, selected));
}

TEST(NpuUrmaDriverProbeTest, PodHostRouteUsesNonMeshDiePgEid) {
    const std::string die0_pg = routeEid(0x30);
    const std::string die1_pg = routeEid(0x70);
    std::map<unsigned int, std::vector<std::string>> groups;
    groups[0] = {routeEid(0x00), routeEid(0x01), die0_pg};
    groups[1] = {routeEid(0x40), routeEid(0x41), die1_pg};

    std::string selected;
    ASSERT_TRUE(npu_urma::SelectHostRemoteEid(groups, false, 0, selected));
    EXPECT_EQ(selected, die1_pg);
    ASSERT_TRUE(npu_urma::SelectHostRemoteEid(groups, false, 1, selected));
    EXPECT_EQ(selected, die0_pg);

    groups.erase(1);
    EXPECT_FALSE(npu_urma::SelectHostRemoteEid(groups, false, 0, selected));
}

TEST(NpuUrmaEdgeMatchTest, MixedUrmaRouteRequiresReciprocalEids) {
    npu_urma::EdgeKey host;
    host.comm_id = "host-eid";
    host.dst_eid = "device-eid";
    host.device_placement = false;
    npu_urma::EdgeKey device;
    device.comm_id = "device-eid";
    device.dst_eid = "host-eid";
    device.device_placement = true;
    EXPECT_TRUE(npu_urma::EdgePairUsable(host, device));

    auto wrong_peer = device;
    wrong_peer.dst_eid = "other-device-eid";
    EXPECT_FALSE(npu_urma::EdgePairUsable(host, wrong_peer));

    auto missing_route = host;
    missing_route.dst_eid.clear();
    EXPECT_FALSE(npu_urma::EdgePairUsable(missing_route, device));
}

}  // namespace
}  // namespace tent
}  // namespace mooncake
