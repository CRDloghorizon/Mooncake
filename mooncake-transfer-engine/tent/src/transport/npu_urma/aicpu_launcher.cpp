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
#include <functional>
#include <limits>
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
    aclrtFuncHandle drain{nullptr};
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
        (rc = aclrtBinaryGetFunction(kernel.binary, "TentNpuUrmaAicpuDrain",
                                     &kernel.drain)) != ACL_SUCCESS ||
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
    if ((rc = aclrtMalloc(&status_, sizeof(AicpuBatchResult),
                          ACL_MEM_MALLOC_NORMAL_ONLY)) != ACL_SUCCESS) {
        const Status status = aclError("aclrtMalloc(AICPU status)", rc);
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
        case AicpuOperation::kDrain:
            return kernel_->drain;
        case AicpuOperation::kFence:
            return kernel_->fence;
        default:
            return nullptr;
    }
}

Status AicpuLauncher::execute(AicpuOperation operation, uint64_t thread,
                              uint64_t channel, int32_t& native_rc) {
    native_rc = -1;
    if (operation != AicpuOperation::kDrain &&
        operation != AicpuOperation::kFence) {
        return Status::InvalidArgument(
            "AICPU control execute only supports drain or fence" LOC_MARK);
    }
    const aclrtFuncHandle func = function(operation);
    if (func == nullptr) {
        return Status::InternalError("missing AICPU kernel function" LOC_MARK);
    }
    AicpuParams param{};
    param.thread = thread;
    param.channel = channel;
    param.status_addr = reinterpret_cast<uint64_t>(status_);
    Status status = launch(func, &param, sizeof(param), &native_rc,
                           sizeof(native_rc));
    if (!status.ok()) return status;
    if (native_rc == -1) {
        return Status::InternalError(
            "AICPU kernel did not publish an hcomm result" LOC_MARK);
    }
    return Status::OK();
}

Status AicpuLauncher::executeBatch(uint64_t thread, uint64_t channel,
                                   const std::vector<AicpuXferParams>& xfers,
                                   size_t& posted, int32_t& native_rc) {
    posted = 0;
    native_rc = -1;
    if (xfers.empty()) {
        return Status::InvalidArgument("AICPU post batch is empty" LOC_MARK);
    }
    if (!kernel_ || kernel_->post == nullptr) {
        return Status::InternalError("missing AICPU post function" LOC_MARK);
    }
    for (const auto& xfer : xfers) {
        if (xfer.operation != kAicpuOperationWrite &&
            xfer.operation != kAicpuOperationRead) {
            return Status::InvalidArgument(
                "AICPU post batch only supports read or write" LOC_MARK);
        }
    }

    while (posted < xfers.size()) {
        const uint32_t count = static_cast<uint32_t>(std::min<size_t>(
            xfers.size() - posted, kAicpuMaxBatchSize));
        AicpuBatchParams param{};
        param.thread = thread;
        param.channel = channel;
        param.status_addr = reinterpret_cast<uint64_t>(status_);
        param.count = count;
        for (uint32_t i = 0; i < count; ++i) {
            param.xfers[i] = xfers[posted + i];
        }

        AicpuBatchResult result{};
        Status status = launch(kernel_->post, &param, sizeof(param), &result,
                               sizeof(result));
        if (!status.ok()) return status;
        if (result.native_rc == -1 &&
            result.posted == std::numeric_limits<uint32_t>::max()) {
            return Status::InternalError(
                "AICPU kernel did not publish a batch result" LOC_MARK);
        }
        if (result.posted > count ||
            (result.native_rc == 0 && result.posted != count) ||
            (result.native_rc != 0 && result.posted == count)) {
            return Status::InternalError(
                "AICPU kernel published an inconsistent batch result" LOC_MARK);
        }
        posted += result.posted;
        native_rc = result.native_rc;
        if (native_rc != 0) return Status::OK();
    }
    return Status::OK();
}

Status AicpuLauncher::launch(aclrtFuncHandle func, void* param,
                             size_t param_size, void* result,
                             size_t result_size) {
    if (!initialized_) {
        return Status::InternalError(
            "AICPU launcher is not initialized" LOC_MARK);
    }
    if (func == nullptr || param == nullptr || param_size == 0 ||
        result == nullptr || result_size > sizeof(AicpuBatchResult)) {
        return Status::InvalidArgument("invalid AICPU launch arguments" LOC_MARK);
    }
    // A launcher created on one thread can be executed on another (for
    // example the channel-0 launcher allocated during createChannels). A
    // thread that never called aclrtSetDevice has no current context and
    // aclrtGetCurrentContext fails with ACL_ERROR_RT_CONTEXT_NULL, so bind
    // the device on the executing thread before switching contexts.
    int32_t rc = ACL_SUCCESS;
    if (user_dev_id_ >= 0) {
        rc = aclrtSetDevice(user_dev_id_);
        if (rc != ACL_SUCCESS) return aclError("aclrtSetDevice", rc);
    }
    ContextGuard guard(context_);
    if (!guard.ok()) return aclError("aclrtSetCurrentContext", guard.rc());

    rc = aclrtMemset(status_, result_size, 0xFF, result_size);
    if (rc != ACL_SUCCESS) return aclError("aclrtMemset(AICPU status)", rc);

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
    if ((rc = aclrtSynchronizeStream(stream_)) != ACL_SUCCESS) {
        return aclError("aclrtSynchronizeStream", rc);
    }
    if ((rc = aclrtMemcpy(result, result_size, status_, result_size,
                          ACL_MEMCPY_DEVICE_TO_HOST)) != ACL_SUCCESS) {
        return aclError("aclrtMemcpy(AICPU status)", rc);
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
            (void)aclrtSynchronizeStream(stream_);
            // Tear the stream down before unloading the binary: the stream
            // still references the kernel functions it dispatched.
            (void)aclrtDestroyStream(stream_);
            stream_ = nullptr;
        }
        if (status_ != nullptr) {
            (void)aclrtFree(status_);
            status_ = nullptr;
        }
        // Release the last shared binary reference only after this channel's
        // stream and status buffer are gone. The last launcher unloads it.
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
