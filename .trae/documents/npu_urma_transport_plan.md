# 实施计划：TENT 新增 npu_urma 传输后端（hcomm host API，UB CTP）

## 1. Summary

在 `mooncake-transfer-engine/tent` 中新增一个独立的传输后端 `npu_urma`，底层通过 **hcomm 公共 host 侧 API**（`D:\commlib\hcomm\include`）实现 **NPU↔NPU** 与 **NPU↔CPU(host)** 的 **UB CTP（URMA CTP）单边读写**：

- 结构照抄现有 `ub` 后端（适配层 + context/endpoint/buffers/slice/workers/quota/rail_monitor + transport 编排），但**适配层与完成模型按 hcomm 重写**（无 CQ、无 per-WR token、无 jetty/JFC、notify 不可用）。
- 端点发现**自研**（`driver_probe`）：device 侧走 DCMI/ACL，host 侧走 `urma_admin show` + DSMI `62/3`（hcomm 与驱动 API 都拿不到 host EID）。
- 集成点：新增 `TransportType::NPU_URMA`、`Topology::NIC_NPU_URMA`、控制面 `NpuUrmaBootstrapDesc` + RPC、loader/selector 分支、CMake 选项与目标。
- 测试：新增 `tests/npu_urma_mock` 回环适配层 + loopback 引擎测试源码（对标 `ub_mock`）。
- 交付后额外产出总结文档 `D:\commlib\traebackup\npu_urma_transport_summary.md`。

**交付方式（已与用户确认的默认决策）**：本机为 Windows，无 NPU / hcomm / ACL 运行环境，TENT 为 Linux-only，因此**只做静态实现 + 自检，不编译不运行**；单测与 mock 以源码形式交付。

## 2. Current State Analysis（关键事实，均来自源码阅读）

### 2.1 模板：TENT `ub` 后端（`tent/src/transport/ub` + `tent/include/ent/transport/ub`）

- `ub_transport.cpp`：`Impl` 持 `adapter / contexts / context_by_topology_id / context_by_topology_name / buffers / endpoints / rails / quota / workers`；`install()` 顺序为 参数校验 → `UbParams::FromConfig` → `adapter->initialize()` + `discoverDevices()` → 设备过滤与 `UbContext::initialize()` → 能力夹紧 slice/jetty → 建 `UbBufferManager/EndpointStore/RailMonitor/QuotaManager` → `publishLocalDevices()`（写 `segmentManager().updateLocal`，`transport_attrs[UB]` + `DeviceDesc`）→ `setBootstrapUbCallback` → `UbWorkers::start()`；`failInstall()` = `shutdownUnlocked()` + WARN；`uninstall()` 严格逆序，任一步失败保留所有权图；析构失败 `impl_.release()` 故意泄漏。
- `workers.h`：`UbWorkers(adapter, contexts, topology, SegmentManager*, UbBufferManager*, RailMonitor*, QuotaManager*, UbParams, EndpointResolver, EndpointRetirer, LocalDeviceFailureHandler)`；回调类型 `EndpointResolver = std::function<Status(const EndpointResolveRequest&, std::shared_ptr<UbEndpoint>&)>`；`submitBatch/start/stop/cancel`；内部 `postingLoop/processPending/pollingLoop/handleCompletion/scanTimeouts`，`Inflight{completion_token,pending,attempt,path,endpoint,local_segment,remote_segment,quota,posted_ns,deadline_ns,...}`。
- 其余组件公开签名已核对（`UbEndpoint{prepare,bind,makeBootstrapDesc,tryAcquireOutstanding,releaseOutstanding,retire,quiesce}`、`EndpointStore{get,getOrCreate,retire,retireLocalDevice,clear}`、`UbContext{initialize,shutdown,markUnavailable,recordPollSuccess,...}`、`UbBufferManager{addBuffer(s),removeBuffer,clear,findLocal,importRemote}`、`QuotaManager{setDeviceLimits,tryAcquire,tryAcquireFirst,availability,release}`、`RailMonitor{registerPath,recordSuccess,recordError,recordTimeout,statsIfPresent,...}`、`slice.h` 的 `UbTask/UbSlice/UbAttemptToken/UbCompletionToken/UbPostPath`）。
- `params.h`：`UbParams::FromConfig(const Config&, UbParams&)`，键前缀 `transports/ub/*`，`readPositive/readNonNegative/readBool/readDeviceFilter` 先按有符号读入拒负值。
- `buffers.cpp`：元数据 JSON `{"schema_version","generation","base","length","location","permission","segments":[{...,"descriptor":{...,"hex"}}]}` 写入 `BufferDesc.transport_attrs[UB]`；`importRemote` 缓存键 `ImportKey{local_topology_id, remote_segment_id, remote_topology_id, buffer_base, generation}`。
- `tests/ub_mock/loopback_urma_adapter.{h,cpp}`：`createLoopbackUrmaAdapter()` + `kLoopbackEnv="MC_TENT_UB_MOCK"` + `loopbackStats()`；`createDefaultUrmaAdapter()` 在 `TENT_UB_MOCK_ADAPTER` 且 env 非空非 "0" 时返回回环实现。`tests/ub_loopback_engine_test.cpp` 用两个 `TransferEngine` + p2p/P2PHANDSHAKE 做 `WriteThenReadThroughUb` 等用例；`tests/CMakeLists.txt` 在 `USE_UB` / `USE_UB_MOCK` 下分别加测试目标并 `set_tests_properties(... ENVIRONMENT "MC_TENT_UB_MOCK=1" TIMEOUT 120)`。

