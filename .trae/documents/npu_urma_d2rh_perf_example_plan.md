# NPU URMA D2RH 实际传输与分块带宽示例计划

## 1. Summary

新增一个独立的 TENT-native 双进程示例，在超节点内完成：

- initiator：本地 NPU Device 显存；target：远端 Host DRAM。
- 通过 Mooncake `tent::TransferEngine` 完成内存注册、Segment 发现、Request 提交和完成等待，不再直接调用 hcomm 数据面。
- 主测试为 `Request::WRITE`，即 NPU Device → Remote Host（D2RH）；用一次 WRITE→READ→Host 校验确认payload。
- 分开测量两类“块大小”：
  1. 固定 `slice_size`，扫描 Mooncake Request `block_size`。
  2. 每组令 `block_size == slice_size` 并重启进程，扫描实际 hcomm slice 大小。
- 每个测量点重复多轮，报告总字节/总时间的聚合吞吐以及轮间波动，不输出失败点的带宽。

首版不扩展通用 `tebench`，不修改 npu_urma worker 热路径，不引入任意 EID 或 CLOS 跨服务器拓扑。

## 2. Current State Analysis

### 2.1 现有样例检查结论

| 现有文件 | 可复用内容 | 不能直接复用的原因 |
| --- | --- | --- |
| `mooncake-transfer-engine/example/transfer_engine_ascend_direct_perf.cpp` | target/initiator 双角色、ACL 初始化、NPU buffer、batch、2 倍块大小扫描、带宽公式 | 使用 Classic TE；`--protocol` 没有实际读取；TENT 下 `getMetadata()` 不可用；FAILED/TIMEOUT 仍会打印带宽；每个大小只测一次；清理和 payload 校验不足 |
| `mooncake-transfer-engine/tent/tests/npu_urma_loopback_engine_test.cpp` | npu_urma-only Config、TENT Request、绝对远端地址、完成状态检查、销毁顺序 | 使用 mock hcomm 和 Host buffer，不代表真实 D2RH 或真实性能 |
| `mooncake-transfer-engine/benchmark/main.cpp`、`benchmark/tent_backend.cpp` | 预热、计时、重复扫参、聚合吞吐口径 | 当前没有 Ascend VRAM 分配和完整 npu_urma 配置；Ascend 指针上的 fill/verify 也不完整；首版接入成本高于独立示例 |
| `docs/source/design/transfer-engine/transport/ascend_direct_transport.md` | P2P 实际端口获取方式、Ascend Direct 示例启动方式 | Ascend Direct/HIXL 与 npu_urma/hcomm 是不同数据面，不能只替换协议名 |

因此，新示例复用 Ascend Direct perf 的测试结构，复用 npu_urma loopback 的 TENT API 和生命周期，不修改旧 Ascend Direct 示例。

### 2.2 first-check 与 Mooncake 全链路的边界

用户已确认原生 first-check 全 PASS，这证明 Device kernel、hcomm、Host/Device 路由以及混合 WRITE/READ 数据面可用；它尚未覆盖：

`tent::TransferEngine → 内存类型识别/注册 → Segment 元数据 → TransportSelector → worker 选路 → completion`。

新示例首先验证这条 Mooncake 公共链路，再开始性能测量。

### 2.3 当前源码中的实际阻塞点

1. `npu_urma_transport.cpp` 在 install 时明确设置 `caps.gpu_to_dram=false`。即使 Request 指定 `NPU_URMA`，TransportSelector 也会拒绝本地 NPU、远端 Host 的组合。
2. `transfer_engine_impl.cpp` 的 `getSupportedTransports(UNSPEC)` 未包含 `NPU_URMA`，导致只启用 npu_urma 时默认 `registerLocalMemory()` 没有可用后端。
3. 仅定义 `USE_NPU_URMA` 时 TENT 选择 CPU Platform，无法把 ACL Device 指针识别为 `npu:N`。首版构建时同时开启 `USE_ASCEND_DIRECT` 以复用 Ascend Platform，但运行时显式禁用 Ascend Direct transport。
4. worker 会按 EID 互配和负载选择端点，不会仅根据远端 buffer 是 Host DRAM 就自动排除 D2D 端点。只在示例中设置 `transport_hint` 不能证明实际命中 D2RH。

### 2.4 路由决策

示例在 Engine 构造前调用现有 `npu_urma::ProbeEndpoints()`，按拓扑选择互配路由，并通过现有 `transports/npu_urma/device_filter` 限制每端只发布一个端点：

