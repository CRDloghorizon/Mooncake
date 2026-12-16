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

#ifndef MOONCAKE_TENT_TRANSPORT_NPU_URMA_TOPOLOGY_ATTRS_H_
#define MOONCAKE_TENT_TRANSPORT_NPU_URMA_TOPOLOGY_ATTRS_H_

#include <cstdint>
#include <string>
#include <unordered_map>

#include "tent/common/status.h"
#include "tent/runtime/topology.h"
#include "tent/transport/npu_urma/driver_probe.h"

namespace mooncake::tent::npu_urma {

// What a peer needs to know about one published endpoint. The full
// EndpointSpec travels in the bootstrap envelope, so this only carries the
// fields used for path selection and diagnostics.
struct DeviceMetadata {
    Topology::NicID topology_id{-1};
    std::string name;
    uint32_t protocol{0};
    bool host_placement{false};
    std::string eid_hex;
    uint32_t eid_index{0};
    std::string ub_device_name;
    int32_t phy_device_id{-1};
    // Edge fields. A peer only selects this endpoint when its own edge names
    // `eid_hex` as dst_eid, so they travel with the published device.
    std::string dst_eid;
    std::string plane;
    int32_t matching_id{-1};
};

std::string encodeDeviceMetadata(Topology::NicID topology_id,
                                 const DiscoveredEndpoint& device);
Status decodeDeviceMetadata(const std::string& encoded, DeviceMetadata& out);

// Writes the namespaced keys consumed by Topology::NicEntry::device_attrs.
void encodeTopologyDeviceAttributes(
    const DiscoveredEndpoint& device, int device_index,
    std::unordered_map<std::string, std::string>& attrs);

}  // namespace mooncake::tent::npu_urma

#endif  // MOONCAKE_TENT_TRANSPORT_NPU_URMA_TOPOLOGY_ATTRS_H_
