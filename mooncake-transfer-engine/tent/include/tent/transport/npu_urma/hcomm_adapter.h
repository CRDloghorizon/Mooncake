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

#ifndef MOONCAKE_TENT_TRANSPORT_NPU_URMA_HCOMM_ADAPTER_H_
#define MOONCAKE_TENT_TRANSPORT_NPU_URMA_HCOMM_ADAPTER_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "tent/common/status.h"

// Thin boundary over the hcomm host-side API (UB CTP / URMA CTP).
//
// The interface deliberately mirrors hcomm instead of introducing a generic
// neutral model: hcomm is already a thin wrapper over URMA, and the built-in
// URMA channel has no completion queue, no per-WR token and no notify. The
// adapter therefore owns exactly four things that the native API does not
// provide:
//
//   1. per-channel ordered tokens and completion aggregation;
//   2. a channel lifetime table (ChannelHandle is a plain uint64_t);
//   3. error normalization from HcommResult / HcclResult to tent::Status;
//   4. a mock injection point so the data path can be tested without hardware.
//
// The engine follows the endpoint placement, the way the vendor stack picks
// it: a device endpoint runs on COMM_ENGINE_AICPU_TS and a host endpoint on
// COMM_ENGINE_CPU. A thread-scheduler engine has no implicit current thread,
// so every AICPU_TS channel owns one thread handle from HcommThreadAlloc and
// every operation is issued on it; host CPU channels use thread 0.
//
// No hcomm header is included here; hcomm_adapter.cpp and the AICPU kernel
// are the only components that call hcomm.

namespace mooncake {
namespace tent {
namespace npu_urma {

// Native handles never escape through this interface. Handles are reference
// counted so a slice can keep a memory handle alive until its completion has
// been dispatched.
class OpaqueHandle {
   public:
    OpaqueHandle() = default;
    virtual ~OpaqueHandle() = default;

    OpaqueHandle(const OpaqueHandle&) = delete;
    OpaqueHandle& operator=(const OpaqueHandle&) = delete;

    [[nodiscard]] virtual bool valid() const noexcept = 0;
};

class Context : public OpaqueHandle {
   public:
    // Port the endpoint listens on when it acts as the socket server. Zero
    // means the endpoint has not been asked for a port yet.
    [[nodiscard]] virtual uint16_t listenPort() const noexcept = 0;
};

class Channel : public OpaqueHandle {
   public:
    // Stable identity for logs and for the channel lifetime table.
    [[nodiscard]] virtual uint64_t id() const noexcept = 0;
};

class MemHandle : public OpaqueHandle {
   public:
    [[nodiscard]] virtual uint64_t address() const noexcept = 0;
    [[nodiscard]] virtual uint64_t length() const noexcept = 0;
};

using ContextPtr = std::shared_ptr<Context>;
using ChannelPtr = std::shared_ptr<Channel>;
using MemHandlePtr = std::shared_ptr<MemHandle>;

// Values mirror hcomm's CommProtocol / CommAddrType / EndpointLocType so the
// adapter can copy them into EndpointDesc without a translation table.
inline constexpr uint32_t kProtocolUbCtp = 4;      // COMM_PROTOCOL_UB_CTP
inline constexpr uint32_t kAddrTypeEid = 3;        // COMM_ADDR_TYPE_EID
inline constexpr uint32_t kLocTypeDevice = 0;      // ENDPOINT_LOC_TYPE_DEVICE
inline constexpr uint32_t kLocTypeHost = 1;        // ENDPOINT_LOC_TYPE_HOST
inline constexpr uint32_t kRoleClient = 0;         // HCOMM_SOCKET_ROLE_CLIENT
inline constexpr uint32_t kRoleServer = 1;         // HCOMM_SOCKET_ROLE_SERVER
inline constexpr uint32_t kQosUnset = 0xFFFFFFFFu;

// One endpoint identity. Only the fields npu_urma fills are modelled.
struct EndpointSpec {
    uint32_t protocol{kProtocolUbCtp};
    uint32_t addr_type{kAddrTypeEid};
    uint8_t addr[16]{};  // EID raw bytes
    uint32_t loc_type{kLocTypeDevice};
    int32_t user_dev_id{-1};
    uint32_t dev_phy_id{0};
    uint32_t super_dev_id{0};
    uint32_t server_idx{0};
    uint32_t super_pod_idx{0};
};

// One channel description. exchangeAllMems is always true because the
// built-in URMA channel cannot take memory handles from the descriptor;
// notifyNum is not exposed because that channel builds no notify.
struct ChannelSpec {
    EndpointSpec remote;
    uint32_t role{kRoleClient};
    uint16_t port{0};  // 0 selects the endpoint default listen port
    std::string name;  // channelName; both peers must use the same value
    uint32_t sq_depth{0};
    uint32_t scq_depth{0};
    uint32_t qos{kQosUnset};
};

enum class Op : uint8_t {
    kWrite,
    kRead,
};

// One one-sided operation. hcomm does not carry a token, so the adapter
// assigns one and matches completions by submission order per channel.
struct Xfer {
    Op op{Op::kWrite};
    uint64_t local_addr{0};   // WRITE: src; READ: dst
    uint64_t remote_addr{0};  // WRITE: dst; READ: src
    uint64_t length{0};
    uint64_t token{0};        // must be non-zero
};

struct Completed {
    uint64_t token{0};
    int32_t native_status{0};  // Zero means successful device execution.
};

struct ChannelStatus {
    bool ready{false};
    bool connecting{false};
    bool failed{false};
    int32_t native{0};
};

struct Limits {
    uint64_t max_write_size{0};
    uint64_t max_read_size{0};
};

class HcommAdapter {
   public:
    virtual ~HcommAdapter() = default;

