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

#include <gflags/gflags.h>
#include <glog/logging.h>
#include <signal.h>
#include <unistd.h>

#include <acl/acl.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "tent/common/config.h"
#include "tent/common/status.h"
#include "tent/common/types.h"
#include "tent/transfer_engine.h"
#include "tent/transport/npu_urma/driver_probe.h"

DEFINE_string(mode, "initiator", "Running mode: initiator or target");
DEFINE_string(local_ip, "", "Local IP address used by the TENT P2P RPC server");
DEFINE_int32(rpc_port, 0, "Local TENT P2P RPC port; 0 selects a free port");
DEFINE_string(target_segment, "", "Target segment name printed by TARGET_READY");
DEFINE_int32(device_logicid, 0,
             "ACL user device ID; target uses the initiator device ID to "
             "select the reciprocal Host route");
DEFINE_string(operation, "write", "Benchmark operation: write or read");
DEFINE_uint32(batch_size, 32, "Requests per batch");
DEFINE_uint64(start_block_size, 4096, "First Request size in bytes");
DEFINE_uint64(max_block_size, 16777216, "Last Request size in bytes");
DEFINE_uint64(slice_size, 65536, "NPU URMA hcomm slice size in bytes");
DEFINE_uint32(warmup_iterations, 4, "Completed warmup batches per block size");
DEFINE_uint32(duration_ms, 1000, "Measured duration per repetition");
DEFINE_uint32(repetitions, 5, "Measured repetitions per block size");
DEFINE_uint64(transfer_timeout_ms, 30000, "Timeout for one batch");

namespace {

using mooncake::tent::BatchID;
using mooncake::tent::Config;
using mooncake::tent::MemoryOptions;
using mooncake::tent::NPU_URMA;
using mooncake::tent::Request;
using mooncake::tent::SegmentID;
using mooncake::tent::SegmentInfo;
using mooncake::tent::Status;
using mooncake::tent::TransferEngine;
using mooncake::tent::TransferStatus;
using mooncake::tent::TransferStatusEnum;

constexpr uint32_t kWorkerCount = 6;
constexpr uint32_t kChannelPerEndpoint = 6;
constexpr size_t kMaxCorrectnessBytes = 1 << 20;
constexpr size_t kMaxSlicesPerTask = 64 * 1024;

volatile sig_atomic_t g_running = 1;

void handleSignal(int) { g_running = 0; }

uint8_t patternByte(size_t index, size_t seed) {
    return static_cast<uint8_t>((index * 7 + seed * 131 + (index >> 12)) & 0xff);
}

bool isPowerOfTwo(uint64_t value) {
    return value != 0 && (value & (value - 1)) == 0;
}

std::string statusName(TransferStatusEnum status) {
    return std::to_string(static_cast<int>(status));
}

struct DeviceBuffer {
    void* ptr = nullptr;
    size_t size = 0;

    DeviceBuffer() = default;
    DeviceBuffer(const DeviceBuffer&) = delete;
    DeviceBuffer& operator=(const DeviceBuffer&) = delete;

    ~DeviceBuffer() {
        // ACL 分配由本对象在 Engine 销毁后释放。
        if (ptr != nullptr) {
            const aclError rc = aclrtFree(ptr);
            if (rc != ACL_SUCCESS) {
                LOG(WARNING) << "aclrtFree failed, rc=" << rc;
            }
        }
    }

    Status allocate(size_t bytes) {
        size = bytes;
        const aclError rc = aclrtMalloc(&ptr, size, ACL_MEM_MALLOC_HUGE_FIRST);
        if (rc != ACL_SUCCESS) {
            return Status::InternalError("aclrtMalloc failed, rc=" +
                                         std::to_string(rc));
        }
        return Status::OK();
    }
};

class D2rhExample {
   public:
    D2rhExample() = default;
    ~D2rhExample() = default;

    D2rhExample(const D2rhExample&) = delete;
    D2rhExample& operator=(const D2rhExample&) = delete;

