# NPU URMA Transport (TENT)

The TENT NPU URMA transport is located at `Mooncake/mooncake-transfer-engine/tent/src/transport/npu_urma`. It uses hcomm UB CTP channels and the AICPU thread scheduler for Device endpoints. This is a native TENT transport and is separate from the HIXL/ADXL-based Ascend Direct transport.

## Overview

The transport supports Device-to-Device (D2D) and Device-to-Host (D2H) transfers within the supported UB CTP supernode topology. The manual example at `mooncake-transfer-engine/example/transfer_engine_npu_urma_perf.cpp` follows the same allocation, warm-up, and measurement flow as `transfer_engine_ascend_direct_perf`:

- The **target** publishes a warm-up buffer and one Device or Host buffer per block size.
- The **initiator** opens the target segment, submits one warm-up request using the selected operation, and then measures one batch per block size.
- `--block_iteration` doubles the request size after each measured iteration.
- The initiator publishes both direct and host-route Device edges. Reciprocal EID matching selects the route compatible with the target, so no peer device ID or hand-written EID is required.

### Additional Dependencies

**Ascend Compute Architecture for Neural Networks (CANN) and hcomm**

Install a CANN package that provides the ACL runtime, hcomm headers, and `libhcomm.so`. Source the `set_env.sh` from the package being tested so that `ASCEND_HOME_PATH` identifies that package root. The example and the real transport cannot be built without this environment.

`USE_ASCEND_DIRECT=ON` is also required to supply TENT's Ascend Platform for identifying ACL device pointers. The example disables the Ascend Direct transport at runtime, so measured traffic uses only NPU URMA.

D2D requires two different NPUs because hcomm does not support a same-card loopback channel. Both processes require a valid ACL user device ID, including a Host target.

## AICPU Batch Submission

For Device endpoints, the adapter translates transfers into zero-initialized `HcommBatchTransferDesc` entries. Each launcher retains a pool of reusable request slots. A slot owns a Device descriptor buffer and a pinned Host staging buffer, both sized for 128 descriptors. The host copies descriptors into pinned staging and enqueues asynchronous H2D on the channel stream, avoiding per-chunk ACL allocations and synchronous descriptor copies. Completed slots return to this pool after their ordered completion. The `CPU_KERNEL_MODE=0` ABI still has one `AicpuBatchParams*` argument; it points to the Device array instead of embedding descriptors in the kernel task arguments. A launch carries at most 128 descriptors. Larger adapter batches are split into independent chunks on the same channel stream, preserving submission order.

Every channel is created with `notifyNum=1`, and both bootstrap directions require the same value. This is required because UB Drain skips its completion path when the drain notify or remote drain buffer is absent. A mismatched endpoint is rejected before channel creation rather than allowing an early completion.

The kernel wraps each chunk in `HcommBatchModeStart` / `HcommBatchModeEnd`, submits the whole chunk with one `HcommBatchTransferOnThread` call, and executes `HcommChannelDrainOnThread` after successful submission so the Host completion flag cannot become visible before the transfer finishes. Only an explicit `HCCL_E_NOT_SUPPORT` result from `HcommBatchTransferOnThread` falls back to ordered per-descriptor `HcommWriteOnThread` / `HcommReadOnThread` calls within the same BatchMode, followed by Drain. Other native errors are reported without a per-descriptor replay.

Host CPU channels (`thread == 0`) keep their existing NBI submission and Drain/Fence completion path; they do not use the AICPU Batch API.

The shared outstanding budget is `channel_per_endpoint * drain_batch` work requests per physical rail and per local device, with saturated multiplication for the corresponding byte limit. This preserves backpressure without limiting every worker on the rail to one channel's batch. A smaller `worker_count` does not reduce this configured budget, although actual concurrency remains limited by the active workers and available channels.

## Asynchronous Completion and Quiesce

After a successful launch, the launcher enqueues a Device `AicpuBatchResult` to pinned Host-result D2H copy, followed by a constant-one to Host-flag D2H copy, on the same stream. It does not immediately synchronize the stream for every post. Normal polling is nonblocking: it checks the pending queue head's Host flag and completes only the continuous ready prefix in submission order. A later request cannot overtake an earlier request, and an empty poll means that no request is ready—not that the channel has drained.

Partial completion reduces channel outstanding work only by the number of completions actually returned. Every completed token carries its `native_status`: zero resolves the corresponding slice as `COMPLETED` with its transferred bytes, while nonzero resolves it as `FAILED` with zero transferred bytes. Native execution failures are therefore not reported as successful transfers.