### 2.2 hcomm host 侧能力（决定实现形态）

- `HcommEndpointCreate`：`{UB_CTP|UBC_TP, HOST}` → `CpuUrmaEndpoint`（`CheckDevTypeSupport({950,960})`）；`{ROCE, HOST}` → `CpuRoceEndpoint`；DEVICE 端点校正 `devPhyId`。`loc.host.id` 在建链/注册/通道中**不被读取**（仅日志打印），可填 0。host 端点 `commAddr` 可为 EID 或 IP（UT 用 IP_V4 + HOST）。
- `HcommChannelCreate`：`COMM_ENGINE_CPU` + 远端协议 `UB_CTP/UBC_TP` → `HostCpuUrmaChannel`（`HcommChannelKind::CPU_URMA`）；`COMM_ENGINE_CPU_TS` 不支持。该通道 traits：`socketBuildMode=BORROW`、**`memFromDescAllowed=false`**、**`notifyBuildMode=NONE`**。
- **数据面**：`HcommWriteNbiOnThread(0, ch, dst, src, len)` / `HcommReadNbiOnThread` 在代码里**没有协议分支**，`HostCpuUrmaChannel::Write/Read` 走 `UrmaPostJettySendWr(URMA_OPC_WRITE/READ)`，按 `devBaseAttr.maxWriteSize/maxReadSize` 切片，仅最后一个 WR `complete_enable=1` → **UB_CTP host 通道实际可用 NBI**；但 API 文档仍写“仅支持 RoCE，不支持 UB_CTP”→ **列为真机首验项**。`HcommWriteOnThread/ReadOnThread` 需真实 ThreadHandle（走 stream），host CPU 通道不可用；`HcommBatchTransferOnThread` 内置 CPU 路径 `HCCL_E_NOT_SUPPORT`。
- **完成**：`HcommChannelFenceOnThread(0, ch)`（`WaitForWqeCompletion` 轮询至 wqeNum_=0 + 置 `fenceFlag_`）、`HcommChannelDrainOnThread(0, ch)` 均可用；**notify / WriteWithNotify 在 URMA host 通道返回 NOT_SUPPORT** → 只能整通道聚合完成。
- **内存**：`HcommMemReg(ep, memTag, CommMem{type,addr,size}, &handle)`，DEVICE/HOST 仅标签差异，host 侧注册 device 内存无额外步骤；`HcommMemExport/Import` 对 HOST+UB_CTP、DEVICE+UB_CTP 均支持；**但内置 URMA 通道 `memFromDescAllowed=false` → `exchangeAllMems` 必须为 true**，本端 tseg 来自 endpoint 已注册内存（`GetLocSeg`），远端 seg 来自**建链握手交换**（`ExchangeUbBufferDto`），不依赖 `HcommMemImport`。
- **建链**：`role` 决定 `isSocketServer = (role != CLIENT)`；`port=0` 用默认监听端口；`socket` 可为 NULL（按 `channelName` 借用）；`channelName` 两端必须一致；`HcommChannelGetStatus` 推进 `UbMemTransport` 状态机（socket OK → INIT→SEND_DATA→RECV_SIZE→RECV_DATA→PROCESS_DATA→SEND_FIN→RECV_FIN→SET_READY），对外 READY=0 / CONNECTING=1 / ≥2 失败。
- **限制**：950/960 代际；同 Channel/Thread 不可并发；`HcommThreadAbort` 仅 `THREAD_TYPE_CPU`，host 数据面 thread=0 不适用；`IS_SHARED_QUEUE` 仅 AIV；UB_MEM/PCIe 不支持 Export/Import。
- **结论**：公共 API 足以实现 host 侧 UB_CTP 单边读写；`experimental/base_comm` 的 host NIC 插件在有 NPU 的机器上不会被加载，**不依赖它**。

