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

#ifndef MOONCAKE_TENT_TRANSPORT_NPU_URMA_DRIVER_PROBE_H_
#define MOONCAKE_TENT_TRANSPORT_NPU_URMA_DRIVER_PROBE_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "tent/common/status.h"
#include "tent/transport/npu_urma/hcomm_adapter.h"

// Self-contained endpoint discovery for the NPU URMA transport.
//
// hcomm requires the caller to supply an EndpointDesc and provides no
// discovery of its own, so this layer reads the driver directly:
//
//   * device side: ACL runtime for user/logic/phy device ids, DCMI for the
//     URMA EID list, super pod / server / mainboard information, and DSMI for
//     the UB device name;
//   * host side: `urma_admin show` for the host UDMA EIDs (no driver API
//     exposes them), plus DSMI for the UB device name used to pair a host
//     port group with a device.
//
// Every native entry point is dlopen'ed with a symbol fallback chain, and a
// missing symbol only degrades the corresponding field. A single unavailable
// item skips that edge with a warning; only "no device at all" is an error.
//
// Only UB CTP device and host endpoints are produced. Other protocols, the
// hardware topology files and cross-node topology are deliberately out of
// scope.

namespace mooncake {
namespace tent {
namespace npu_urma {

// Decoded EID fields. The EID is a 128-bit application address whose byte 6
// carries the port group flag, the io-die id and the physical port id.
struct EidInfo {
    int32_t die_id{-1};
    int32_t port_id{-1};
    int32_t fe_id{-1};
    bool is_port_group{false};
    bool is_scale_out{false};  // UBOE / UB_RTP
    bool valid{false};
};

// One candidate edge. `spec()` is what the adapter turns into an hcomm
// EndpointDesc; the remaining fields are diagnostics and topology attributes.
struct DiscoveredEndpoint {
    // Identity. ACL exposes user ids; DCMI/DSMI expect the driver logic id.
    int32_t user_dev_id{-1};
    int32_t logic_dev_id{-1};
    int32_t phy_dev_id{-1};

    // Address.
    uint8_t eid[16]{};
    uint32_t eid_index{0};
    std::string eid_hex;  // 32 hex characters, no separators

    // Decoded EID fields.
    EidInfo info{};

    // Location. -1 means the driver did not report the value.
    int64_t super_device_id{-1};
    int64_t super_pod_id{-1};
    int64_t server_id{-1};
    int64_t mainboard_id{-1};

    // Placement and naming.
    bool host_placement{false};
    std::string ub_device_name;  // DSMI main command 62 / sub command 3
    std::string topology_name;   // stable TENT-side identity

    [[nodiscard]] EndpointSpec spec() const;
};

struct ProbeOptions {
    // Empty means "no filter". A name matches when it equals the topology
    // name or the UB device name.
    std::vector<std::string> device_filter;
    // Host endpoints come from `urma_admin show`, which is a process-level
    // command; disable it for device-only deployments.
    bool enable_host_endpoint{true};
};

struct ProbeReport {
    size_t device_edges{0};
    size_t host_edges{0};
    size_t skipped_edges{0};
    std::vector<std::string> warnings;
};

// Discovers every usable UB CTP edge. Returns an error only when no device is
// visible at all; every other gap skips one edge and records a warning.
Status ProbeEndpoints(const ProbeOptions& options,
                      std::vector<DiscoveredEndpoint>& endpoints,
                      ProbeReport* report = nullptr);

// Pure helpers, exposed for unit tests.

// Formats 16 raw bytes as 32 lowercase hex characters.
std::string EidToHex(const uint8_t eid[16]);

// Accepts 32 hex characters, with or without ':' separators.
bool HexToEid(const std::string& text, uint8_t eid[16]);

// Decodes byte 6 of an EID. Never touches the driver.
EidInfo DecodeEid(const uint8_t eid[16]);

// One `urma_admin show` row.
struct HostEidEntry {
    std::string device_name;  // udma name, e.g. udmac1d1e2
    std::string eid_hex;      // 32 hex characters
    bool is_port_group{false};
    bool link_up{false};
};

// Parses `urma_admin show` output. Rows look like
//   0 udmac0d1e2 UB eid0 0000:0000:003f:0200:0010:0000:df08:0b00 ACTIVE
// Header rows, separator rows and rows without an eid are skipped.
std::vector<HostEidEntry> ParseUrmaAdminOutput(const std::string& text);

// Extracts the "cXdY" key of a UB device name such as udmac1d1e2 -> c1d1.
// Returns an empty string when the name does not follow that pattern.
std::string ExtractCpuDieKey(const std::string& device_name);

}  // namespace npu_urma
}  // namespace tent
}  // namespace mooncake

#endif  // MOONCAKE_TENT_TRANSPORT_NPU_URMA_DRIVER_PROBE_H_
