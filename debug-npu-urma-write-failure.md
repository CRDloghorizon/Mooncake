# Debug Session: npu-urma-write-failure
- **Status**: [OPEN]
- **progress_status**: collecting
- **Issue**: NPU URMA D2RH 首个 correctness WRITE 返回通用 FAILED(status 6)，随后进程退出出现 `corrupted size vs. prev_size`；需定位失败阶段并核对两端 device 匹配语义。
- **Project Root**: d:\commlib\Mooncake
- **Evidence Source**: Ascend 机器上的现有 glog 输出、Ascend plog、HIXL/first-check 路由配置；本机无法直接运行真机复现。
- **Evidence Directory**: C:\Users\admin\AppData\Local\Temp\trae-debug\d-commlib-Mooncake\npu-urma-write-failure
- **Session ID**: npu-urma-write-failure
- **Run ID**: pre-fix

## Reproduction Steps
1. target 发布 2097152 字节 Host buffer，选择 `npu_urma:host:udmac0d1e5`。
2. initiator 选择 `npu_urma:dev7:d2h:eid0`，打开 target segment。
3. 首个 correctness WRITE 返回 `Task 0 ended with status 6`，随后进程 abort。
4. 2026-12-24 19:28:52 的日志未显示新增 WARNING，需用 glog stderr 或默认日志文件确认 WARNING 是否存在。

## Hypotheses & Verification
| ID | Hypothesis | Likelihood | Effort | Evidence |
|----|------------|------------|--------|----------|
| A | endpoint 解析或建链失败，未进入 hcomm post | Medium | Low | 待采集 `endpoint resolve failed`、path selected 次数与状态 |
| B | 建链成功，AICPU launch/synchronize/status readback 或 HcommWriteOnThread 失败 | High | Low | 待采集 `post failed` 的 Status/rc 与对应 plog |
| C | target/initiator device_logicid 或 Host↔Device 路由匹配错误 | Low | Medium | first-check `run_firstcheck.sh:415-428` 确认 Host 端使用对端 Device ID；双方 EID 已互配，运行日志仍需排除 user-ID 映射差异 |
| D | 原生 WRITE 已接受，但 completion/drain/fence/清理路径导致失败和堆损坏 | Medium | High | 待采集 token、drain/fence 日志和崩溃 backtrace |
| E | 堆损坏是 CANN 退出期独立问题，与 WRITE 失败不是同一根因 | Low | Medium | 待崩溃栈及无传输最小退出对照 |

## Log Evidence
- `REMOTE_BUFFER ... length=2097152,location=cpu:0`：远端元数据获取成功，不能证明建链或 post 成功。
- `D2RH correctness WRITE failed ... status 6`：仅确认聚合任务 FAILED，尚无底层 rc。
- first-check `run_firstcheck.sh:418-424`：server=Host 时 `server_route_dev=CLIENT_DEV`，client=Host 时反向替换；当前 target 使用 initiator ID 与此一致。
- first-check `hcomm_probe.cpp:1352-1374`：Host route 依据传入 Device ID 枚举 Device EID/UB 名称并选择互配 Host PG EID。
- HIXL `endpoint_matcher.cc:183-203,238-255`：实际按 `comm_id/dst_eid/plane/placement` 匹配，不直接比较 ACL user ID。
- 当前 target `eid=...6b03,dst_eid=...e103` 与 initiator `eid=...e103,dst_eid=...6b03` 互为倒数，静态路由匹配成立。

## Instrumentation
- `workers.cpp`：route build、endpoint resolve、endpoint selection、local memory lookup、post entry/result/failure、drain failure。
- 所有临时点均带 `#region debug-point`、`sessionId=npu-urma-write-failure`、`runId=pre-fix` 和 hypothesis ID。
- 证据通道：项目现有 glog；`GLOG_logtostderr=1` 采集 INFO/WARNING/ERROR 到终端日志。

## Verification Conclusion
INCONCLUSIVE：缺少 WARNING/glog 文件、plog 和崩溃栈，不能定位到具体原生步骤。

## Final Evidence Gate
- **Evidence Sources**: 用户下一次次真机运行的 glog stderr/文件、必要时的 Ascend plog 和 gdb backtrace。
- **progress_status**: collecting
- **Hypothesis Conclusions**: A/B/C/D/E 均为 INCONCLUSIVE。
