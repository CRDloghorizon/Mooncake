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

#ifndef MOONCAKE_TENT_TRANSPORT_NPU_URMA_PARAMS_H_
#define MOONCAKE_TENT_TRANSPORT_NPU_URMA_PARAMS_H_

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "tent/common/config.h"
#include "tent/common/status.h"
#include "tent/transport/npu_urma/hcomm_adapter.h"

namespace mooncake::tent::npu_urma {

struct NpuUrmaParams {
    // Opt-in: the transport needs a 950/960 NPU and a working hcomm build.
    bool enable{false};
    std::vector<std::string> device_filter;

    // Each worker owns one channel of every endpoint it posts on, so
    // worker_count must not exceed channel_per_endpoint.
    uint32_t worker_count{6};
    uint32_t channel_per_endpoint{6};
    size_t max_endpoints{65536};

    size_t slice_size{64 * 1024};
    size_t max_slices_per_task{64 * 1024};
    uint32_t max_retries{8};
    uint32_t slice_timeout_ms{5000};
    uint32_t endpoint_cooldown_ms{1000};
    uint32_t handshake_timeout_ms{10000};
    // Maximum slices popped per worker iteration. Consecutive slices on one
    // channel share an AICPU launch before the worker drains it. The shared
    // outstanding budget is channel_per_endpoint * drain_batch.
    uint32_t drain_batch{16};

    // channelName prefix; the pair-sorted endpoint paths are appended so both
    // peers derive the same name.
    std::string channel_name_prefix{"tent"};
    // 0 keeps the hcomm defaults. When both are set, the host CPU engine
    // requires scq_depth >= 4 * sq_depth.
    uint32_t sq_depth{0};
    uint32_t scq_depth{0};
    uint32_t qos{kQosUnset};

    bool enable_host_endpoint{true};
    bool enable_bandwidth_estimation{true};

    // Reads every setting from transports/npu_urma/*. Numeric settings are
    // read as signed integers first so a negative value is rejected instead
    // of silently wrapping to an unsigned default.
    static Status FromConfig(const Config& config, NpuUrmaParams& output) {
        NpuUrmaParams parsed;

        CHECK_STATUS(readBool(config, "transports/npu_urma/enable",
                              parsed.enable, parsed.enable));
        CHECK_STATUS(readDeviceFilter(config, parsed.device_filter));

        CHECK_STATUS(readPositive(config, "transports/npu_urma/worker_count",
                                  parsed.worker_count, parsed.worker_count));
        CHECK_STATUS(readPositive(
            config, "transports/npu_urma/channel_per_endpoint",
            parsed.channel_per_endpoint, parsed.channel_per_endpoint));
        CHECK_STATUS(readPositive(config, "transports/npu_urma/max_endpoints",
                                  parsed.max_endpoints, parsed.max_endpoints));

        uint64_t slice_size = parsed.slice_size;
        CHECK_STATUS(readPositive(config, "transports/npu_urma/slice_size",
                                  slice_size, slice_size));
        if (slice_size > std::numeric_limits<uint32_t>::max()) {
            return Status::InvalidArgument(
                "transports/npu_urma/slice_size exceeds the hcomm transfer "
                "limit" LOC_MARK);
        }
        parsed.slice_size = static_cast<size_t>(slice_size);

        uint64_t max_slices = parsed.max_slices_per_task;
        CHECK_STATUS(readPositive(
            config, "transports/npu_urma/max_slices_per_task", max_slices,
            max_slices));
        parsed.max_slices_per_task = static_cast<size_t>(max_slices);

        CHECK_STATUS(readNonNegative(config, "transports/npu_urma/max_retries",
                                     parsed.max_retries, parsed.max_retries));
        CHECK_STATUS(readPositive(config, "transports/npu_urma/slice_timeout_ms",
                                  parsed.slice_timeout_ms,
                                  parsed.slice_timeout_ms));
        CHECK_STATUS(readPositive(
            config, "transports/npu_urma/endpoint_cooldown_ms",
            parsed.endpoint_cooldown_ms, parsed.endpoint_cooldown_ms));
        CHECK_STATUS(readPositive(
            config, "transports/npu_urma/handshake_timeout_ms",
            parsed.handshake_timeout_ms, parsed.handshake_timeout_ms));
        CHECK_STATUS(readPositive(config, "transports/npu_urma/drain_batch",
                                  parsed.drain_batch, parsed.drain_batch));

        CHECK_STATUS(readString(config,
                                "transports/npu_urma/channel_name_prefix",
                                parsed.channel_name_prefix,
                                parsed.channel_name_prefix));
        CHECK_STATUS(readNonNegative(config, "transports/npu_urma/sq_depth",
                                     parsed.sq_depth, parsed.sq_depth));
        CHECK_STATUS(readNonNegative(config, "transports/npu_urma/scq_depth",
                                     parsed.scq_depth, parsed.scq_depth));
        CHECK_STATUS(readNonNegative(config, "transports/npu_urma/qos",
                                     parsed.qos, parsed.qos));

        CHECK_STATUS(readBool(config,
                              "transports/npu_urma/enable_host_endpoint",
                              parsed.enable_host_endpoint,
                              parsed.enable_host_endpoint));
        CHECK_STATUS(readBool(config,
                              "transports/npu_urma/enable_bandwidth_estimation",
                              parsed.enable_bandwidth_estimation,
                              parsed.enable_bandwidth_estimation));

        if (parsed.worker_count > parsed.channel_per_endpoint) {
            return Status::InvalidArgument(
                "transports/npu_urma/worker_count must not exceed "
                "channel_per_endpoint: each worker owns one channel" LOC_MARK);
        }

        output = std::move(parsed);
        return Status::OK();
    }

