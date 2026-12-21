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

#include "tent/transport/npu_urma/edge_match.h"

namespace mooncake::tent::npu_urma {
namespace {

// The placeholder rule: a fullmesh peer is named by topo id, so the two edges
// match when each names the other's id.
bool npuLocalIdsMatch(const EdgeKey& stored, const EdgeKey& query) {
    if (stored.local_id < 0 || query.local_id < 0) return false;
    return stored.dst_eid == FormatNpuDstEid(query.local_id) &&
           query.dst_eid == FormatNpuDstEid(stored.local_id);
}

}  // namespace

EdgeKey MakeEdgeKey(const DiscoveredEndpoint& endpoint) {
    EdgeKey key;
    key.comm_id = endpoint.eid_hex;
    key.dst_eid = endpoint.dst_eid;
    key.plane = endpoint.plane;
    key.device_placement = !endpoint.host_placement;
    key.local_id = endpoint.matching_id;
    return key;
}

EdgeKey MakeEdgeKey(const DeviceMetadata& metadata) {
    EdgeKey key;
    key.comm_id = metadata.eid_hex;
    key.dst_eid = metadata.dst_eid;
    key.plane = metadata.plane;
    key.device_placement = !metadata.host_placement;
    key.local_id = metadata.matching_id;
    return key;
}

bool EdgeKeysMatch(const EdgeKey& local, const EdgeKey& remote) {
    const bool both_addressed =
        !remote.dst_eid.empty() && !local.comm_id.empty();
    if (local.device_placement != remote.device_placement) {
        // A mixed host/device pair is valid only on the exact URMA route:
        // remote.dst_eid must name the endpoint described by local.comm_id.
        return both_addressed && remote.dst_eid == local.comm_id &&
               remote.plane == local.plane;
    }

    // The stored remote key carries its dst_eid where the query carries the
    // local comm_id, so this single comparison is the address rule.
    const bool npu_hit = both_addressed &&
                         remote.dst_eid != local.comm_id &&
                         npuLocalIdsMatch(remote, local);
    if (both_addressed && remote.dst_eid != local.comm_id && !npu_hit) {
        return false;
    }
    if (!npu_hit && remote.plane != local.plane) return false;
    if (local.device_placement != remote.device_placement) return false;
    return true;
}

bool EdgePairUsable(const EdgeKey& local, const EdgeKey& remote) {
    return EdgeKeysMatch(local, remote) && EdgeKeysMatch(remote, local);
}

}  // namespace mooncake::tent::npu_urma
