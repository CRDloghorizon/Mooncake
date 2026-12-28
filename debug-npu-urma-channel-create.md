# Debug Session: npu-urma-channel-create
- **Status**: [OPEN]
- **progress_status**: collecting
- **Issue**: TENT NPU URMA D2D fails in HcommChannelCreate with rc=15; verify final reciprocal FM edge selection and alignment with npu_urma_firstcheck.
- **Project Root**: d:\commlib\Mooncake
- **Evidence Source**: Existing project GLOG output on the Ascend host (local fallback; the hardware process is remote from this Windows workspace).
- **Evidence Directory**: C:\Users\admin\AppData\Local\Temp\trae-debug\npu-urma-channel-create (reserved but unused by the GLOG fallback)
- **Log File**: User-provided Ascend-host stdout/stderr and GLOG files; no local NDJSON file is active.

## Reproduction Steps
1. Start the NPU 7 device-memory target and NPU 6 initiator with the TENT NPU URMA performance example.
2. Run with GLOG_logtostderr=1 on both sides and retain both complete logs.
3. Observe HcommChannelCreate rc=15 before the correctness WRITE reaches the data plane.

## Hypotheses & Verification
| ID | Hypothesis | Likelihood | Effort | Evidence |
|----|------------|------------|--------|----------|
| A | The final selected endpoints are not the reciprocal NPU 6/NPU 7 FM edge used by first-check. | Medium | Low | REJECTED: target dev7:eid2 ...f807 names dev6 ...d806, and dev6 ...d806 names dev7 ...f807; both directions match exactly. |
| B | The RPC/worker thread calling HcommChannelCreate lacks the expected ACL current device/context. | High | Low | CONFIRMED: target RPC thread expected device 7 but reported current_device=-1, device_rc=107002, current_context=0 and context_rc=107002 immediately before rc=15. |
| C | Passive-client/active-server role direction and synchronous RPC ordering differ from first-check and prevent a valid handshake. | Medium | Low | CONFIRMED for the direction/ordering mismatch: target passive endpoint is client while the active NPU 6 endpoint is server; passive connect also waits before the RPC reply that lets the active side create. Its independent contribution to native rc=15 remains unisolated. |
| D | Creating six channels at once triggers a resource or implementation difference from the one-channel first-check. | Medium | Medium | INCONCLUSIVE: both sides now create six channels successfully, but none becomes READY; no one-channel control has been run. |
| E | The passive server does not poll channel status while the active client polls, so the native handshake cannot advance. | High | Low | INCONCLUSIVE: the active client polls for ten seconds while the passive server waits for a second RPC that only happens after active READY. Native status values are not yet logged. |
| F | Channel names or descriptor fields differ between peers despite successful creation. | Low | Low | INCONCLUSIVE: role, port, EIDs, depths and qos match first-check; full channel names and native status values are not yet logged. |

## Log Evidence
- User pre-fix log: initiator published seven direct NPU 6 edges and one D2H edge. This is candidate publication, not seven simultaneous D2D channel connections.
- User pre-fix log: dev6:eid2 local EID ends d806 and dst_eid ends f807; they are not identical. The native create failure is returned through the target bootstrap RPC with rc=15.
- Static first-check comparison: run_firstcheck.sh selects one reciprocal pair from /etc/hixlep/ub_endpoint_npu_<id>.json and explicitly passes both EIDs; TENT publishes all candidates and uses EdgePairUsable at transfer time.
- 2026-12-26 17:54:29 target pre-fix GLOG: dev7:eid2 ...f807 and dev6:eid2 ...d806 are exact reciprocal endpoints. The passive target has role=client, port=42155 and channels=6.
- 2026-12-26 17:54:29 target pre-fix GLOG: expected_device=7 but current_device=-1, device_rc=107002, current_context=0 and context_rc=107002 on the RPC thread immediately before HcommChannelCreate returned rc=15.
- 2026-12-26 18:14:44 post-fix GLOG: target is server and initiator is client, both use port 39347, both have the expected current ACL device and non-null context, and both successfully create six AICPU_TS channels. The original rc=15 is absent.
- 2026-12-26 18:14:54 post-fix GLOG: the active client times out waiting for channel READY. The second passive bootstrap is therefore not reached. aclrtSynchronizeStream rc=507018 occurs later during failed endpoint cleanup and is not yet a primary cause.

## Instrumentation
- `endpoint.cpp:before_create`: logs the final local/peer NIC and EIDs, reciprocal dst_eids, role, selected hcomm port, channel count and thread id (hypotheses A/C).
- `hcomm_adapter.cpp:before_create`: logs expected/current ACL device, current ACL context and return codes, channel count and thread id immediately before HcommChannelCreate (hypotheses B/C/D).
- `endpoint.cpp:before_create`: now also logs local/peer listen ports, channel_name_base, sq/scq depths and qos for descriptor comparison (hypothesis F).
- `hcomm_adapter.cpp:drive_channels`: logs HcommChannelGetStatus rc and all native status values on the first and every 1000th poll (hypotheses D/E/F).
- Both creation points use the existing GLOG sink. The captured failing run used runId=pre-fix; the rewritten classic-style performance example uses runId=classic-perf.
- The performance example was rewritten to follow transfer_engine_ascend_direct_perf and renamed to transfer_engine_npu_urma_perf. It no longer overrides worker/channel counts, so transport defaults remain six and the temporary one-channel control is no longer active.

## Minimal Fix
- `hcomm_adapter.cpp`: call aclrtSetDevice(real->userDevId()) on the actual RPC/worker thread immediately before building the native channel descriptors.
- `endpoint.cpp`: derive active endpoints as hcomm clients and passive endpoints as hcomm servers from the endpoint key, rather than lexical NIC-name ordering.
- `endpoint.cpp` and `npu_urma_transport.cpp`: let the passive server create channels and reply in kConnecting; after the active client creates and reaches READY, a second bootstrap completes the passive READY wait. No detached handshake thread was added.
- `npu_urma_loopback_engine_test.cpp`: cover active-client/passive-server roles and the two-phase create/READY sequence, including idempotent reuse.
- Local check: git diff --check passed. No local build/test binary or Ascend toolchain is available; pre-commit is not installed. Hardware post-fix verification remains pending.

## Verification Conclusion
Pre-fix evidence rejects incorrect endpoint selection and confirms the missing ACL device/context on the native channel-creation thread. It also confirms the active-server/passive-client direction mismatch and a synchronous RPC ordering problem. The minimal fix must bind the device on the creation thread, assign active=client/passive=server, and split passive channel creation from READY completion so both sides can create before either waits. Post-fix hardware evidence is still required.

## Final Evidence Gate
- **Evidence Sources**: User-provided 2026-12-26 17:54:29 Ascend-host GLOG output; instrumented endpoint.cpp and hcomm_adapter.cpp source locations.
- **progress_status**: analyzed
- **Hypothesis Conclusions**: A=REJECTED, B=CONFIRMED, C=CONFIRMED for direction/ordering (INCONCLUSIVE as an independent native rc=15 cause), D=INCONCLUSIVE