Final quiesce uses the retained `TentNpuUrmaAicpuFence` entry and stream synchronization, followed by forced ordered result processing before resources are released. A successful Fence/quiesce, rather than an empty nonblocking poll, establishes the final drain guarantee. Normal completion calls `HcommChannelDrainOnThread` inside each Post kernel; no separate Drain operator entry is registered.

Performance validation for this Batch/asynchronous implementation is scoped to D2D READ/WRITE on supported hardware. The D2H commands below remain functional coverage, and the Host CPU path is unchanged. This document does not report before/after performance results.

## Build and Deployment

Run the following commands from the Mooncake repository root on an Ascend Linux host:

```bash
source /usr/local/Ascend/ascend-toolkit/set_env.sh

cmake -S . -B build-npu-urma \
  -DUSE_TENT=ON \
  -DUSE_ASCEND_DIRECT=ON \
  -DUSE_NPU_URMA=ON \
  -DBUILD_EXAMPLES=ON

cmake --build build-npu-urma \
  --target transfer_engine_npu_urma_perf \
            tent_npu_urma_aicpu_package -j

cmake --install build-npu-urma
```

If the same configuration has already been generated, only the incremental `cmake --build` command is needed after changing the example. This shortcut does not replace the install step after an AICPU kernel or JSON change.

The install step deploys the AICPU kernel package and JSON under the sourced CANN package's `opp/built-in/op_impl/aicpu` directory and registers the package in `conf/ascend_package_load.ini`. The current JSON registers `TentNpuUrmaAicpuPost` and `TentNpuUrmaAicpuFence`; `TentNpuUrmaAicpuDrain` has been removed because normal completion no longer launches Drain. When upgrading from an older package, rebuild and reinstall the AICPU tar, kernel `.so`, and JSON together. Relinking only the example or host binary does not deploy the new kernel package. Run the install with permission to update those CANN directories, and use the same CANN and driver environment for building, installation, and execution.

Set the example path for the commands below:

```bash
BIN=build-npu-urma/mooncake-transfer-engine/example/transfer_engine_npu_urma_perf
```

## Test Cases

The examples below use NPU 6 as the initiator and NPU 7 as the target. Use two terminals and start the target first. `--segment_id` must match the target's `--local_server_name`; the target's `Target ready` log prints the same segment name.

### D2D: NPU 6 Device Memory to NPU 7 Device Memory

**Start the target on NPU 7:**

```bash
$BIN \
  --metadata_server=P2PHANDSHAKE \
  --local_server_name=127.0.0.1:12345 \
  --mode=target \
  --device_logicid=7 \
  --operation=write \
  --block_size=16384 \
  --batch_size=32 \
  --block_iteration=10 \
  --slice_size=65536
```

The target reports its published Device buffer:

```text
Target ready: segment=127.0.0.1:12345,location=npu:7
```

**Start the initiator on NPU 6:**

```bash
$BIN \
  --metadata_server=P2PHANDSHAKE \
  --local_server_name=127.0.0.1:12346 \
  --mode=initiator \
  --device_logicid=6 \
  --operation=write \
  --block_size=16384 \
  --batch_size=32 \
  --block_iteration=10 \
  --slice_size=65536 \
  --segment_id=127.0.0.1:12345
```

### D2H: NPU 6 Device Memory to Target Host DRAM

Stop the D2D target before starting the Host target. Only the target needs `--target_host_mem=true`; the initiator command is unchanged.

**Start the Host target:**

```bash
$BIN \
  --metadata_server=P2PHANDSHAKE \
  --local_server_name=127.0.0.1:12345 \
  --mode=target \
  --device_logicid=7 \
  --operation=write \
  --target_host_mem=true \
  --block_size=16384 \
  --batch_size=32 \
  --block_iteration=10 \
  --slice_size=65536
```

The target now reports a Host buffer:

```text
Target ready: segment=127.0.0.1:12345,location=cpu:0
```

**Start the initiator on NPU 6:**

```bash
$BIN \
  --metadata_server=P2PHANDSHAKE \
  --local_server_name=127.0.0.1:12346 \
  --mode=initiator \
  --device_logicid=6 \
  --operation=write \
  --block_size=16384 \
  --batch_size=32 \
  --block_iteration=10 \
  --slice_size=65536 \
  --segment_id=127.0.0.1:12345
```

### READ Direction and Quick Smoke Test