    Status run() {
        Status status = validateFlags();
        if (!status.ok()) return status;

        mooncake::tent::npu_urma::DiscoveredEndpoint endpoint;
        status = selectEndpoint(endpoint);
        if (!status.ok()) return status;
        std::cout << "ROLE_ENDPOINT,mode=" << FLAGS_mode
                  << ",name=" << endpoint.topology_name
                  << ",placement=" << (endpoint.host_placement ? "host" : "device")
                  << ",eid=" << endpoint.eid_hex
                  << ",dst_eid=" << endpoint.dst_eid
                  << ",user_dev_id=" << endpoint.user_dev_id
                  << ",phy_dev_id=" << endpoint.phy_dev_id
                  << ",ub_device=" << endpoint.ub_device_name << std::endl;

        engine_ = std::make_unique<TransferEngine>(makeConfig(endpoint));
        if (!engine_->available()) {
            return Status::InternalError(
                "TENT engine is unavailable with the selected NPU URMA endpoint");
        }
        return FLAGS_mode == "target" ? runTarget() : runInitiator();
    }

    bool preserveResources() const { return preserve_resources_; }

   private:
    Status validateFlags() const {
        if (FLAGS_mode != "target" && FLAGS_mode != "initiator") {
            return Status::InvalidArgument("mode must be target or initiator");
        }
        if (FLAGS_local_ip.empty()) {
            return Status::InvalidArgument("local_ip must not be empty");
        }
        if (FLAGS_rpc_port < 0 || FLAGS_rpc_port > 65535) {
            return Status::InvalidArgument("rpc_port must be in [0, 65535]");
        }
        if (FLAGS_device_logicid < 0) {
            return Status::InvalidArgument("device_logicid must be non-negative");
        }
        if (FLAGS_mode == "initiator" && FLAGS_target_segment.empty()) {
            return Status::InvalidArgument(
                "initiator requires target_segment from TARGET_READY");
        }
        if (FLAGS_operation != "write" && FLAGS_operation != "read") {
            return Status::InvalidArgument("operation must be write or read");
        }
        if (FLAGS_batch_size == 0 || !isPowerOfTwo(FLAGS_start_block_size) ||
            !isPowerOfTwo(FLAGS_max_block_size) ||
            FLAGS_start_block_size > FLAGS_max_block_size) {
            return Status::InvalidArgument(
                "batch_size must be positive and block sizes must be powers of "
                "two with start_block_size <= max_block_size");
        }
        if (FLAGS_max_block_size >
            std::numeric_limits<size_t>::max() / FLAGS_batch_size) {
            return Status::InvalidArgument("batch buffer size overflows size_t");
        }
        if (FLAGS_slice_size == 0 ||
            FLAGS_slice_size > std::numeric_limits<uint32_t>::max()) {
            return Status::InvalidArgument(
                "slice_size must be in [1, UINT32_MAX]");
        }
        const uint64_t slice_count =
            FLAGS_max_block_size / FLAGS_slice_size +
            (FLAGS_max_block_size % FLAGS_slice_size != 0 ? 1 : 0);
        if (slice_count > kMaxSlicesPerTask) {
            return Status::InvalidArgument(
                "max_block_size needs more than 65536 slices per Request");
        }
        if (FLAGS_warmup_iterations == 0 || FLAGS_duration_ms == 0 ||
            FLAGS_repetitions == 0 || FLAGS_transfer_timeout_ms == 0) {
            return Status::InvalidArgument(
                "warmup_iterations, duration_ms, repetitions and "
                "transfer_timeout_ms must be positive");
        }
        return Status::OK();
    }

