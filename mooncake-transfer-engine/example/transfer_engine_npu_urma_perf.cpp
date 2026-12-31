// Copyright 2025 Huawei Technologies Co., Ltd
// Copyright 2024 KVCache.AI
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
#include <sys/time.h>
#include <unistd.h>

#include <acl/acl.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "tent/common/config.h"
#include "tent/common/status.h"
#include "tent/common/types.h"
#include "tent/transfer_engine.h"
#include "tent/transport/npu_urma/driver_probe.h"

DEFINE_string(local_server_name, "10.20.130.154:12345",
              "Local server name for segment discovery");
DEFINE_string(metadata_server, "P2PHANDSHAKE", "Metadata server; P2PHANDSHAKE only");
DEFINE_string(mode, "initiator",
              "Running mode: initiator or target. Initiator node read/write "
              "data blocks from target node");
DEFINE_string(operation, "write", "Operation type: read or write");
DEFINE_string(segment_id, "10.20.130.154:12346", "Segment ID to access data");
DEFINE_int32(batch_size, 32, "Batch size");
DEFINE_uint64(block_size, 32768, "Block size for each transfer request");
DEFINE_uint64(block_iteration, 10, "Number of iterations of the block");
DEFINE_uint64(device_logicid, 0, "ACL user device ID of this process");
DEFINE_bool(target_host_mem, false,
            "Allocate target buffers in host DRAM (cpu:0) instead of NPU "
            "memory");
DEFINE_uint64(slice_size, 65536, "NPU URMA hcomm slice size in bytes");
DEFINE_uint32(worker_count, 6, "NPU URMA worker thread count");
DEFINE_uint32(channel_per_endpoint, 6,
              "NPU URMA channel count per endpoint");
DEFINE_uint32(drain_batch, 16,
              "Maximum NPU URMA slices popped per worker iteration");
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

int g_deviceLogicId = 0;
volatile bool target_running = true;

const std::unordered_map<std::string, uint64_t> RATE_UNIT_MP = {
    {"GB", 1000ull * 1000ull * 1000ull},
    {"GiB", 1ull << 30},
    {"Gb", 1000ull * 1000ull * 1000ull / 8},
    {"MB", 1000ull * 1000ull},
    {"MiB", 1ull << 20},
    {"Mb", 1000ull * 1000ull / 8},
    {"KB", 1000ull},
    {"KiB", 1ull << 10},
    {"Kb", 1000ull / 8}};

void handleSignal(int) { target_running = false; }

[[noreturn]] void exitAfterFlush(int result) {
    if (result == 0) {
        LOG(INFO) << "All NPU URMA resources finalized cleanly, exiting process.";
    } else {
        LOG(ERROR) << "NPU URMA perf exiting with result=" << result;
    }
    google::FlushLogFiles(google::GLOG_INFO);
    std::fflush(stdout);
    std::fflush(stderr);
    _exit(result);
}

std::string calculateRate(uint64_t data_bytes, uint64_t duration) {
    if (!RATE_UNIT_MP.count(FLAGS_report_unit)) {
        LOG(WARNING) << "Invalid flag: report_unit only support "
                        "GB|GiB|Gb|MB|MiB|Mb|KB|KiB|Kb, not support "
                     << FLAGS_report_unit
                     << " . Now use GB(default) as report_unit";
        FLAGS_report_unit = "GB";
    }
    if (duration == 0) duration = 1;
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(FLAGS_report_precision)
        << 1.0 * data_bytes * 1000000 / duration /
               RATE_UNIT_MP.at(FLAGS_report_unit)
        << " " << FLAGS_report_unit << "/s";
    return oss.str();
}

