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

#include "aicpu_launcher.h"

#include <dlfcn.h>
#include <glog/logging.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "aicpu_params.h"

namespace mooncake::tent::npu_urma {
namespace {

constexpr const char* kKernelJsonName = "tent_npu_urma_aicpu_kernel.json";
// ACL_ERROR_RT_CONTEXT_NULL: the calling thread has no current ACL context.
constexpr int32_t kAclContextNull = 107002;

Status aclError(const char* what, int32_t rc) {
    return Status::InternalError(std::string(what) + " failed, rc=" +
                                 std::to_string(rc) + LOC_MARK);
}

std::string directoryOf(const std::string& path) {
    const size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

std::string moduleDirectory() {
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(&moduleDirectory), &info) == 0 ||
        info.dli_fname == nullptr) {
        return {};
    }
    return directoryOf(info.dli_fname);
}

Status kernelJsonPath(std::string& path) {
    std::vector<std::string> candidates;
    const char* cann_root = std::getenv("ASCEND_HOME_PATH");
    if (cann_root != nullptr && cann_root[0] != '\0') {
        candidates.push_back(std::string(cann_root) +
                             "/opp/built-in/op_impl/aicpu/config/" +
                             kKernelJsonName);
    }
    const std::string module_dir = moduleDirectory();
    if (!module_dir.empty()) {
        candidates.push_back(module_dir + "/npu_urma/" + kKernelJsonName);
        candidates.push_back(module_dir + "/../lib/npu_urma/" +
                             kKernelJsonName);
    }
#ifdef TENT_NPU_URMA_AICPU_BUILD_JSON
    candidates.push_back(TENT_NPU_URMA_AICPU_BUILD_JSON);
#endif
    for (const auto& candidate : candidates) {
        if (::access(candidate.c_str(), R_OK) == 0) {
            path = candidate;
            return Status::OK();
        }
    }
    return Status::InternalError(
        "NPU URMA AICPU kernel JSON is not installed in the CANN opp config "
        "directory or the build tree" LOC_MARK);
}

class ContextGuard {
   public:
    explicit ContextGuard(aclrtContext context) : context_(context) {
        int32_t rc = aclrtGetCurrentContext(&previous_);
        if (rc == kAclContextNull) {
            // A fresh worker/background thread has no current context yet.
            // There is nothing to restore afterwards; bind ours below.
            previous_ = nullptr;
            rc = ACL_SUCCESS;
        }
        if (rc != ACL_SUCCESS) {
            rc_ = rc;
            return;
        }
        if (context_ != nullptr && context_ != previous_) {
            rc_ = aclrtSetCurrentContext(context_);
        }
    }

    ~ContextGuard() {
        if (previous_ != nullptr && previous_ != context_) {
            (void)aclrtSetCurrentContext(previous_);
        }
    }

    [[nodiscard]] bool ok() const noexcept { return rc_ == ACL_SUCCESS; }
    [[nodiscard]] int32_t rc() const noexcept { return rc_; }

   private:
    aclrtContext context_{nullptr};
    aclrtContext previous_{nullptr};
    int32_t rc_{ACL_SUCCESS};
};

std::mutex g_native_kernel_mutex;

}  // namespace

struct AicpuRequest {
    AicpuRequest(int32_t device, aclrtContext acl_context,
                 aclrtStream acl_stream)
        : user_dev_id(device), context(acl_context), stream(acl_stream) {}