    Status selectEndpoint(
        mooncake::tent::npu_urma::DiscoveredEndpoint& selected) const {
        mooncake::tent::npu_urma::ProbeOptions options;
        std::vector<mooncake::tent::npu_urma::DiscoveredEndpoint> endpoints;
        mooncake::tent::npu_urma::ProbeReport report;
        Status status = mooncake::tent::npu_urma::ProbeEndpoints(
            options, endpoints, &report);
        if (!status.ok()) return status;
        for (const auto& warning : report.warnings) {
            LOG(WARNING) << "NPU URMA probe: " << warning;
        }

        size_t matching_pairs = 0;
        for (const auto& device : endpoints) {
            if (device.host_placement ||
                device.user_dev_id != FLAGS_device_logicid ||
                device.topology_name.find(":d2h:") == std::string::npos) {
                continue;
            }
            for (const auto& host : endpoints) {
                if (!host.host_placement ||
                    host.ub_device_name != device.ub_device_name ||
                    host.eid_hex != device.dst_eid ||
                    host.dst_eid != device.eid_hex) {
                    continue;
                }
                ++matching_pairs;
                selected = FLAGS_mode == "initiator" ? device : host;
            }
        }
        if (matching_pairs != 1) {
            return Status::InvalidArgument(
                "Expected exactly one reciprocal Host/Device route for device " +
                std::to_string(FLAGS_device_logicid) + ", found " +
                std::to_string(matching_pairs));
        }
        return Status::OK();
    }

    std::shared_ptr<Config> makeConfig(
        const mooncake::tent::npu_urma::DiscoveredEndpoint& endpoint) const {
        auto config = std::make_shared<Config>();
        config->set("metadata_type", "p2p");
        config->set("metadata_servers", "P2PHANDSHAKE");
        config->set("rpc_server_hostname", FLAGS_local_ip);
        config->set("rpc_server_port", FLAGS_rpc_port);
        config->set("transports/tcp/enable", false);
        config->set("transports/rdma/enable", false);
        config->set("transports/shm/enable", false);
        config->set("transports/io_uring/enable", false);
        config->set("transports/ub/enable", false);
        config->set("transports/ascend_direct/enable", false);
        config->set("transports/npu_urma/enable", true);
        config->set("transports/npu_urma/device_filter",
                    std::vector<std::string>{endpoint.topology_name});
        config->set("transports/npu_urma/worker_count",
                    static_cast<int64_t>(kWorkerCount));
        config->set("transports/npu_urma/channel_per_endpoint",
                    static_cast<int64_t>(kChannelPerEndpoint));
        config->set("transports/npu_urma/slice_size",
                    static_cast<int64_t>(FLAGS_slice_size));
        return config;
    }

    size_t bufferSize() const {
        return static_cast<size_t>(FLAGS_max_block_size) * FLAGS_batch_size;
    }

    size_t correctnessSize() const {
        return static_cast<size_t>(
            std::min<uint64_t>(FLAGS_max_block_size, kMaxCorrectnessBytes));
    }

    Status registerMemory(void* address, size_t size,
                          const std::string& location, bool& registered) {
        MemoryOptions options;
        options.location = location;
        options.type = NPU_URMA;
        Status status = engine_->registerLocalMemory(address, size, options);
        if (status.ok()) registered = true;
        return status;
    }

    Status fillDevice(DeviceBuffer& buffer, size_t seed) const {
        constexpr size_t kStagingBytes = 1 << 20;
        std::vector<uint8_t> staging(
            std::min(buffer.size, kStagingBytes));
        for (size_t offset = 0; offset < buffer.size; offset += staging.size()) {
            const size_t length = std::min(staging.size(), buffer.size - offset);
            for (size_t i = 0; i < length; ++i) {
                staging[i] = patternByte(offset + i, seed);
            }
            const aclError rc = aclrtMemcpy(
                static_cast<uint8_t*>(buffer.ptr) + offset, length,
                staging.data(), length, ACL_MEMCPY_HOST_TO_DEVICE);
            if (rc != ACL_SUCCESS) {
                return Status::InternalError(
                    "aclrtMemcpy HOST_TO_DEVICE failed, rc=" +
                    std::to_string(rc));
            }
        }
        return Status::OK();
    }