- initiator 只保留指定 `user_dev_id` 的 `!host_placement`、名称含 `:d2h:` 的 Device host-route。
- target 只保留对应 UB 设备的 `host_placement` Host 端点。
- 两端打印 `eid_hex`、`dst_eid`、placement 和 topology name；路由必须满足 reciprocal EID，失败即退出，不回退到第一个 EID或 D2D。
- target 的具体 Host 端点仍由对端 Device route 的 `dst_eid` 决定；示例只依据 DSMI/UB 设备名和拓扑匹配，不接受用户手工指定 EID。

这样无需修改 worker 热路径，且实际路径只能是 Device host-route ↔ Host endpoint。

## 3. Proposed Changes

### 3.1 补齐最小的 TENT 集成能力

#### `mooncake-transfer-engine/tent/src/transport/npu_urma/npu_urma_transport.cpp`

- 将 `gpu_to_dram` 设置为存在本地 Device endpoint 时可用。
- 保持 `dram_to_gpu=false`，因为本任务只要求本地 NPU、远端 Host 的 D2RH/RH2D Request 组合，不顺带声明反向 Host-local 能力。
- 更新过时注释：Host route 已由 `driver_probe.cpp` 生成，最终可用性仍由 reciprocal route 和 `EdgePairUsable` 保证。
- 不修改提交、切片、完成或选路热路径，不声明性能提升。

#### `mooncake-transfer-engine/tent/src/runtime/transfer_engine_impl.cpp`

- 在 `getSupportedTransports(UNSPEC)` 中加入已安装的 `NPU_URMA`，修复默认内存注册遗漏。
- 不扩展默认 `allocateLocalMemory()` 的后端选择；新示例仍显式使用 `MemoryOptions.type=NPU_URMA`，避免扩大本任务范围。

### 3.2 新增独立 D2RH 功能/性能示例

#### 新文件 `mooncake-transfer-engine/example/transfer_engine_npu_urma_d2rh_perf.cpp`

实现一个二进制的两种角色。

**公共初始化**

- gflags 参数：
  - `mode=target|initiator`
  - `local_ip`、`rpc_port`、`target_segment`
  - `device_logicid`
  - `operation=write|read`，默认 `write`；READ 仅作为反向检查，主报告仍是 D2RH WRITE
  - `batch_size=32`
  - `start_block_size=4096`、`max_block_size=16777216`
  - `slice_size=65536`
  - `warmup_iterations=4`、`duration_ms=1000`、`repetitions=5`
  - `transfer_timeout_ms`
- 两端都执行 `aclInit` 和 `aclrtSetDevice`；HOST endpoint 也依赖已设置的 current device。
- 构造 npu_urma-only Config：P2P metadata、禁用 TCP/RDMA/SHM/UB/io_uring/Ascend Direct transport，启用 npu_urma，并写入单端点 `device_filter` 与 `slice_size`。
- 每个 Request 都显式设置 `transport_hint=NPU_URMA`；每块注册内存都显式设置 `MemoryOptions.type=NPU_URMA`。

**内存与 Segment**

- initiator：
  - 用 `aclrtMalloc(..., ACL_MEM_MALLOC_HUGE_FIRST)` 分配主 Device buffer，大小为 `batch_size * max_block_size`。
  - 另分配一个不超过 1 MiB 的 Device readback buffer，用于 correctness；所有 buffer 在任何传输前一次注册完成。
  - 通过 Host staging + `aclrtMemcpy` 写入确定性 pattern。
- target：
  - 按 first-check 已验证方式用 Host `malloc` 分配并初始化 `batch_size * max_block_size` 的 DRAM buffer，注册为 `cpu:0`。
- initiator 通过 target 打印的 `getSegmentName()` 调 `openSegment()`。
- 用 `getSegmentInfo()` 获取远端 buffer 的绝对基址；要求唯一 Host buffer 且长度足够，`target_offset = remote_base + offset`，不使用 Segment 内零基偏移。
- 注册集合在 warmup 前固定，避免测量期间触发 endpoint retire/rebuild。

**正确性闸门**

- correctness 长度为 `min(max_block_size, 1 MiB)`。
- initiator 先 WRITE Device pattern 到远端 Host，再 READ 同一远端地址到独立 Device readback buffer。
- 通过 `aclrtMemcpy` 读回 Host 并逐字节比较；只有全部一致才打印 `CORRECTNESS PASS` 并进入性能阶段。
- 任一 ACL、注册、openSegment、submit、wait 或 payload 检查失败，都以非零状态退出，不开始正式测量。