### 2.3 端点发现（自研，不引入 hixl）

- device 侧（纯驱动 API）：`aclrtGetDeviceCount` / `aclrtGetPhyDevIdByUserDevId`（回退 `aclrtGetPhyDevIdByLogicDevId`）/ `aclrtGetLogicDevIdByUserDevId`（回退 `aclrtGetLogicDevIdByPhyDevId`）；DCMI `dcmiv2_init` / `dcmiv2_get_dev_id_by_chip_phy_id`（回退 `..._from_chip_phyid`）/ `dcmiv2_get_urma_device_cnt` / `dcmiv2_get_eid_list_by_urma_dev_index`；位置 `dcmiv2_get_device_info(12,1)` 或 `halGetDeviceInfo`（`SPOD_ID=29`/`SERVER_ID=27`/`CHASSI_ID=48`/`SPOD_TYPE=49`/`MAINBOARD_ID=39`）；DSMI `dsmi_get_device_info(logicId, 62, 3)` 取 UB 设备名。
- EID 解码（纯算法）：`ParseEidByte6` 语义——32 hex 的第 6 字节（下标 10-11）高半字节 `0x3`/`0x7` → PG EID；`&0x4` → die=1；低半字节为 port（物理口 0..8）；`portID==0x3F` 为 portgroup。
- **host 侧（必须跑命令）**：`urma_admin show`（`/usr/local/sbin/urma_admin` 或 PATH），行格式 `num / ubep_dev / tp_type / eidN / eid(带冒号) / link`，按设备名分组取 PG EID；`eid_count>=8` 的组用 `cXdY` 键建 host 8-port PG 表；再与 DSMI 取到的 UB 设备名 `cXdY` 映射得到 host `local_eid`。host 端点 `comm_id` 最终是 **EID**（不是设备名/IP）。
- 已知不可得：跨节点拓扑、硬件 topo 细节（`driver/topo/950/atlas_*.json`）——本阶段不实现。

### 2.4 集成点现状

- `tent/include/ent/common/types.h`：`TransportType` 末尾有哨兵 `kNumTransportTypes`，新增枚举必须**插在哨兵之前**；同步 `transportTypeName()` / `parseTransportType()`。
- `tent/include/ent/runtime/topology.h`：`NicType{NIC_RDMA=0,NIC_TCP=1,NIC_UNKNOWN=2,NIC_UB=3}`；`NicEntry{name,pci_bus_id,type,numa_node,device_attrs}`；`topology.cpp` 的 UB 分支用 adapter `discoverDevices` 逐 EID 生成 `NicEntry` 并写 `device_list[rank]`。
- `tent/include/ent/runtime/control_plane.h`：`UbBootstrapDesc` + 手写 `to_json/from_json`（版本不符抛 `std::invalid_argument`）；`OnReceiveUbBootstrap`；`ControlService::setBootstrapUbCallback`（持 `ub_bootstrap_callback_mutex_`）；`ControlClient::bootstrapUb` → `tl_rpc_agent.call(server_addr, BootstrapUb, ...)`。RPC 方法名常量在 `tent/include/ent/rpc/rpc.h` 的 `enum RpcFuncID`（`BootstrapUb`=12），新项**追加在末尾**。
- `tent/src/runtime/transport_loader.cpp`：`#ifdef USE_UB` + `conf_->get("transports/ub/enable", false)` + `topology_->getNicCount(Topology::NIC_UB)`。
- `tent/src/runtime/transport_selector.cpp`：`isTransportAvailable` / `matchesMemoryPattern` / `resolveDeviceMasks` 等，UB 无特判；**支持 NPU 显存需在 `isTransportAvailable` 加分支**。
- 构建：`tent/src/transport/CMakeLists.txt`（`add_subdirectory` + `tent_transport_all` foreach）、`tent/src/CMakeLists.txt`（`tent_link_group` foreach）、`mooncake-common/common.cmake`（`option(USE_UB)` / `USE_UB_MOCK` + `add_compile_definitions` + `include(FindUrma.cmake)`）。

## 3. Proposed Changes

### 3.1 新增后端目录与文件

`tent/include/ent/transport/npu_urma/` 与 `tent/src/transport/npu_urma/`（一一对应）：