    Status runTarget() {
        host_buffer_.assign(bufferSize(), 0);
        Status status = registerMemory(host_buffer_.data(), host_buffer_.size(),
                                       "cpu:0", host_registered_);
        if (!status.ok()) return status;

        std::cout << "TARGET_READY,segment=" << engine_->getSegmentName()
                  << ",buffer_bytes=" << host_buffer_.size() << std::endl;
        while (g_running) ::pause();
        return Status::OK();
    }

    Status runInitiator() {
        Status status = device_buffer_.allocate(bufferSize());
        if (!status.ok()) return status;
        status = readback_buffer_.allocate(correctnessSize());
        if (!status.ok()) return status;
        status = fillDevice(device_buffer_, 42);
        if (!status.ok()) return status;
        status = fillDevice(readback_buffer_, 99);
        if (!status.ok()) return status;

        const std::string location = "npu:" + std::to_string(FLAGS_device_logicid);
        status = registerMemory(device_buffer_.ptr, device_buffer_.size, location,
                                device_registered_);
        if (!status.ok()) return status;
        status = registerMemory(readback_buffer_.ptr, readback_buffer_.size,
                                location, readback_registered_);
        if (!status.ok()) return status;

        status = engine_->openSegment(remote_segment_, FLAGS_target_segment);
        if (!status.ok()) return status;
        SegmentInfo info;
        status = engine_->getSegmentInfo(remote_segment_, info);
        if (!status.ok()) return status;
        if (info.type != SegmentInfo::Memory || info.buffers.size() != 1 ||
            info.buffers[0].location.rfind("cpu", 0) != 0 ||
            info.buffers[0].base == 0 ||
            info.buffers[0].length < bufferSize()) {
            return Status::InvalidArgument(
                "Target must publish exactly one Host buffer covering "
                "batch_size * max_block_size");
        }
        const uint64_t remote_base = info.buffers[0].base;
        if (remote_base >
            std::numeric_limits<uint64_t>::max() - bufferSize()) {
            return Status::InvalidArgument("Target buffer address overflows");
        }
        std::cout << "REMOTE_BUFFER,segment=" << FLAGS_target_segment
                  << ",base=" << remote_base
                  << ",length=" << info.buffers[0].length
                  << ",location=" << info.buffers[0].location << std::endl;

        status = runCorrectness(remote_base);
        if (!status.ok()) return status;
        return runPerformance(remote_base);
    }

    std::vector<Request> makeRequests(void* local_base, uint64_t remote_base,
                                      uint64_t block_size, uint32_t count,
                                      Request::OpCode opcode) const {
        std::vector<Request> requests;
        requests.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            const size_t offset = static_cast<size_t>(block_size) * i;
            Request request{};
            request.opcode = opcode;
            request.source = static_cast<uint8_t*>(local_base) + offset;
            request.target_id = remote_segment_;
            request.target_offset = remote_base + offset;
            request.length = static_cast<size_t>(block_size);
            request.transport_hint = NPU_URMA;
            requests.push_back(request);
        }
        return requests;
    }

    Status runCorrectness(uint64_t remote_base) {
        const size_t length = correctnessSize();
        auto write = makeRequests(device_buffer_.ptr, remote_base, length, 1,
                                  Request::WRITE);
        uint64_t transferred = 0;
        Status status = runBatch(write, transferred);
        if (!status.ok()) {
            return Status::InternalError("D2RH correctness WRITE failed: " +
                                         status.ToString());
        }

        auto read = makeRequests(readback_buffer_.ptr, remote_base, length, 1,
                                 Request::READ);
        status = runBatch(read, transferred);
        if (!status.ok()) {
            return Status::InternalError("D2RH correctness READ failed: " +
                                         status.ToString());
        }

        std::vector<uint8_t> actual(length);
        const aclError rc = aclrtMemcpy(actual.data(), length,
                                        readback_buffer_.ptr, length,
                                        ACL_MEMCPY_DEVICE_TO_HOST);
        if (rc != ACL_SUCCESS) {
            return Status::InternalError(
                "aclrtMemcpy DEVICE_TO_HOST failed, rc=" + std::to_string(rc));
        }
        for (size_t i = 0; i < length; ++i) {
            if (actual[i] != patternByte(i, 42)) {
                return Status::InternalError(
                    "Payload mismatch at byte " + std::to_string(i) + ": got " +
                    std::to_string(actual[i]) + ", expected " +
                    std::to_string(patternByte(i, 42)));
            }
        }
        std::cout << "CORRECTNESS PASS,bytes=" << length << ",mismatches=0"
                  << std::endl;
        return Status::OK();
    }

