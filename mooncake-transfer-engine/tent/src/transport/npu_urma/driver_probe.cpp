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
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "tent/thirdparty/nlohmann/json.h"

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

// Driver topology directory and the link vocabulary of its files.
constexpr const char* kDefaultTopoDir = "/usr/local/Ascend/driver/topo/950";
constexpr const char* kLinkTypePeer2Peer = "PEER2PEER";
constexpr const char* kTopoType1DMesh = "1DMESH";
constexpr const char* kTopoTypeClos = "CLOS";

// Mesh port bounds, as encoded in EID byte 6.
constexpr int32_t kPortMaxValue = 8;
constexpr int32_t kTopoDieIdMax = 1;

// 16-card fullmesh: the topology names peers by topo id, not by device id.
constexpr const char* kNpuDstEidPrefix = "npu:";
constexpr size_t kNpuDstEidPrefixLen = 4;
constexpr int32_t kFm16LogicIdMax = 7;
constexpr int32_t kFm16HighGroupOffset = 8;
constexpr int32_t kFm16TopoIdMax = kFm16LogicIdMax + kFm16HighGroupOffset;

// Mainboard ids of the product forms that ship a topology file.
constexpr uint32_t kMainboardIdPod1 = 0x3;
constexpr uint32_t kMainboardIdPod2 = 0x5;
constexpr uint32_t kMainboardIdPod3 = 0x7;
constexpr uint32_t kMainboardIdPc16a = 0x2D;
constexpr uint32_t kMainboardIdPc16b = 0x2F;
constexpr uint32_t kMainboardIdSp1 = 0x44;
constexpr uint32_t kMainboardIdSp2 = 0x46;
constexpr uint32_t kMainboardIdSp3 = 0x48;
constexpr uint32_t kMainboardIdServerMin1 = 0x21;
constexpr uint32_t kMainboardIdServerMax1 = 0x2B;
constexpr uint32_t kMainboardIdServerMin2 = 0x40;
constexpr uint32_t kMainboardIdServerMax2 = 0x46;
// Only these server ids switch file on super_pod_type.
constexpr uint32_t kMainboardIdServerType1 = 0x23;
constexpr uint32_t kMainboardIdServer8Pmesh = 0x25;
constexpr uint32_t kMainboardIdServer8PmeshUboe = 0x27;
constexpr uint32_t kMainboardIdServer8PmeshNosp = 0x29;
constexpr uint32_t kMainboardIdServer8PmeshNospUboe = 0x2B;
constexpr uint32_t kSuperPodTypeServer16Fm = 3;

constexpr const char* kTopoFileAtlas950 = "atlas_950_1.json";
constexpr const char* kTopoFileAtlas950Pc16 = "atlas_950_2.json";
constexpr const char* kTopoFileAtlas850 = "atlas_850_1.json";
constexpr const char* kTopoFileAtlas8502 = "atlas_850_2.json";
constexpr const char* kTopoFileSp1 = "atlas_850_3.json";
constexpr const char* kTopoFileSp2 = "atlas_550EL_100.json";
constexpr const char* kTopoFileSp3 = "atlas_550EL_200.json";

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

