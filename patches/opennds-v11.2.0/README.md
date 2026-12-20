# openNDS v11.2.0 auth_restore session-timeout patch

This directory contains a proposed upstream-source patch for
`forward_authentication_service/libs/libopennds.sh` from the openNDS
`v11.2.0` tag. It is deliberately separate from the CoinPulse payment
implementation and does not modify the router.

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
- `../../tests/opennds-auth-restore-test.sh`: isolated POSIX shell boundary test.

## Validation scope

The test covers remaining times -1, 0, 1, 59, 60, 61, 119, and 120 seconds.
It tests the conversion rule in isolation; it is not a full openNDS build or
router integration test. The patch has not been applied to a router or merged
upstream.