    Status runBatch(const std::vector<Request>& requests,
                    uint64_t& transferred_bytes) {
        transferred_bytes = 0;
        const BatchID batch = engine_->allocateBatch(requests.size());
        if (batch == 0) {
            return Status::InternalError("allocateBatch failed");
        }

        Status outcome = engine_->submitTransfer(batch, requests);
        if (!outcome.ok()) {
            const Status freed = engine_->freeBatch(batch);
            if (!freed.ok()) {
                preserve_resources_ = true;
                return freed;
            }
            return outcome;
        }

        std::vector<TransferStatus> statuses;
        outcome = engine_->waitTransfer(batch, &statuses,
                                        FLAGS_transfer_timeout_ms);
        if (statuses.size() != requests.size()) {
            statuses.clear();
            const Status queried = engine_->getTransferStatus(batch, statuses);
            if (!queried.ok() || statuses.size() != requests.size()) {
                for (size_t i = 0; i < requests.size(); ++i) {
                    (void)engine_->cancelTransfer(batch, i);
                }
                preserve_resources_ = true;
                return queried.ok()
                           ? Status::InternalError("Batch status count mismatch")
                           : queried;
            }
        }

        bool had_pending = false;
        for (const auto& status : statuses) {
            if (status.s == mooncake::tent::PENDING ||
                status.s == mooncake::tent::INITIAL) {
                had_pending = true;
                break;
            }
        }
        if (had_pending) {
            for (size_t i = 0; i < requests.size(); ++i) {
                (void)engine_->cancelTransfer(batch, i);
            }
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(
                                      FLAGS_transfer_timeout_ms);
            bool drained = false;
            while (std::chrono::steady_clock::now() < deadline) {
                statuses.clear();
                const Status polled = engine_->getTransferStatus(batch, statuses);
                if (!polled.ok() || statuses.size() != requests.size()) {
                    preserve_resources_ = true;
                    return polled.ok() ? Status::InternalError(
                                             "Batch status count mismatch")
                                       : polled;
                }
                drained = std::all_of(
                    statuses.begin(), statuses.end(), [](const auto& status) {
                        return status.s != mooncake::tent::PENDING &&
                               status.s != mooncake::tent::INITIAL;
                    });
                if (drained) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (!drained) {
                // DMA 状态未知，调用方保留整个资源图并由进程退出回收。
                preserve_resources_ = true;
                return Status::TimedOut("Batch did not drain after cancellation");
            }
            outcome = Status::TimedOut("Batch exceeded transfer_timeout_ms");
        }

        uint64_t actual_bytes = 0;
        if (outcome.ok()) {
            for (size_t i = 0; i < requests.size(); ++i) {
                if (statuses[i].s != mooncake::tent::COMPLETED) {
                    outcome = Status::InternalError(
                        "Task " + std::to_string(i) + " ended with status " +
                        statusName(statuses[i].s));
                    break;
                }
                if (statuses[i].transferred_bytes != requests[i].length) {
                    outcome = Status::InternalError(
                        "Task " + std::to_string(i) + " transferred " +
                        std::to_string(statuses[i].transferred_bytes) +
                        " bytes, expected " + std::to_string(requests[i].length));
                    break;
                }
                actual_bytes += statuses[i].transferred_bytes;
            }
        }

        if (!outcome.ok()) {
            // A native operation may have been accepted before an error was
            // reported. Do not unregister its buffers or tear down channels;
            // main() preserves the ownership graph until process exit.
            preserve_resources_ = true;
        }
        const Status freed = engine_->freeBatch(batch);
        if (!freed.ok()) {
            preserve_resources_ = true;
            return freed;
        }
        if (outcome.ok()) transferred_bytes = actual_bytes;
        return outcome;
    }

    Status runPerformance(uint64_t remote_base) {
        const Request::OpCode opcode = FLAGS_operation == "write"
                                           ? Request::WRITE
                                           : Request::READ;
        const std::string sweep_type =
            FLAGS_start_block_size == FLAGS_max_block_size &&
                    FLAGS_start_block_size == FLAGS_slice_size
                ? "hcomm_slice"
                : "request";

        for (uint64_t block_size = FLAGS_start_block_size;;
             block_size *= 2) {
            auto requests = makeRequests(device_buffer_.ptr, remote_base,
                                         block_size, FLAGS_batch_size, opcode);
            for (uint32_t i = 0; i < FLAGS_warmup_iterations; ++i) {
                uint64_t transferred = 0;
                Status status = runBatch(requests, transferred);
                if (!status.ok()) {
                    return Status::InternalError("Warmup failed: " +
                                                 status.ToString());
                }
            }

            std::vector<double> gb_per_second;
            gb_per_second.reserve(FLAGS_repetitions);
            for (uint32_t repetition = 0; repetition < FLAGS_repetitions;
                 ++repetition) {
                uint64_t total_bytes = 0;
                uint64_t completed_batches = 0;
                const auto started = std::chrono::steady_clock::now();
                while (std::chrono::steady_clock::now() - started <
                       std::chrono::milliseconds(FLAGS_duration_ms)) {
                    uint64_t transferred = 0;
                    Status status = runBatch(requests, transferred);
                    if (!status.ok()) {
                        return Status::InternalError(
                            "Measured batch failed: " + status.ToString());
                    }
                    total_bytes += transferred;
                    ++completed_batches;
                }
                const auto elapsed = std::chrono::steady_clock::now() - started;
                const uint64_t elapsed_us =
                    std::chrono::duration_cast<std::chrono::microseconds>(elapsed)
                        .count();
                if (completed_batches == 0 || elapsed_us == 0) {
                    return Status::InternalError(
                        "Measured case produced no usable timing");
                }
                const double seconds = elapsed_us / 1'000'000.0;
                const double gbps = total_bytes / seconds / 1'000'000'000.0;
                const double gibps = total_bytes / seconds / 1'073'741'824.0;
                gb_per_second.push_back(gbps);
                std::cout << std::fixed << std::setprecision(6)
                          << "RESULT,sweep_type=" << sweep_type
                          << ",operation=" << FLAGS_operation
                          << ",block_size=" << block_size
                          << ",slice_size=" << FLAGS_slice_size
                          << ",batch_size=" << FLAGS_batch_size
                          << ",worker_count=" << kWorkerCount
                          << ",channel_per_endpoint=" << kChannelPerEndpoint
                          << ",repeat=" << repetition
                          << ",completed_batches=" << completed_batches
                          << ",payload_bytes=" << total_bytes
                          << ",elapsed_us=" << elapsed_us << ",GBps=" << gbps
                          << ",GiBps=" << gibps << std::endl;
            }
            printSummary(sweep_type, block_size, gb_per_second);
            if (block_size == FLAGS_max_block_size) break;
        }
        return Status::OK();
    }

    void printSummary(const std::string& sweep_type, uint64_t block_size,
                      std::vector<double> rates) const {
        std::sort(rates.begin(), rates.end());
        const double minimum = rates.front();
        const double maximum = rates.back();
        const size_t middle = rates.size() / 2;
        const double median = rates.size() % 2 == 0
                                  ? (rates[middle - 1] + rates[middle]) / 2.0
                                  : rates[middle];
        constexpr double kDecimalToBinary = 1'000'000'000.0 / 1'073'741'824.0;
        std::cout << std::fixed << std::setprecision(6)
                  << "SUMMARY,sweep_type=" << sweep_type
                  << ",operation=" << FLAGS_operation
                  << ",block_size=" << block_size
                  << ",slice_size=" << FLAGS_slice_size
                  << ",batch_size=" << FLAGS_batch_size
                  << ",repetitions=" << rates.size() << ",median_GBps=" << median
                  << ",min_GBps=" << minimum << ",max_GBps=" << maximum
                  << ",median_GiBps=" << median * kDecimalToBinary << std::endl;
    }

   public:
    void cleanup() {
        if (!engine_) return;
        if (remote_segment_ != 0) {
            const Status status = engine_->closeSegment(remote_segment_);
            if (!status.ok()) {
                LOG(WARNING) << "closeSegment failed: " << status.ToString();
            }
        }
        if (readback_registered_) {
            const Status status = engine_->unregisterLocalMemory(
                readback_buffer_.ptr, readback_buffer_.size);
            if (!status.ok()) {
                LOG(WARNING) << "Readback unregister failed: "
                             << status.ToString();
                preserve_resources_ = true;
                return;
            }
        }
        if (device_registered_) {
            const Status status = engine_->unregisterLocalMemory(
                device_buffer_.ptr, device_buffer_.size);
            if (!status.ok()) {
                LOG(WARNING) << "Device unregister failed: " << status.ToString();
                preserve_resources_ = true;
                return;
            }
        }
        if (host_registered_) {
            const Status status = engine_->unregisterLocalMemory(
                host_buffer_.data(), host_buffer_.size());
            if (!status.ok()) {
                LOG(WARNING) << "Host unregister failed: " << status.ToString();
                preserve_resources_ = true;
                return;
            }
        }
        engine_.reset();
    }

   private:
    std::unique_ptr<TransferEngine> engine_;
    SegmentID remote_segment_ = 0;
    DeviceBuffer device_buffer_;
    DeviceBuffer readback_buffer_;
    std::vector<uint8_t> host_buffer_;
    bool device_registered_ = false;
    bool readback_registered_ = false;
    bool host_registered_ = false;
    bool preserve_resources_ = false;
};

}  // namespace