| 文件 | 作用 | 关键实现点 |
|---|---|---|
| `hcomm_adapter.{h,cpp}` | **唯一原生边界（薄适配层）** | 纯虚 `HcommAdapter`，**只暴露 hcomm 形状的 6 组接口**（endpoint / 内存注册 / 通道 / 数据面 / limits / 运行时），参数用窄 POD（`EndpointSpec` / `ChannelSpec` / `Xfer`），**不引入通用中性模型**（不要 `WorkRequest` / `SegmentDescriptor` / 远端 import / 能力大结构）。`RealHcommAdapter`（仅此文件 include hcomm 头）、`UnavailableHcommAdapter`、`createDefaultHcommAdapter()`。**适配层内部只做四件事**：per-channel 令牌 FIFO + drain 聚合、`ChannelHandle` 生命周期表、错误归一化（`HcommResult`/`HcclResult` → `Status` + 完成类别，可重试集合 = `E_AGAIN` / `CHANNEL_STATUS_CONNECTING`）、mock 注入点。接口定义见 3.1.1。 |
| `driver_probe.{h,cpp}` | 自研发现层 | 全部 `dlopen`（`libdcmi.so` / `libdrvdsmi_host.so` / ACL）+ 符号回退链 + 缺符号降级；device 侧产出 `DiscoveredEndpoint`（phy/logic/user id、EID 列表 + byte6 解码、spod/server/mainboard、UB 设备名）；host 侧解析 `urma_admin show` + DSMI `62/3` 的 `cXdY` 映射得 host EID；`ToEndpointDesc()` 产出 hcomm `EndpointDesc`（先 `EndpointDescInit` 再填字段）。失败语义：单项缺失 → 跳过该条边 + WARN；设备数 0 → 返回错误使 install 失败。符号集中成函数表便于 UT 注入。 |
| `context.{h,cpp}` | `NpuUrmaContext` | 持 `ContextPtr`（endpoint）+ 监听端口 + 能力；状态机沿用 UB（Uninitialized/Active/Failed/Draining/Closed）+ 失败 epoch；`initialize()` 内做 950/960 代际校验与 `aclrtSetDevice`。 |
| `completion.{h,cpp}` | `NpuUrmaCompletion` | **替代 UB 的 jfc**：per-channel inflight 令牌 FIFO + drain/fence 驱动；无 notify（URMA host 通道不支持）。 |
| `endpoint.{h,cpp}` | `NpuUrmaEndpoint` | 一代不可复用的 `ChannelHandle` 集合 + 进程级单调 generation；`prepare()`=创建 channel；`drive()`=轮询状态机至整批 READY；`makeBootstrapDesc()`；`tryAcquireOutstanding/releaseOutstanding`；`retire()`；`quiesce(timeout_ms, completions)`=fence/drain → destroy，失败保活可重试。**无显式 bind**。 |
| `endpoint_store.{h,cpp}` | `NpuUrmaEndpointStore` | generation 感知缓存 + `quarantined_` + 250ms 节流重试；新增“缓冲区集合变化 → 旧代端点 retire”钩子。 |
| `buffers.{h,cpp}` | `NpuUrmaBufferManager` | 本地 `HcommMemReg`（DEVICE/HOST，按 context 各注册一份）+ range→handle 有序 map（拒重叠）+ generation；**不做远端 import 缓存**（远端 seg 由 hcomm 握手交换）；元数据写 `BufferDesc.transport_attrs[NPU_URMA]`（`schema_version/generation/base/length/location/permission`）。 |
| `slice.h` | 任务/切片状态机 | 沿用 UB 的 `UbTask/UbSlice/UbAttemptToken/UbCompletionToken/UbPostPath` 语义（改命名空间与字段名）；完成匹配键 `slice_id + attempt + path(endpoint_generation)`。 |
| `workers.{h,cpp}` | `NpuUrmaWorkers` | 每 worker **独占**一组 channel；提交走 `adapter->post`；完成线程阻塞在 `adapter->poll`（drain）上，按 `drain_batch` 聚合；超时只触发 fence/隔离，**不释放缓冲区**；`stop()` 顺序：停 posting → 取消队列 → 逐 endpoint quiesce → 等 inflight → 停 poller → 残余判 FAILED。 |
| `quota.{h,cpp}`、`rail_monitor.{h,cpp}` | 流控与多轨 | 复制 UB 实现，改命名空间与 rail key 字段（物理 rail，不含 generation）；rail 恢复必须来自真实成功样本。 |
| `device_selection.h`、`topology_attrs.h` | 设备过滤/拓扑属性 | `encodeTopologyDeviceAttributes` 写 `npu_urma.native_name/device_index/eid_index/eid/protocol/placement/discovery_active`。 |
| `params.h` | `NpuUrmaParams` | 键前缀 `transports/npu_urma/*`：`enable(false)`、`device_filter`、`worker_count(6)`、`completion_thread_count(2)`、`channel_per_endpoint(6)`、`channel_name_prefix("tent")`、`listen_port(0)`、`slice_size(64K)`、`max_slices_per_task`、`max_retries(8)`、`slice_timeout_ms(5000)`、`drain_batch(16)`、`endpoint_cooldown_ms(1000)`、`enable_bandwidth_estimation(true)`、`allow_device_memory(true)`、`host_endpoint_enable(true)`；沿用 UB 的有符号读入校验。 |
| `npu_urma_transport.{h,cpp}` | `Transport` 实现 | `getName()=="npu_urma"`；override `install/uninstall/allocateSubBatch/freeSubBatch/submitTransferTasks/getTransferStatus/supportsCancellation(true)/cancelTransferTask/addMemoryBuffer(两个重载)/removeMemoryBuffer/warmupMemory/getEstimatedBandwidth/getNicLoadStats/supportNotification(false)`；`caps` 按支持情况设 `dram_to_dram/gpu_to_gpu/dram_to_gpu/gpu_to_dram`。install 顺序与 uninstall 逆序、失败保留所有权图、析构泄漏兜底均照 UB。 |