bool parseLocalServerName(const std::string& text, std::string& host,
                          int& port) {
    const size_t colon = text.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= text.size()) {
        LOG(ERROR) << "local_server_name must have the form <host>:<port>";
        return false;
    }
    const std::string port_text = text.substr(colon + 1);
    char* end = nullptr;
    const long parsed = std::strtol(port_text.c_str(), &end, 10);
    if (end == port_text.c_str() || *end != '\0' || parsed < 0 ||
        parsed > 65535) {
        LOG(ERROR) << "local_server_name has an invalid port";
        return false;
    }
    host = text.substr(0, colon);
    port = static_cast<int>(parsed);
    return true;
}

bool selectEndpoints(std::vector<std::string>& names) {
    mooncake::tent::npu_urma::ProbeOptions options;
    std::vector<mooncake::tent::npu_urma::DiscoveredEndpoint> endpoints;
    mooncake::tent::npu_urma::ProbeReport report;
    Status status = mooncake::tent::npu_urma::ProbeEndpoints(options, endpoints,
                                                             &report);
    if (!status.ok()) {
        LOG(ERROR) << "NPU URMA endpoint probe failed: " << status.ToString();
        return false;
    }
    for (const auto& warning : report.warnings) {
        VLOG(1) << "NPU URMA probe: " << warning;
    }

    for (const auto& endpoint : endpoints) {
        bool selected = false;
        if (FLAGS_mode == "initiator") {
            // The reciprocal edge matcher selects D2D or D2H from the target's
            // published endpoint type, so no peer device ID is needed.
            selected = !endpoint.host_placement &&
                       endpoint.user_dev_id == FLAGS_device_logicid;
        } else if (FLAGS_target_host_mem) {
            selected = endpoint.host_placement;
        } else {
            selected = !endpoint.host_placement &&
                       endpoint.user_dev_id == FLAGS_device_logicid &&
                       endpoint.topology_name.find(":d2h:") == std::string::npos;
        }
        if (selected) names.push_back(endpoint.topology_name);
    }
    if (names.empty()) {
        LOG(ERROR) << "No usable NPU URMA endpoint matches mode=" << FLAGS_mode
                   << ", device_logicid=" << FLAGS_device_logicid
                   << ", target_host_mem=" << FLAGS_target_host_mem;
        return false;
    }
    return true;
}

std::unique_ptr<TransferEngine> createEngine(
    const std::vector<std::string>& endpoint_names) {
    std::string hostname;
    int port = 0;
    if (!parseLocalServerName(FLAGS_local_server_name, hostname, port)) {
        return nullptr;
    }

    auto config = std::make_shared<Config>();
    config->set("log_level", "warning");
    config->set("local_segment_name", FLAGS_local_server_name);
    config->set("metadata_type", "p2p");
    config->set("metadata_servers", FLAGS_metadata_server);
    config->set("rpc_server_hostname", hostname);
    config->set("rpc_server_port", static_cast<int64_t>(port));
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
                static_cast<int64_t>(FLAGS_worker_count));
    config->set("transports/npu_urma/channel_per_endpoint",
                static_cast<int64_t>(FLAGS_channel_per_endpoint));
    config->set("transports/npu_urma/slice_size",
                static_cast<int64_t>(FLAGS_slice_size));
    config->set("transports/npu_urma/drain_batch",
                static_cast<int64_t>(FLAGS_drain_batch));

    auto engine = std::make_unique<TransferEngine>(config);
    if (!engine->available()) {
        LOG(ERROR) << "TENT engine is unavailable with NPU URMA";
        return nullptr;
    }
    return engine;
}

int registerLocalMemory(TransferEngine& engine, void* address, size_t size,
                        const std::string& location) {
    MemoryOptions options;
    options.location = location;
    options.type = NPU_URMA;
    const Status status = engine.registerLocalMemory(address, size, options);
    if (!status.ok()) {
        LOG(ERROR) << "Failed to registerLocalMemory: " << status.ToString();
        return -1;
    }
    return 0;
}