bool fileExists(const std::string& path) {
    std::ifstream file(path);
    return file.is_open();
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

// Everything discovery reads about one visible device.
struct DeviceRecord {
    int32_t user_id{-1};
    int32_t logic_id{-1};
    int32_t phy_id{-1};
    // DCMI device id, which is the driver logic id.
    unsigned int dcmi_dev_id{0};
    std::string ub_device_name;
    std::vector<std::string> eid_hex_list;  // every non-zero EID
    std::map<std::string, uint32_t> eid_index_by_hex;
    std::map<std::string, unsigned int> eid_urma_index_by_hex;
    int64_t super_pod_id{-1};
    int64_t server_index{-1};
    int64_t mainboard_id{-1};
    uint32_t super_pod_type{0};
};

void readSpodInfo(const DriverSymbols& symbols, unsigned int dev_id,
                  DeviceRecord& record, ProbeReport* report) {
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
    record.super_pod_id = static_cast<int64_t>(info.super_pod_id);
    record.server_index = static_cast<int64_t>(info.server_index);
    record.super_pod_type = info.super_pod_type;
}

void readMainboardId(const DriverSymbols& symbols, unsigned int dev_id,
                     DeviceRecord& record) {
    if (symbols.dcmi.mainboard_id == nullptr) return;
    unsigned int mainboard = 0;
    if (symbols.dcmi.mainboard_id(dev_id, &mainboard) == 0) {
        record.mainboard_id = static_cast<int64_t>(mainboard);
    }
}

void readEidList(const DriverSymbols& symbols, unsigned int dev_id,
                 DeviceRecord& record, ProbeReport* report) {
    unsigned int urma_device_count = 0;
    if (symbols.dcmi.urma_device_cnt == nullptr ||
        symbols.dcmi.urma_device_cnt(dev_id, &urma_device_count) != 0) {
        appendWarning(report, "URMA device count unavailable for dev " +
                                  std::to_string(dev_id));
        return;
    }
    urma_device_count =
        std::min<unsigned int>(urma_device_count, kMaxUrmaDevicesPerNpu);

    for (unsigned int index = 0; index < urma_device_count; ++index) {
        std::array<DcmiUrmaEidInfo, kMaxEidPerUrmaDevice> eids{};
        unsigned int eid_count = static_cast<unsigned int>(eids.size());
        if (symbols.dcmi.eid_list == nullptr ||
            symbols.dcmi.eid_list(dev_id, index, eids.data(), &eid_count) !=
                0) {
            appendWarning(report, "EID list unavailable for dev " +
                                      std::to_string(dev_id) +
                                      " urma index " + std::to_string(index));
            continue;
        }
        eid_count = std::min<unsigned int>(eid_count, eids.size());

        for (unsigned int e = 0; e < eid_count; ++e) {
            const DcmiUrmaEidInfo& entry = eids[e];
            if (isAllZero(entry.eid.raw, kEidBytes)) continue;
            const std::string hex = EidToHex(entry.eid.raw);
            record.eid_hex_list.push_back(hex);
            record.eid_index_by_hex.emplace(hex, entry.eid_index);
            record.eid_urma_index_by_hex.emplace(hex, index);
        }
    }
}

// Reads every device this process can see. A device that cannot be resolved
// is skipped with a warning; an empty result is an error.
Status collectDevices(const DriverSymbols& symbols, ProbeReport* report,
                      std::vector<DeviceRecord>& records) {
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
        DeviceRecord record;
        record.user_id = static_cast<int32_t>(user_id);
        if (symbols.acl.user_to_logic != nullptr &&
            symbols.acl.user_to_logic(static_cast<int32_t>(user_id),
                                      &record.logic_id) != 0) {
            record.logic_id = -1;
        }
        if (symbols.acl.user_to_phy != nullptr &&
            symbols.acl.user_to_phy(static_cast<int32_t>(user_id),
                                    &record.phy_id) != 0) {
            record.phy_id = -1;
        }
        if (record.phy_id < 0 && record.logic_id >= 0 &&
            symbols.acl.logic_to_phy != nullptr) {
            if (symbols.acl.logic_to_phy(record.logic_id, &record.phy_id) !=
                0) {
                record.phy_id = -1;
            }
        }
        if (record.phy_id < 0) {
            appendWarning(report, "cannot resolve the physical id of user "
                                  "device " +
                                      std::to_string(user_id));
            continue;
        }
        if (symbols.dcmi.phy_to_dev == nullptr ||
            symbols.dcmi.phy_to_dev(static_cast<unsigned int>(record.phy_id),
                                    &record.dcmi_dev_id) != 0) {
            appendWarning(report, "cannot resolve DCMI device id for phy " +
                                      std::to_string(record.phy_id));
            continue;
        }

        record.ub_device_name = readUbDeviceName(symbols, record.logic_id);
        readSpodInfo(symbols, record.dcmi_dev_id, record, report);
        readMainboardId(symbols, record.dcmi_dev_id, record);
        readEidList(symbols, record.dcmi_dev_id, record, report);
        records.push_back(std::move(record));
    }

    if (records.empty()) {
        return Status::DeviceNotFound(
            "no visible NPU device could be resolved" LOC_MARK);
    }
    return Status::OK();
}

// Topo id of a device on a 16-card fullmesh: the driver logic id, shifted by
// eight on the second server of the super pod.
bool mapFm16TopoId(const DeviceRecord& record, int32_t& topo_id) {
    if (record.dcmi_dev_id > static_cast<unsigned int>(kFm16LogicIdMax)) {
        return false;
    }
    if (record.server_index != 0 && record.server_index != 1) return false;
    topo_id = static_cast<int32_t>(record.dcmi_dev_id);
    if (record.server_index == 1) topo_id += kFm16HighGroupOffset;
    return true;
}