### 3.1.1 薄适配层接口（`hcomm_adapter.h`）

原则：**接口形状贴着 hcomm**，只保留 npu_urma 真正用到的调用；参数是窄 POD（值语义、不含 hcomm 头），句柄是三个不透明引用计数类型。

```cpp
namespace mooncake::tent::npu_urma {

// 不透明句柄：Context=EndpointHandle，Channel=ChannelHandle(uint64)+生命周期表，Mem=HcommMemHandle
class Context;  using ContextPtr = std::shared_ptr<Context>;
class Channel;  using ChannelPtr = std::shared_ptr<Channel>;
class MemHandle; using MemHandlePtr = std::shared_ptr<MemHandle>;

// 只含用到的字段；protocol/addr_type/loc_type 用 uint32 承载 hcomm 枚举值
struct EndpointSpec {
    uint32_t protocol{4};        // COMM_PROTOCOL_UB_CTP
    uint32_t addr_type{3};       // COMM_ADDR_TYPE_EID
    uint8_t  addr[16]{};         // EID raw
    uint32_t loc_type{0};        // 0=DEVICE, 1=HOST
    uint32_t dev_phy_id{0}, super_dev_id{0}, server_idx{0}, super_pod_idx{0};
};

struct ChannelSpec {
    EndpointSpec remote;         // → HcommChannelDesc.remoteEndpoint
    uint32_t role{0};            // 0=CLIENT, 1=SERVER
    uint16_t port{0};            // 0 = 默认监听端口
    std::string name;            // channelName，两端必须一致
    uint32_t sq_depth{0}, scq_depth{0};  // 0 = 默认（HOST 要求 scq >= 4*sq）
    uint32_t qos{0xFFFFFFFFu};   // 未配置
    // exchangeAllMems 恒为 true（内置 URMA 通道强制），notifyNum 不暴露（URMA host 不支持 notify）
};

enum class Op : uint8_t { kWrite, kRead };

struct Xfer {                    // 一次单边操作；token 由适配层分配，hcomm 不携带
    Op       op{Op::kWrite};
    uint64_t local_addr{0};      // WRITE: src；READ: dst
    uint64_t remote_addr{0};     // WRITE: dst；READ: src
    uint64_t length{0};
    uint64_t token{0};           // 非 0
};

struct Completed { uint64_t token{0}; int32_t native_status{0}; };

struct ChannelStatus { bool ready{false}; bool connecting{false}; bool failed{false}; int32_t native{0}; };

struct Limits { uint64_t max_write_size{0}; uint64_t max_read_size{0}; };  // 0 = 未上报，用保守常量

class HcommAdapter {
   public:
    virtual ~HcommAdapter() = default;
    virtual bool available() const noexcept = 0;
    virtual Status initialize() = 0;                       // 进程级
    virtual Status shutdown() = 0;

    // endpoint
    virtual Status openEndpoint(const EndpointSpec&, ContextPtr&) = 0;   // HcommEndpointCreate
    virtual Status closeEndpoint(ContextPtr&) = 0;                       // 成功才 reset
    virtual Status listenPort(const ContextPtr&, uint16_t& port) = 0;    // HcommEndpointGetListenPort
    virtual Status limits(const ContextPtr&, Limits&) = 0;               // maxWriteSize/maxReadSize

    // 本地内存注册（远端内存由 hcomm 建链握手交换，不做 export/import）
    virtual Status registerMemory(const ContextPtr&, uint64_t addr, uint64_t len,
                                  bool device_memory, const std::string& tag, MemHandlePtr&) = 0;
    virtual Status unregisterMemory(MemHandlePtr&) = 0;

    // 通道：create 只创建不建链；drive 推进状态机；destroy 逐个、遇错即返、保留未销毁
    virtual Status createChannels(const ContextPtr&, const std::vector<ChannelSpec>&,
                                  std::vector<ChannelPtr>&) = 0;
    virtual Status driveChannels(const std::vector<ChannelPtr>&, std::vector<ChannelStatus>&) = 0;
    virtual Status destroyChannels(std::vector<ChannelPtr>&) = 0;

    // 数据面（thread 恒为 0）
    virtual Status post(const ChannelPtr&, const std::vector<Xfer>&, size_t& posted) = 0;  // NBI 循环 + 按 limits 拆分
    virtual Status poll(const ChannelPtr&, std::vector<Completed>&) = 0;                   // Drain 阻塞 + 令牌 FIFO 出队
    virtual Status fence(const ChannelPtr&) = 0;                                          // Fence，供 retire/quiesce
};

std::shared_ptr<HcommAdapter> createDefaultHcommAdapter();  // mock / real / unavailable
}
```