    ~AicpuRequest() {
        if (user_dev_id >= 0) {
            const int32_t rc = aclrtSetDevice(user_dev_id);
            if (rc != ACL_SUCCESS) {
                LOG(ERROR) << "aclrtSetDevice(AICPU request cleanup) failed, rc="
                           << rc << " device=" << user_dev_id;
            }
        }
        ContextGuard guard(context);
        if (!guard.ok()) {
            LOG(ERROR) << "aclrtSetCurrentContext(AICPU request cleanup) "
                          "failed, rc="
                       << guard.rc() << " device=" << user_dev_id;
        }
        if (descs != nullptr) {
            const int32_t rc = aclrtFree(descs);
            if (rc != ACL_SUCCESS) {
                LOG(ERROR) << "aclrtFree(AICPU descriptors) failed, rc=" << rc;
            }
        }
        if (result != nullptr) {
            const int32_t rc = aclrtFree(result);
            if (rc != ACL_SUCCESS) {
                LOG(ERROR) << "aclrtFree(AICPU result) failed, rc=" << rc;
            }
        }
        if (host_result != nullptr) {
            const int32_t rc = aclrtFreeHost(host_result);
            if (rc != ACL_SUCCESS) {
                LOG(ERROR) << "aclrtFreeHost(AICPU result) failed, rc=" << rc;
            }
        }
        if (host_flag != nullptr) {
            const int32_t rc = aclrtFreeHost(host_flag);
            if (rc != ACL_SUCCESS) {
                LOG(ERROR) << "aclrtFreeHost(AICPU flag) failed, rc=" << rc;
            }
        }
        if (host_descs != nullptr) {
            const int32_t rc = aclrtFreeHost(host_descs);
            if (rc != ACL_SUCCESS) {
                LOG(ERROR) << "aclrtFreeHost(AICPU descriptors) failed, rc="
                           << rc;
            }
        }
    }

    AicpuBatchResult* hostResult() const noexcept {
        return static_cast<AicpuBatchResult*>(host_result);
    }

    volatile uint64_t* hostFlag() const noexcept {
        return static_cast<volatile uint64_t*>(host_flag);
    }

    const int32_t user_dev_id;
    // Non-owning; the launcher coordinates their lifetime with request cleanup.
    const aclrtContext context;
    aclrtStream stream;
    // Owning ACL allocation pairs, released by this request's destructor.
    void* descs{nullptr};
    void* result{nullptr};
    void* host_result{nullptr};
    void* host_flag{nullptr};
    void* host_descs{nullptr};
    std::vector<uint64_t> tokens;
    // Valid once the stream is synchronized, either by its async D2H or by
    // the forced-poll synchronous fallback.
    bool result_available_after_sync{false};
};

struct AicpuKernel {
    AicpuKernel(int32_t device, aclrtContext acl_context, std::string path)
        : user_dev_id(device), context(acl_context), json_path(std::move(path)) {}

    ~AicpuKernel() {
        if (binary == nullptr) return;
        // Teardown validation: leave the CPU_KERNEL_MODE binary to CANN's
        // process-exit cleanup instead of explicitly unloading it here.
        LOG(INFO) << "NPU URMA AICPU kernel binary explicit unload skipped: "
                  << "device=" << user_dev_id << " json=" << json_path;
        binary = nullptr;
    }

    const int32_t user_dev_id;
    const aclrtContext context;
    const std::string json_path;
    std::mutex mutex;
    bool attempted{false};
    Status status{Status::OK()};
    aclrtBinHandle binary{nullptr};
    aclrtFuncHandle post{nullptr};
    aclrtFuncHandle fence{nullptr};
};

namespace {

struct AicpuKernelKey {
    int32_t user_dev_id;
    aclrtContext context;
    std::string json_path;