Status probeDeviceEdges(const DriverSymbols& symbols,
                        const ProbeOptions& options,
                        std::vector<DiscoveredEndpoint>& endpoints,
                        ProbeReport* report) {
    std::vector<DeviceRecord> records;
    CHECK_STATUS(collectDevices(symbols, report, records));

    // Every device of a node shares the mainboard, so the first resolved
    // device selects the topology file.
    std::string topo_path = options.topo_path;
    if (topo_path.empty()) {
        for (const auto& record : records) {
            if (record.mainboard_id < 0) continue;
            topo_path = ResolveTopoFile(
                static_cast<uint32_t>(record.mainboard_id),
                record.super_pod_type, kDefaultTopoDir);
            break;
        }
    }
    if (topo_path.empty()) {
        return Status::DeviceNotFound(
            "no driver topology file matches this mainboard; set "
            "MC_TENT_NPU_URMA_TOPO_PATH" LOC_MARK);
    }

    TopoData topo;
    CHECK_STATUS(ParseTopoFile(topo_path, topo));
    const bool fm16 = IsFm16Topo(topo);
    if (report != nullptr) {
        report->topo_path = topo.path;
        report->fm16 = fm16;
    }

    // Map the mesh ports of every visible device to their EIDs. A peer that
    // is not visible simply produces no edge.
    std::map<int32_t, MeshPortEids> rootinfos;
    std::map<int32_t, int32_t> topo_id_by_phy;
    for (const auto& record : records) {
        int32_t topo_id = record.phy_id;
        if (fm16 && !mapFm16TopoId(record, topo_id)) {
            appendWarning(report,
                          "cannot resolve the fullmesh topo id of phy " +
                              std::to_string(record.phy_id) + ", logic " +
                              std::to_string(record.dcmi_dev_id) +
                              ", server_index " +
                              std::to_string(record.server_index));
            continue;
        }
        std::set<std::string> mesh_port_keys;
        CollectMeshPortKeys(topo, topo_id, mesh_port_keys);
        if (mesh_port_keys.empty()) {
            appendWarning(report, "the topology wires no fullmesh port to phy " +
                                      std::to_string(record.phy_id));
            continue;
        }
        MeshPortEids port_to_eid;
        auto status = CollectMeshPortEids(record.eid_hex_list, mesh_port_keys,
                                          port_to_eid);
        if (!status.ok()) {
            appendWarning(report, "phy " + std::to_string(record.phy_id) +
                                      ": " + status.ToString());
            continue;
        }
        if (port_to_eid.empty()) {
            appendWarning(report, "no fullmesh port EID for phy " +
                                      std::to_string(record.phy_id));
            continue;
        }
        topo_id_by_phy.emplace(record.phy_id, topo_id);
        rootinfos.emplace(record.phy_id, std::move(port_to_eid));
    }

    for (const auto& record : records) {
        auto rootinfo = rootinfos.find(record.phy_id);
        if (rootinfo == rootinfos.end()) continue;

        D2DEdgeInput input;
        input.topo = &topo;
        input.rootinfos = &rootinfos;
        input.phy_id = record.phy_id;
        input.fm16 = fm16;
        if (fm16) input.fm16_topo_id = topo_id_by_phy[record.phy_id];
        std::vector<std::string> edge_warnings;
        input.warnings = &edge_warnings;

        std::vector<UbCtpEdge> edges;
        auto status = GenerateD2DEdges(input, edges);
        for (auto& warning : edge_warnings) {
            appendWarning(report, std::move(warning));
        }
        if (!status.ok()) {
            appendWarning(report, "phy " + std::to_string(record.phy_id) +
                                      ": " + status.ToString());
            continue;
        }

        for (const auto& edge : edges) {
            DiscoveredEndpoint endpoint;
            endpoint.user_dev_id = record.user_id;
            endpoint.logic_dev_id = record.logic_id;
            endpoint.phy_dev_id = record.phy_id;
            if (!HexToEid(edge.comm_id, endpoint.eid)) continue;
            endpoint.eid_hex = EidToHex(endpoint.eid);
            auto index = record.eid_index_by_hex.find(edge.comm_id);
            endpoint.eid_index =
                index == record.eid_index_by_hex.end() ? 0 : index->second;
            endpoint.info = DecodeEid(endpoint.eid);
            endpoint.dst_eid = edge.dst_eid;
            // The vendor stack keys a direct edge by the physical device id
            // and switches to the topo id only for a placeholder peer.
            endpoint.matching_id = IsNpuPlaceholderDstEid(edge.dst_eid)
                                       ? topo_id_by_phy[record.phy_id]
                                       : record.phy_id;
            endpoint.super_pod_id = record.super_pod_id;
            endpoint.server_id = record.server_index;
            endpoint.mainboard_id = record.mainboard_id;
            endpoint.host_placement = false;
            endpoint.ub_device_name = record.ub_device_name;
            endpoint.topology_name = "npu_urma:dev" +
                                     std::to_string(record.phy_id) + ":eid" +
                                     std::to_string(endpoint.eid_index);
            if (!matchesFilter(options, endpoint)) continue;
            endpoints.push_back(std::move(endpoint));
            if (report != nullptr) ++report->device_edges;
        }
    }
    return Status::OK();
}

