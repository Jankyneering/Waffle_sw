# Host tests

Run from the repository root:

```bash
.venv/bin/python tests/host/run_tests.py
```

The runner uses the active Python interpreter and does not require a C++
toolchain or additional packages.

Coverage includes:

- Factory-data privacy guards for every release channel, including private
  credentials/messages and unknown or legacy fields.
- Alpha, nightly/RC, and stable tag grammar shared by packaging and the WebUI
  release-asset proxy.
- Workflow branch sanitizing, shell syntax, credential handling, channel
  targets, and packaging preflight ordering.
- WebUI raw-command validation, release-channel filtering, manifest checks,
  and deferred firmware-logger writes.
- WebUI updater downloads, total watchdog deadlines (including an uninterruptible
  connect), cancellation, stale-write prevention, truncated-response recovery,
  conditional requests, crash-safe restart recovery, same-channel persistence,
  and volume writability.
- Worker wake-up, atomic-write directory fsync, dynamic HEAD routing, anti-framing
  headers, Host/Origin validation, settings API validation, out-of-order WebUI
  request guards, and minimal container build-context configuration.
- Source checks that the deferred TX feature and its schema/controls are
  absent and the known-working RX start sequence remains intact.

These are host and static checks only. They do not verify SX1278 register
behavior, over-air reception, on-pager state, or the container image build.
Hardware and Docker/Podman runtime checks require those respective environments.