    bool operator<(const AicpuKernelKey& other) const {
        if (user_dev_id != other.user_dev_id) {
            return user_dev_id < other.user_dev_id;
        }
        if (context != other.context) {
            return std::less<aclrtContext>{}(context, other.context);
        }
        return json_path < other.json_path;
    }
};

std::mutex g_kernel_registry_mutex;
std::map<AicpuKernelKey, std::weak_ptr<AicpuKernel>> g_kernel_registry;

Status loadAicpuKernel(AicpuKernel& kernel) {
    // Loading and registering functions may touch CANN's process-wide binary
    // table. Keep these calls out of worker concurrency even for distinct
    // devices; the table's thread safety is not part of this code's contract.
    std::lock_guard<std::mutex> native_lock(g_native_kernel_mutex);
    int32_t rc = aclrtSetDevice(kernel.user_dev_id);
    if (rc != ACL_SUCCESS) return aclError("aclrtSetDevice", rc);
    ContextGuard guard(kernel.context);
    if (!guard.ok()) return aclError("aclrtSetCurrentContext", guard.rc());

    aclrtBinaryLoadOptions options{};
    aclrtBinaryLoadOption option{};
    option.type = ACL_RT_BINARY_LOAD_OPT_CPU_KERNEL_MODE;
    option.value.cpuKernelMode = 0;
    options.numOpt = 1;
    options.options = &option;
    rc = aclrtBinaryLoadFromFile(kernel.json_path.c_str(), &options,
                                 &kernel.binary);
    if (rc != ACL_SUCCESS) return aclError("aclrtBinaryLoadFromFile", rc);
    if ((rc = aclrtBinaryGetFunction(kernel.binary, "TentNpuUrmaAicpuPost",
                                     &kernel.post)) != ACL_SUCCESS ||
        (rc = aclrtBinaryGetFunction(kernel.binary, "TentNpuUrmaAicpuFence",
                                     &kernel.fence)) != ACL_SUCCESS) {
        return aclError("aclrtBinaryGetFunction", rc);
    }
    LOG(INFO) << "NPU URMA AICPU kernel binary loaded: device="
              << kernel.user_dev_id << " json=" << kernel.json_path;
    return Status::OK();
}

Status acquireAicpuKernel(int32_t user_dev_id, aclrtContext context,
                          const std::string& json_path,
                          std::shared_ptr<AicpuKernel>& output) {
    const AicpuKernelKey key{user_dev_id, context, json_path};
    std::shared_ptr<AicpuKernel> kernel;
    {
        std::lock_guard<std::mutex> lock(g_kernel_registry_mutex);
        auto& slot = g_kernel_registry[key];
        kernel = slot.lock();
        if (!kernel) {
            kernel = std::make_shared<AicpuKernel>(user_dev_id, context,
                                                   json_path);
            slot = kernel;
        }
    }

    // Only one caller attempts the load for this device/JSON incarnation.
    // A failed incarnation expires when its callers leave, so a later channel
    // can retry with a fresh record instead of caching the error forever.
    std::lock_guard<std::mutex> lock(kernel->mutex);
    if (!kernel->attempted) {
        kernel->attempted = true;
        kernel->status = loadAicpuKernel(*kernel);
    }
    if (!kernel->status.ok()) return kernel->status;
    output = std::move(kernel);
    return Status::OK();
}

}  // namespace

AicpuLauncher::AicpuLauncher() = default;

AicpuLauncher::~AicpuLauncher() { shutdown(); }

Status AicpuLauncher::initialize(int32_t user_dev_id,
                                 aclrtContext shared_context) {
    if (initialized_) return Status::OK();
    if (user_dev_id < 0) {
        return Status::InvalidArgument(
            "AICPU launcher needs a valid user device id" LOC_MARK);
    }
    user_dev_id_ = user_dev_id;
    int32_t rc = aclrtSetDevice(user_dev_id);
    if (rc != ACL_SUCCESS) return aclError("aclrtSetDevice", rc);
    if (shared_context != nullptr) {
        context_ = shared_context;
        owns_context_ = false;
    } else {
        rc = aclrtCreateContext(&context_, user_dev_id);
        if (rc != ACL_SUCCESS) return aclError("aclrtCreateContext", rc);
        owns_context_ = true;
    }

    ContextGuard guard(context_);
    if (!guard.ok()) {
        const Status status = aclError("aclrtSetCurrentContext", guard.rc());
        shutdown();
        return status;
    }
    if ((rc = aclrtCreateStream(&stream_)) != ACL_SUCCESS) {
        const Status status = aclError("aclrtCreateStream", rc);
        shutdown();
        return status;
    }
    if ((rc = aclrtSetStreamFailureMode(stream_, ACL_STOP_ON_FAILURE)) !=
        ACL_SUCCESS) {
        const Status status = aclError("aclrtSetStreamFailureMode", rc);
        shutdown();
        return status;
    }
    if ((rc = aclrtMalloc(&status_, sizeof(int32_t),
                          ACL_MEM_MALLOC_NORMAL_ONLY)) != ACL_SUCCESS) {
        const Status status = aclError("aclrtMalloc(AICPU status)", rc);
        shutdown();
        return status;
    }
    if ((rc = aclrtMalloc(&device_one_, sizeof(uint64_t),
                          ACL_MEM_MALLOC_NORMAL_ONLY)) != ACL_SUCCESS) {
        const Status status = aclError("aclrtMalloc(AICPU device one)", rc);
        shutdown();
        return status;
    }
    constexpr uint64_t kOne = 1;
    if ((rc = aclrtMemcpy(device_one_, sizeof(kOne), &kOne, sizeof(kOne),
                          ACL_MEMCPY_HOST_TO_DEVICE)) != ACL_SUCCESS) {
        const Status status = aclError("aclrtMemcpy(AICPU device one)", rc);
        shutdown();
        return status;
    }

    std::string json_path;
    Status status = kernelJsonPath(json_path);
    if (!status.ok()) {
        shutdown();
        return status;
    }
    status = acquireAicpuKernel(user_dev_id_, context_, json_path, kernel_);
    if (!status.ok()) {
        shutdown();
        return status;
    }
    initialized_ = true;
    LOG(INFO) << "NPU URMA AICPU launcher initialized: device=" << user_dev_id
              << " json=" << json_path;
    return Status::OK();
}