bool isProductServer(uint32_t mainboard_id);

bool selectHostRemoteEid(const DeviceRecord& record, int32_t mesh_die_id,
                         std::string& remote_eid) {
    if (record.mainboard_id < 0) return false;
    std::map<unsigned int, std::vector<std::string>> groups;
    for (const auto& hex : record.eid_hex_list) {
        const auto index = record.eid_urma_index_by_hex.find(hex);
        if (index == record.eid_urma_index_by_hex.end()) continue;
        groups[index->second].push_back(hex);
    }
    return SelectHostRemoteEid(
        groups, isProductServer(static_cast<uint32_t>(record.mainboard_id)),
        mesh_die_id, remote_eid);
}

DiscoveredEndpoint makeHostRouteEndpoint(const DeviceRecord& record,
                                         const std::string& comm_id,
                                         const std::string& dst_eid,
                                         bool host_placement) {
    DiscoveredEndpoint endpoint;
    endpoint.user_dev_id = record.user_id;
    endpoint.logic_dev_id = record.logic_id;
    endpoint.phy_dev_id = record.phy_id;
    if (!HexToEid(comm_id, endpoint.eid)) return endpoint;
    endpoint.eid_hex = EidToHex(endpoint.eid);
    const auto index = record.eid_index_by_hex.find(comm_id);
    endpoint.eid_index =
        index == record.eid_index_by_hex.end() ? 0 : index->second;
    endpoint.info = DecodeEid(endpoint.eid);
    endpoint.dst_eid = dst_eid;
    endpoint.matching_id = record.phy_id;
    endpoint.super_pod_id = record.super_pod_id;
    endpoint.server_id = record.server_index;
    endpoint.mainboard_id = record.mainboard_id;
    endpoint.host_placement = host_placement;
    endpoint.ub_device_name = record.ub_device_name;
    endpoint.topology_name =
        host_placement
            ? "npu_urma:host:" + record.ub_device_name
            : "npu_urma:dev" + std::to_string(record.phy_id) +
                  ":d2h:eid" + std::to_string(endpoint.eid_index);
    return endpoint;
}

