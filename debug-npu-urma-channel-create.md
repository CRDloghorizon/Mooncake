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
| A | The final selected endpoints are not the reciprocal NPU 6/NPU 7 FM edge used by first-check. | Medium | Low | INCONCLUSIVE: candidate publication is visible, but both sides' final path-selected peer EIDs are not yet captured. |
| B | The RPC/worker thread calling HcommChannelCreate lacks the expected ACL current device/context. | High | Low | INCONCLUSIVE: openEndpoint sets the device only on its calling thread; createChannels currently has no same-thread device/context evidence. |
| C | Passive-client-before-active-server channel creation differs from first-check and causes rc=15. | Medium | Low | INCONCLUSIVE: static order is compatible with this hypothesis, but both sides' native call timestamps are missing. |
| D | Creating six channels at once triggers a resource or implementation difference from the one-channel first-check. | Medium | Medium | INCONCLUSIVE: current example uses six channels; no one-channel control has been run. |

## Log Evidence
- User pre-fix log: initiator published seven direct NPU 6 edges and one D2H edge. This is candidate publication, not seven simultaneous D2D channel connections.
- User pre-fix log: dev6:eid2 local EID ends d806 and dst_eid ends f807; they are not identical. The native create failure is returned through the target bootstrap RPC with rc=15.
- Static first-check comparison: run_firstcheck.sh selects one reciprocal pair from /etc/hixlep/ub_endpoint_npu_<id>.json and explicitly passes both EIDs; TENT publishes all candidates and uses EdgePairUsable at transfer time.

## Instrumentation
- `endpoint.cpp:before_create`: logs the final local/peer NIC and EIDs, reciprocal dst_eids, role, selected hcomm port, channel count and thread id (hypotheses A/C).
- `hcomm_adapter.cpp:before_create`: logs expected/current ACL device, current ACL context and return codes, channel count and thread id immediately before HcommChannelCreate (hypotheses B/C/D).
- Both points use runId=pre-fix and the existing GLOG sink. No selection, channel-count, context or connection-order behavior was changed.

## Verification Conclusion
No root cause is confirmed yet. Instrumentation must capture final local/peer EIDs, role, port, channel count, thread identity, ACL device and current context immediately before HcommChannelCreate on both sides.

## Final Evidence Gate
- **Evidence Sources**: User-provided pre-fix log; pending instrumented Ascend-host GLOG output.
- **progress_status**: collecting
- **Hypothesis Conclusions**: A=INCONCLUSIVE, B=INCONCLUSIVE, C=INCONCLUSIVE, D=INCONCLUSIVE