aclrtFuncHandle AicpuLauncher::function(AicpuOperation operation) const noexcept {
    if (!kernel_) return nullptr;
    switch (operation) {
        case AicpuOperation::kFence:
            return kernel_->fence;
        default:
            return nullptr;
    }
}

Status AicpuLauncher::execute(AicpuOperation operation, uint64_t thread,
                              uint64_t channel, int32_t& native_rc) {
    native_rc = -1;
    if (operation != AicpuOperation::kFence) {
        return Status::InvalidArgument(
            "AICPU control execute only supports fence" LOC_MARK);
    }
    if (!initialized_ || stream_ == nullptr || status_ == nullptr) {
        return Status::InternalError(
            "AICPU launcher is not initialized" LOC_MARK);
    }
    const aclrtFuncHandle func = function(operation);
    if (func == nullptr) {
        return Status::InternalError("missing AICPU fence function" LOC_MARK);
    }

    int32_t rc = aclrtSetDevice(user_dev_id_);
    if (rc != ACL_SUCCESS) return aclError("aclrtSetDevice", rc);
    ContextGuard guard(context_);
    if (!guard.ok()) return aclError("aclrtSetCurrentContext", guard.rc());

    rc = aclrtMemset(status_, sizeof(native_rc), 0xFF, sizeof(native_rc));
    if (rc != ACL_SUCCESS) return aclError("aclrtMemset(AICPU status)", rc);
    AicpuParams param{};
    param.thread = thread;
    param.channel = channel;
    param.status_addr = reinterpret_cast<uint64_t>(status_);
    Status status = launch(func, &param, sizeof(param));
    if (!status.ok()) return status;
    rc = aclrtSynchronizeStream(stream_);
    if (rc != ACL_SUCCESS) return aclError("aclrtSynchronizeStream", rc);
    rc = aclrtMemcpy(&native_rc, sizeof(native_rc), status_, sizeof(native_rc),
                     ACL_MEMCPY_DEVICE_TO_HOST);
    if (rc != ACL_SUCCESS) return aclError("aclrtMemcpy(AICPU status)", rc);
    if (native_rc == -1) {
        return Status::InternalError(
            "AICPU kernel did not publish an hcomm result" LOC_MARK);
    }
    if (native_rc == 0 && !pending_.empty()) {
        // The next poll drains every request accepted before this fence. Keep
        // new posts behind it until that forced drain has finished.
        force_complete_ = true;
    }
    return Status::OK();
}

