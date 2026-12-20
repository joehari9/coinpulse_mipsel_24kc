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

## Live daemon restart/recovery test

The patched package was also tested against the running openNDS daemon on the
same OpenWrt 23.05.3 test router, using one dedicated preauthenticated test
client. The client was authenticated with an explicit 10-minute session using
`ndsctl auth`; no CoinPulse transaction or payment backend operation was
performed.

Immediately before the daemon restart, the client's recorded session end was
Unix timestamp `1797777045`. After `/etc/init.d/opennds restart`, openNDS
recovered the same MAC address (`c4:7d:46:53:db:e0`) as an authenticated
`preemptive` client. Its restored entry contained the custom marker
`YXV0aF9yZXN0b3Jl` (Base64 for `auth_restore`) and session end
`1797777090`.

The restored end time was 45 seconds later than the original end time, within
the patch's documented maximum 59-second upward rounding. At the subsequent
status check, openNDS was running normally and reported 121 seconds remaining.
The client was not restored with the 1440-minute global timeout.

This live test demonstrates that the installed patch preserves the remaining
session duration across an actual daemon restart, subject to the documented
minute-granularity rounding. It complements, but does not replace, the
isolated boundary harness and CI checks.

The patch remains proposed in this draft pull request and has not been merged
upstream.