**明确不放在适配层的**：通用 `WorkRequest`/`Completion` 中性模型、`SegmentDescriptor` 版本化信封与远端 import 缓存、device capabilities 大结构（只保留 `Limits`）、notify 相关接口（URMA host 通道不支持）、批量传输接口（host 内置通道 `NOT_SUPPORT`）。

### 3.2 集成点改动

| 文件 | 改动 |
|---|---|
| `tent/include/ent/common/types.h` | `TransportType` 在 `kNumTransportTypes` 之前加 `NPU_URMA`；补 `transportTypeName` / `parseTransportType`（`"npu_urma"`）。 |
| `tent/include/ent/runtime/topology.h` | `NicType` 加 `NIC_NPU_URMA = 4`（追加，不改既有值）。 |
| `tent/src/runtime/topology.cpp` | 新增 `#ifdef USE_NPU_URMA` 分支：调 `driver_probe::ProbeEndpoints`，每条 UB CTP 边生成 `NicEntry{.type=NIC_NPU_URMA}` + `encodeTopologyDeviceAttributes` + numa 排序。 |
| `tent/include/ent/rpc/rpc.h` | `RpcFuncID` **末尾追加** `BootstrapNpuUrma`。 |
| `tent/include/ent/runtime/control_plane.h` / `.cpp` | `NpuUrmaBootstrapDesc`（`protocol_version=1`、`segment_name`、`local_nic_path`、`peer_nic_path`、`local_endpoint_desc{protocol, addr_type, addr_hex, loc_type, dev_phy_id, super_dev_id, super_pod_idx, server_idx}`、`local_device_id`、`listen_port`、`role`、`channel_name`、`channel_num`、`notify_num`、`exchange_all_mems`、`endpoint_generation`、`segment_generation`、`capabilities[]`、`reply_msg`）+ `to_json/from_json`（版本不符抛错）；`OnReceiveNpuUrmaBootstrap`；`ControlService::setBootstrapNpuUrmaCallback`（带互斥量，充当 uninstall 栅栏）；`ControlClient::bootstrapNpuUrma`；服务端 `registerFunction(BootstrapNpuUrma, ...)`。 |
| `tent/src/runtime/transport_loader.cpp` | `#ifdef USE_NPU_URMA` + `transports/npu_urma/enable`(默认 false) + `getNicCount(NIC_NPU_URMA)` 三条件创建。 |
| `tent/src/runtime/transport_selector.cpp` | `isTransportAvailable` 增加 NPU 显存分支（`allow_device_memory` 或能力不支持时不得选中，交 staging）。 |
| `tent/src/runtime/transfer_engine_impl.cpp` | 如需与 UB 对齐的带宽降级/默认 type/`getSupportedTransports` 顺序，按 UB 现有位置逐处评估追加（不改动既有行为）。 |
| `mooncake-common/common.cmake` | `option(USE_NPU_URMA)`、`option(USE_NPU_URMA_MOCK)`（依赖前者）、`add_compile_definitions(USE_NPU_URMA)`、新增 `HCOMM_ROOT`/`HCOMM_INCLUDE_DIR` 变量（默认指向 `D:/commlib/hcomm/include`，Linux 构建可覆盖）。 |
| `tent/src/transport/CMakeLists.txt`、`tent/src/CMakeLists.txt` | `add_subdirectory(npu_urma)`；target 名加入 `tent_transport_all` 与 `tent_link_group` 的 foreach。 |
| `tent/src/transport/npu_urma/CMakeLists.txt` | `if(USE_NPU_URMA)` → glob `*.cpp` → `tent_xport_npu_urma`；链接 hcomm（头文件 + 库，库名可配）与 `tent_common`；定义 `TENT_HAS_REAL_HCOMM`；`USE_NPU_URMA_MOCK` 追加 mock 源与 `TENT_NPU_URMA_MOCK_ADAPTER=1`。 |

