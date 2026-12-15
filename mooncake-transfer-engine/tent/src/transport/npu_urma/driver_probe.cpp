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

#include "tent/transport/npu_urma/driver_probe.h"

#include <dlfcn.h>
#include <glog/logging.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <sstream>
#include <string>
#include <vector>

namespace mooncake {
namespace tent {
namespace npu_urma {
namespace {

constexpr size_t kEidBytes = 16;
constexpr size_t kMaxEidPerUrmaDevice = 32;
constexpr size_t kMaxUrmaDevicesPerNpu = 8;
constexpr size_t kSpodInfoBufferBytes = 256;

// DCMI main/sub command for the super pod information block.
constexpr uint32_t kDcmiMainCmdChipInfo = 12;
constexpr uint32_t kDcmiSubCmdSpodInfo = 1;

// DSMI main/sub command for the UB (URMA) device name. The value is a
// hardware-probed constant: it is absent from older CANN headers.
constexpr uint32_t kDsmiMainCmdUb = 62;
constexpr uint32_t kDsmiSubCmdUrmaName = 3;
constexpr size_t kUrmaNameCap = 64;

// Super pod information as reported by DCMI. The field order and width must
// match the driver; a short or unexpected block only degrades the fields.
struct DcmiSpodInfo {
    uint32_t sdid{0};
    uint32_t super_pod_size{0};
    uint32_t super_pod_id{0};
    uint32_t server_index{0};
    uint32_t chassis_id{0};
    uint32_t super_pod_type{0};
    uint32_t reserved[6]{};
};

struct DcmiUrmaEid {
    union {
        uint8_t raw[kEidBytes];
        struct {
            uint64_t subnet_prefix;
            uint64_t interface_id;
        } in6;
    };
};

struct DcmiUrmaEidInfo {
    DcmiUrmaEid eid;
    uint32_t eid_index;
};

// A dlopen'ed library with a symbol fallback chain. Every lookup clears
// dlerror so a missing optional symbol never leaks into the next lookup.
class DynamicLibrary {
   public:
    explicit DynamicLibrary(std::initializer_list<const char*> paths) {
        for (const char* path : paths) {
            if (path == nullptr) continue;
            handle_ = dlopen(path, RTLD_NOW | RTLD_LOCAL);
            if (handle_ != nullptr) {
                loaded_path_ = path;
                return;
            }
            (void)dlerror();
        }
    }

    ~DynamicLibrary() {
        if (handle_ != nullptr) dlclose(handle_);
    }

    DynamicLibrary(const DynamicLibrary&) = delete;
    DynamicLibrary& operator=(const DynamicLibrary&) = delete;

    [[nodiscard]] bool loaded() const noexcept { return handle_ != nullptr; }
    [[nodiscard]] const std::string& path() const noexcept {
        return loaded_path_;
    }

    template <typename Fn>
    [[nodiscard]] Fn symbol(const char* primary,
                            const char* fallback = nullptr) const {
        if (handle_ == nullptr) return nullptr;
        (void)dlerror();
        void* address = dlsym(handle_, primary);
        if (address == nullptr && fallback != nullptr) {
            (void)dlerror();
            address = dlsym(handle_, fallback);
        }
        (void)dlerror();
        return reinterpret_cast<Fn>(address);
    }

   private:
    void* handle_{nullptr};
    std::string loaded_path_;
};

// ACL runtime. Signatures follow CANN 9.x; the id conversion helpers have a
// documented fallback because the primary symbols are newer.
struct AclSymbols {
    using GetDeviceCountFn = int (*)(uint32_t*);
    using UserToPhyFn = int (*)(int32_t, int32_t*);
    using UserToLogicFn = int (*)(int32_t, int32_t*);
    using LogicToPhyFn = int (*)(int32_t, int32_t*);
    using PhyToLogicFn = int (*)(int32_t, int32_t*);

