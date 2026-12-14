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

#ifndef MOONCAKE_TENT_TRANSPORT_NPU_URMA_DEVICE_SELECTION_H_
#define MOONCAKE_TENT_TRANSPORT_NPU_URMA_DEVICE_SELECTION_H_

#include "tent/transport/npu_urma/driver_probe.h"

namespace mooncake::tent::npu_urma {

[[nodiscard]] inline bool isHostEndpoint(const DiscoveredEndpoint& device) {
    return device.host_placement;
}

// Ordering used when several local endpoints can reach the same peer: a
// device endpoint is preferred over a host endpoint because a device-to-device
// path avoids the host staging hop. Ties keep discovery order, so this is a
// strict weak ordering usable with std::stable_sort.
[[nodiscard]] inline bool preferDeviceEndpoint(const DiscoveredEndpoint& a,
                                               const DiscoveredEndpoint& b) {
    return !a.host_placement && b.host_placement;
}

}  // namespace mooncake::tent::npu_urma

#endif  // MOONCAKE_TENT_TRANSPORT_NPU_URMA_DEVICE_SELECTION_H_