### 3.3 测试（源码交付，不运行）

- `tent/tests/npu_urma_mock/loopback_hcomm_adapter.{h,cpp}`：`createLoopbackHcommAdapter()`、`kLoopbackEnv="MC_TENT_NPU_URMA_MOCK"`、`loopbackStats()`；实现 3.1.1 的**全部薄接口**——`openEndpoint/closeEndpoint/listenPort/limits`、`registerMemory/unregisterMemory`、`createChannels`（只创建）、`driveChannels`（推进 CONNECTING→READY，可注入 FAILED）、`post`（memcpy 并入令牌 FIFO，可注入中途失败验证前缀语义）、`poll`（等 inflight 清零后按序出队，可注入 `E_TIMEOUT`/`E_SUSPENDING`）、`fence`、`destroyChannels`（逐个、遇错即返、可注入部分失败）。**不需要**实现 import / notify / 批量接口（薄接口里已无这些方法）。
- `tent/tests/npu_urma_loopback_engine_test.cpp`：对标 `ub_loopback_engine_test.cpp`（两个 `TransferEngine` + p2p，`WriteThenRead`、`UnhintedBatchUsesNpuUrma`、`OutOfRangeTargetFails`），无硬件 `GTEST_SKIP`。
- `tent/tests/CMakeLists.txt`：`if(USE_NPU_URMA)` / `if(USE_NPU_URMA_MOCK)` 追加测试目标并设置 `ENVIRONMENT "MC_TENT_NPU_URMA_MOCK=1"`。
- 适配层契约单测源码：释放重试、posted 前缀、令牌 FIFO 顺序、fence 失败不释放、超时路径不释放缓冲区、重复释放幂等。

### 3.4 关键实现决策（写死，不留选择）

1. **数据面**：`thread = 0`；`HcommWriteNbiOnThread` / `HcommReadNbiOnThread` 循环提交；按 `maxWriteSize/maxReadSize`（取不到时用保守常量）拆分；每 worker 独占 channel；**不实现** notify 细粒度完成（URMA host 通道不支持）。
2. **完成**：`HcommChannelDrainOnThread(0, ch)` 阻塞聚合，`drain_batch` 控制累积量；`HcommChannelFenceOnThread` 用于 retire/quiesce。
3. **内存**：`exchangeAllMems = true`（内置通道强制）；本地注册先于建链；**不做** `HcommMemExport/Import` 路径；新增缓冲区后旧代端点 retire 重建（generation bump）——真机需确认“建链后注册是否可见”，若可见则可省去重建。
4. **握手**：两端交换 `EndpointDesc` + `role` + `listen_port` + `channel_name`；角色由确定性规则决定（比较 `segment_name`+`nic_path` 字典序，较小者 SERVER）；`channelName` 需两端一致且同 remoteEndpoint/port 下唯一。
5. **fence 与泄漏兜底**：按设计文档 5.16 的三级兜底（L0 正常释放 / L1 保活重试 / L2 进程级泄漏）与不变量 I1–I5；判超时只触发 fence/隔离，不释放缓冲区。
6. **不实现**：其他协议（RoCE/UBoE/UB_RTP/HCCS/UB_MEM）、host NIC 插件、`HcommBatchTransferOnThread`、notify、硬件 topo（`atlas_*.json`）、`hccn_tool`、跨节点拓扑、ranktable/rootinfo。
7. **独立目录**：不修改 `ub` 后端任何文件；不引入 hixl。
8. **适配层保持薄**：接口形状贴着 hcomm（3.1.1），只暴露 endpoint / 内存注册 / 通道 / 数据面 / limits / 运行时 6 组；**不定义通用中性模型**（无 `WorkRequest`/`Completion` 分类体系、无 `SegmentDescriptor` 信封、无远端 import 缓存、无能力大结构）；适配层内部只保留令牌 FIFO + drain 聚合、channel 生命周期表、错误归一化、mock 注入点四件事。理由：hcomm 本身已是 URMA/verbs 的薄封装，再加一层通用抽象只增加 review 与维护成本；而这四件事是“无 per-WR 完成 / 无引用计数句柄 / 无硬件可测”所必需的，无法省掉。

## 4. Assumptions & Decisions