int allocateDevMem(void*& devAddr, size_t size) {
    aclError ret = aclrtMalloc(&devAddr, size, ACL_MEM_MALLOC_HUGE_ONLY);
    if (ret != ACL_ERROR_NONE) {
        LOG(ERROR) << "Failed to allocate device memory, ret:" << ret;
        return ret;
    }

    void* host_addr = nullptr;
    ret = aclrtMallocHost(&host_addr, size);
    if (ret != ACL_ERROR_NONE || host_addr == nullptr) {
        LOG(ERROR) << "Failed to allocate host staging memory, ret:" << ret;
        (void)aclrtFree(devAddr);
        devAddr = nullptr;
        return ret == ACL_ERROR_NONE ? -1 : ret;
    }

    for (size_t i = 0; i < size; i += sizeof(uint32_t)) {
        *(uint32_t*)((char*)host_addr + i) = 0x12345678;
    }

    ret = aclrtMemcpy(devAddr, size, host_addr, size, ACL_MEMCPY_HOST_TO_DEVICE);
    if (ret != ACL_ERROR_NONE) {
        LOG(ERROR) << "Failed to copy data from host to device, ret: " << ret;
        (void)aclrtFreeHost(host_addr);
        (void)aclrtFree(devAddr);
        devAddr = nullptr;
        return ret;
    }

    ret = aclrtFreeHost(host_addr);
    if (ret != ACL_ERROR_NONE) {
        LOG(ERROR) << "Failed to aclrtFreeHost, ret: " << ret;
        (void)aclrtFree(devAddr);
        devAddr = nullptr;
        return ret;
    }
    return 0;
}

int allocateHostMem(void*& hostAddr, size_t size) {
    aclError ret = aclrtMallocHost(&hostAddr, size);
    if (ret != ACL_ERROR_NONE || hostAddr == nullptr) {
        LOG(ERROR) << "Failed to allocate host memory, ret:" << ret;
        return ret == ACL_ERROR_NONE ? -1 : ret;
    }
    std::memset(hostAddr, 0, size);
    return 0;
}

int waitForBatch(TransferEngine& engine, BatchID batch_id) {
    bool completed = false;
    TransferStatus status{};
    while (!completed) {
        const Status query = engine.getTransferStatus(batch_id, status);
        if (!query.ok()) {
            LOG(ERROR) << "getTransferStatus failed: " << query.ToString();
            return -1;
        }
        if (status.s == TransferStatusEnum::COMPLETED) {
            completed = true;
        } else if (status.s == TransferStatusEnum::FAILED) {
            LOG(ERROR) << "getTransferStatus FAILED";
            return -1;
        } else if (status.s == TransferStatusEnum::TIMEOUT) {
            LOG(ERROR) << "Data transfer timeout";
            return -1;
        }
    }
    return 0;
}

