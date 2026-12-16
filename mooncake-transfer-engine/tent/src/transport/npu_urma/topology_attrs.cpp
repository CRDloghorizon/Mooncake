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

#include "tent/transport/npu_urma/topology_attrs.h"

#include <string>

#include "tent/thirdparty/nlohmann/json.h"

namespace mooncake::tent::npu_urma {
namespace {

using json = nlohmann::json;

}  // namespace

std::string encodeDeviceMetadata(Topology::NicID topology_id,
                                 const DiscoveredEndpoint& device) {
    json value = {{"schema_version", 1},
                  {"topology_id", topology_id},
                  {"name", device.topology_name},
                  {"protocol", device.spec().protocol},
                  {"placement", device.host_placement ? "host" : "device"},
                  {"eid", device.eid_hex},
                  {"eid_index", device.eid_index},
                  {"ub_device_name", device.ub_device_name},
                  {"phy_device_id", device.phy_dev_id},
                  {"dst_eid", device.dst_eid},
                  {"plane", device.plane},
                  {"matching_id", device.matching_id}};
    return value.dump();
}

Status decodeDeviceMetadata(const std::string& encoded, DeviceMetadata& out) {
    try {
        auto value = json::parse(encoded);
        if (!value.is_object()) {
            return Status::InvalidMetadataType(
                "NPU URMA device metadata is not an object" LOC_MARK);
        }
        if (value.value("schema_version", 0u) != 1u) {
            return Status::InvalidMetadataType(
                "unsupported NPU URMA device metadata schema" LOC_MARK);
        }
        out.topology_id = value.value("topology_id", -1);
        out.name = value.value("name", std::string{});
        out.protocol = value.value("protocol", 0u);
        out.host_placement = value.value("placement", std::string{}) == "host";
        out.eid_hex = value.value("eid", std::string{});
        out.eid_index = value.value("eid_index", 0u);
        out.ub_device_name = value.value("ub_device_name", std::string{});
        out.phy_device_id = value.value("phy_device_id", -1);
        out.dst_eid = value.value("dst_eid", std::string{});
        out.plane = value.value("plane", std::string{});
        out.matching_id = value.value("matching_id", -1);
    } catch (const std::exception& e) {
        return Status::MalformedJson(
            std::string("malformed NPU URMA device metadata: ") + e.what() +
            LOC_MARK);
    }
    if (out.topology_id < 0 || out.name.empty()) {
        return Status::InvalidMetadataType(
            "NPU URMA device metadata is missing its identity" LOC_MARK);
    }
    return Status::OK();
}

void encodeTopologyDeviceAttributes(
    const DiscoveredEndpoint& device, int device_index,
    std::unordered_map<std::string, std::string>& attrs) {
    attrs["npu_urma.native_name"] = device.topology_name;
    attrs["npu_urma.device_index"] = std::to_string(device_index);
    attrs["npu_urma.eid_index"] = std::to_string(device.eid_index);
    attrs["npu_urma.eid"] = device.eid_hex;
    attrs["npu_urma.dst_eid"] = device.dst_eid;
    attrs["npu_urma.protocol"] = "ub_ctp";
    attrs["npu_urma.placement"] = device.host_placement ? "host" : "device";
    attrs["npu_urma.ub_device_name"] = device.ub_device_name;
    attrs["npu_urma.phy_device_id"] = std::to_string(device.phy_dev_id);
    attrs["npu_urma.discovery_active"] = "1";
}

}  // namespace mooncake::tent::npu_urma