- **不编译不运行**：本机 Windows、无 NPU/hcomm/ACL；交付为源码 + 静态自检。测试与 mock 以源码形式提供，需在 Linux + 950/960 真机环境编译运行。
- **host 侧发现包含 `urma_admin show` 解析**（驱动 API 无法获得 host EID）；device 侧纯驱动 API。
- **枚举只追加不插入**：`TransportType` 插在 `kNumTransportTypes` 之前、`NicType` 追加 `=4`、`RpcFuncID` 末尾追加，避免破坏已序列化的 `transport_attrs` 键与拓扑。
- **独立目录实现**，不改动 `ub` / `rdma` 等既有后端；`transports/npu_urma/enable` 默认 false，未开启时对现有部署零影响。
- **hcomm 头文件来源**：CMake 变量 `HCOMM_ROOT` / `HCOMM_INCLUDE_DIR`，默认 `D:/commlib/hcomm/include`（Linux 构建覆盖为实际安装路径）；仅 `hcomm_adapter.cpp` 与 `driver_probe.cpp` 允许 include hcomm/dcmi/dsmi 头。
- **代际校验**：启动时校验 950/960（`CheckDevTypeSupport` 等价判断），不满足则 install 失败并给出明确错误，不静默降级。
- **许可边界**：不移植 hcomm 源码（`hal.c` / `eid_util.c`），仅按其公开行为自行实现 EID 解码与采集逻辑，避免 CANN Open Software License 与 Apache-2.0 的兼容性风险。

## 5. 必须在真机首验的事项（写入代码注释与总结文档）

1. **UB_CTP host 通道的 NBI 单边读写是否可用**（代码无协议分支、文档称仅 RoCE）——若不可用，数据面需改走其他提交方式，属于阻塞项。
2. **建链后新增注册内存是否对已有 channel 可见**——决定是否必须“新增缓冲区即重建通道”。
3. **单 WR 长度上限**（`maxWriteSize` / `maxReadSize` 实际取值）与 `drain` 的合理累积量。
4. **`HcommChannelGetStatus` 轮询间隔与失败细分码**、SERVER 监听端口与通信域端口范围是否冲突。
5. **`exchangeAllMems=true` 的暴露面**（endpoint 上全部注册内存都会交换给对端）——需在日志中显式告警。
6. **950/960 代际与 A3/A2 的适用范围**、容器内 `ASCEND_RT_VISIBLE_DEVICES` 对 user/logic id 的影响。

## 6. Verification Steps

静态自检（本次实际执行）：
1. 新增/修改文件的括号、标签与命名空间配对检查；每个 `.cpp` 的 include 完整性（对应头 + TENT 公共头）。
2. `grep` 校验：`hcomm_*` / `dcmiv2_*` / `dsmi_*` / `urma_admin` 符号**只出现在** `hcomm_adapter.*` 与 `driver_probe.*`。
3. 与设计文档 5.1–5.17 的一致性核对（适配层方法集、握手字段、fence/泄漏兜底、发现层信息项）。
4. 集成点枚举值与字符串映射成对检查（`TransportType`/`transportTypeName`/`parseTransportType`、`NicType`、RPC 方法名注册与调用）。
5. 列出未实现/待真机验证项清单（对应第 5 节）。

**如实声明**：不运行构建、不运行测试、不测性能；上述仅是静态检查。

## 7. Execution Order

1. 集成点枚举与控制面（types.h、topology.h、rpc.h、control_plane.h/.cpp）。
2. `hcomm_adapter`（中性类型 + 真实实现 + unavailable stub）与 `driver_probe`。
3. `context` / `completion` / `endpoint` / `endpoint_store` / `buffers` / `slice.h`。
4. `workers` / `quota` / `rail_monitor` / `device_selection` / `topology_attrs` / `params`。
5. `npu_urma_transport` + CMake（后端、common.cmake、transport/CMakeLists、src/CMakeLists）。
6. `topology.cpp` 发现分支、`transport_loader.cpp`、`transport_selector.cpp`、（必要时）`transfer_engine_impl.cpp`。
7. mock 适配层 + loopback 测试 + 契约单测源码 + `tests/CMakeLists.txt`。
8. 静态自检 + 修复。
9. 写总结文档 `D:\commlib\traebackup\npu_urma_transport_summary.md`（实现范围、关键决策、文件清单、未验证项、后续真机验证步骤）。

## 8. Deliverables

- `mooncake-transfer-engine/tent/include/ent/transport/npu_urma/*`（14 个头文件）
- `mooncake-transfer-engine/tent/src/transport/npu_urma/*`（对应 .cpp + `CMakeLists.txt`）
- 集成点改动（7 个既有文件）
- `tent/tests/npu_urma_mock/*`、`tent/tests/npu_urma_loopback_engine_test.cpp`、`tests/CMakeLists.txt` 追加
- `D:\commlib\traebackup\npu_urma_transport_summary.md`