int initiator() {
    aclrtContext context = nullptr;
    aclError ret = aclrtCreateContext(&context, g_deviceLogicId);
    if (ret != ACL_ERROR_NONE) {
        LOG(ERROR) << "Failed to create context, ret: " << ret;
        return ret;
    }

    std::vector<std::string> endpoint_names;
    if (!selectEndpoints(endpoint_names)) return -1;
    auto engine = createEngine(endpoint_names);
    if (!engine) return -1;

    // Warm-up transmission
    void* tmp_devAddr = nullptr;
    ret = allocateDevMem(tmp_devAddr, FLAGS_block_size);
    if (ret) {
        LOG(ERROR) << "Failed to allocateDevMem, ret: " << ret;
        return ret;
    }
    LOG(INFO) << "tmp_devAddr_initiator: " << tmp_devAddr
              << ", len: " << FLAGS_block_size;
    const std::string location = "npu:" + std::to_string(g_deviceLogicId);
    if (registerLocalMemory(*engine, tmp_devAddr, FLAGS_block_size, location)) {
        return -1;
    }

    void* devAddr = nullptr;
    std::vector<void*> g_addr;
    for (uint32_t i = 0; i < FLAGS_block_iteration; i++) {
        const uint64_t block_size = FLAGS_block_size * (1ull << i);
        const size_t buffer_size = FLAGS_batch_size * block_size * 2;
        ret = allocateDevMem(devAddr, buffer_size);
        if (ret) {
            LOG(ERROR) << "Failed to allocateDevMem, ret: " << ret;
            return -1;
        }
        LOG(INFO) << "dev_addr_initiator: " << devAddr << " len:" << buffer_size;
        if (registerLocalMemory(*engine, devAddr, buffer_size, location)) {
            return -1;
        }
        g_addr.push_back(devAddr);
    }

    SegmentID segment_id = 0;
    Status status = engine->openSegment(segment_id, FLAGS_segment_id);
    if (!status.ok()) {
        LOG(ERROR) << "openSegment failed: " << status.ToString();
        return -1;
    }
    SegmentInfo segment_desc;
    status = engine->getSegmentInfo(segment_id, segment_desc);
    if (!status.ok() || segment_desc.type != SegmentInfo::Memory ||
        segment_desc.buffers.size() < FLAGS_block_iteration + 1) {
        LOG(ERROR) << "Unable to get all target buffers: " << status.ToString();
        return -1;
    }

    Request::OpCode opcode;
    if (FLAGS_operation == "read") {
        opcode = Request::READ;
    } else if (FLAGS_operation == "write") {
        opcode = Request::WRITE;
    } else {
        LOG(ERROR) << "Unsupported operation: must be 'read' or 'write'";
        return -1;
    }

    uint64_t remote_base = segment_desc.buffers[0].base;
    auto tmp_batch_id = engine->allocateBatch(1);
    std::vector<Request> tmp_requests;
    Request entry{};
    entry.opcode = opcode;
    entry.length = FLAGS_block_size;
    entry.source = static_cast<uint8_t*>(tmp_devAddr);
    entry.target_id = segment_id;
    entry.target_offset = remote_base;
    entry.transport_hint = NPU_URMA;
    tmp_requests.emplace_back(entry);

    status = engine->submitTransfer(tmp_batch_id, tmp_requests);
    if (!status.ok()) {
        LOG(ERROR) << "Warm-up submitTransfer failed: " << status.ToString();
        return -1;
    }
    if (waitForBatch(*engine, tmp_batch_id)) return -1;
    status = engine->freeBatch(tmp_batch_id);
    if (!status.ok()) {
        LOG(ERROR) << "freeBatch failed: " << status.ToString();
        return -1;
    }

    for (uint32_t i = 0; i < FLAGS_block_iteration; i++) {
        const uint64_t block_size = FLAGS_block_size * (1ull << i);
        struct timeval start_tv, stop_tv;
        gettimeofday(&start_tv, nullptr);
        remote_base = segment_desc.buffers[i + 1].base;
        auto batch_id = engine->allocateBatch(FLAGS_batch_size);
        std::vector<Request> requests;
        // Send every other block to ensure that all the sent memory is
        // non-contiguous
        for (int j = 0; j < FLAGS_batch_size; ++j) {
            Request request{};
            request.opcode = opcode;
            request.length = block_size;
            request.source = static_cast<uint8_t*>(g_addr[i]) + block_size * 2 * j;
            request.target_id = segment_id;
            request.target_offset = remote_base + block_size * 2 * j;
            request.transport_hint = NPU_URMA;
            requests.emplace_back(request);
        }
        status = engine->submitTransfer(batch_id, requests);
        if (!status.ok()) {
            LOG(ERROR) << "submitTransfer failed: " << status.ToString();
            return -1;
        }
        if (waitForBatch(*engine, batch_id)) return -1;
        gettimeofday(&stop_tv, nullptr);
        const uint64_t duration = (stop_tv.tv_sec - start_tv.tv_sec) * 1000000.0 +
                                  (stop_tv.tv_usec - start_tv.tv_usec);

        std::cout << "Test completed: duration " << duration
                  << "us, block size " << block_size / 1024 << "KB, total size "
                  << FLAGS_batch_size * block_size / 1024 << "KB , throughput "
                  << calculateRate(FLAGS_batch_size * block_size, duration)
                  << std::endl;
        LOG(INFO) << "NPU URMA perf cleanup stage=free_batch phase=begin "
                  << "batch_id=" << batch_id;
        status = engine->freeBatch(batch_id);
        LOG(INFO) << "NPU URMA perf cleanup stage=free_batch phase=end "
                  << "batch_id=" << batch_id << " status=" << status.ToString();
        if (!status.ok()) {
            LOG(ERROR) << "freeBatch failed: " << status.ToString();
            return -1;
        }
    }

    // Normal completion unregisters buffers before releasing their ACL memory.
    LOG(INFO) << "NPU URMA perf cleanup stage=unregister_local_memory "
              << "phase=begin buffer=warmup address=" << tmp_devAddr
              << " size=" << FLAGS_block_size;
    status = engine->unregisterLocalMemory(tmp_devAddr, FLAGS_block_size);
    LOG(INFO) << "NPU URMA perf cleanup stage=unregister_local_memory "
              << "phase=end buffer=warmup status=" << status.ToString();
    for (uint32_t i = 0; i < FLAGS_block_iteration; i++) {
        const uint64_t block_size = FLAGS_block_size * (1ull << i);
        const size_t buffer_size = FLAGS_batch_size * block_size * 2;
        LOG(INFO) << "NPU URMA perf cleanup stage=unregister_local_memory "
                  << "phase=begin iteration=" << i << " address=" << g_addr[i]
                  << " size=" << buffer_size;
        status = engine->unregisterLocalMemory(g_addr[i], buffer_size);
        LOG(INFO) << "NPU URMA perf cleanup stage=unregister_local_memory "
                  << "phase=end iteration=" << i
                  << " status=" << status.ToString();
    }
    LOG(INFO) << "NPU URMA perf cleanup stage=engine_reset phase=begin";
    engine.reset();
    LOG(INFO) << "NPU URMA perf cleanup stage=engine_reset phase=end";
    LOG(INFO) << "NPU URMA perf cleanup stage=aclrt_free phase=begin "
              << "buffer=warmup address=" << tmp_devAddr;
    ret = aclrtFree(tmp_devAddr);
    LOG(INFO) << "NPU URMA perf cleanup stage=aclrt_free phase=end "
              << "buffer=warmup ret=" << ret;
    for (size_t i = 0; i < g_addr.size(); ++i) {
        LOG(INFO) << "NPU URMA perf cleanup stage=aclrt_free phase=begin "
                  << "iteration=" << i << " address=" << g_addr[i];
        ret = aclrtFree(g_addr[i]);
        LOG(INFO) << "NPU URMA perf cleanup stage=aclrt_free phase=end "
                  << "iteration=" << i << " ret=" << ret;
    }
    LOG(INFO) << "NPU URMA perf cleanup phase=complete";
    return 0;
}