**性能循环**

- Request sweep：固定 `slice_size`，从 `start_block_size` 以 2 倍增长到 `max_block_size`。
- 每个 case 先完成指定次数 warmup，首批 warmup 同时承担懒建链，建链时间不计入结果。
- 每轮在 `duration_ms` 内重复完整 batch：构造 batch、`submitTransfer`、`waitTransfer`、确认全部 COMPLETED、`freeBatch`。
- 记录墙钟时间和成功 payload 字节数，计算：
  - `GB/s = bytes / elapsed_seconds / 1e9`
  - `GiB/s = bytes / elapsed_seconds / 2^30`
- 每个 case 独立执行 `repetitions` 轮，输出每轮值以及 median/min/max，min/max 用作本轮噪声范围。
- submit 失败、非 COMPLETED、超时或实际完成字节不符时，该 case 和整个进程返回失败，不打印“有效带宽”。
- 超时先取消并确认任务到终态后再复用/释放 buffer；无法 drain 时保留资源并非零退出，避免 DMA-after-free。

**结果输出**

每个结果行至少包含：

`sweep_type, operation, block_size, slice_size, batch_size, worker_count, channel_per_endpoint, repeat, completed_batches, payload_bytes, elapsed_us, GB/s, GiB/s`

另打印本地/远端 segment、所选端点及路由信息。统一使用机器可解析的前缀，shell 可直接 `tee` 保存，不另写结果文件库。

**清理**

正常路径按 `closeSegment → unregisterLocalMemory → 销毁 Engine → aclrtFree/free → aclFinalize` 执行。target 处理 SIGINT/SIGTERM 后走同一清理路径；ACL C 接口的分配/释放保持配对，C++ 对象使用 RAII。

### 3.3 注册构建目标

#### `mooncake-transfer-engine/example/CMakeLists.txt`

- 在 `USE_NPU_URMA AND USE_ASCEND_DIRECT` 时添加 `transfer_engine_npu_urma_d2rh_perf`。
- 链接 `tent_link_group`、`ascendcl` 及示例使用的 gflags/glog；不链接 Classic TE，不经过 `MC_USE_TENT` shim。
- `USE_ASCEND_DIRECT=ON` 仅用于 Ascend Platform 和既有 CANN 依赖；运行配置明确关闭其 transport，保证数据不会走 HIXL。

### 3.4 更新现有文档，不新增文档页

#### `docs/source/api-reference/cpp/tent.md`

- 在 `TransportType` 参考中补充 `NPU_URMA`。
- 增加简短的“NPU URMA D2RH manual example”小节：构建前提、target/initiator 启动方式、单端点拓扑过滤原则、结果字段，以及 Request 与 hcomm slice 两种扫描命令。
- 明确超节点 UB CTP 范围、需要实际 Ascend 硬件、mock 带宽无效，以及首版仍要求构建 Ascend Platform 的原因。
- 修改前遵循 `docs/AGENTS.md`，不改无关 API 文档结构。

## 4. Verification

### 4.1 先证明新集成用例能捕获原问题

在 Ascend 机器上按以下顺序保留日志：

1. 先构建“新示例已加入、但 `gpu_to_dram` 仍为 false”的版本。
2. 运行单个小块 correctness case，确认其在 TransportSelector/提交阶段失败，且不输出带宽。
3. 再开启 `gpu_to_dram`，使用完全相同参数重建并运行，确认 correctness 变为 PASS。

这作为 capability bug 的 fail-before/pass-after 集成回归证据；不能只用修改后的成功日志替代。

### 4.2 真实构建与 AICPU 部署

沿用 first-check 已验证的 CANN/driver 环境：

```bash
source /usr/local/Ascend/ascend-toolkit/set_env.sh
cmake -S . -B build-npu-urma \
  -DWITH_TE=ON \
  -DUSE_TENT=ON \
  -DUSE_NPU_URMA=ON \
  -DUSE_ASCEND_DIRECT=ON \
  -DBUILD_EXAMPLES=ON
cmake --build build-npu-urma \
  --target transfer_engine_npu_urma_d2rh_perf tent_npu_urma_aicpu_package -j
cmake --install build-npu-urma
```

检查：

