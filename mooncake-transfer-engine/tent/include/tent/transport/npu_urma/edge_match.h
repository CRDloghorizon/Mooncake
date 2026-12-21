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

#ifndef MOONCAKE_TENT_TRANSPORT_NPU_URMA_EDGE_MATCH_H_
#define MOONCAKE_TENT_TRANSPORT_NPU_URMA_EDGE_MATCH_H_

#include <cstdint>
#include <string>

#include "tent/transport/npu_urma/driver_probe.h"
#include "tent/transport/npu_urma/topology_attrs.h"

// Edge matching for the NPU URMA transport.
//
// A UB CTP channel only comes up when both endpoints sit on the two ends of
// the same wire, so an endpoint is usable for a peer only when the peer's
// dst_eid is exactly the address the local endpoint was created with. That is
// the rule the vendor stack applies:
//
//   * the remote edge is keyed by its dst_eid, the local edge is queried by
//     its comm_id, and the two must be equal;
//   * a 16-card fullmesh names its peers by topo id ("npu:<id>") instead of by
//     EID, and then the two edges must name each other's topo id;
//   * direct D2D edges require equal placement and plane; a mixed host/device
//     URMA route requires complementary placement and reciprocal EIDs;
//
// The vendor matcher runs on the connect initiator only, because its server
// resolves the pair from the client's request. Both TENT peers create their
// own channel, so a usable pair must satisfy the rule in both directions.

namespace mooncake::tent::npu_urma {

// The fields of an edge the matcher compares.
struct EdgeKey {
    std::string comm_id;  // address the endpoint is created with
    std::string dst_eid;  // address the peer endpoint must be created with
    std::string plane;
    bool device_placement{true};
    int32_t local_id{-1};  // physical device id, or fullmesh topo id
};

[[nodiscard]] EdgeKey MakeEdgeKey(const DiscoveredEndpoint& endpoint);
[[nodiscard]] EdgeKey MakeEdgeKey(const DeviceMetadata& metadata);

// One direction of the vendor rule: can `local` reach the endpoint `remote`
// describes?
[[nodiscard]] bool EdgeKeysMatch(const EdgeKey& local, const EdgeKey& remote);

// Both directions, which is what a channel between two TENT peers needs.
[[nodiscard]] bool EdgePairUsable(const EdgeKey& local, const EdgeKey& remote);

}  // namespace mooncake::tent::npu_urma

#endif  // MOONCAKE_TENT_TRANSPORT_NPU_URMA_EDGE_MATCH_H_