int target() {
    aclrtContext context = nullptr;
    aclError ret = aclrtCreateContext(&context, g_deviceLogicId);
    if (ret != ACL_ERROR_NONE) {
        LOG(ERROR) << "Failed to create context, ret: " << ret;
        return ret;
    }

    std::vector<std::string> endpoint_names;
    if (!selectEndpoints(endpoint_names)) return -1;
    auto engine = createEngine(endpoint_names);
    if (!engine) return -1;

    const std::string target_location =
        FLAGS_target_host_mem ? "cpu:0" : "npu:" + std::to_string(g_deviceLogicId);
    auto allocateTargetMem = [](void*& addr, size_t size) {
        return FLAGS_target_host_mem ? allocateHostMem(addr, size)
                                     : allocateDevMem(addr, size);
    };

    // Warm-up transmission
    void* tmp_devAddr = nullptr;
    ret = allocateTargetMem(tmp_devAddr, FLAGS_block_size);
    if (ret) {
        LOG(ERROR) << "Failed to allocate target memory, ret: " << ret;
        return ret;
    }
    LOG(INFO) << "tmp_devAddr_target: " << tmp_devAddr
              << ", len: " << FLAGS_block_size
              << ", location: " << target_location;
    if (registerLocalMemory(*engine, tmp_devAddr, FLAGS_block_size,
                            target_location)) {
        return -1;
    }

    void* devAddr = nullptr;
    std::vector<void*> g_addr;
    for (uint32_t i = 0; i < FLAGS_block_iteration; i++) {
        const uint64_t block_size = FLAGS_block_size * (1ull << i);
        const size_t buffer_size = FLAGS_batch_size * block_size * 2;
        ret = allocateTargetMem(devAddr, buffer_size);
        if (ret) {
            LOG(ERROR) << "Failed to allocate target memory, ret: " << ret;
            return ret;
        }
        LOG(INFO) << "devAddr_target: " << devAddr << ", len: " << buffer_size
                  << ", location: " << target_location;
        if (registerLocalMemory(*engine, devAddr, buffer_size, target_location)) {
            return -1;
        }
        g_addr.push_back(devAddr);
    }

    std::cout << "Target ready: segment=" << engine->getSegmentName()
              << ", location=" << target_location << std::endl;
    while (target_running) sleep(1);

    (void)engine->unregisterLocalMemory(tmp_devAddr, FLAGS_block_size);
    for (uint32_t i = 0; i < FLAGS_block_iteration; i++) {
        const uint64_t block_size = FLAGS_block_size * (1ull << i);
        (void)engine->unregisterLocalMemory(g_addr[i],
                                            FLAGS_batch_size * block_size * 2);
    }
    engine.reset();
    if (FLAGS_target_host_mem) {
        (void)aclrtFreeHost(tmp_devAddr);
        for (void* address : g_addr) (void)aclrtFreeHost(address);
    } else {
        (void)aclrtFree(tmp_devAddr);
        for (void* address : g_addr) (void)aclrtFree(address);
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    gflags::ParseCommandLineFlags(&argc, &argv, false);
    g_deviceLogicId = FLAGS_device_logicid;
    if (FLAGS_metadata_server != "P2PHANDSHAKE" || FLAGS_batch_size <= 0 ||
        FLAGS_block_size == 0 || FLAGS_block_iteration == 0 ||
        FLAGS_slice_size == 0 || FLAGS_drain_batch == 0 ||
        FLAGS_worker_count == 0 || FLAGS_channel_per_endpoint == 0 ||
        FLAGS_worker_count > FLAGS_channel_per_endpoint) {
        LOG(ERROR) << "Invalid metadata_server, batch_size, block_size, "
                      "block_iteration, slice_size, drain_batch, worker_count "
                      "or channel_per_endpoint";
        exitAfterFlush(-1);
    }

    aclError ret = aclInit(nullptr);
    if (ret != ACL_ERROR_NONE) {
        LOG(ERROR) << "Failed to initialize ACL";
        exitAfterFlush(ret);
    }
    ret = aclrtSetDevice(g_deviceLogicId);
    if (ret != ACL_ERROR_NONE) {
        LOG(ERROR) << "Failed to set device ACL";
        exitAfterFlush(ret);
    }

    int result = 0;
    if (FLAGS_mode == "initiator") {
        result = initiator();
    } else if (FLAGS_mode == "target") {
        signal(SIGINT, handleSignal);
        signal(SIGTERM, handleSignal);
        result = target();
    } else {
        LOG(ERROR) << "Unsupported mode: must be 'initiator' or 'target'";
        result = -1;
    }
    exitAfterFlush(result);
}