Status AicpuLauncher::executeBatch(
    uint64_t thread, uint64_t channel,
    const std::vector<HcommBatchTransferDesc>& descs,
    const std::vector<uint64_t>& tokens, size_t& posted) {
    posted = 0;
    if (descs.empty()) {
        return Status::InvalidArgument("AICPU post batch is empty" LOC_MARK);
    }
    if (descs.size() != tokens.size()) {
        return Status::InvalidArgument(
            "AICPU descriptor and token counts differ" LOC_MARK);
    }
    // Validate the entire input before accepting any chunk, so malformed input
    // cannot leave a partially posted prefix behind.
    for (size_t i = 0; i < descs.size(); ++i) {
        const auto& desc = descs[i];
        uint64_t len = 0;
        void* dst = nullptr;
        const void* src = nullptr;
        if (desc.transType == HCOMM_TRANSFER_TYPE_WRITE) {
            len = desc.transferInfo.write.len;
            dst = desc.transferInfo.write.dst;
            src = desc.transferInfo.write.src;
        } else if (desc.transType == HCOMM_TRANSFER_TYPE_READ) {
            len = desc.transferInfo.read.len;
            dst = desc.transferInfo.read.dst;
            src = desc.transferInfo.read.src;
        } else {
            return Status::InvalidArgument(
                "AICPU post batch only supports read or write" LOC_MARK);
        }
        if (tokens[i] == 0 || len == 0 || dst == nullptr || src == nullptr) {
            return Status::InvalidArgument(
                "AICPU descriptor needs a non-zero token, length and addresses" LOC_MARK);
        }
    }
    if (force_complete_) {
        return Status::InternalError(
            "AICPU fenced requests must be polled before new posts" LOC_MARK);
    }
    if (!initialized_ || stream_ == nullptr || device_one_ == nullptr) {
        return Status::InternalError(
            "AICPU launcher is not initialized" LOC_MARK);
    }
    if (!kernel_ || kernel_->post == nullptr) {
        return Status::InternalError("missing AICPU post function" LOC_MARK);
    }

    // A launcher created on one thread can be executed on another. Bind the
    // device before switching contexts; all async operations below use stream_.
    int32_t rc = aclrtSetDevice(user_dev_id_);
    if (rc != ACL_SUCCESS) return aclError("aclrtSetDevice", rc);
    ContextGuard guard(context_);
    if (!guard.ok()) return aclError("aclrtSetCurrentContext", guard.rc());

    // Once async work may exist, an unaccepted request still needs the stream
    // to reach its flag before its buffers can be freed. It carries no tokens,
    // so the current chunk is not reported as posted or completed.
    auto retain_unlaunched = [this](std::unique_ptr<AicpuRequest> request) {
        request->tokens.clear();
        AicpuRequest* cleanup = request.get();
        pending_.push_back(std::move(request));
        const int32_t flag_rc = aclrtMemcpyAsync(
            cleanup->host_flag, sizeof(uint64_t), device_one_, sizeof(uint64_t),
            ACL_MEMCPY_DEVICE_TO_HOST, stream_);
        if (flag_rc != ACL_SUCCESS) {
            // Keep the request for Fence/shutdown if even the marker cannot be
            // enqueued; its buffers must not be released while work may exist.
            LOG(ERROR) << "aclrtMemcpyAsync(AICPU cleanup flag) failed, rc="
                       << flag_rc << " device=" << user_dev_id_;
        }
    };

    while (posted < descs.size()) {
        const size_t count = std::min<size_t>(
            descs.size() - posted, kAicpuMaxDescriptorsPerLaunch);
        const size_t bytes = count * sizeof(HcommBatchTransferDesc);
        std::unique_ptr<AicpuRequest> request;
        if (free_requests_.empty()) {
            request = std::make_unique<AicpuRequest>(user_dev_id_, context_,
                                                     stream_);
            constexpr size_t kMaxDescBytes =
                kAicpuMaxDescriptorsPerLaunch * sizeof(HcommBatchTransferDesc);
            if ((rc = aclrtMalloc(&request->descs, kMaxDescBytes,
                                  ACL_MEM_MALLOC_NORMAL_ONLY)) != ACL_SUCCESS) {
                return aclError("aclrtMalloc(AICPU descriptors)", rc);
            }
            if ((rc = aclrtMalloc(&request->result, sizeof(AicpuBatchResult),
                                  ACL_MEM_MALLOC_NORMAL_ONLY)) != ACL_SUCCESS) {
                return aclError("aclrtMalloc(AICPU batch result)", rc);
            }
            if ((rc = aclrtMallocHost(&request->host_result,
                                      sizeof(AicpuBatchResult))) !=
                ACL_SUCCESS) {
                return aclError("aclrtMallocHost(AICPU batch result)", rc);
            }
            if ((rc = aclrtMallocHost(&request->host_flag, sizeof(uint64_t))) !=
                ACL_SUCCESS) {
                return aclError("aclrtMallocHost(AICPU host flag)", rc);
            }
            if ((rc = aclrtMallocHost(&request->host_descs, kMaxDescBytes)) !=
                ACL_SUCCESS) {
                return aclError("aclrtMallocHost(AICPU descriptors)", rc);
            }
        } else {
            request = std::move(free_requests_.back());
            free_requests_.pop_back();
        }
        request->tokens.assign(tokens.begin() + posted,
                               tokens.begin() + posted + count);
        request->result_available_after_sync = false;
        *request->hostResult() = AicpuBatchResult{-1, 0};
        *request->hostFlag() = 0;

        rc = aclrtMemsetAsync(request->result, sizeof(AicpuBatchResult), 0xFF,
                              sizeof(AicpuBatchResult), stream_);
        if (rc != ACL_SUCCESS) {
            retain_unlaunched(std::move(request));
            return aclError("aclrtMemsetAsync(AICPU batch result)", rc);
        }
        // The pinned staging buffer stays owned by the pending request until
        // the stream reaches its completion flag.
        std::memcpy(request->host_descs, descs.data() + posted, bytes);
        rc = aclrtMemcpyAsync(request->descs, bytes, request->host_descs, bytes,
                              ACL_MEMCPY_HOST_TO_DEVICE, stream_);
        if (rc != ACL_SUCCESS) {
            retain_unlaunched(std::move(request));
            return aclError("aclrtMemcpyAsync(AICPU descriptors)", rc);
        }

        AicpuBatchParams param{};
        param.thread = thread;
        param.channel = channel;
        param.status_addr = reinterpret_cast<uint64_t>(request->result);
        param.desc_addr = reinterpret_cast<uint64_t>(request->descs);
        param.count = static_cast<uint32_t>(count);
        Status status = launch(kernel_->post, &param, sizeof(param));
        if (!status.ok()) {
            retain_unlaunched(std::move(request));
            return status;
        }

        // Acceptance is defined by a successful launch. Publish the request
        // and its posted prefix before any later step can fail.
        // Non-owning observation; pending_ takes ownership on the next line.
        AicpuRequest* accepted = request.get();
        pending_.push_back(std::move(request));
        posted += count;

        rc = aclrtMemcpyAsync(accepted->host_result, sizeof(AicpuBatchResult),
                              accepted->result, sizeof(AicpuBatchResult),
                              ACL_MEMCPY_DEVICE_TO_HOST, stream_);
        if (rc != ACL_SUCCESS) {
            return aclError("aclrtMemcpyAsync(AICPU batch result)", rc);
        }
        accepted->result_available_after_sync = true;
        rc = aclrtMemcpyAsync(accepted->host_flag, sizeof(uint64_t), device_one_,
                              sizeof(uint64_t), ACL_MEMCPY_DEVICE_TO_HOST,
                              stream_);
        if (rc != ACL_SUCCESS) {
            return aclError("aclrtMemcpyAsync(AICPU host flag)", rc);
        }
    }
    return Status::OK();
}