The commands above use `--operation=write`, so data moves from the initiator's NPU 6 Device buffer to the target Device or Host buffer. Changing the initiator to `--operation=read` reverses the direction:

- D2D READ: NPU 7 Device memory to NPU 6 Device memory.
- D2H READ: target Host DRAM to NPU 6 Device memory (H2D).

For a quick single-size smoke test, use `--block_size=65536 --block_iteration=1` on both sides.

### Command-Line Options

| Option | Description | Default |
|----------|-------------|---------|
| `--local_server_name` | Local segment name and P2P RPC endpoint in `<host>:<port>` form | `10.20.130.154:12345` |
| `--metadata_server` | Metadata service; this example supports `P2PHANDSHAKE` only | `P2PHANDSHAKE` |
| `--mode` | `target` or `initiator` | `initiator` |
| `--operation` | `write` or `read` | `write` |
| `--segment_id` | Target segment name, normally the target's `--local_server_name` | `10.20.130.154:12346` |
| `--device_logicid` | ACL user device ID of this process | `0` |
| `--target_host_mem` | Allocate and publish the target buffer as `cpu:0`; target only | `false` |
| `--block_size` | Initial Request size in bytes | `32768` |
| `--batch_size` | Number of Requests in one measured batch | `32` |
| `--block_iteration` | Number of measurements; the Request size doubles each time | `10` |
| `--slice_size` | NPU URMA hcomm slice size in bytes | `65536` |
| `--worker_count` | NPU URMA worker thread count | `6` |
| `--channel_per_endpoint` | NPU URMA channel count per endpoint | `6` |
| `--drain_batch` | Maximum pending slices popped per worker iteration | `16` |
| `--report_unit` | Throughput unit: `GB`, `GiB`, `Gb`, `MB`, `MiB`, `Mb`, `KB`, `KiB`, or `Kb` | `GB` |
| `--report_precision` | Number of digits after the decimal point | `2` |

`--worker_count` and `--channel_per_endpoint` set the corresponding TENT transport parameters. Both must be greater than zero, and `worker_count` must not exceed `channel_per_endpoint`. `--drain_batch` sets `transports/npu_urma/drain_batch` and must also be greater than zero. It controls transport scheduling, not the number of public Requests in a measured batch; `--batch_size` retains that meaning. Values greater than 128 are valid: when an adapter batch exceeds the launch limit, the launcher splits it into chunks of at most 128 descriptors. There is no separate AICPU batch-size option.

### Warm-up and Output

Before measuring bandwidth, the initiator submits one request to the target's warm-up buffer using the operation selected by `--operation`. This matches the Ascend Direct example and does not perform a separate WRITE/READ payload comparison.

Each measured iteration prints the Ascend Direct-compatible throughput format:

```text
Test completed: duration <microseconds>us, block size <KiB>KB, total size <KiB>KB , throughput <rate>
```

Failed or timed-out batches stop the example without printing a bandwidth result for that iteration. The reported throughput is the batch payload bytes divided by the measured batch duration. With `--block_size=16384 --block_iteration=10`, the sweep covers 16 KiB through 8 MiB. The largest per-iteration buffer is 512 MiB with the default batch size of 32.

## Important Notes

1. **Native TENT example**: Do not set `MC_USE_TENT=1` for this executable; it constructs `tent::TransferEngine` directly and does not use the classic TE compatibility shim.

2. **AICPU package required**: Device channels execute hcomm OnThread operations inside an AICPU kernel. A successful build alone does not deploy that kernel; run `cmake --install build-npu-urma` before testing.

3. **Route verification**: Check the target's `Target ready` log before comparing results. D2D must show an `npu:N` target location. D2H must show a `cpu:0` target location.

4. **Fair comparison with Ascend Direct**: Use the same `--block_size`, `--batch_size`, `--block_iteration`, `--operation`, and `--report_unit` on both backends. `--slice_size`, `--worker_count`, `--channel_per_endpoint`, and `--drain_batch` are specific to NPU URMA and are independent of the Request count; keep them fixed when comparing NPU URMA revisions. For NPU URMA tuning, compare worker/channel counts and `--drain_batch=16/32/64/128` over multiple runs rather than treating a single result as evidence of improvement.

5. **Topology scope**: This is a manual hardware benchmark for the supported UB CTP supernode topology, not a CLOS benchmark. Mock loopback results are functional only and must not be used as bandwidth evidence.

6. **Shutdown**: Let the initiator finish before stopping the target with Ctrl-C, so the target's registered buffer remains available for all measured iterations.
