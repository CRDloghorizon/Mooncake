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
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tent/common/config.h"
#include "tent/common/status.h"
#include "tent/common/types.h"
#include "tent/transfer_engine.h"
#include "tent/transport/npu_urma/driver_probe.h"

DEFINE_string(local_server_name, "127.0.0.1:12345",
              "Local server name for segment discovery");
DEFINE_string(metadata_server, "P2PHANDSHAKE", "Metadata server; P2PHANDSHAKE only");
DEFINE_string(mode, "initiator", "Running mode: initiator or target");
DEFINE_string(operation, "write", "Operation type: read or write");
DEFINE_string(segment_id, "127.0.0.1:12345", "Target segment name");
DEFINE_int32(batch_size, 32, "Batch size");
DEFINE_uint64(block_size, 32768, "Block size for each transfer request");
DEFINE_uint64(block_iteration, 10, "Number of block-size iterations");
DEFINE_uint64(device_logicid, 0, "ACL user device ID of this process");
DEFINE_bool(target_host_mem, false,
            "Allocate and publish target buffers in host DRAM (cpu:0)");
DEFINE_uint64(slice_size, 65536, "NPU URMA hcomm slice size in bytes");
DEFINE_uint64(transfer_timeout_ms, 30000, "Timeout for one batch");
DEFINE_string(report_unit, "GB", "Report unit: GB|GiB|Gb|MB|MiB|Mb|KB|KiB|Kb");
DEFINE_uint32(report_precision, 2, "Report precision");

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

const std::unordered_map<std::string, uint64_t> kRateUnitMp = {
    {"GB", 1000ull * 1000ull * 1000ull},
    {"GiB", 1ull << 30},
    {"Gb", 1000ull * 1000ull * 1000ull / 8},
    {"MB", 1000ull * 1000ull},
    {"MiB", 1ull << 20},
    {"Mb", 1000ull * 1000ull / 8},
    {"KB", 1000ull},
    {"KiB", 1ull << 10},
    {"Kb", 1000ull / 8}};

std::string calculateRate(uint64_t data_bytes, uint64_t duration_us) {
    if (duration_us == 0) duration_us = 1;
    auto unit = kRateUnitMp.find(FLAGS_report_unit);
    if (unit == kRateUnitMp.end()) {
        LOG(WARNING) << "Invalid report_unit " << FLAGS_report_unit
                     << "; using GB";
        unit = kRateUnitMp.find("GB");
    }
    std::ostringstream out;
    out << std::fixed << std::setprecision(FLAGS_report_precision)
        << 1.0 * data_bytes * 1000000 / duration_us / unit->second << " "
        << unit->first << "/s";
    return out.str();
}

uint8_t patternByte(size_t index, size_t seed) {
    return static_cast<uint8_t>((index * 7 + seed * 131 + (index >> 12)) & 0xff);
}

std::string statusName(TransferStatusEnum status) {
    return std::to_string(static_cast<int>(status));
}

Status parseLocalServerName(const std::string& text, std::string& host,
                            int& port) {
    const size_t colon = text.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= text.size()) {
        return Status::InvalidArgument(
            "local_server_name must have the form <host>:<port>" LOC_MARK);
    }
    const std::string port_text = text.substr(colon + 1);
    char* end = nullptr;
    const long parsed = std::strtol(port_text.c_str(), &end, 10);
    if (end == port_text.c_str() || *end != '\0' || parsed < 0 ||
        parsed > 65535) {
        return Status::InvalidArgument(
            "local_server_name has an invalid port" LOC_MARK);
    }
    host = text.substr(0, colon);
    port = static_cast<int>(parsed);
    return Status::OK();
}

struct DeviceBuffer {
    void* ptr = nullptr;
    size_t size = 0;

    DeviceBuffer() = default;
    DeviceBuffer(const DeviceBuffer&) = delete;
    DeviceBuffer& operator=(const DeviceBuffer&) = delete;

    ~DeviceBuffer() {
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
                                         std::to_string(rc) + LOC_MARK);
        }
        return Status::OK();
    }
};