Status AicpuLauncher::poll(std::vector<Completed>& completed) {
    if (!initialized_) {
        return Status::InternalError(
            "AICPU launcher is not initialized" LOC_MARK);
    }
    if (pending_.empty()) {
        force_complete_ = false;
        return Status::OK();
    }

    const bool force = force_complete_;
    const bool needs_result_copy =
        force && std::any_of(pending_.begin(), pending_.end(),
                             [](const auto& request) {
                                 return !request->tokens.empty() &&
                                        !request->result_available_after_sync;
                             });
    if (needs_result_copy) {
        // Normal polling only reads pinned host memory. Bind ACL solely for the
        // forced fallback after a fence synchronized the stream.
        int32_t rc = aclrtSetDevice(user_dev_id_);
        if (rc != ACL_SUCCESS) return aclError("aclrtSetDevice", rc);
        ContextGuard guard(context_);
        if (!guard.ok()) return aclError("aclrtSetCurrentContext", guard.rc());
        for (auto& request : pending_) {
            if (request->tokens.empty() ||
                request->result_available_after_sync) {
                continue;
            }
            rc = aclrtMemcpy(request->host_result, sizeof(AicpuBatchResult),
                             request->result, sizeof(AicpuBatchResult),
                             ACL_MEMCPY_DEVICE_TO_HOST);
            if (rc != ACL_SUCCESS) {
                return aclError("aclrtMemcpy(AICPU batch result)", rc);
            }
            request->result_available_after_sync = true;
        }
    }

    while (!pending_.empty()) {
        auto& request = pending_.front();
        if (!force && *request->hostFlag() != 1) {
            // Later requests stay queued even if their flags land early: the
            // channel completion contract is submission ordered.
            break;
        }
        const int32_t native_rc = request->hostResult()->native_rc;
        for (const uint64_t token : request->tokens) {
            completed.push_back(Completed{token, native_rc});
        }
        request->tokens.clear();
        request->result_available_after_sync = false;
        free_requests_.push_back(std::move(request));
        pending_.pop_front();
    }
    if (force) force_complete_ = false;
    return Status::OK();
}