Status probeHostEdges(const DriverSymbols& symbols,
                      const ProbeOptions& options,
                      std::vector<DiscoveredEndpoint>& endpoints,
                      ProbeReport* report) {
    std::string output;
    for (const auto& command : UrmaAdminShowCommands()) {
        output = readCommandOutput(command);
        if (!output.empty()) break;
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
    std::map<std::string, HostEidEntry> host_by_ub_name;
    for (const auto& entry : entries) {
        if (entry.is_port_group && entry.link_up) {
            host_by_ub_name.emplace(entry.device_name, entry);
        }
    }

    std::vector<DeviceRecord> records;
    CHECK_STATUS(collectDevices(symbols, report, records));
    std::string topo_path = options.topo_path;
    if (topo_path.empty()) {
        for (const auto& record : records) {
            if (record.mainboard_id < 0) continue;
            topo_path = ResolveTopoFile(
                static_cast<uint32_t>(record.mainboard_id),
                record.super_pod_type, kDefaultTopoDir);
            break;
        }
    }
    if (topo_path.empty()) {
        return Status::DeviceNotFound(
            "no driver topology file matches this mainboard; set "
            "MC_TENT_NPU_URMA_TOPO_PATH" LOC_MARK);
    }
    TopoData topo;
    CHECK_STATUS(ParseTopoFile(topo_path, topo));

    for (const auto& record : records) {
        const auto host = host_by_ub_name.find(record.ub_device_name);
        if (host == host_by_ub_name.end()) continue;
        int32_t mesh_die_id = -1;
        if (!ResolveMeshDieIdFromTopo(topo, record.phy_id, mesh_die_id)) {
            appendWarning(report, "no fullmesh die for host-route device " +
                                      record.ub_device_name);
            continue;
        }
        std::string remote_eid;
        if (!selectHostRemoteEid(record, mesh_die_id, remote_eid)) {
            appendWarning(report, "no unique non-mesh-die host-route device "
                                  "EID for " +
                                      record.ub_device_name);
            continue;
        }

        // HIXL route_data: host local_eid -> device remote_eid, and the
        // reciprocal device remote_eid -> host local_eid.
        auto host_endpoint = makeHostRouteEndpoint(
            record, host->second.eid_hex, remote_eid, true);
        if (!host_endpoint.eid_hex.empty() && matchesFilter(options, host_endpoint)) {
            endpoints.push_back(std::move(host_endpoint));
            if (report != nullptr) ++report->host_edges;
        }
        auto device_endpoint = makeHostRouteEndpoint(
            record, remote_eid, host->second.eid_hex, false);
        if (!device_endpoint.eid_hex.empty() &&
            matchesFilter(options, device_endpoint)) {
            endpoints.push_back(std::move(device_endpoint));
            if (report != nullptr) ++report->device_edges;
        }
    }
    return Status::OK();
}

bool needsServer16FmTopoType(uint32_t mainboard_id) {
    switch (mainboard_id) {
        case kMainboardIdServerType1:
        case kMainboardIdServer8Pmesh:
        case kMainboardIdServer8PmeshUboe:
        case kMainboardIdServer8PmeshNosp:
        case kMainboardIdServer8PmeshNospUboe:
            return true;
        default:
            return false;
    }
}

bool isProductServer(uint32_t mainboard_id) {
    return (mainboard_id >= kMainboardIdServerMin1 &&
            mainboard_id <= kMainboardIdServerMax1 && (mainboard_id % 2 == 1)) ||
           (mainboard_id >= kMainboardIdServerMin2 &&
            mainboard_id <= kMainboardIdServerMax2 && (mainboard_id % 2 == 0));
}

bool matchProductForm(uint32_t mainboard_id, uint32_t super_pod_type,
                      std::string& topo_file_name) {
    switch (mainboard_id) {
        case kMainboardIdPod1:
        case kMainboardIdPod2:
        case kMainboardIdPod3:
            topo_file_name = kTopoFileAtlas950;
            return true;
        case kMainboardIdPc16a:
        case kMainboardIdPc16b:
            topo_file_name = kTopoFileAtlas950Pc16;
            return true;
        case kMainboardIdSp1:
            topo_file_name = kTopoFileSp1;
            return true;
        case kMainboardIdSp2:
            topo_file_name = kTopoFileSp2;
            return true;
        case kMainboardIdSp3:
            topo_file_name = kTopoFileSp3;
            return true;
        default:
            break;
    }
    if (isProductServer(mainboard_id)) {
        const bool use_16fm = needsServer16FmTopoType(mainboard_id) &&
                              super_pod_type == kSuperPodTypeServer16Fm;
        topo_file_name = use_16fm ? kTopoFileAtlas8502 : kTopoFileAtlas850;
        return true;
    }
    return false;
}

bool parsePortsFromJson(const nlohmann::json& edge, const char* key,
                        std::vector<std::string>& ports) {
    if (!edge.contains(key) || !edge[key].is_array()) return false;
    for (const auto& port : edge[key]) {
        if (port.is_string()) ports.push_back(port.get<std::string>());
    }
    return true;
}

// The mesh ports of one side of a link, or nullptr when the link is not a
// fullmesh link of that device.
const std::vector<std::string>* meshPortsForNpu(const TopoLink& link,
                                                int32_t npu_id) {
    if (link.topo_type != kTopoType1DMesh) return nullptr;
    if (link.local_a == npu_id) return &link.local_a_ports;
    if (link.local_b == npu_id) return &link.local_b_ports;
    return nullptr;
}

}  // namespace