class NpuUrmaPerfExample {
   public:
    NpuUrmaPerfExample() = default;
    ~NpuUrmaPerfExample() = default;

    NpuUrmaPerfExample(const NpuUrmaPerfExample&) = delete;
    NpuUrmaPerfExample& operator=(const NpuUrmaPerfExample&) = delete;

    Status run() {
        Status status = validateFlags();
        if (!status.ok()) return status;

        std::vector<std::string> endpoint_names;
        status = selectEndpoints(endpoint_names);
        if (!status.ok()) return status;

        engine_ = std::make_unique<TransferEngine>(makeConfig(endpoint_names));
        if (!engine_->available()) {
            return Status::InternalError(
                "TENT engine is unavailable with the selected NPU URMA "
                "endpoints" LOC_MARK);
        }
        return FLAGS_mode == "target" ? runTarget() : runInitiator();
    }

    bool preserveResources() const { return preserve_resources_; }

   private:
    Status validateFlags() {
        if (FLAGS_mode != "target" && FLAGS_mode != "initiator") {
            return Status::InvalidArgument("mode must be target or initiator" LOC_MARK);
        }
        if (FLAGS_metadata_server != "P2PHANDSHAKE") {
            return Status::InvalidArgument(
                "this example supports metadata_server=P2PHANDSHAKE only" LOC_MARK);
        }
        if (FLAGS_operation != "write" && FLAGS_operation != "read") {
            return Status::InvalidArgument("operation must be write or read" LOC_MARK);
        }
        if (FLAGS_mode == "initiator" && FLAGS_segment_id.empty()) {
            return Status::InvalidArgument("initiator requires segment_id" LOC_MARK);
        }
        if (FLAGS_batch_size <= 0 || FLAGS_block_size == 0 ||
            FLAGS_block_iteration == 0) {
            return Status::InvalidArgument(
                "batch_size, block_size and block_iteration must be positive" LOC_MARK);
        }
        if (FLAGS_device_logicid >
            static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
            return Status::InvalidArgument("device_logicid is out of range" LOC_MARK);
        }
        if (FLAGS_slice_size == 0 ||
            FLAGS_slice_size > std::numeric_limits<uint32_t>::max() ||
            FLAGS_transfer_timeout_ms == 0) {
            return Status::InvalidArgument(
                "slice_size and transfer_timeout_ms are out of range" LOC_MARK);
        }

        max_block_size_ = FLAGS_block_size;
        for (uint32_t i = 1; i < FLAGS_block_iteration; ++i) {
            if (max_block_size_ > std::numeric_limits<uint64_t>::max() / 2) {
                return Status::InvalidArgument("block size overflows" LOC_MARK);
            }
            max_block_size_ *= 2;
        }
        constexpr uint64_t kBufferFactor = 2;
        if (max_block_size_ > std::numeric_limits<size_t>::max() /
                                  kBufferFactor /
                                  static_cast<uint64_t>(FLAGS_batch_size)) {
            return Status::InvalidArgument("batch buffer size overflows" LOC_MARK);
        }
        buffer_size_ = static_cast<size_t>(
            kBufferFactor * static_cast<uint64_t>(FLAGS_batch_size) *
            max_block_size_);
        const uint64_t slice_count =
            max_block_size_ / FLAGS_slice_size +
            (max_block_size_ % FLAGS_slice_size != 0 ? 1 : 0);
        if (slice_count > kMaxSlicesPerTask) {
            return Status::InvalidArgument(
                "the largest Request needs more than 65536 slices" LOC_MARK);
        }
        return parseLocalServerName(FLAGS_local_server_name, rpc_host_, rpc_port_);
    }

