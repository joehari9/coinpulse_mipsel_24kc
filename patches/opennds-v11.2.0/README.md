# openNDS v11.2.0 auth_restore session-timeout patch

This directory contains a proposed upstream-source patch for
`forward_authentication_service/libs/libopennds.sh` from the openNDS
`v11.2.0` tag. The source patch is deliberately separate from the CoinPulse
payment implementation: it does not change router configuration or
CoinPulse/payment code.

## Problem

In v11.2.0, `auth_restore()` computes the remaining session duration using
integer division by 60. A positive remainder of 1–59 seconds becomes zero
minutes. The preemptive-authentication argument parser treats a zero or
omitted per-client timeout as “use the global timeout”. With the default
global `sessiontimeout` of 1440 minutes, a daemon restart in this narrow
window can therefore restore a nearly expired session using the global
duration.

## Proposed behavior

- If `session_left <= 0`, skip writing a preemptive-auth entry.
- If `session_left > 0`, round up to the next whole minute:
  `(session_left + 59) / 60`.
- The restored session can gain at most 59 seconds due to minute granularity;
  it cannot accidentally receive the global timeout through a zero value.

This does not change normal login behavior, CoinPulse payment duration
calculation, idle-timeout settings, or the global session timeout.

## Files

- `auth-restore-session-rounding.patch`: proposed source patch.
- `../../tests/opennds-auth-restore-test.sh`: POSIX shell regression tests.

## Validation scope

The regression test covers remaining times -1, 0, 1, 59, 60, 61, 119, and
120 seconds. In CI, it also extracts and executes the actual patched
`auth_restore()` function from the upstream v11.2.0 source. The harness uses
a temporary filesystem, fixed time, and stubbed `ndsctl`/configuration
helpers; it does not contact a running openNDS daemon or payment backend.

The test verifies that expired and exactly-expired sessions do not create a
preemptive-auth entry, while positive remainders create one with the expected
rounded-up timeout. CI separately checks that the patch applies cleanly to the
exact upstream tag and that the patched shell file passes `sh -n`.

## Router validation

A package containing this patch was built for `mipsel_24kc` and installed
on an OpenWrt 23.05.3 test router running openNDS v11.2.0-1. The installed
`auth_restore()` function was extracted from
`/usr/lib/opennds/libopennds.sh` and executed by an isolated runtime harness
with mocked dependencies and a temporary test filesystem.

All six runtime boundary cases passed:

- -1 seconds: skipped
- 0 seconds: skipped
- 1 second: 1 minute
- 59 seconds: 1 minute
- 60 seconds: 1 minute
- 61 seconds: 2 minutes

This confirms the installed function's boundary behavior in the isolated
harness. It is not a full authenticated-client restart/recovery test against
a live openNDS daemon. The patch remains proposed and has not been merged
upstream.