- `libtent_npu_urma_aicpu_kernel.so` 已打入 `aicpu_kernels_device/`。
- JSON/tar 已安装到当前 CANN 的 `opp/built-in/op_impl/aicpu`。
- `ascend_package_load.ini` 只有一条 `tent_npu_urma_aicpu.tar.gz` 注册。
- 不复用 first-check 的 probe kernel 代替 Mooncake TENT kernel。

### 4.3 Mock/单元回归

使用独立 mock build，不与真实性能二进制混用：

```bash
cmake -S . -B build-npu-urma-mock \
  -DWITH_TE=ON \
  -DUSE_TENT=ON \
  -DUSE_NPU_URMA=ON \
  -DUSE_NPU_URMA_MOCK=ON \
  -DBUILD_UNIT_TESTS=ON
cmake --build build-npu-urma-mock --target tent_npu_urma_loopback_engine_test -j
ctest --test-dir build-npu-urma-mock -R tent_npu_urma_loopback_engine_test --output-on-failure
```

覆盖默认注册修复、现有 READ/WRITE、无 hint 路由、地址边界和 reciprocal mixed-route 测试。真实 D2RH 不以 mock 结果替代。

### 4.4 真机功能验收

使用相同 CANN、驱动和拓扑，启动 target 后把其实际 segment name 传给 initiator。首批仅跑一个小块，必须满足：

- 两端选择的 EID 与 first-check 已验证的互配 Host/Device route 一致。
- initiator 日志显示本地 Device host-route，target 显示 Host endpoint。
- 未创建 D2D channel，未启用 Ascend Direct 数据面。
- `CORRECTNESS PASS`，payload mismatch 为 0。
- 正常退出无残留 batch、未 drain channel 或反注册错误。

### 4.5 两组性能矩阵

固定相同机器、Device、远端 Host、batch、worker/channel 和其他配置。

| 测试组 | `block_size` | `slice_size` | 目的 |
| --- | --- | --- | --- |
| Request sweep | 4 KiB、8 KiB、…、16 MiB | 固定 64 KiB | Mooncake 应用 Request 大小对端到端吞吐的影响 |
| hcomm slice sweep | 每个进程只测一个值，且等于 slice | 4 KiB、16 KiB、64 KiB、256 KiB、1 MiB、4 MiB、16 MiB | 实际 hcomm 提交大小对吞吐的影响 |

- 两组默认均用 WRITE、batch=32、相同的预热、每轮计时和重复次数。
- slice sweep 的每个点启动新的 target/initiator 进程对，确保 install-time `slice_size` 真正生效。
- 先确认所有点功能和状态有效，再比较 median 及 min/max 波动；异常点重跑并保留原始日志，不删除离群值来制造结论。
- 额外做一次 READ 小块功能检查即可，不与 D2RH WRITE 混为同一数据方向。
- 本改动不触碰 npu_urma 数据面实现，因此不声称前后性能提升；产出的是各配置绝对带宽和噪声，不是优化收益对比。

### 4.6 工程检查

- 对 C++ 改动行使用仓库配置的 clang-format，对 CMake 使用现有格式工具，不手工全仓格式化。
- 运行 `git diff --check`，审查最终 diff 只包含本计划文件涉及的代码、示例、构建和文档。
- 工具链可用时执行 `pre-commit run --files <本次实际修改文件>`；不可用时明确记录。
- 在 `docs/` 运行 `make html` 并检查变更页面；Windows 无法执行的 Linux/CANN/真机步骤必须在交接中明确标为未执行。

## 5. Assumptions & Decisions

- D2RH 已确认是“超节点内，本地 NPU Device 显存到另一 Host 的 DRAM”，不是同机 D2H，也不是通用跨服务器 CLOS。
- 两种块大小都需要测量，结果分表，不能把大于 64 KiB 的 Request 当成同等大小的单个 hcomm 操作。
- 首版选择独立示例而非 tebench；后续若要多线程、多 target 或长期回归，再单独扩展 tebench。
- 为保证路由确定性，示例复用现有 driver probe 和 `device_filter`，不修改通用 worker 的内存感知选路；通用自动选路改进不属于本任务。
- 目标 Ascend 环境具备现有 Ascend Direct 示例的构建依赖。若该前提不成立，先报告依赖阻塞，不通过切换数据面或复用 mock 绕过。
- 继续使用 first-check 已验证的拓扑、CANN/driver 和 AICPU 安装机制；不引入自定义 EID、固定等待式同步或放宽 payload 校验。