    Status selectEndpoints(std::vector<std::string>& names) const {
        mooncake::tent::npu_urma::ProbeOptions options;
        std::vector<mooncake::tent::npu_urma::DiscoveredEndpoint> endpoints;
        mooncake::tent::npu_urma::ProbeReport report;
        Status status = mooncake::tent::npu_urma::ProbeEndpoints(
            options, endpoints, &report);
        if (!status.ok()) return status;
        for (const auto& warning : report.warnings) {
            LOG(WARNING) << "NPU URMA probe: " << warning;
        }

        for (const auto& endpoint : endpoints) {
            bool selected = false;
            if (FLAGS_mode == "initiator") {
                // Publish every direct and host-route edge of this device. The
                // reciprocal edge matcher selects D2D or D2H from the target's
                // published endpoint type, so no peer device ID is needed.
                selected = !endpoint.host_placement &&
                           endpoint.user_dev_id == FLAGS_device_logicid;
            } else if (FLAGS_target_host_mem) {
                // A Host target publishes all Host endpoints; the initiator's
                // unique reciprocal host-route edge determines the actual pair.
                selected = endpoint.host_placement;
            } else {
                selected = !endpoint.host_placement &&
                           endpoint.user_dev_id == FLAGS_device_logicid &&
                           endpoint.topology_name.find(":d2h:") ==
                               std::string::npos;
            }
            if (!selected) continue;
            names.push_back(endpoint.topology_name);
            std::cout << "ROLE_ENDPOINT,mode=" << FLAGS_mode
                      << ",name=" << endpoint.topology_name
                      << ",placement="
                      << (endpoint.host_placement ? "host" : "device")
                      << ",eid=" << endpoint.eid_hex
                      << ",dst_eid=" << endpoint.dst_eid
                      << ",user_dev_id=" << endpoint.user_dev_id
                      << ",phy_dev_id=" << endpoint.phy_dev_id
                      << ",ub_device=" << endpoint.ub_device_name << std::endl;
        }
        if (names.empty()) {
            return Status::InvalidArgument(
                "no usable NPU URMA endpoint matches mode=" + FLAGS_mode +
                ", device_logicid=" + std::to_string(FLAGS_device_logicid) +
                ", target_host_mem=" + std::to_string(FLAGS_target_host_mem) +
                LOC_MARK);
        }
        return Status::OK();
    }