    [[nodiscard]] virtual bool available() const noexcept = 0;

    // Process-wide runtime. Reference counted by the implementation so
    // several transports in one process share one runtime lease.
    virtual Status initialize() = 0;
    virtual Status shutdown() = 0;

    virtual Status openEndpoint(const EndpointSpec& spec,
                                ContextPtr& context) = 0;
    // close/unregister/destroy reset the caller's pointer only after the
    // provider released the native resource. A busy or failed release leaves
    // the handle intact so the caller can retry; a null handle is a no-op.
    virtual Status closeEndpoint(ContextPtr& context) = 0;
    virtual Status listenPort(const ContextPtr& context, uint16_t& port) = 0;
    // Reported limits are informational: the built-in URMA channel already
    // slices by the device limits internally, so the adapter never splits.
    virtual Status limits(const ContextPtr& context, Limits& limits) = 0;

    // Local registration only. Remote memory is exchanged by the hcomm
    // channel handshake, so there is no export/import in this interface.
    virtual Status registerMemory(const ContextPtr& context, uint64_t address,
                                  uint64_t length, bool device_memory,
                                  const std::string& tag,
                                  MemHandlePtr& handle) = 0;
    virtual Status unregisterMemory(MemHandlePtr& handle) = 0;

    // createChannels only creates the channels; the connection is driven by
    // driveChannels until the whole batch reports ready.
    virtual Status createChannels(const ContextPtr& context,
                                  const std::vector<ChannelSpec>& specs,
                                  std::vector<ChannelPtr>& channels) = 0;
    virtual Status driveChannels(const std::vector<ChannelPtr>& channels,
                                 std::vector<ChannelStatus>& statuses) = 0;
    // Non-atomic and per channel: a failure leaves the remaining handles in
    // `channels` so the caller can retry exactly the ones still alive.
    virtual Status destroyChannels(std::vector<ChannelPtr>& channels) = 0;

    // Data path. Every operation is issued on the thread handle the channel
    // owns; a channel must not be used from two caller threads at once.
    //
    // On a native post error `posted` is the number of leading requests that
    // were accepted; those must still be completed through poll().
    virtual Status post(const ChannelPtr& channel,
                        const std::vector<Xfer>& xfers, size_t& posted) = 0;
    // Appends the currently completed token prefix in submission order. An
    // empty list means no new completions, not an empty channel. Errors give
    // no completion guarantee and must not release buffers. fence() followed
    // by poll() provides the final drain during quiesce.
    virtual Status poll(const ChannelPtr& channel,
                        std::vector<Completed>& completed) = 0;
    virtual Status fence(const ChannelPtr& channel) = 0;
};

// Returns the loopback adapter when TENT_NPU_URMA_MOCK_ADAPTER is defined and
// MC_TENT_NPU_URMA_MOCK is set to a non-empty value other than "0"; otherwise
// the real hcomm implementation when TENT_HAS_REAL_HCOMM is defined; otherwise
// a stub whose operational methods report Status::NotImplemented.
std::shared_ptr<HcommAdapter> createDefaultHcommAdapter();

}  // namespace npu_urma
}  // namespace tent
}  // namespace mooncake

#endif  // MOONCAKE_TENT_TRANSPORT_NPU_URMA_HCOMM_ADAPTER_H_
