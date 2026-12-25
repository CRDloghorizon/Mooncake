# NPU URMA Transport (TENT)

The TENT NPU URMA transport is located at `Mooncake/mooncake-transfer-engine/tent/src/transport/npu_urma`. It uses hcomm UB CTP channels and the AICPU thread scheduler for Device endpoints. This is a native TENT transport and is separate from the HIXL/ADXL-based Ascend Direct transport.

## Overview

The transport supports Device-to-Device (D2D) and Device-to-Host (D2H) transfers within the supported UB CTP supernode topology. The manual example at `mooncake-transfer-engine/example/transfer_engine_npu_urma_d2rh_perf.cpp` uses the same roles and block-size sweep as `transfer_engine_ascend_direct_perf`:

- The **target** publishes one Device or Host buffer.
- The **initiator** opens the target segment, checks the payload with a WRITE followed by a READ, and then measures one batch per block size.
- `--block_iteration` doubles the request size after each measured iteration.
- The initiator publishes both direct and host-route Device edges. Reciprocal EID matching selects the route compatible with the target, so no peer device ID or hand-written EID is required.

The executable is named `transfer_engine_npu_urma_d2rh_perf` for historical reasons; it now covers both D2D and D2H.

### Additional Dependencies

**Ascend Compute Architecture for Neural Networks (CANN) and hcomm**

Install a CANN package that provides the ACL runtime, hcomm headers, and `libhcomm.so`. Source the `set_env.sh` from the package being tested so that `ASCEND_HOME_PATH` identifies that package root. The example and the real transport cannot be built without this environment.

`USE_ASCEND_DIRECT=ON` is also required to supply TENT's Ascend Platform for identifying ACL device pointers. The example disables the Ascend Direct transport at runtime, so measured traffic uses only NPU URMA.

D2D requires two different NPUs because hcomm does not support a same-card loopback channel. Both processes require a valid ACL user device ID, including a Host target.

## Build and Deployment

Run the following commands from the Mooncake repository root on an Ascend Linux host:

```bash
source /usr/local/Ascend/ascend-toolkit/set_env.sh

cmake -S . -B build-npu-urma \
  -DWITH_TE=ON \
  -DUSE_TENT=ON \
  -DUSE_ASCEND_DIRECT=ON \
  -DUSE_NPU_URMA=ON \
  -DBUILD_EXAMPLES=ON

cmake --build build-npu-urma \
  --target transfer_engine_npu_urma_d2rh_perf \
            tent_npu_urma_aicpu_package -j

cmake --install build-npu-urma
```

If the same configuration has already been generated, only the incremental `cmake --build` command is needed after changing the example.

The install step deploys the AICPU kernel package and JSON under the sourced CANN package's `opp/built-in/op_impl/aicpu` directory and registers the package in `conf/ascend_package_load.ini`. Run it with permission to update those CANN directories. Use the same CANN and driver environment for building, installation, and execution.

Set the example path for the commands below:

```bash
BIN=build-npu-urma/mooncake-transfer-engine/example/transfer_engine_npu_urma_d2rh_perf
```

## Test Cases

The examples below use NPU 6 as the initiator and NPU 7 as the target. Use two terminals and start the target first. `--segment_id` must match the target's `--local_server_name`; `TARGET_READY` prints the same segment name.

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
TARGET_READY,segment=127.0.0.1:12345,...,location=npu:7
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

`REMOTE_BUFFER` must report the NPU 7 Device buffer:

```text
REMOTE_BUFFER,segment=127.0.0.1:12345,...,location=npu:7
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
TARGET_READY,segment=127.0.0.1:12345,...,location=cpu:0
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

`REMOTE_BUFFER` must report the Host buffer:

```text
REMOTE_BUFFER,segment=127.0.0.1:12345,...,location=cpu:0
```

### READ Direction and Quick Smoke Test

The commands above use `--operation=write`, so data moves from the initiator's NPU 6 Device buffer to the target Device or Host buffer. Changing the initiator to `--operation=read` reverses the direction:

- D2D READ: NPU 7 Device memory to NPU 6 Device memory.
- D2H READ: target Host DRAM to NPU 6 Device memory (H2D).

For a quick single-size smoke test, use `--block_size=65536 --block_iteration=1` on both sides.

### Command-Line Options

| Option | Description | Default |
|----------|-------------|---------|
| `--local_server_name` | Local segment name and P2P RPC endpoint in `<host>:<port>` form | `127.0.0.1:12345` |
| `--metadata_server` | Metadata service; this example supports `P2PHANDSHAKE` only | `P2PHANDSHAKE` |
| `--mode` | `target` or `initiator` | `initiator` |
| `--operation` | `write` or `read` | `write` |
| `--segment_id` | Target segment name, normally the target's `--local_server_name` | `127.0.0.1:12345` |
| `--device_logicid` | ACL user device ID of this process | `0` |
| `--target_host_mem` | Allocate and publish the target buffer as `cpu:0`; target only | `false` |
| `--block_size` | Initial Request size in bytes | `32768` |
| `--batch_size` | Number of Requests in one measured batch | `32` |
| `--block_iteration` | Number of measurements; the Request size doubles each time | `10` |
| `--slice_size` | NPU URMA hcomm slice size in bytes | `65536` |
| `--transfer_timeout_ms` | Timeout for one batch in milliseconds | `30000` |
| `--report_unit` | Throughput unit: `GB`, `GiB`, `Gb`, `MB`, `MiB`, `Mb`, `KB`, `KiB`, or `Kb` | `GB` |
| `--report_precision` | Number of digits after the decimal point | `2` |

### Output and Payload Verification

Before measuring bandwidth, the initiator performs a WRITE, reads the same target range into a separate Device buffer, and compares every payload byte. A successful check prints:

```text
CORRECTNESS PASS,bytes=<bytes>,mismatches=0
```

Each measured iteration prints the Ascend Direct-compatible throughput format:

```text
Test completed: duration <microseconds>us, block size <KiB>KB, total size <KiB>KB , throughput <rate>, slice_size=<bytes>
```

Failed, timed-out, or partially completed batches do not produce a bandwidth result. The reported throughput is the batch payload bytes divided by the measured batch duration. With `--block_size=16384 --block_iteration=10`, the sweep covers 16 KiB through 8 MiB and each side's main buffer is approximately 512 MiB.

## Important Notes

1. **Native TENT example**: Do not set `MC_USE_TENT=1` for this executable; it constructs `tent::TransferEngine` directly and does not use the classic TE compatibility shim.

2. **AICPU package required**: Device channels execute hcomm OnThread operations inside an AICPU kernel. A successful build alone does not deploy that kernel; run `cmake --install build-npu-urma` before testing.

3. **Route verification**: Check `ROLE_ENDPOINT`, `TARGET_READY`, and `REMOTE_BUFFER` before comparing results. D2D must show Device endpoints and an `npu:N` target location. D2H must show a Host target and a `cpu:0` target location.

4. **Fair comparison with Ascend Direct**: Use the same `--block_size`, `--batch_size`, `--block_iteration`, `--operation`, and `--report_unit` on both backends. `--slice_size` is specific to NPU URMA and is independent of the Request size.

5. **Topology scope**: This is a manual hardware benchmark for the supported UB CTP supernode topology, not a CLOS benchmark. Mock loopback results are functional only and must not be used as bandwidth evidence.

6. **Shutdown**: Let the initiator finish before stopping the target with Ctrl-C, so the target's registered buffer remains available for all measured iterations.