    std::shared_ptr<Config> makeConfig(
        const std::vector<std::string>& endpoint_names) const {
        auto config = std::make_shared<Config>();
        config->set("local_segment_name", FLAGS_local_server_name);
        config->set("metadata_type", "p2p");
        config->set("metadata_servers", "P2PHANDSHAKE");
        config->set("rpc_server_hostname", rpc_host_);
        config->set("rpc_server_port", static_cast<int64_t>(rpc_port_));
        config->set("transports/tcp/enable", false);
        config->set("transports/hp_tcp/enable", false);
        config->set("transports/rdma/enable", false);
        config->set("transports/shm/enable", false);
        config->set("transports/io_uring/enable", false);
        config->set("transports/ub/enable", false);
        config->set("transports/ascend_direct/enable", false);
        config->set("transports/npu_urma/enable", true);
        config->set("transports/npu_urma/device_filter", endpoint_names);
        config->set("transports/npu_urma/worker_count",
                    static_cast<int64_t>(kWorkerCount));
        config->set("transports/npu_urma/channel_per_endpoint",
                    static_cast<int64_t>(kChannelPerEndpoint));
        config->set("transports/npu_urma/slice_size",
                    static_cast<int64_t>(FLAGS_slice_size));
        return config;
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
        std::vector<uint8_t> staging(std::min(buffer.size, kStagingBytes));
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
                    std::to_string(rc) + LOC_MARK);
            }
        }
        return Status::OK();
    }

    Status runTarget() {
        std::string location;
        if (FLAGS_target_host_mem) {
            location = "cpu:0";
            host_buffer_.assign(buffer_size_, 0);
            Status status = registerMemory(host_buffer_.data(),
                                           host_buffer_.size(), location,
                                           host_registered_);
            if (!status.ok()) return status;
        } else {
            location = "npu:" + std::to_string(FLAGS_device_logicid);
            Status status = target_device_buffer_.allocate(buffer_size_);
            if (!status.ok()) return status;
            status = fillDevice(target_device_buffer_, 7);
            if (!status.ok()) return status;
            status = registerMemory(target_device_buffer_.ptr,
                                    target_device_buffer_.size, location,
                                    target_device_registered_);
            if (!status.ok()) return status;
        }

        std::cout << "TARGET_READY,segment=" << engine_->getSegmentName()
                  << ",buffer_bytes=" << buffer_size_
                  << ",location=" << location << std::endl;
        while (g_running) ::pause();
        return Status::OK();
    }

    Status runInitiator() {
        Status status = device_buffer_.allocate(buffer_size_);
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

        status = engine_->openSegment(remote_segment_, FLAGS_segment_id);
        if (!status.ok()) return status;
        SegmentInfo info;
        status = engine_->getSegmentInfo(remote_segment_, info);
        if (!status.ok()) return status;
        if (info.type != SegmentInfo::Memory || info.buffers.size() != 1 ||
            info.buffers[0].base == 0 ||
            info.buffers[0].length < buffer_size_) {
            return Status::InvalidArgument(
                "target must publish exactly one buffer covering "
                "2 * batch_size * largest block_size" LOC_MARK);
        }
        const uint64_t remote_base = info.buffers[0].base;
        if (remote_base > std::numeric_limits<uint64_t>::max() - buffer_size_) {
            return Status::InvalidArgument("target buffer address overflows" LOC_MARK);
        }
        std::cout << "REMOTE_BUFFER,segment=" << FLAGS_segment_id
                  << ",base=" << remote_base
                  << ",length=" << info.buffers[0].length
                  << ",location=" << info.buffers[0].location << std::endl;

        status = runCorrectness(remote_base);
        if (!status.ok()) return status;
        return runPerformance(remote_base);
    }

    size_t correctnessSize() const {
        return static_cast<size_t>(
            std::min<uint64_t>(FLAGS_block_size, kMaxCorrectnessBytes));
    }

    std::vector<Request> makeRequests(void* local_base, uint64_t remote_base,
                                      uint64_t block_size, uint32_t count,
                                      Request::OpCode opcode) const {
        std::vector<Request> requests;
        requests.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            const size_t offset = static_cast<size_t>(2 * block_size * i);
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
            return Status::InternalError("correctness WRITE failed: " +
                                         status.ToString() + LOC_MARK);
        }

        auto read = makeRequests(readback_buffer_.ptr, remote_base, length, 1,
                                 Request::READ);
        status = runBatch(read, transferred);
        if (!status.ok()) {
            return Status::InternalError("correctness READ failed: " +
                                         status.ToString() + LOC_MARK);
        }

        std::vector<uint8_t> actual(length);
        const aclError rc = aclrtMemcpy(actual.data(), length,
                                        readback_buffer_.ptr, length,
                                        ACL_MEMCPY_DEVICE_TO_HOST);
        if (rc != ACL_SUCCESS) {
            return Status::InternalError(
                "aclrtMemcpy DEVICE_TO_HOST failed, rc=" + std::to_string(rc) +
                LOC_MARK);
        }
        for (size_t i = 0; i < length; ++i) {
            if (actual[i] != patternByte(i, 42)) {
                return Status::InternalError(
                    "payload mismatch at byte " + std::to_string(i) + ": got " +
                    std::to_string(actual[i]) + ", expected " +
                    std::to_string(patternByte(i, 42)) + LOC_MARK);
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
            return Status::InternalError("allocateBatch failed" LOC_MARK);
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
                           ? Status::InternalError("Batch status count mismatch" LOC_MARK)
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
                                             "Batch status count mismatch" LOC_MARK)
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
                preserve_resources_ = true;
                return Status::TimedOut("Batch did not drain after cancellation" LOC_MARK);
            }
            outcome = Status::TimedOut("Batch exceeded transfer_timeout_ms" LOC_MARK);
        }

        uint64_t actual_bytes = 0;
        if (outcome.ok()) {
            for (size_t i = 0; i < requests.size(); ++i) {
                if (statuses[i].s != mooncake::tent::COMPLETED) {
                    outcome = Status::InternalError(
                        "Task " + std::to_string(i) + " ended with status " +
                        statusName(statuses[i].s) + LOC_MARK);
                    break;
                }
                if (statuses[i].transferred_bytes != requests[i].length) {
                    outcome = Status::InternalError(
                        "Task " + std::to_string(i) + " transferred " +
                        std::to_string(statuses[i].transferred_bytes) +
                        " bytes, expected " + std::to_string(requests[i].length) +
                        LOC_MARK);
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
        uint64_t block_size = FLAGS_block_size;
        for (uint32_t iteration = 0; iteration < FLAGS_block_iteration;
             ++iteration) {
            auto requests = makeRequests(device_buffer_.ptr, remote_base,
                                         block_size, FLAGS_batch_size, opcode);
            uint64_t transferred = 0;
            const auto started = std::chrono::steady_clock::now();
            Status status = runBatch(requests, transferred);
            const auto elapsed = std::chrono::steady_clock::now() - started;
            if (!status.ok()) {
                return Status::InternalError("measured batch failed: " +
                                             status.ToString() + LOC_MARK);
            }
            const uint64_t elapsed_us =
                std::chrono::duration_cast<std::chrono::microseconds>(elapsed)
                    .count();
            LOG(INFO) << "Test completed: duration " << elapsed_us
                      << "us, block size " << block_size / 1024
                      << "KB, total size "
                      << FLAGS_batch_size * block_size / 1024
                      << "KB , throughput "
                      << calculateRate(FLAGS_batch_size * block_size, elapsed_us)
                      << ", slice_size=" << FLAGS_slice_size;
            block_size *= 2;
        }
        return Status::OK();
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
                LOG(WARNING) << "Readback unregister failed: " << status.ToString();
                preserve_resources_ = true;
                return;
            }
            readback_registered_ = false;
        }
        if (device_registered_) {
            const Status status = engine_->unregisterLocalMemory(
                device_buffer_.ptr, device_buffer_.size);
            if (!status.ok()) {
                LOG(WARNING) << "Device unregister failed: " << status.ToString();
                preserve_resources_ = true;
                return;
            }
            device_registered_ = false;
        }
        if (target_device_registered_) {
            const Status status = engine_->unregisterLocalMemory(
                target_device_buffer_.ptr, target_device_buffer_.size);
            if (!status.ok()) {
                LOG(WARNING) << "Target device unregister failed: "
                             << status.ToString();
                preserve_resources_ = true;
                return;
            }
            target_device_registered_ = false;
        }
        if (host_registered_) {
            const Status status = engine_->unregisterLocalMemory(
                host_buffer_.data(), host_buffer_.size());
            if (!status.ok()) {
                LOG(WARNING) << "Host unregister failed: " << status.ToString();
                preserve_resources_ = true;
                return;
            }
            host_registered_ = false;
        }
        engine_.reset();
    }

   private:
    std::unique_ptr<TransferEngine> engine_;
    SegmentID remote_segment_ = 0;
    DeviceBuffer device_buffer_;
    DeviceBuffer readback_buffer_;
    DeviceBuffer target_device_buffer_;
    std::vector<uint8_t> host_buffer_;
    bool device_registered_ = false;
    bool readback_registered_ = false;
    bool target_device_registered_ = false;
    bool host_registered_ = false;
    bool preserve_resources_ = false;
    std::string rpc_host_;
    int rpc_port_ = 0;
    uint64_t max_block_size_ = 0;
    size_t buffer_size_ = 0;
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

    auto example = std::make_unique<NpuUrmaPerfExample>();
    Status status = example->run();
    if (!example->preserveResources()) example->cleanup();
    const bool preserve = example->preserveResources();
    if (preserve && status.ok()) {
        status = Status::InternalError(
            "Resource cleanup did not complete; preserved Engine and buffers" LOC_MARK);
    }
    if (preserve) {
        // Do not destroy resources that the device may still access.
        (void)example.release();
    } else {
        example.reset();
        acl_rc = aclFinalize();
        if (acl_rc != ACL_SUCCESS) {
            LOG(ERROR) << "aclFinalize failed, rc=" << acl_rc;
            if (status.ok()) {
                status = Status::InternalError("aclFinalize failed, rc=" +
                                               std::to_string(acl_rc) + LOC_MARK);
            }
        }
    }
    if (!status.ok()) {
        LOG(ERROR) << "NPU URMA example failed: " << status.ToString();
        return 1;
    }
    return 0;
}