EndpointSpec DiscoveredEndpoint::spec() const {
    EndpointSpec result;
    result.protocol = kProtocolUbCtp;
    result.addr_type = kAddrTypeEid;
    std::memcpy(result.addr, eid, sizeof(result.addr));
    result.loc_type = host_placement ? kLocTypeHost : kLocTypeDevice;
    result.user_dev_id = user_dev_id;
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

std::string MakeDiePortKey(int32_t die_id, int32_t port) {
    return std::to_string(die_id) + "/" + std::to_string(port);
}

bool ParseDiePort(const std::string& port_str, int32_t& die_id,
                  int32_t& port) {
    const size_t slash = port_str.find('/');
    if (slash == std::string::npos || slash == 0 ||
        slash + 1 >= port_str.size()) {
        return false;
    }
    try {
        size_t parsed_die = 0;
        size_t parsed_port = 0;
        const int die = std::stoi(port_str.substr(0, slash), &parsed_die);
        const int value = std::stoi(port_str.substr(slash + 1), &parsed_port);
        if (parsed_die != slash ||
            parsed_port != port_str.size() - (slash + 1)) {
            return false;
        }
        if (die < 0 || die > kTopoDieIdMax || value < 0) return false;
        die_id = die;
        port = value;
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

bool ResolveMeshDieIdFromTopo(const TopoData& data, int32_t npu_id,
                              int32_t& mesh_die_id) {
    for (const auto& link : data.links) {
        if (link.net_layer != 0) continue;
        const std::vector<std::string>* ports = nullptr;
        if (link.local_a == npu_id) {
            ports = &link.local_a_ports;
        } else if (link.local_b == npu_id) {
            ports = &link.local_b_ports;
        } else {
            continue;
        }
        if (ports->empty()) return false;
        int32_t port = -1;
        return ParseDiePort(ports->front(), mesh_die_id, port);
    }
    return false;
}

bool SelectHostRemoteEid(
    const std::map<unsigned int, std::vector<std::string>>& eid_groups,
    bool is_server, int32_t mesh_die_id, std::string& remote_eid) {
    remote_eid.clear();
    if (mesh_die_id < 0 || mesh_die_id > kTopoDieIdMax) return false;
    const int32_t non_mesh_die = 1 - mesh_die_id;
    std::vector<std::string> candidates;
    for (const auto& [index, entries] : eid_groups) {
        if (is_server) {
            if (entries.size() != 1) continue;
            uint8_t raw[kEidBytes]{};
            if (!HexToEid(entries.front(), raw)) continue;
            const EidInfo info = DecodeEid(raw);
            if (info.die_id == non_mesh_die && !info.is_port_group) {
                candidates.push_back(entries.front());
            }
            continue;
        }
        if (entries.size() != 3) continue;
        for (const auto& hex : entries) {
            uint8_t raw[kEidBytes]{};
            if (!HexToEid(hex, raw)) continue;
            const EidInfo info = DecodeEid(raw);
            if (info.die_id == non_mesh_die && info.is_port_group) {
                candidates.push_back(hex);
            }
        }
    }
    if (candidates.size() != 1) return false;
    remote_eid = candidates.front();
    return true;
}

Status ParseTopoFile(const std::string& path, TopoData& data) {
    data.links.clear();
    data.path.clear();

    std::ifstream file(path);
    if (!file.is_open()) {
        return Status::InvalidArgument("cannot open topology file " + path +
                                       LOC_MARK);
    }

    nlohmann::json document;
    try {
        file >> document;
    } catch (const std::exception& e) {
        return Status::MalformedJson(std::string("malformed topology file ") +
                                     path + ": " + e.what() + LOC_MARK);
    }
    if (!document.contains("edge_list") || !document["edge_list"].is_array() ||
        document["edge_list"].empty()) {
        return Status::MalformedJson("topology file " + path +
                                     " has no edge_list" LOC_MARK);
    }

    for (const auto& edge : document["edge_list"]) {
        TopoLink link;
        try {
            link.net_layer = edge.value("net_layer", 0);
            link.link_type = edge.value("link_type", std::string{});
            link.topo_type = edge.value("topo_type", std::string{});
            link.local_a = edge.value("local_a", 0);
            link.local_b = edge.value("local_b", 0);
            link.remote_a = edge.value("remote_a", -1);
            link.remote_b = edge.value("remote_b", -1);
        } catch (const std::exception& e) {
            return Status::MalformedJson(std::string("malformed topology "
                                                     "edge in ") +
                                         path + ": " + e.what() + LOC_MARK);
        }
        parsePortsFromJson(edge, "local_a_ports", link.local_a_ports);
        parsePortsFromJson(edge, "local_b_ports", link.local_b_ports);
        data.links.push_back(std::move(link));
    }

    data.path = path;
    return Status::OK();
}

std::string ResolveTopoFile(uint32_t mainboard_id, uint32_t super_pod_type,
                            const std::string& topo_dir) {
    std::string file_name;
    if (!matchProductForm(mainboard_id, super_pod_type, file_name)) {
        return {};
    }
    const std::string full_path = topo_dir + "/" + file_name;
    if (!fileExists(full_path)) return {};
    return full_path;
}

void CollectMeshPortKeys(const TopoData& data, int32_t npu_id,
                         std::set<std::string>& mesh_port_keys) {
    mesh_port_keys.clear();
    for (const auto& link : data.links) {
        const std::vector<std::string>* ports = meshPortsForNpu(link, npu_id);
        if (ports == nullptr) continue;
        for (const auto& port_str : *ports) {
            int32_t die_id = -1;
            int32_t port = -1;
            if (!ParseDiePort(port_str, die_id, port)) continue;
            mesh_port_keys.insert(MakeDiePortKey(die_id, port));
        }
    }
}

Status CollectMeshPortEids(const std::vector<std::string>& eid_hex_list,
                           const std::set<std::string>& mesh_port_keys,
                           MeshPortEids& port_to_eid) {
    port_to_eid.clear();
    for (const auto& eid_hex : eid_hex_list) {
        uint8_t raw[kEidBytes]{};
        if (!HexToEid(eid_hex, raw)) continue;
        const EidInfo info = DecodeEid(raw);
        if (!info.valid || info.is_port_group) continue;
        if (info.port_id < 0 || info.port_id > kPortMaxValue) continue;
        const std::string key = MakeDiePortKey(info.die_id, info.port_id);
        if (mesh_port_keys.count(key) == 0) continue;

        auto existing = port_to_eid.find(key);
        if (existing == port_to_eid.end()) {
            port_to_eid.emplace(key, eid_hex);
            continue;
        }
        if (existing->second != eid_hex) {
            return Status::InternalError(
                "fullmesh port " + key + " resolves to two different EIDs" +
                LOC_MARK);
        }
    }
    return Status::OK();
}

bool IsFm16Topo(const TopoData& data) {
    bool has_mesh = false;
    for (const auto& link : data.links) {
        if (link.topo_type == kTopoTypeClos) return false;
        if (link.topo_type == kTopoType1DMesh) has_mesh = true;
    }
    return has_mesh;
}

std::string FormatNpuDstEid(int32_t topo_id) {
    return std::string(kNpuDstEidPrefix) + std::to_string(topo_id);
}

bool IsNpuPlaceholderDstEid(const std::string& dst_eid) {
    if (dst_eid.size() <= kNpuDstEidPrefixLen ||
        dst_eid.compare(0, kNpuDstEidPrefixLen, kNpuDstEidPrefix) != 0) {
        return false;
    }
    const std::string suffix = dst_eid.substr(kNpuDstEidPrefixLen);
    // Canonical decimal: no leading zero, at most two digits, at most 15.
    if (suffix.empty() || suffix.size() > 2 ||
        (suffix[0] == '0' && suffix.size() != 1)) {
        return false;
    }
    int32_t value = 0;
    for (const char digit : suffix) {
        if (digit < '0' || digit > '9') return false;
        value = value * 10 + (digit - '0');
    }
    return value <= kFm16TopoIdMax;
}

Status GenerateD2DEdges(const D2DEdgeInput& input,
                        std::vector<UbCtpEdge>& edges) {
    edges.clear();
    if (input.topo == nullptr || input.rootinfos == nullptr) {
        return Status::InvalidArgument(
            "D2D edge generation needs a topology and rootinfos" LOC_MARK);
    }
    if (input.phy_id < 0) {
        return Status::InvalidArgument(
            "D2D edge generation needs a device id" LOC_MARK);
    }

    const auto self_it = input.rootinfos->find(input.phy_id);
    if (self_it == input.rootinfos->end() || self_it->second.empty()) {
        if (input.warnings != nullptr) {
            input.warnings->push_back("no fullmesh port for phy " +
                                      std::to_string(input.phy_id));
        }
        return Status::OK();
    }
    const MeshPortEids& self = self_it->second;
    const int32_t self_topo_id = input.fm16 ? input.fm16_topo_id : input.phy_id;

    for (const auto& link : input.topo->links) {
        if (link.link_type != kLinkTypePeer2Peer ||
            link.topo_type != kTopoType1DMesh) {
            continue;
        }
        const bool on_a = link.local_a == self_topo_id;
        const bool on_b = link.local_b == self_topo_id;
        if (!on_a && !on_b) continue;

        const int32_t peer_id = on_a ? link.local_b : link.local_a;
        const std::vector<std::string>& local_ports =
            on_a ? link.local_a_ports : link.local_b_ports;
        const std::vector<std::string>& peer_ports =
            on_a ? link.local_b_ports : link.local_a_ports;
        if (local_ports.empty() || local_ports.size() != peer_ports.size()) {
            if (input.warnings != nullptr) {
                input.warnings->push_back(
                    "fullmesh link phy " + std::to_string(input.phy_id) +
                    " peer " + std::to_string(peer_id) +
                    " has an unusable port list");
            }
            continue;
        }

        const MeshPortEids* peer = nullptr;
        if (!input.fm16) {
            const auto peer_it = input.rootinfos->find(peer_id);
            if (peer_it == input.rootinfos->end()) {
                if (input.warnings != nullptr) {
                    input.warnings->push_back(
                        "peer " + std::to_string(peer_id) + " of phy " +
                        std::to_string(input.phy_id) + " is not visible");
                }
                continue;
            }
            peer = &peer_it->second;
        }

        // Ports are paired by index: the i-th local port is wired to the
        // i-th peer port. The key is rebuilt from the parsed values so a
        // file that spells a port differently still resolves.
        for (size_t i = 0; i < local_ports.size(); ++i) {
            int32_t local_die = -1;
            int32_t local_port = -1;
            if (!ParseDiePort(local_ports[i], local_die, local_port)) {
                if (input.warnings != nullptr) {
                    input.warnings->push_back("unparsable fullmesh port " +
                                              local_ports[i] + " of phy " +
                                              std::to_string(input.phy_id));
                }
                continue;
            }
            const auto local_eid =
                self.find(MakeDiePortKey(local_die, local_port));
            if (local_eid == self.end()) {
                if (input.warnings != nullptr) {
                    input.warnings->push_back(
                        "no EID for fullmesh port " + local_ports[i] +
                        " of phy " + std::to_string(input.phy_id));
                }
                continue;
            }

            UbCtpEdge edge;
            edge.comm_id = local_eid->second;
            edge.peer_id = peer_id;
            if (input.fm16) {
                edge.dst_eid = FormatNpuDstEid(peer_id);
            } else {
                int32_t peer_die = -1;
                int32_t peer_port = -1;
                if (!ParseDiePort(peer_ports[i], peer_die, peer_port)) {
                    if (input.warnings != nullptr) {
                        input.warnings->push_back("unparsable fullmesh port " +
                                                  peer_ports[i] + " of peer " +
                                                  std::to_string(peer_id));
                    }
                    continue;
                }
                const auto peer_eid =
                    peer->find(MakeDiePortKey(peer_die, peer_port));
                if (peer_eid == peer->end()) {
                    if (input.warnings != nullptr) {
                        input.warnings->push_back(
                            "no EID for fullmesh port " + peer_ports[i] +
                            " of peer " + std::to_string(peer_id));
                    }
                    continue;
                }
                edge.dst_eid = peer_eid->second;
            }
            edges.push_back(std::move(edge));
        }
    }
    return Status::OK();
}

const std::vector<std::string>& UrmaAdminShowCommands() {
    static const std::vector<std::string> commands = {
        "/usr/local/sbin/urma_admin show 2>/dev/null",
        "/usr/local/bin/urma_admin show 2>/dev/null",
        "/usr/sbin/urma_admin show 2>/dev/null",
        "/usr/bin/urma_admin show 2>/dev/null",
        "urma_admin show 2>/dev/null",
    };
    return commands;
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

    // Topology discovery and the transport both call this, and they must see
    // the same edges, so the override comes from the environment when the
    // caller passes none.
    ProbeOptions resolved = options;
    if (resolved.topo_path.empty()) {
        const char* override_path =
            std::getenv("MC_TENT_NPU_URMA_TOPO_PATH");
        if (override_path != nullptr && override_path[0] != '\0') {
            resolved.topo_path = override_path;
        }
    }

    CHECK_STATUS(probeDeviceEdges(symbols, resolved, endpoints, report));
    if (resolved.enable_host_endpoint) {
        CHECK_STATUS(probeHostEdges(symbols, resolved, endpoints, report));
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
