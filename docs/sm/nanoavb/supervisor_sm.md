# Device Supervisor

![diagram](supervisor_sm.svg)


**Implements:** (no standard — application-level orchestrator over the protocol SMs below)

| State | Entry | Exit |
|-------|-------|------|
| Down | stop_all() | - |

| Event | Start | Down | Init | Ready | Degraded |
|-------|--------|--------|--------|--------|--------|
| UCT | init_iface()<br/>-> Down | -x- | -x- | -x- | -x- |
| LinkUp | -x- | start_protocols()<br/>-> Init | -x- | -x- | -x- |
| LinkDown | -x- | -x- | -> Down | -> Down | -> Down |
| GptpLocked | -x- | -x- | enter_ready()<br/>-> Ready | -x- | report_relocked()<br/>-> Ready |
| GptpLost | -x- | -x- | -x- | report_degraded()<br/>-> Degraded | -x- |
| Timeout | -x- | -x- | timeout_gptp()<br/>-> Init | -x- | -x- |