    GetDeviceCountFn get_device_count{nullptr};
    UserToPhyFn user_to_phy{nullptr};
    UserToLogicFn user_to_logic{nullptr};
    LogicToPhyFn logic_to_phy{nullptr};
    PhyToLogicFn phy_to_logic{nullptr};
};

struct DcmiSymbols {
    using InitFn = int (*)();
    using PhyToDevFn = int (*)(unsigned int, unsigned int*);
    using UrmaDeviceCntFn = int (*)(unsigned int, unsigned int*);
    using EidListFn = int (*)(unsigned int, unsigned int, void*, unsigned int*);
    using DeviceInfoFn = int (*)(unsigned int, unsigned int, unsigned int,
                                 void*, unsigned int*);
    using MainboardIdFn = int (*)(unsigned int, unsigned int*);

    InitFn init{nullptr};
    PhyToDevFn phy_to_dev{nullptr};
    UrmaDeviceCntFn urma_device_cnt{nullptr};
    EidListFn eid_list{nullptr};
    DeviceInfoFn device_info{nullptr};
    MainboardIdFn mainboard_id{nullptr};
};

struct DsmiSymbols {
    using DeviceInfoFn = int (*)(unsigned int, unsigned int, unsigned int,
                                 void*, unsigned int*);
    DeviceInfoFn device_info{nullptr};
};

struct DriverSymbols {
    AclSymbols acl;
    DcmiSymbols dcmi;
    DsmiSymbols dsmi;
    bool acl_loaded{false};
    bool dcmi_loaded{false};
    bool dsmi_loaded{false};
};

// Loaded once per process. Discovery is a startup path, so a single lazy
// load keeps the cost off every probe call.
const DriverSymbols& LoadDriverSymbols() {
    static const DriverSymbols symbols = [] {
        DriverSymbols loaded;
        {
            DynamicLibrary acl({"libacl_rt.so", "libascendcl.so", nullptr});
            loaded.acl_loaded = acl.loaded();
            loaded.acl.get_device_count =
                acl.symbol<AclSymbols::GetDeviceCountFn>("aclrtGetDeviceCount");
            loaded.acl.user_to_phy = acl.symbol<AclSymbols::UserToPhyFn>(
                "aclrtGetPhyDevIdByUserDevId", "aclrtGetPhyDevIdByLogicDevId");
            loaded.acl.user_to_logic = acl.symbol<AclSymbols::UserToLogicFn>(
                "aclrtGetLogicDevIdByUserDevId", "aclrtGetLogicDevIdByPhyDevId");
            loaded.acl.logic_to_phy = acl.symbol<AclSymbols::LogicToPhyFn>(
                "aclrtGetPhyDevIdByLogicDevId");
            loaded.acl.phy_to_logic = acl.symbol<AclSymbols::PhyToLogicFn>(
                "aclrtGetLogicDevIdByPhyDevId");
            if (!loaded.acl_loaded) {
                LOG(WARNING) << "[npu_urma] ACL runtime not loadable; device "
                                "discovery is unavailable";
            }
        }
        {
            DynamicLibrary dcmi({"libdcmi.so", nullptr});
            loaded.dcmi_loaded = dcmi.loaded();
            loaded.dcmi.init = dcmi.symbol<DcmiSymbols::InitFn>("dcmiv2_init");
            loaded.dcmi.phy_to_dev = dcmi.symbol<DcmiSymbols::PhyToDevFn>(
                "dcmiv2_get_dev_id_by_chip_phy_id",
                "dcmiv2_get_dev_id_from_chip_phyid");
            loaded.dcmi.urma_device_cnt =
                dcmi.symbol<DcmiSymbols::UrmaDeviceCntFn>(
                    "dcmiv2_get_urma_device_cnt");
            loaded.dcmi.eid_list = dcmi.symbol<DcmiSymbols::EidListFn>(
                "dcmiv2_get_eid_list_by_urma_dev_index");
            loaded.dcmi.device_info = dcmi.symbol<DcmiSymbols::DeviceInfoFn>(
                "dcmiv2_get_device_info");
            loaded.dcmi.mainboard_id =
                dcmi.symbol<DcmiSymbols::MainboardIdFn>(
                    "dcmiv2_get_mainboard_id");
            if (!loaded.dcmi_loaded) {
                LOG(WARNING) << "[npu_urma] libdcmi.so not loadable; device "
                                "EIDs are unavailable";
            }
        }
        {
            DynamicLibrary dsmi({"libdrvdsmi_host.so",
                                 "/usr/local/Ascend/driver/lib64/driver/"
                                 "libdrvdsmi_host.so",
                                 nullptr});
            loaded.dsmi_loaded = dsmi.loaded();
            loaded.dsmi.device_info = dsmi.symbol<DsmiSymbols::DeviceInfoFn>(
                "dsmi_get_device_info");
        }
        return loaded;
    }();
    return symbols;
}

bool isAllZero(const uint8_t* bytes, size_t length) {
    for (size_t i = 0; i < length; ++i) {
        if (bytes[i] != 0) return false;
    }
    return true;
}

int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string readCommandOutput(const std::string& command) {
    FILE* pipe = popen(command.c_str(), "r");
    if (pipe == nullptr) return {};
    std::string output;
    std::array<char, 512> buffer{};
    while (true) {
        const size_t read = std::fread(buffer.data(), 1, buffer.size(), pipe);
        if (read == 0) break;
        output.append(buffer.data(), read);
    }
    (void)pclose(pipe);
    return output;
}

bool matchesFilter(const ProbeOptions& options,
                   const DiscoveredEndpoint& endpoint) {
    if (options.device_filter.empty()) return true;
    for (const auto& name : options.device_filter) {
        if (name == endpoint.topology_name || name == endpoint.ub_device_name) {
            return true;
        }
    }
    return false;
}

void appendWarning(ProbeReport* report, std::string warning) {
    LOG(WARNING) << "[npu_urma] " << warning;
    if (report != nullptr) report->warnings.push_back(std::move(warning));
}

// Reads the UB device name of one driver logic id. A failure only removes a
// diagnostic field, so it never skips the edge.
std::string readUbDeviceName(const DriverSymbols& symbols, int32_t logic_id) {
    if (symbols.dsmi.device_info == nullptr || logic_id < 0) return {};
    char name[kUrmaNameCap];
    std::memset(name, 0, sizeof(name));
    unsigned int size = sizeof(name);
    const int rc = symbols.dsmi.device_info(
        static_cast<unsigned int>(logic_id), kDsmiMainCmdUb,
        kDsmiSubCmdUrmaName, name, &size);
    if (rc != 0 || name[0] == '\0') return {};
    return std::string(name);
}

void readSpodInfo(const DriverSymbols& symbols, unsigned int dev_id,
                  DiscoveredEndpoint& endpoint, ProbeReport* report) {
    if (symbols.dcmi.device_info == nullptr) return;
    std::array<uint8_t, kSpodInfoBufferBytes> buffer{};
    unsigned int size = static_cast<unsigned int>(buffer.size());
    const int rc = symbols.dcmi.device_info(dev_id, kDcmiMainCmdChipInfo,
                                            kDcmiSubCmdSpodInfo, buffer.data(),
                                            &size);
    if (rc != 0 || size < sizeof(DcmiSpodInfo)) {
        appendWarning(report,
                      "super pod information unavailable for dev " +
                          std::to_string(dev_id) + ", rc=" + std::to_string(rc));
        return;
    }
    DcmiSpodInfo info{};
    std::memcpy(&info, buffer.data(), sizeof(info));
    endpoint.super_pod_id = static_cast<int64_t>(info.super_pod_id);
    endpoint.server_id = static_cast<int64_t>(info.server_index);
}

void readMainboardId(const DriverSymbols& symbols, unsigned int dev_id,
                     DiscoveredEndpoint& endpoint) {
    if (symbols.dcmi.mainboard_id == nullptr) return;
    unsigned int mainboard = 0;
    if (symbols.dcmi.mainboard_id(dev_id, &mainboard) == 0) {
        endpoint.mainboard_id = static_cast<int64_t>(mainboard);
    }
}

Status probeDeviceEdges(const DriverSymbols& symbols,
                        const ProbeOptions& options,
                        std::vector<DiscoveredEndpoint>& endpoints,
                        ProbeReport* report) {
    if (symbols.acl.get_device_count == nullptr) {
        return Status::DeviceNotFound(
            "ACL runtime symbols are unavailable" LOC_MARK);
    }
    uint32_t device_count = 0;
    if (symbols.acl.get_device_count(&device_count) != 0 || device_count == 0) {
        return Status::DeviceNotFound("no visible NPU device" LOC_MARK);
    }

    if (symbols.dcmi.init != nullptr) {
        // dcmiv2_init may report a transient failure while the driver is
        // still coming up; a single retry keeps startup deterministic.
        if (symbols.dcmi.init() != 0 && symbols.dcmi.init() != 0) {
            appendWarning(report, "dcmiv2_init failed; device EIDs unavailable");
            return Status::DeviceNotFound("dcmiv2_init failed" LOC_MARK);
        }
    } else {
        return Status::DeviceNotFound("dcmiv2_init symbol missing" LOC_MARK);
    }

    for (uint32_t user_id = 0; user_id < device_count; ++user_id) {
        int32_t logic_id = -1;
        int32_t phy_id = -1;
        if (symbols.acl.user_to_logic != nullptr) {
            if (symbols.acl.user_to_logic(static_cast<int32_t>(user_id),
                                          &logic_id) != 0) {
                logic_id = -1;
            }
        }
        if (symbols.acl.user_to_phy != nullptr) {
            // Primary symbol maps a user id; the fallback maps a logic id, so
            // only the primary may be called with the user id.
            if (symbols.acl.user_to_phy(static_cast<int32_t>(user_id),
                                        &phy_id) != 0) {
                phy_id = -1;
            }
        }
        if (phy_id < 0 && logic_id >= 0 &&
            symbols.acl.logic_to_phy != nullptr) {
            if (symbols.acl.logic_to_phy(logic_id, &phy_id) != 0) {
                phy_id = -1;
            }
        }
        if (logic_id < 0) {
            appendWarning(report, "cannot resolve logic id for user device " +
                                      std::to_string(user_id));
            continue;
        }

        unsigned int dev_id = 0;
        if (symbols.dcmi.phy_to_dev == nullptr || phy_id < 0 ||
            symbols.dcmi.phy_to_dev(static_cast<unsigned int>(phy_id),
                                    &dev_id) != 0) {
            appendWarning(report, "cannot resolve DCMI device id for phy " +
                                      std::to_string(phy_id));
            continue;
        }

        unsigned int urma_device_count = 0;
        if (symbols.dcmi.urma_device_cnt == nullptr ||
            symbols.dcmi.urma_device_cnt(dev_id, &urma_device_count) != 0) {
            appendWarning(report, "URMA device count unavailable for dev " +
                                      std::to_string(dev_id));
            continue;
        }
        urma_device_count =
            std::min<unsigned int>(urma_device_count, kMaxUrmaDevicesPerNpu);

        const std::string ub_device_name =
            readUbDeviceName(symbols, logic_id);

        for (unsigned int index = 0; index < urma_device_count; ++index) {
            std::array<DcmiUrmaEidInfo, kMaxEidPerUrmaDevice> eids{};
            unsigned int eid_count = static_cast<unsigned int>(eids.size());
            if (symbols.dcmi.eid_list == nullptr ||
                symbols.dcmi.eid_list(dev_id, index, eids.data(),
                                      &eid_count) != 0) {
                appendWarning(report, "EID list unavailable for dev " +
                                          std::to_string(dev_id) +
                                          " urma index " +
                                          std::to_string(index));
                continue;
            }
            eid_count = std::min<unsigned int>(eid_count, eids.size());

            for (unsigned int e = 0; e < eid_count; ++e) {
                const DcmiUrmaEidInfo& entry = eids[e];
                if (isAllZero(entry.eid.raw, kEidBytes)) continue;

                DiscoveredEndpoint endpoint;
                endpoint.user_dev_id = static_cast<int32_t>(user_id);
                endpoint.logic_dev_id = logic_id;
                endpoint.phy_dev_id = phy_id;
                endpoint.eid_index = entry.eid_index;
                std::memcpy(endpoint.eid, entry.eid.raw, kEidBytes);
                endpoint.eid_hex = EidToHex(endpoint.eid);
                endpoint.info = DecodeEid(endpoint.eid);
                endpoint.ub_device_name = ub_device_name;
                endpoint.host_placement = false;
                readSpodInfo(symbols, dev_id, endpoint, report);
                readMainboardId(symbols, dev_id, endpoint);

                // UB CTP uses a plain device EID: port groups and scale-out
                // EIDs belong to other protocols or to a different path.
                if (endpoint.info.is_port_group ||
                    endpoint.info.is_scale_out) {
                    if (report != nullptr) ++report->skipped_edges;
                    continue;
                }

                endpoint.topology_name = "npu_urma:dev" +
                                         std::to_string(phy_id) + ":eid" +
                                         std::to_string(endpoint.eid_index);
                if (!matchesFilter(options, endpoint)) continue;
                endpoints.push_back(std::move(endpoint));
                if (report != nullptr) ++report->device_edges;
            }
        }
    }
    return Status::OK();
}

Status probeHostEdges(const ProbeOptions& options,
                      std::vector<DiscoveredEndpoint>& endpoints,
                      ProbeReport* report) {
    // urma_admin ships in either /usr/local/sbin or /usr/local/bin
    // depending on the installation; fall back to PATH last.
    std::string output;
    for (const char* candidate :
         {"/usr/local/sbin/urma_admin", "/usr/local/bin/urma_admin",
          "/usr/sbin/urma_admin", "/usr/bin/urma_admin"}) {
        output = readCommandOutput(std::string(candidate) + " show 2>/dev/null");
        if (!output.empty()) break;
    }
    if (output.empty()) {
        output = readCommandOutput("urma_admin show 2>/dev/null");
    }
    if (output.empty()) {
        appendWarning(report,
                      "urma_admin show produced no output; host endpoints "
                      "are unavailable");
        return Status::OK();
    }

    const std::vector<HostEidEntry> entries = ParseUrmaAdminOutput(output);
    if (entries.empty()) {
        appendWarning(report, "urma_admin output has no usable EID row");
        return Status::OK();
    }

    // One host edge per UDMA group that exposes a port-group EID: that is the
    // address a peer device endpoint can target.
    std::vector<std::string> seen_devices;
    for (const HostEidEntry& entry : entries) {
        if (!entry.is_port_group || !entry.link_up) continue;
        if (std::find(seen_devices.begin(), seen_devices.end(),
                      entry.device_name) != seen_devices.end()) {
            continue;
        }
        seen_devices.push_back(entry.device_name);

        DiscoveredEndpoint endpoint;
        if (!HexToEid(entry.eid_hex, endpoint.eid)) continue;
        endpoint.eid_hex = EidToHex(endpoint.eid);
        endpoint.info = DecodeEid(endpoint.eid);
        endpoint.host_placement = true;
        endpoint.ub_device_name = entry.device_name;
        endpoint.topology_name = "npu_urma:host:" + entry.device_name;
        if (!matchesFilter(options, endpoint)) continue;
        endpoints.push_back(std::move(endpoint));
        if (report != nullptr) ++report->host_edges;
    }
    return Status::OK();
}

}  // namespace

EndpointSpec DiscoveredEndpoint::spec() const {
    EndpointSpec result;
    result.protocol = kProtocolUbCtp;
    result.addr_type = kAddrTypeEid;
    std::memcpy(result.addr, eid, sizeof(result.addr));
    result.loc_type = host_placement ? kLocTypeHost : kLocTypeDevice;
    if (!host_placement) {
        result.dev_phy_id = phy_dev_id >= 0 ? static_cast<uint32_t>(phy_dev_id)
                                            : 0u;
        result.super_dev_id = super_device_id >= 0
                                  ? static_cast<uint32_t>(super_device_id)
                                  : 0u;
        result.server_idx =
            server_id >= 0 ? static_cast<uint32_t>(server_id) : 0u;
        result.super_pod_idx =
            super_pod_id >= 0 ? static_cast<uint32_t>(super_pod_id) : 0u;
    }
    return result;
}

std::string EidToHex(const uint8_t eid[16]) {
    static const char kDigits[] = "0123456789abcdef";
    std::string text;
    text.reserve(kEidBytes * 2);
    for (size_t i = 0; i < kEidBytes; ++i) {
        text.push_back(kDigits[(eid[i] >> 4) & 0x0F]);
        text.push_back(kDigits[eid[i] & 0x0F]);
    }
    return text;
}

bool HexToEid(const std::string& text, uint8_t eid[16]) {
    std::string digits;
    digits.reserve(kEidBytes * 2);
    for (char c : text) {
        if (c == ':' || c == ' ' || c == '-') continue;
        digits.push_back(c);
    }
    if (digits.size() != kEidBytes * 2) return false;
    for (size_t i = 0; i < kEidBytes; ++i) {
        const int high = hexValue(digits[i * 2]);
        const int low = hexValue(digits[i * 2 + 1]);
        if (high < 0 || low < 0) return false;
        eid[i] = static_cast<uint8_t>((high << 4) | low);
    }
    return true;
}

EidInfo DecodeEid(const uint8_t eid[16]) {
    EidInfo info;
    if (isAllZero(eid, kEidBytes)) return info;

    // Byte 6 (index 5) carries the port-group flag in its high nibble, the
    // io-die id in bit 0x4 and the physical port id in the low nibble.
    const uint8_t byte6 = eid[5];
    const uint8_t high = static_cast<uint8_t>(byte6 >> 4);
    const uint8_t low = static_cast<uint8_t>(byte6 & 0x0F);
    info.port_id = static_cast<int32_t>(low);
    info.die_id = (high & 0x4) != 0 ? 1 : 0;
    info.is_port_group = high == 0x3 || high == 0x7;
    // hcomm also treats port id 0x3F as a port group on some generations;
    // both rules are applied until the hardware behaviour is confirmed.
    if (info.port_id == 0x3F) info.is_port_group = true;

    // Scale-out EIDs (UBOE / UB_RTP) are filtered out: npu_urma only speaks
    // UB CTP. The mask follows the UBG EID filter used by the vendor stack
    // and must be confirmed on hardware.
    info.is_scale_out = (eid[7] & 0xC0) == 0x80;

    // The FE (UBEntity) id is not decoded here: npu_urma does not use it and
    // the encoding differs between generations.
    info.fe_id = -1;
    info.valid = true;
    return info;
}

std::vector<HostEidEntry> ParseUrmaAdminOutput(const std::string& text) {
    std::vector<HostEidEntry> entries;
    std::istringstream stream(text);
    std::string line;
    while (std::getline(stream, line)) {
        if (line.empty()) continue;
        if (line.find("---") != std::string::npos) continue;
        if (line.find("num") != std::string::npos &&
            line.find("ubep_dev") != std::string::npos) {
            continue;  // header row
        }
        if (line.find("eid") == std::string::npos) continue;

        std::istringstream fields(line);
        std::string num, device, tp_type, eid_name, eid_value, link;
        if (!(fields >> num >> device >> tp_type >> eid_name >> eid_value >>
              link)) {
            continue;
        }

        HostEidEntry entry;
        entry.device_name = device;
        uint8_t raw[kEidBytes]{};
        if (!HexToEid(eid_value, raw)) continue;
        entry.eid_hex = EidToHex(raw);
        entry.is_port_group = DecodeEid(raw).is_port_group;
        entry.link_up = link == "ACTIVE" || link == "UP";
        entries.push_back(std::move(entry));
    }
    return entries;
}

std::string ExtractCpuDieKey(const std::string& device_name) {
    // udmac1d1e2 -> c1d1
    std::string key;
    for (size_t i = 0; i + 1 < device_name.size(); ++i) {
        if (device_name[i] == 'c' || device_name[i] == 'd') {
            key.push_back(device_name[i]);
            key.push_back(device_name[i + 1]);
            ++i;
        }
    }
    if (key.size() != 4 || key[0] != 'c' || key[2] != 'd') return {};
    return key;
}

Status ProbeEndpoints(const ProbeOptions& options,
                      std::vector<DiscoveredEndpoint>& endpoints,
                      ProbeReport* report) {
    endpoints.clear();
    const DriverSymbols& symbols = LoadDriverSymbols();

    CHECK_STATUS(probeDeviceEdges(symbols, options, endpoints, report));
    if (options.enable_host_endpoint) {
        CHECK_STATUS(probeHostEdges(options, endpoints, report));
    }

    if (endpoints.empty()) {
        return Status::DeviceNotFound(
            "no usable UB CTP endpoint was discovered" LOC_MARK);
    }
    return Status::OK();
}

}  // namespace npu_urma
}  // namespace tent
}  // namespace mooncake