int main(int argc, char** argv) {
    google::InitGoogleLogging(argv[0]);
    gflags::ParseCommandLineFlags(&argc, &argv, false);
    signal(SIGINT, handleSignal);
    signal(SIGTERM, handleSignal);

    aclError acl_rc = aclInit(nullptr);
    if (acl_rc != ACL_SUCCESS) {
        LOG(ERROR) << "aclInit failed, rc=" << acl_rc;
        return 1;
    }
    acl_rc = aclrtSetDevice(FLAGS_device_logicid);
    if (acl_rc != ACL_SUCCESS) {
        LOG(ERROR) << "aclrtSetDevice failed, rc=" << acl_rc;
        (void)aclFinalize();
        return 1;
    }

    auto example = std::make_unique<D2rhExample>();
    Status status = example->run();
    if (!example->preserveResources()) example->cleanup();
    const bool preserve = example->preserveResources();
    if (preserve && status.ok()) {
        status = Status::InternalError(
            "Resource cleanup did not complete; preserved Engine and buffers");
    }
    if (preserve) {
        // 不析构仍可能被 DMA 使用的 Engine、batch 和 buffer。
        (void)example.release();
    } else {
        example.reset();
        acl_rc = aclFinalize();
        if (acl_rc != ACL_SUCCESS) {
            LOG(ERROR) << "aclFinalize failed, rc=" << acl_rc;
            if (status.ok()) {
                status = Status::InternalError("aclFinalize failed, rc=" +
                                               std::to_string(acl_rc));
            }
        }
    }
    if (!status.ok()) {
        LOG(ERROR) << "D2RH example failed: " << status.ToString();
        return 1;
    }
    return 0;
}