   private:
    template <typename T>
    static Status readPositive(const Config& config, const char* key,
                               T default_value, T& output) {
        const json value = config.get<json>(key, json());
        if (value.is_null()) {
            output = default_value;
            return Status::OK();
        }
        if (!value.is_number_integer()) {
            return Status::InvalidArgument(std::string(key) +
                                           " must be a positive integer" LOC_MARK);
        }
        int64_t signed_value = 0;
        try {
            signed_value = value.get<int64_t>();
        } catch (...) {
            return Status::InvalidArgument(std::string(key) +
                                           " is outside the supported range" LOC_MARK);
        }
        if (signed_value <= 0 ||
            static_cast<uint64_t>(signed_value) >
                static_cast<uint64_t>(std::numeric_limits<T>::max())) {
            return Status::InvalidArgument(std::string(key) +
                                           " must be a positive integer in the "
                                           "supported range" LOC_MARK);
        }
        output = static_cast<T>(signed_value);
        return Status::OK();
    }

    template <typename T>
    static Status readNonNegative(const Config& config, const char* key,
                                  T default_value, T& output) {
        const json value = config.get<json>(key, json());
        if (value.is_null()) {
            output = default_value;
            return Status::OK();
        }
        if (!value.is_number_integer()) {
            return Status::InvalidArgument(
                std::string(key) + " must be a non-negative integer" LOC_MARK);
        }
        int64_t signed_value = 0;
        try {
            signed_value = value.get<int64_t>();
        } catch (...) {
            return Status::InvalidArgument(std::string(key) +
                                           " is outside the supported range" LOC_MARK);
        }
        if (signed_value < 0 ||
            static_cast<uint64_t>(signed_value) >
                static_cast<uint64_t>(std::numeric_limits<T>::max())) {
            return Status::InvalidArgument(
                std::string(key) +
                " must be a non-negative integer in the supported range" LOC_MARK);
        }
        output = static_cast<T>(signed_value);
        return Status::OK();
    }

    static Status readBool(const Config& config, const char* key,
                           bool default_value, bool& output) {
        const json value = config.get<json>(key, json());
        if (value.is_null()) {
            output = default_value;
            return Status::OK();
        }
        if (!value.is_boolean()) {
            return Status::InvalidArgument(std::string(key) +
                                           " must be a boolean" LOC_MARK);
        }
        output = value.get<bool>();
        return Status::OK();
    }

    static Status readString(const Config& config, const char* key,
                             const std::string& default_value,
                             std::string& output) {
        const json value = config.get<json>(key, json());
        if (value.is_null()) {
            output = default_value;
            return Status::OK();
        }
        if (!value.is_string()) {
            return Status::InvalidArgument(std::string(key) +
                                           " must be a string" LOC_MARK);
        }
        output = value.get<std::string>();
        if (output.empty()) {
            return Status::InvalidArgument(std::string(key) +
                                           " must not be empty" LOC_MARK);
        }
        return Status::OK();
    }

    static Status readDeviceFilter(const Config& config,
                                   std::vector<std::string>& output) {
        static constexpr const char* kKey =
            "transports/npu_urma/device_filter";
        const json value = config.get<json>(kKey, json());
        if (value.is_null()) {
            output.clear();
            return Status::OK();
        }

        std::vector<std::string> parsed;
        if (value.is_string()) {
            parsed.push_back(value.get<std::string>());
        } else if (value.is_array()) {
            for (const auto& entry : value) {
                if (!entry.is_string()) {
                    return Status::InvalidArgument(
                        "transports/npu_urma/device_filter entries must be "
                        "strings" LOC_MARK);
                }
                parsed.push_back(entry.get<std::string>());
            }
        } else {
            return Status::InvalidArgument(
                "transports/npu_urma/device_filter must be a string or string "
                "array" LOC_MARK);
        }

        for (const auto& name : parsed) {
            if (name.empty()) {
                return Status::InvalidArgument(
                    "transports/npu_urma/device_filter entries must not be "
                    "empty" LOC_MARK);
            }
        }
        output = std::move(parsed);
        return Status::OK();
    }
};

}  // namespace mooncake::tent::npu_urma

#endif  // MOONCAKE_TENT_TRANSPORT_NPU_URMA_PARAMS_H_