Status AicpuLauncher::launch(aclrtFuncHandle func, void* param,
                             size_t param_size) {
    if (!initialized_) {
        return Status::InternalError(
            "AICPU launcher is not initialized" LOC_MARK);
    }
    if (func == nullptr || param == nullptr || param_size == 0 ||
        stream_ == nullptr) {
        return Status::InvalidArgument("invalid AICPU launch arguments" LOC_MARK);
    }
    int32_t rc = ACL_SUCCESS;
    aclrtArgsHandle args = nullptr;
    if ((rc = aclrtKernelArgsInit(func, &args)) != ACL_SUCCESS) {
        return aclError("aclrtKernelArgsInit", rc);
    }
    aclrtParamHandle param_handle = nullptr;
    rc = aclrtKernelArgsAppend(args, param, param_size, &param_handle);
    if (rc != ACL_SUCCESS) return aclError("aclrtKernelArgsAppend", rc);
    if ((rc = aclrtKernelArgsFinalize(args)) != ACL_SUCCESS) {
        return aclError("aclrtKernelArgsFinalize", rc);
    }
    if ((rc = aclrtLaunchKernelWithConfig(func, 1, stream_, nullptr, args,
                                          nullptr)) != ACL_SUCCESS) {
        return aclError("aclrtLaunchKernelWithConfig", rc);
    }
    return Status::OK();
}

void AicpuLauncher::shutdown() noexcept {
    if (context_ != nullptr) {
        if (user_dev_id_ >= 0) {
            (void)aclrtSetDevice(user_dev_id_);
        }
        ContextGuard guard(context_);
        if (stream_ != nullptr) {
            const int32_t rc = aclrtSynchronizeStream(stream_);
            if (rc != ACL_SUCCESS) {
                LOG(ERROR) << "aclrtSynchronizeStream(AICPU shutdown) failed, "
                              "rc="
                           << rc << " device=" << user_dev_id_;
                // If destruction cannot be retried, keep the native resources
                // alive instead of letting in-flight DMA access freed memory.
                for (auto& request : pending_) (void)request.release();
                pending_.clear();
                for (auto& request : free_requests_) (void)request.release();
                free_requests_.clear();
                stream_ = nullptr;
                status_ = nullptr;
                device_one_ = nullptr;
                kernel_.reset();
                context_ = nullptr;
                owns_context_ = false;
                initialized_ = false;
                return;
            }
            // Tear the stream down before unloading the binary: the stream
            // still references the kernel functions it dispatched.
            (void)aclrtDestroyStream(stream_);
            stream_ = nullptr;
        }
        pending_.clear();
        free_requests_.clear();
        force_complete_ = false;
        if (status_ != nullptr) {
            (void)aclrtFree(status_);
            status_ = nullptr;
        }
        if (device_one_ != nullptr) {
            (void)aclrtFree(device_one_);
            device_one_ = nullptr;
        }
        // Release the last shared binary reference only after this channel's
        // stream, requests and control buffers are gone.
        kernel_.reset();
    }
    initialized_ = false;
    if (context_ != nullptr) {
        if (owns_context_) {
            (void)aclrtDestroyContext(context_);
        }
        context_ = nullptr;
        owns_context_ = false;
    }
}

}  // namespace mooncake::tent::npu_urma
