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

#include <string>
#include <vector>
#include <cstdlib>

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

}  // namespace

AicpuLauncher::~AicpuLauncher() { shutdown(); }

Status AicpuLauncher::initialize(int32_t user_dev_id) {
    if (initialized_) return Status::OK();
    if (user_dev_id < 0) {
        return Status::InvalidArgument(
            "AICPU launcher needs a valid user device id" LOC_MARK);
    }
    user_dev_id_ = user_dev_id;
    int32_t rc = aclrtSetDevice(user_dev_id);
    if (rc != ACL_SUCCESS) return aclError("aclrtSetDevice", rc);
    rc = aclrtCreateContext(&context_, user_dev_id);
    if (rc != ACL_SUCCESS) return aclError("aclrtCreateContext", rc);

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

    std::string json_path;
    Status status = kernelJsonPath(json_path);
    if (!status.ok()) {
        shutdown();
        return status;
    }
    aclrtBinaryLoadOptions options{};
    aclrtBinaryLoadOption option{};
    option.type = ACL_RT_BINARY_LOAD_OPT_CPU_KERNEL_MODE;
    option.value.cpuKernelMode = 0;
    options.numOpt = 1;
    options.options = &option;
    if ((rc = aclrtBinaryLoadFromFile(json_path.c_str(), &options, &binary_)) !=
        ACL_SUCCESS) {
        status = aclError("aclrtBinaryLoadFromFile", rc);
        shutdown();
        return status;
    }
    if ((rc = aclrtBinaryGetFunction(binary_, "TentNpuUrmaAicpuWrite",
                                     &write_)) != ACL_SUCCESS ||
        (rc = aclrtBinaryGetFunction(binary_, "TentNpuUrmaAicpuRead",
                                     &read_)) != ACL_SUCCESS ||
        (rc = aclrtBinaryGetFunction(binary_, "TentNpuUrmaAicpuDrain",
                                     &drain_)) != ACL_SUCCESS ||
        (rc = aclrtBinaryGetFunction(binary_, "TentNpuUrmaAicpuFence",
                                     &fence_)) != ACL_SUCCESS) {
        status = aclError("aclrtBinaryGetFunction", rc);
        shutdown();
        return status;
    }
    initialized_ = true;
    LOG(INFO) << "NPU URMA AICPU launcher initialized: device=" << user_dev_id
              << " json=" << json_path;
    return Status::OK();
}

Status AicpuLauncher::makeCurrent() {
    if (context_ == nullptr) {
        return Status::InternalError(
            "AICPU launcher has no ACL context" LOC_MARK);
    }
    if (user_dev_id_ >= 0) {
        const int32_t set_device_rc = aclrtSetDevice(user_dev_id_);
        if (set_device_rc != ACL_SUCCESS) {
            return aclError("aclrtSetDevice", set_device_rc);
        }
    }
    const int32_t rc = aclrtSetCurrentContext(context_);
    if (rc != ACL_SUCCESS) return aclError("aclrtSetCurrentContext", rc);
    return Status::OK();
}

aclrtFuncHandle AicpuLauncher::function(AicpuOperation operation) const noexcept {
    switch (operation) {
        case AicpuOperation::kWrite:
            return write_;
        case AicpuOperation::kRead:
            return read_;
        case AicpuOperation::kDrain:
            return drain_;
        case AicpuOperation::kFence:
            return fence_;
    }
    return nullptr;
}

Status AicpuLauncher::execute(AicpuOperation operation, uint64_t thread,
                              uint64_t channel, uint64_t local_addr,
                              uint64_t remote_addr, uint64_t length,
                              int32_t& native_rc) {
    native_rc = -1;
    if (!initialized_) {
        return Status::InternalError(
            "AICPU launcher is not initialized" LOC_MARK);
    }
    const aclrtFuncHandle func = function(operation);
    if (func == nullptr) {
        return Status::InternalError("missing AICPU kernel function" LOC_MARK);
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

    rc = aclrtMemset(status_, sizeof(int32_t), 0xFF, sizeof(int32_t));
    if (rc != ACL_SUCCESS) return aclError("aclrtMemset(AICPU status)", rc);
    AicpuParams param{thread, channel, 0, 0, length,
                      reinterpret_cast<uint64_t>(status_)};
    if (operation == AicpuOperation::kWrite) {
        param.dst = remote_addr;
        param.src = local_addr;
    } else if (operation == AicpuOperation::kRead) {
        param.dst = local_addr;
        param.src = remote_addr;
    }

    aclrtArgsHandle args = nullptr;
    if ((rc = aclrtKernelArgsInit(func, &args)) != ACL_SUCCESS) {
        return aclError("aclrtKernelArgsInit", rc);
    }
    aclrtParamHandle param_handle = nullptr;
    if ((rc = aclrtKernelArgsAppend(args, &param, sizeof(param),
                                    &param_handle)) != ACL_SUCCESS ||
        (rc = aclrtKernelArgsFinalize(args)) != ACL_SUCCESS) {
        return aclError("aclrtKernelArgsAppend/Finalize", rc);
    }
    if ((rc = aclrtLaunchKernelWithConfig(func, 1, stream_, nullptr, args,
                                          nullptr)) != ACL_SUCCESS) {
        return aclError("aclrtLaunchKernelWithConfig", rc);
    }
    if ((rc = aclrtSynchronizeStream(stream_)) != ACL_SUCCESS) {
        return aclError("aclrtSynchronizeStream", rc);
    }
    if ((rc = aclrtMemcpy(&native_rc, sizeof(native_rc), status_,
                          sizeof(native_rc), ACL_MEMCPY_DEVICE_TO_HOST)) !=
        ACL_SUCCESS) {
        native_rc = -1;
        return aclError("aclrtMemcpy(AICPU status)", rc);
    }
    if (native_rc == -1) {
        return Status::InternalError(
            "AICPU kernel did not publish an hcomm result" LOC_MARK);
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
        if (binary_ != nullptr) {
            (void)aclrtBinaryUnLoad(binary_);
            binary_ = nullptr;
        }
    }
    write_ = nullptr;
    read_ = nullptr;
    drain_ = nullptr;
    fence_ = nullptr;
    initialized_ = false;
    if (context_ != nullptr) {
        (void)aclrtDestroyContext(context_);
        context_ = nullptr;
    }
}

}  // namespace mooncake::tent::npu_urma
