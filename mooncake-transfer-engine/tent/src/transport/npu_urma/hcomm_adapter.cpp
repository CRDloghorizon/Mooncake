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

#include "tent/transport/npu_urma/hcomm_adapter.h"

#include <glog/logging.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef TENT_HAS_REAL_HCOMM
#include "aicpu_launcher.h"
#include "hcomm_channel.h"
#include "hcomm_primitives.h"
#include "hcomm_res.h"
#endif

#ifdef TENT_NPU_URMA_MOCK_ADAPTER
#include "loopback_hcomm_adapter.h"
#endif

namespace mooncake {
namespace tent {
namespace npu_urma {
namespace {

// HcommResult values. hcomm passes HcclResult through for everything that is
// not one of its own codes, so the adapter maps a small, documented subset and
// treats the rest as an internal error.
constexpr int32_t kHcommOk = 0;
constexpr int32_t kHcommPara = 1;
constexpr int32_t kHcommPtr = 2;
constexpr int32_t kHcommMemory = 3;
constexpr int32_t kHcommNotSupport = 5;
constexpr int32_t kHcommNotFound = 6;
constexpr int32_t kHcclUnavail = 7;
constexpr int32_t kHcclTimeout = 9;
constexpr int32_t kHcclAgain = 20;
constexpr int32_t kHcclSuspending = 22;

// Notifies requested per channel thread. The vendor device data plane
// allocates its AICPU thread scheduler threads without notifies and completes
// through the channel drain and fence, and this data path does the same.
constexpr uint32_t kNotifyNumPerThread = 0;

// Status::TooManyRequests means "retry later"; Status::TimedOut means "no
// drain guarantee". Neither may release buffers or dequeue tokens.
Status mapError(const char* what, int32_t rc) {
    std::string message =
        std::string(what) + " failed, rc=" + std::to_string(rc) + LOC_MARK;
    switch (rc) {
        case kHcommPara:
        case kHcommPtr:
            return Status::InvalidArgument(message);
        case kHcommMemory:
            return Status::InternalError(message);
        case kHcommNotSupport:
            return Status::NotImplemented(message);
        case kHcommNotFound:
        case kHcclUnavail:
            return Status::DeviceNotFound(message);
        case kHcclAgain:
            return Status::TooManyRequests(message);
        case kHcclTimeout:
        case kHcclSuspending:
            return Status::TimedOut(message);
        default:
            return Status::InternalError(message);
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// Unavailable adapter: used when the build has neither a real hcomm nor the
// loopback adapter. Every operational method reports NotImplemented so a
// misconfigured build fails loudly instead of silently doing nothing.
// ---------------------------------------------------------------------------
class UnavailableHcommAdapter final : public HcommAdapter {
   public:
    [[nodiscard]] bool available() const noexcept override { return false; }

    Status initialize() override {
        return Status::NotImplemented(
            "hcomm is not available in this build" LOC_MARK);
    }
    Status shutdown() override { return Status::OK(); }

    Status openEndpoint(const EndpointSpec&, ContextPtr&) override {
        return Status::NotImplemented(
            "hcomm is not available in this build" LOC_MARK);
    }
    Status closeEndpoint(ContextPtr& context) override {
        context.reset();
        return Status::OK();
    }
    Status listenPort(const ContextPtr&, uint16_t&) override {
        return Status::NotImplemented(
            "hcomm is not available in this build" LOC_MARK);
    }
    Status limits(const ContextPtr&, Limits&) override {
        return Status::NotImplemented(
            "hcomm is not available in this build" LOC_MARK);
    }
    Status registerMemory(const ContextPtr&, uint64_t, uint64_t, bool,
                          const std::string&, MemHandlePtr&) override {
        return Status::NotImplemented(
            "hcomm is not available in this build" LOC_MARK);
    }
    Status unregisterMemory(MemHandlePtr& handle) override {
        handle.reset();
        return Status::OK();
    }
    Status createChannels(const ContextPtr&, const std::vector<ChannelSpec>&,
                          std::vector<ChannelPtr>&) override {
        return Status::NotImplemented(
            "hcomm is not available in this build" LOC_MARK);
    }
    Status driveChannels(const std::vector<ChannelPtr>&,
                         std::vector<ChannelStatus>&) override {
        return Status::NotImplemented(
            "hcomm is not available in this build" LOC_MARK);
    }
    Status destroyChannels(std::vector<ChannelPtr>& channels) override {
        channels.clear();
        return Status::OK();
    }
    Status post(const ChannelPtr&, const std::vector<Xfer>&,
                size_t& posted) override {
        posted = 0;
        return Status::NotImplemented(
            "hcomm is not available in this build" LOC_MARK);
    }
    Status poll(const ChannelPtr&, std::vector<Completed>&) override {
        return Status::NotImplemented(
            "hcomm is not available in this build" LOC_MARK);
    }
    Status fence(const ChannelPtr&) override {
        return Status::NotImplemented(
            "hcomm is not available in this build" LOC_MARK);
    }
};

#ifdef TENT_HAS_REAL_HCOMM

namespace {

// All hcomm host calls for one endpoint must run on the same ACL context
// that created the endpoint. Worker, RPC and background handshake threads
// otherwise get their own default context from aclrtSetDevice(), which makes
// HcommThreadAlloc / channel-init kernel launches fail with runtime errors.
Status activateHcommContext(int32_t user_dev_id, aclrtContext acl_context) {
    if (user_dev_id < 0) return Status::OK();
    int32_t rc = aclrtSetDevice(user_dev_id);
    if (rc != ACL_SUCCESS) {
        return Status::InternalError(
            "aclrtSetDevice(" + std::to_string(user_dev_id) +
            ") failed, rc=" + std::to_string(rc) + LOC_MARK);
    }
    if (acl_context != nullptr) {
        rc = aclrtSetCurrentContext(acl_context);
        if (rc != ACL_SUCCESS) {
            return Status::InternalError(
                "aclrtSetCurrentContext failed, rc=" + std::to_string(rc) +
                LOC_MARK);
        }
    }
    return Status::OK();
}

// hcomm ChannelHandle is a plain value type, so the adapter owns the
// lifetime table: the token FIFO lives with the handle and a failed destroy
// keeps the entry alive for a later retry.
class RealContext final : public Context {
   public:
    RealContext(EndpointHandle handle, const EndpointDesc& desc,
                int32_t user_dev_id, aclrtContext acl_context = nullptr)
        : handle_(handle),
          desc_(desc),
          user_dev_id_(user_dev_id),
          acl_context_(acl_context) {}

    [[nodiscard]] bool valid() const noexcept override {
        return handle_ != nullptr;
    }
    [[nodiscard]] uint16_t listenPort() const noexcept override {
        return port_;
    }

    [[nodiscard]] EndpointHandle handle() const noexcept { return handle_; }
    [[nodiscard]] const EndpointDesc& desc() const noexcept { return desc_; }
    [[nodiscard]] int32_t userDevId() const noexcept { return user_dev_id_; }
    [[nodiscard]] aclrtContext aclContext() const noexcept {
        return acl_context_;
    }
    void setListenPort(uint16_t port) noexcept { port_ = port; }

   private:
    EndpointHandle handle_{nullptr};
    EndpointDesc desc_{};
    int32_t user_dev_id_{-1};
    aclrtContext acl_context_{nullptr};
    uint16_t port_{0};
};

// A channel owns the thread handle its operations are issued on: the AICPU
// thread scheduler has no implicit "current thread" the way the host CPU
// engine does, so every AICPU_TS channel gets one from HcommThreadAlloc while
// host CPU channels keep thread 0.
class RealChannel final : public Channel {
   public:
    RealChannel(ChannelHandle handle, ThreadHandle thread,
                int32_t user_dev_id = -1,
                std::unique_ptr<AicpuLauncher> launcher = nullptr,
                aclrtContext acl_context = nullptr)
        : handle_(handle),
          thread_(thread),
          user_dev_id_(user_dev_id),
          launcher_(std::move(launcher)),
          acl_context_(acl_context) {}

    [[nodiscard]] bool valid() const noexcept override { return handle_ != 0; }
    [[nodiscard]] uint64_t id() const noexcept override {
        return static_cast<uint64_t>(handle_);
    }

    [[nodiscard]] ChannelHandle handle() const noexcept { return handle_; }
    [[nodiscard]] ThreadHandle thread() const noexcept { return thread_; }
    [[nodiscard]] int32_t userDevId() const noexcept { return user_dev_id_; }
    [[nodiscard]] aclrtContext aclContext() const noexcept {
        return acl_context_;
    }
    Status prepareLauncher() {
        if (launcher_) return Status::OK();
        auto launcher = std::make_unique<AicpuLauncher>();
        auto status = launcher->initialize(user_dev_id_, acl_context_);
        if (!status.ok()) return status;
        launcher_ = std::move(launcher);
        return Status::OK();
    }
    [[nodiscard]] AicpuLauncher& launcher() noexcept { return *launcher_; }
    [[nodiscard]] AicpuLauncher* initializedLauncher() noexcept {
        return launcher_.get();
    }
    // Once the native channel is gone only the thread handle is left, so a
    // retry must free the thread without destroying the channel again.
    [[nodiscard]] bool destroyed() const noexcept { return destroyed_; }
    void markDestroyed() noexcept {
        destroyed_ = true;
        handle_ = 0;
    }
    // Set only after HcommChannelGetStatus reported the whole batch READY;
    // hcomm launches the device-side channel-init kernel at that point and the
    // handle becomes usable from an AICPU kernel. Before that the ctx is
    // zeroed memory and OnThread operations must not touch it.
    [[nodiscard]] bool ready() const noexcept {
        return ready_.load(std::memory_order_acquire);
    }
    void markReady() noexcept { ready_.store(true, std::memory_order_release); }
    [[nodiscard]] std::mutex& mutex() noexcept { return mutex_; }
    [[nodiscard]] std::deque<uint64_t>& tokens() noexcept { return tokens_; }

   private:
    ChannelHandle handle_{0};
    ThreadHandle thread_{0};
    int32_t user_dev_id_{-1};
    bool destroyed_{false};
    std::atomic<bool> ready_{false};
    std::mutex mutex_;
    std::unique_ptr<AicpuLauncher> launcher_;
    aclrtContext acl_context_{nullptr};
    // Submission order is the only completion order hcomm can express.
    std::deque<uint64_t> tokens_;
};

class RealMemHandle final : public MemHandle {
   public:
    RealMemHandle(EndpointHandle owner, HcommMemHandle handle, uint64_t address,
                  uint64_t length, int32_t user_dev_id = -1,
                  aclrtContext acl_context = nullptr)
        : owner_(owner),
          handle_(handle),
          address_(address),
          length_(length),
          user_dev_id_(user_dev_id),
          acl_context_(acl_context) {}

    [[nodiscard]] bool valid() const noexcept override {
        return handle_ != nullptr;
    }
    [[nodiscard]] uint64_t address() const noexcept override {
        return address_;
    }
    [[nodiscard]] uint64_t length() const noexcept override { return length_; }

    [[nodiscard]] EndpointHandle owner() const noexcept { return owner_; }
    [[nodiscard]] HcommMemHandle handle() const noexcept { return handle_; }
    [[nodiscard]] int32_t userDevId() const noexcept { return user_dev_id_; }
    [[nodiscard]] aclrtContext aclContext() const noexcept {
        return acl_context_;
    }

   private:
    EndpointHandle owner_{nullptr};
    HcommMemHandle handle_{nullptr};
    uint64_t address_{0};
    uint64_t length_{0};
    int32_t user_dev_id_{-1};
    aclrtContext acl_context_{nullptr};
};

void fillEndpointDesc(const EndpointSpec& spec, EndpointDesc& desc) {
    desc.protocol = static_cast<CommProtocol>(spec.protocol);
    desc.commAddr.type = static_cast<CommAddrType>(spec.addr_type);
    if (spec.addr_type == kAddrTypeEid) {
        std::memcpy(desc.commAddr.eid, spec.addr, sizeof(desc.commAddr.eid));
    }
    desc.loc.locType = static_cast<EndpointLocType>(spec.loc_type);
    if (spec.loc_type == kLocTypeDevice) {
        desc.loc.device.devPhyId = spec.dev_phy_id;
        desc.loc.device.superDevId = spec.super_dev_id;
        desc.loc.device.serverIdx = spec.server_idx;
        desc.loc.device.superPodIdx = spec.super_pod_idx;
    }
    // loc.host.id is never read by hcomm's endpoint, channel or memory code,
    // so it is left at the value EndpointDescInit produced.
}

class RealHcommAdapter final : public HcommAdapter {
   public:
    [[nodiscard]] bool available() const noexcept override { return true; }

    Status initialize() override {
        std::lock_guard<std::mutex> lock(runtime_mutex_);
        ++runtime_refcount_;
        return Status::OK();
    }

    Status shutdown() override {
        std::lock_guard<std::mutex> lock(runtime_mutex_);
        if (runtime_refcount_ == 0) {
            return Status::InternalError(
                "hcomm runtime reference count underflow" LOC_MARK);
        }
        --runtime_refcount_;
        return Status::OK();
    }

    Status openEndpoint(const EndpointSpec& spec,
                        ContextPtr& context) override {
        // CpuUrmaEndpoint::Init calls hrtGetDevice for HOST as well as DEVICE.
        // Keep the selected device current on the calling thread for hcomm.
        const int32_t set_device_rc = aclrtSetDevice(spec.user_dev_id);
        if (set_device_rc != ACL_SUCCESS) {
            return Status::InternalError(
                "aclrtSetDevice(" + std::to_string(spec.user_dev_id) +
                ") failed, rc=" + std::to_string(set_device_rc) + LOC_MARK);
        }
        aclrtContext acl_context = nullptr;
        const aclError context_rc = aclrtGetCurrentContext(&acl_context);
        if (context_rc != ACL_SUCCESS) {
            return Status::InternalError(
                "aclrtGetCurrentContext failed, rc=" +
                std::to_string(context_rc) + LOC_MARK);
        }

        EndpointDesc desc{};
        if (EndpointDescInit(&desc, 1) != kHcommOk) {
            return Status::InternalError("EndpointDescInit failed" LOC_MARK);
        }
        fillEndpointDesc(spec, desc);

        EndpointHandle handle = nullptr;
        const int32_t rc = HcommEndpointCreate(&desc, &handle);
        if (rc != kHcommOk || handle == nullptr) {
            return mapError("HcommEndpointCreate", rc);
        }
        context = std::make_shared<RealContext>(handle, desc, spec.user_dev_id,
                                                acl_context);
        return Status::OK();
    }

    Status closeEndpoint(ContextPtr& context) override {
        if (!context) return Status::OK();
        auto* real = dynamic_cast<RealContext*>(context.get());
        if (real == nullptr || !real->valid()) {
            context.reset();
            return Status::OK();
        }
        auto status =
            activateHcommContext(real->userDevId(), real->aclContext());
        if (!status.ok()) return status;
        const int32_t rc = HcommEndpointDestroy(real->handle());
        if (rc != kHcommOk) {
            // Keep the handle: a later retry may still succeed, and dropping
            // it would let the destructor release an unfenced endpoint.
            return mapError("HcommEndpointDestroy", rc);
        }
        context.reset();
        return Status::OK();
    }

    Status listenPort(const ContextPtr& context, uint16_t& port) override {
        auto* real = dynamic_cast<RealContext*>(context.get());
        if (real == nullptr || !real->valid()) {
            return Status::InvalidArgument("invalid endpoint" LOC_MARK);
        }
        auto status =
            activateHcommContext(real->userDevId(), real->aclContext());
        if (!status.ok()) return status;
        uint32_t native_port = 0;
        const int32_t rc = HcommEndpointGetListenPort(real->handle(),
                                                      &native_port);
        if (rc != kHcommOk) return mapError("HcommEndpointGetListenPort", rc);
        real->setListenPort(static_cast<uint16_t>(native_port));
        port = static_cast<uint16_t>(native_port);
        return Status::OK();
    }

    Status limits(const ContextPtr& context, Limits& limits) override {
        auto* real = dynamic_cast<RealContext*>(context.get());
        if (real == nullptr || !real->valid()) {
            return Status::InvalidArgument("invalid endpoint" LOC_MARK);
        }
        // The public API exposes no device limits, and the built-in URMA
        // channel already slices every work request by the device limits, so
        // the adapter reports "not reported" and never splits.
        limits.max_write_size = 0;
        limits.max_read_size = 0;
        return Status::OK();
    }

    Status registerMemory(const ContextPtr& context, uint64_t address,
                          uint64_t length, bool device_memory,
                          const std::string& tag,
                          MemHandlePtr& handle) override {
        auto* real = dynamic_cast<RealContext*>(context.get());
        if (real == nullptr || !real->valid()) {
            return Status::InvalidArgument("invalid endpoint" LOC_MARK);
        }
        if (address == 0 || length == 0) {
            return Status::InvalidArgument(
                "memory registration needs a non-empty range" LOC_MARK);
        }
        auto status =
            activateHcommContext(real->userDevId(), real->aclContext());
        if (!status.ok()) return status;
        CommMem mem{};
        mem.type = device_memory ? COMM_MEM_TYPE_DEVICE : COMM_MEM_TYPE_HOST;
        mem.addr = reinterpret_cast<void*>(address);
        mem.size = length;

        HcommMemHandle native = nullptr;
        const int32_t rc =
            HcommMemReg(real->handle(), tag.c_str(), &mem, &native);
        if (rc != kHcommOk || native == nullptr) {
            return mapError("HcommMemReg", rc);
        }
        handle = std::make_shared<RealMemHandle>(
            real->handle(), native, address, length, real->userDevId(),
            real->aclContext());
        return Status::OK();
    }

    Status unregisterMemory(MemHandlePtr& handle) override {
        if (!handle) return Status::OK();
        auto* real = dynamic_cast<RealMemHandle*>(handle.get());
        if (real == nullptr || !real->valid()) {
            handle.reset();
            return Status::OK();
        }
        auto status =
            activateHcommContext(real->userDevId(), real->aclContext());
        if (!status.ok()) return status;
        const int32_t rc = HcommMemUnreg(real->owner(), real->handle());
        if (rc != kHcommOk) return mapError("HcommMemUnreg", rc);
        handle.reset();
        return Status::OK();
    }

    Status createChannels(const ContextPtr& context,
                          const std::vector<ChannelSpec>& specs,
                          std::vector<ChannelPtr>& channels) override {
        auto* real = dynamic_cast<RealContext*>(context.get());
        if (real == nullptr || !real->valid()) {
            return Status::InvalidArgument("invalid endpoint" LOC_MARK);
        }
        if (specs.empty()) {
            return Status::InvalidArgument("no channel spec" LOC_MARK);
        }

        // Channel creation may run on an RPC or worker thread rather than the
        // thread that created the endpoint. hcomm requires the same ACL
        // context that created the endpoint on every calling thread.
        auto activate =
            activateHcommContext(real->userDevId(), real->aclContext());
        if (!activate.ok()) return activate;

        // The engine follows the endpoint placement, the way the vendor
        // stack picks it: a device endpoint runs on the AICPU thread
        // scheduler, a host endpoint on the host CPU.
        const CommEngine engine =
            real->desc().loc.locType == ENDPOINT_LOC_TYPE_DEVICE
                ? COMM_ENGINE_AICPU_TS
                : COMM_ENGINE_CPU;

        std::vector<HcommChannelDesc> descs(specs.size());
        if (HcommChannelDescInit(descs.data(),
                                 static_cast<uint32_t>(descs.size())) !=
            kHcommOk) {
            return Status::InternalError("HcommChannelDescInit failed" LOC_MARK);
        }
        for (size_t i = 0; i < specs.size(); ++i) {
            const ChannelSpec& spec = specs[i];
            if (spec.name.empty()) {
                return Status::InvalidArgument(
                    "channelName must not be empty" LOC_MARK);
            }
            fillEndpointDesc(spec.remote, descs[i].remoteEndpoint);
            descs[i].role = static_cast<HcommSocketRole>(spec.role);
            descs[i].port = spec.port;
            // The built-in URMA channel cannot take memory handles from the
            // descriptor, and this data path completes through drain and
            // fence, so it builds no notify.
            descs[i].exchangeAllMems = true;
            descs[i].notifyNum = 0;
            descs[i].ubAttr.sqDepth = spec.sq_depth;
            descs[i].ubAttr.scqDepth = spec.scq_depth;
            descs[i].qos = spec.qos;
            // channelName is only read during the synchronous create call.
            descs[i].channelName = spec.name.c_str();
        }

        // #region debug-point B:channel-acl-context
        int32_t current_device = -1;
        const aclError device_rc = aclrtGetDevice(&current_device);
        aclrtContext current_context = nullptr;
        const aclError context_rc = aclrtGetCurrentContext(&current_context);
        LOG(INFO) << "[DEBUG] sessionId=npu-urma-channel-create "
                  << "runId=classic-perf hypothesisId=B,C,D "
                  << "location=hcomm_adapter.cpp:before_create "
                  << "msg=native_channel_acl_state data.expected_device="
                  << real->userDevId() << " data.current_device=" << current_device
                  << " data.device_rc=" << device_rc
                  << " data.current_context=" << current_context
                  << " data.context_rc=" << context_rc
                  << " data.channel_count=" << specs.size()
                  << " data.thread=" << std::this_thread::get_id();
        // #endregion
        std::vector<ChannelHandle> handles(specs.size(), 0);
        const int32_t rc = HcommChannelCreate(
            real->handle(), engine, descs.data(),
            static_cast<uint32_t>(descs.size()), handles.data());
        if (rc != kHcommOk) {
            // A failed create may still have produced some channels; adopt
            // them so the caller can destroy exactly what exists.
            for (ChannelHandle handle : handles) {
                if (handle != 0) {
                    channels.push_back(std::make_shared<RealChannel>(
                        handle, 0, real->userDevId(), nullptr,
                        real->aclContext()));
                }
            }
            return mapError("HcommChannelCreate", rc);
        }

        // Destroy what this call created when a later step fails, so no
        // channel outlives the failure without an owner.
        auto rollback = [&handles, &channels, real](Status failure) {
            std::vector<ChannelHandle> created;
            for (ChannelHandle handle : handles) {
                if (handle != 0) created.push_back(handle);
            }
            if (created.empty()) return failure;
            (void)activateHcommContext(real->userDevId(), real->aclContext());
            const int32_t destroy_rc = HcommChannelDestroy(
                created.data(), static_cast<uint32_t>(created.size()));
            if (destroy_rc != kHcommOk) {
                for (ChannelHandle handle : created) {
                    channels.push_back(std::make_shared<RealChannel>(
                        handle, 0, real->userDevId(), nullptr,
                        real->aclContext()));
                }
            }
            return failure;
        };

        for (ChannelHandle handle : handles) {
            if (handle == 0) {
                return rollback(Status::InternalError(
                    "HcommChannelCreate returned a null channel" LOC_MARK));
            }
        }

        // HcommThreadAlloc requires the target ACL device context on the
        // calling host thread. Keep the first channel's launcher alive across
        // allocation; the remaining channel streams initialize lazily.
        // Only the AICPU thread scheduler needs an allocated thread; the host
        // CPU engine issues NBI operations directly on thread 0.
        std::unique_ptr<AicpuLauncher> first_launcher;
        std::vector<ThreadHandle> threads(handles.size(), 0);
        if (engine == COMM_ENGINE_AICPU_TS) {
            first_launcher = std::make_unique<AicpuLauncher>();
            auto status = first_launcher->initialize(real->userDevId(),
                                                     real->aclContext());
            if (!status.ok()) return rollback(status);
            // Keep hcomm's thread allocation on the endpoint's creation
            // context, the same context that created the channels.
            status =
                activateHcommContext(real->userDevId(), real->aclContext());
            if (!status.ok()) return rollback(status);

            // One thread per channel: a worker owns one channel of every
            // endpoint it posts on, so a channel is never used from two
            // threads at once. No notify is requested per thread, matching
            // the vendor data plane.
            std::vector<uint32_t> notify_num(handles.size(),
                                             kNotifyNumPerThread);
            const int32_t thread_rc = HcommThreadAlloc(
                engine, static_cast<uint32_t>(handles.size()),
                notify_num.data(), threads.data());
            if (thread_rc != kHcommOk) {
                return rollback(mapError("HcommThreadAlloc", thread_rc));
            }
        }

        channels.reserve(channels.size() + handles.size());
        for (size_t i = 0; i < handles.size(); ++i) {
            channels.push_back(std::make_shared<RealChannel>(
                handles[i], threads[i], real->userDevId(),
                i == 0 ? std::move(first_launcher) : nullptr,
                real->aclContext()));
        }
        LOG(INFO) << "NPU URMA channels created: engine="
                  << (engine == COMM_ENGINE_AICPU_TS ? "AICPU_TS" : "CPU")
                  << " endpoint_placement="
                  << (real->desc().loc.locType == ENDPOINT_LOC_TYPE_DEVICE
                          ? "device"
                          : "host")
                  << " channels=" << handles.size();
        return Status::OK();
    }

    Status driveChannels(const std::vector<ChannelPtr>& channels,
                         std::vector<ChannelStatus>& statuses) override {
        statuses.assign(channels.size(), ChannelStatus{});
        if (channels.empty()) return Status::OK();

        std::vector<ChannelHandle> handles;
        std::vector<RealChannel*> real_channels;
        handles.reserve(channels.size());
        real_channels.reserve(channels.size());
        int32_t user_dev_id = -1;
        aclrtContext acl_context = nullptr;
        for (const auto& channel : channels) {
            auto* real = dynamic_cast<RealChannel*>(channel.get());
            if (real == nullptr || !real->valid()) {
                return Status::InvalidArgument("invalid channel" LOC_MARK);
            }
            handles.push_back(real->handle());
            real_channels.push_back(real);
            if (user_dev_id < 0 && real->userDevId() >= 0) {
                user_dev_id = real->userDevId();
                acl_context = real->aclContext();
            } else if (acl_context == nullptr) {
                acl_context = real->aclContext();
            }
        }
        // The driver may run HcommChannelGetStatus on a worker, RPC or
        // background handshake thread. hcomm requires the device and the
        // endpoint's creation context bound on the calling thread.
        auto activate = activateHcommContext(user_dev_id, acl_context);
        if (!activate.ok()) return activate;

        std::vector<int32_t> native(handles.size(), 0);
        const int32_t rc = HcommChannelGetStatus(
            handles.data(), static_cast<uint32_t>(handles.size()),
            native.data());
        if (rc != kHcommOk) return mapError("HcommChannelGetStatus", rc);

        bool all_ready = !native.empty();
        for (size_t i = 0; i < native.size(); ++i) {
            statuses[i].native = native[i];
            statuses[i].ready = native[i] == 0;
            statuses[i].connecting = native[i] == 1;
            // Anything at or above FAILED_INTERNAL is a handshake failure.
            statuses[i].failed = native[i] >= 2;
            if (!statuses[i].ready) all_ready = false;
        }
        if (all_ready) {
            // hcomm ran the channel-init kernel synchronously inside
            // HcommChannelGetStatus once every channel was READY, so each
            // device ctx now carries its initialized device handle.
            for (RealChannel* real : real_channels) real->markReady();
        }
        // #region debug-point E:native-handshake-status
        std::ostringstream native_states;
        for (size_t i = 0; i < native.size(); ++i) {
            if (i != 0) native_states << ',';
            native_states << native[i];
        }
        LOG_EVERY_N(INFO, 1000)
            << "[DEBUG] sessionId=npu-urma-channel-create "
            << "runId=classic-perf hypothesisId=D,E,F "
            << "location=hcomm_adapter.cpp:drive_channels "
            << "msg=native_channel_status data.get_status_rc=" << rc
            << " data.native_states=" << native_states.str()
            << " data.channel_count=" << channels.size()
            << " data.thread=" << std::this_thread::get_id();
        // #endregion
        return Status::OK();
    }

    Status destroyChannels(std::vector<ChannelPtr>& channels) override {
        Status first_error = Status::OK();
        int32_t user_dev_id = -1;
        aclrtContext acl_context = nullptr;
        for (auto& channel : channels) {
            auto* real = dynamic_cast<RealChannel*>(channel.get());
            if (real != nullptr && real->userDevId() >= 0) {
                user_dev_id = real->userDevId();
                acl_context = real->aclContext();
                if (acl_context != nullptr) break;
            }
        }
        auto activate = activateHcommContext(user_dev_id, acl_context);
        if (!activate.ok()) return activate;
        std::vector<ChannelPtr> remaining;
        for (auto& channel : channels) {
            auto* real = dynamic_cast<RealChannel*>(channel.get());
            if (real == nullptr) {
                channel.reset();
                continue;
            }

            if (!real->destroyed()) {
                ChannelHandle handle = real->handle();
                const int32_t rc = HcommChannelDestroy(&handle, 1);
                if (rc != kHcommOk) {
                    if (first_error.ok()) {
                        first_error = mapError("HcommChannelDestroy", rc);
                    }
                    // Keep the handle so a retry can destroy it later.
                    remaining.push_back(std::move(channel));
                    continue;
                }
                real->markDestroyed();
            }

            // The thread only exists for this channel, so it is released once
            // the channel is gone.
            ThreadHandle thread = real->thread();
            if (thread != 0) {
                const int32_t rc = HcommThreadFree(&thread, 1);
                if (rc != kHcommOk) {
                    if (first_error.ok()) {
                        first_error = mapError("HcommThreadFree", rc);
                    }
                    // Keep the entry so a retry frees the thread without
                    // touching the already destroyed channel.
                    remaining.push_back(std::move(channel));
                    continue;
                }
            }
            channel.reset();
        }
        channels = std::move(remaining);
        return first_error;
    }

    Status post(const ChannelPtr& channel, const std::vector<Xfer>& xfers,
                size_t& posted) override {
        posted = 0;
        auto* real = dynamic_cast<RealChannel*>(channel.get());
        if (real == nullptr || !real->valid()) {
            return Status::InvalidArgument("invalid channel" LOC_MARK);
        }
        if (!real->ready()) {
            return Status::InvalidArgument(
                "hcomm channel is not ready" LOC_MARK);
        }
        // Validate before crossing the native boundary so a malformed batch
        // never leaves a partially posted prefix behind.
        for (const auto& xfer : xfers) {
            if (xfer.token == 0 || xfer.length == 0 ||
                xfer.local_addr == 0 || xfer.remote_addr == 0) {
                return Status::InvalidArgument(
                    "xfer needs non-zero token, length and addresses" LOC_MARK);
            }
        }

        // AICPU OnThread operations execute only inside the launched kernel.
        // Synchronize and read the submission result before accepting a token;
        // never hold the token lock across a launch or stream wait.
        if (real->thread() != 0) {
            auto status = real->prepareLauncher();
            if (!status.ok()) return status;
            for (const auto& xfer : xfers) {
                int32_t rc = 0;
                const AicpuOperation operation = xfer.op == Op::kWrite
                                                     ? AicpuOperation::kWrite
                                                     : AicpuOperation::kRead;
                status = real->launcher().execute(
                    operation, real->thread(), real->handle(), xfer.local_addr,
                    xfer.remote_addr, xfer.length, rc);
                if (!status.ok()) return status;
                if (rc != kHcommOk) {
                    return mapError("AICPU HcommWriteOnThread/HcommReadOnThread",
                                    rc);
                }
                {
                    std::lock_guard<std::mutex> lock(real->mutex());
                    real->tokens().push_back(xfer.token);
                }
                ++posted;
            }
            return Status::OK();
        }

        std::lock_guard<std::mutex> lock(real->mutex());
        for (const auto& xfer : xfers) {
            int32_t rc = 0;
            if (xfer.op == Op::kWrite) {
                rc = HcommWriteNbiOnThread(
                    real->thread(), real->handle(),
                    reinterpret_cast<void*>(xfer.remote_addr),
                    reinterpret_cast<const void*>(xfer.local_addr),
                    xfer.length);
            } else {
                rc = HcommReadNbiOnThread(
                    real->thread(), real->handle(),
                    reinterpret_cast<void*>(xfer.local_addr),
                    reinterpret_cast<const void*>(xfer.remote_addr),
                    xfer.length);
            }
            if (rc != kHcommOk) {
                // `posted` is the accepted prefix; those transfers must still
                // be completed through poll().
                return mapError("HcommWriteNbiOnThread/HcommReadNbiOnThread",
                                rc);
            }
            ++posted;
            real->tokens().push_back(xfer.token);
        }
        return Status::OK();
    }

    Status poll(const ChannelPtr& channel,
                std::vector<Completed>& completed) override {
        auto* real = dynamic_cast<RealChannel*>(channel.get());
        if (real == nullptr || !real->valid()) {
            return Status::InvalidArgument("invalid channel" LOC_MARK);
        }
        if (!real->ready()) {
            return Status::InvalidArgument(
                "hcomm channel is not ready" LOC_MARK);
        }
        int32_t rc = 0;
        if (real->thread() != 0 && real->initializedLauncher() != nullptr) {
            auto status = real->initializedLauncher()->execute(
                AicpuOperation::kDrain, real->thread(), real->handle(), 0, 0, 0,
                rc);
            if (!status.ok()) return status;
        } else if (real->thread() == 0) {
            rc = HcommChannelDrainOnThread(real->thread(), real->handle());
        }
        // A null launcher means this channel never issued a local AICPU
        // operation. There is no local work to drain, and teardown must not
        // initialize a launcher just to discover that the channel is idle.
        if (rc != kHcommOk) {
            // No drain guarantee: tokens stay queued and buffers must not be
            // released.
            return mapError("HcommChannelDrainOnThread", rc);
        }
        std::lock_guard<std::mutex> lock(real->mutex());
        for (uint64_t token : real->tokens()) {
            completed.push_back(Completed{token, kHcommOk});
        }
        real->tokens().clear();
        return Status::OK();
    }

    Status fence(const ChannelPtr& channel) override {
        auto* real = dynamic_cast<RealChannel*>(channel.get());
        if (real == nullptr || !real->valid()) {
            return Status::InvalidArgument("invalid channel" LOC_MARK);
        }
        if (!real->ready()) {
            return Status::InvalidArgument(
                "hcomm channel is not ready" LOC_MARK);
        }
        int32_t rc = 0;
        if (real->thread() != 0 && real->initializedLauncher() != nullptr) {
            auto status = real->initializedLauncher()->execute(
                AicpuOperation::kFence, real->thread(), real->handle(), 0, 0, 0,
                rc);
            if (!status.ok()) return status;
        } else if (real->thread() == 0) {
            rc = HcommChannelFenceOnThread(real->thread(), real->handle());
        }
        // An uninitialized launcher proves no local AICPU work was posted on
        // this channel, so there is nothing local to fence during teardown.
        if (rc != kHcommOk) return mapError("HcommChannelFenceOnThread", rc);
        return Status::OK();
    }

   private:
    std::mutex runtime_mutex_;
    size_t runtime_refcount_{0};
};

}  // namespace

#endif  // TENT_HAS_REAL_HCOMM

std::shared_ptr<HcommAdapter> createDefaultHcommAdapter() {
#ifdef TENT_NPU_URMA_MOCK_ADAPTER
    {
        const char* mock = std::getenv("MC_TENT_NPU_URMA_MOCK");
        if (mock != nullptr && mock[0] != '\0' && std::strcmp(mock, "0") != 0) {
            LOG(INFO) << "NPU URMA transport uses the loopback hcomm adapter";
            return createLoopbackHcommAdapter();
        }
    }
#endif
#ifdef TENT_HAS_REAL_HCOMM
    return std::make_shared<RealHcommAdapter>();
#else
    return std::make_shared<UnavailableHcommAdapter>();
#endif
}

}  // namespace npu_urma
}  // namespace tent
}  // namespace mooncake
