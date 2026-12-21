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
#include <map>
#include <set>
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
// A device endpoint is never "any EID of the card": a UB CTP channel only
// comes up when the local address is the mesh port that is physically wired
// to the peer, and the peer endpoint carries the EID of the port on the other
// end of the same wire. Edges are therefore generated the way the vendor
// stack generates them:
//
//   1. the driver topology file (edge_list) says which "<die>/<port>" of which
//      device is wired to which "<die>/<port>" of which peer;
//   2. every visible device maps its own "<die>/<port>" to the EID DCMI
//      reports for it;
//   3. one edge per wired port pair: comm_id = local port EID, dst_eid = peer
//      port EID.
//
// Both ends of a wire must agree, which is what the edge matcher checks.
//
// Every native entry point is dlopen'ed with a symbol fallback chain, and a
// missing symbol only degrades the corresponding field. A single unavailable
// item skips that edge with a warning; only "no device at all" is an error.
//
// Only UB CTP device and host endpoints are produced. Other protocols, CLOS
// gateway edges and cross-node topology are deliberately out of scope.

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

// One entry of the driver topology file (the "edge_list" array).
struct TopoLink {
    int32_t net_layer{0};
    std::string link_type;  // PEER2PEER, PEER2NET
    std::string topo_type;  // 1DMESH, CLOS
    int32_t local_a{0};
    int32_t local_b{0};
    int32_t remote_a{-1};
    int32_t remote_b{-1};
    std::vector<std::string> local_a_ports;  // "<die>/<port>"
    std::vector<std::string> local_b_ports;
};

struct TopoData {
    std::vector<TopoLink> links;
    std::string path;  // file the links were parsed from
};

// Mesh port EIDs of one device: "<die>/<port>" -> 32 hex characters.
using MeshPortEids = std::map<std::string, std::string>;

// One wired port pair. `comm_id` is the address the local endpoint is created
// with; `dst_eid` is the address the peer endpoint must be created with.
struct UbCtpEdge {
    std::string comm_id;
    std::string dst_eid;
    int32_t peer_id{-1};  // topology id of the peer device
};

// Input of GenerateD2DEdges.
struct D2DEdgeInput {
    const TopoData* topo{nullptr};
    // Mesh port EIDs of every device this process can see, keyed by physical
    // device id.
    const std::map<int32_t, MeshPortEids>* rootinfos{nullptr};
    int32_t phy_id{-1};        // device the edges are generated for
    bool fm16{false};          // 16-card fullmesh: peers are named by topo id
    int32_t fm16_topo_id{-1};  // topo id of phy_id when fm16 is set
    // Links that cannot be turned into edges are recorded here instead of
    // failing the whole device.
    std::vector<std::string>* warnings{nullptr};
};

// One candidate endpoint. `spec()` is what the adapter turns into an hcomm
// EndpointDesc; the remaining fields are diagnostics and topology attributes.
struct DiscoveredEndpoint {
    // Identity. ACL exposes user ids; DCMI/DSMI expect the driver logic id.
    int32_t user_dev_id{-1};
    int32_t logic_dev_id{-1};
    int32_t phy_dev_id{-1};

    // Address. For a device endpoint this is the edge comm_id: the EID of the
    // local mesh port that is wired to `dst_eid`.
    uint8_t eid[16]{};
    uint32_t eid_index{0};
    std::string eid_hex;  // 32 hex characters, no separators

    // Decoded EID fields.
    EidInfo info{};

    // Edge. `dst_eid` is the peer address this endpoint can reach: a 32 hex
    // EID, or the "npu:<topo id>" placeholder of a 16-card fullmesh. It is
    // empty for a host endpoint, which is not wired to one device.
    std::string dst_eid;
    // Always empty for a direct device-to-device edge; kept so the matcher
    // can compare it with a peer that publishes planes.
    std::string plane;
    // Matching id: the physical device id, or the fullmesh topo id when the
    // edge uses the "npu:" placeholder.
    int32_t matching_id{-1};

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
    // Topology file used to wire device edges. Empty selects the driver file
    // that matches the mainboard id, or MC_TENT_NPU_URMA_TOPO_PATH when that
    // variable is set; the environment is used so topology discovery and the
    // transport, which both probe, always agree on the edges.
    std::string topo_path;
};

struct ProbeReport {
    size_t device_edges{0};
    size_t host_edges{0};
    std::string topo_path;
    bool fm16{false};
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

// "<die>/<port>" key of a mesh port.
std::string MakeDiePortKey(int32_t die_id, int32_t port);

// Parses "<die>/<port>". The die must be 0 or 1 and the port must be
// non-negative; the whole string must be consumed.
bool ParseDiePort(const std::string& port_str, int32_t& die_id, int32_t& port);

// Resolves the fullmesh die of one NPU from the first port of its first
// net_layer=0 topology link, matching the vendor host-route generator.
bool ResolveMeshDieIdFromTopo(const TopoData& data, int32_t npu_id,
                              int32_t& mesh_die_id);

// Selects the unique host-route device EID on the non-mesh die. Server
// products use a standalone non-PG EID; other products use the PG EID of a
// 2 physical + 1 PG group. Groups are keyed by URMA device index.
bool SelectHostRemoteEid(
    const std::map<unsigned int, std::vector<std::string>>& eid_groups,
    bool is_server, int32_t mesh_die_id, std::string& remote_eid);

// Reads and parses a driver topology file.
Status ParseTopoFile(const std::string& path, TopoData& data);

// Selects the topology file of a product form inside `topo_dir`. Returns an
// empty string for an unknown mainboard id or a missing file.
std::string ResolveTopoFile(uint32_t mainboard_id, uint32_t super_pod_type,
                            const std::string& topo_dir);

// Collects the mesh port keys the topology wires to `npu_id`.
void CollectMeshPortKeys(const TopoData& data, int32_t npu_id,
                         std::set<std::string>& mesh_port_keys);

// Maps the mesh ports of one device to their EIDs. Port-group EIDs and ports
// above 8 are not mesh ports, and a port that resolves to two different EIDs
// is an error.
Status CollectMeshPortEids(const std::vector<std::string>& eid_hex_list,
                           const std::set<std::string>& mesh_port_keys,
                           MeshPortEids& port_to_eid);

// A 16-card fullmesh has fullmesh links and no CLOS links.
bool IsFm16Topo(const TopoData& data);

// Formats a 16-card fullmesh peer topo id as dst_eid.
std::string FormatNpuDstEid(int32_t topo_id);

// Whether dst_eid is a canonical "npu:<topo id 0-15>" placeholder.
bool IsNpuPlaceholderDstEid(const std::string& dst_eid);

// Generates the direct device-to-device edges of one device.
Status GenerateD2DEdges(const D2DEdgeInput& input,
                        std::vector<UbCtpEdge>& edges);

// One `urma_admin show` row.
struct HostEidEntry {
    std::string device_name;  // udma name, e.g. udmac1d1e2
    std::string eid_hex;      // 32 hex characters
    bool is_port_group{false};
    bool link_up{false};
};

// Ordered `urma_admin show` commands. Standard installation paths are tried
// before the PATH lookup.
const std::vector<std::string>& UrmaAdminShowCommands();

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
