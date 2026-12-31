# Host tests

Run from the repository root:

```bash
python tests/host/run_tests.py
```

The runner uses the active Python interpreter and no third-party Python
packages. Workflow tests also invoke Bash and `sed`, so both executables must
be on `PATH`. A host C++ compiler (`c++`, `g++`, or `clang++`) or Zig is required
for the compiled repeater-name, radio-handoff, scrolling-configuration, and
message-store behavior tests. The tests also find Zig in the project's `.venv`
when present. On Windows, use Git
Bash or WSL; Windows test execution is not verified by repository automation.

Coverage includes:

- Factory-data privacy guards for every release channel, including private
  credentials/messages and unknown or legacy fields.
- Alpha, nightly/RC, and stable tag grammar shared by packaging and the WebUI
  release-asset proxy.
- Workflow branch sanitizing, shell syntax, credential handling, channel
  targets, and packaging preflight ordering.
- WebUI raw-command validation, release-channel filtering, manifest checks,
  and deferred firmware-logger writes.
- Source checks that the deferred TX feature and its schema/controls are
  absent and the known-working RX start sequence remains intact.
- Compiled repeater-name sanitization, source tracking, and expiry tests, plus
  configuration, special-RIC, WebUI, and Network UI wiring checks.
- Compiled radio-handoff policy tests for canonical mode strings, timeout
  limits, exact timer boundaries, RF-activity timer reset, and timer wrap.
- Handoff integration/source checks for factory defaults, legacy migration and
  projection, runtime WiFi guards, serial upload/status, and the embedded WebUI
  contract.
- Scrolling-speed factory defaults, legacy fallback, validation, configuration
  serialization, and pager/WebUI application checks.
- Compiled message-store tests for 256-row rollover, oldest-message replacement,
  oversized-store migration and boot compaction, valid-index read/unread/delete
  edits, invalid-row and outgoing-row handling, maximum escaped text,
  staged-append failure preservation using injected file-size failures,
  write-failure preservation, and checked recovery failures.
- SPIFFS capacity checks with rotation and filesystem-overhead reserves, plus
  source checks that all 256 rows are exposed without a whole-file RAM buffer.
- Restore-cancellation, summary-read failure handling, validity-latched rebuild
  retries, map-before-generation publication, recovery-before-validation,
  notification store-lock/generation
  checks, store-generation, generation-checked serial edits, storage-ready,
  strict serial parsing, staged-clear source guards, and embedded-HTML
  bulk-action identity/generation and live-event invalidation guards.
- Static radio-driver tests for `stopRx()` cleanup, sleep/standby transitions,
  stopped-state safety, and unchanged RX start sequences.
- Documentation links, PlatformIO environment names, upload examples,
  serial-command coverage, generated UI hashes/images, compiler-path
  portability, and the unchanged License & Acknowledgements block.

The real UI renderer has a separate test suite that needs a host C++ compiler.
See [the renderer guide](../../tools/ui_docs/README.md).

These are host checks, not hardware verification. They do not exercise physical
SX1278 register behavior, over-air reception, actual RSSI expiry, WiFi loss,
RF sleep/wake, WiFi disconnect timing, SPIFFS wear from staged full-store
rewrites, task stack high-water marks, or on-pager state. Auto handoff,
RF sleep/wake, rolling storage on the device, and the new on-pager
scrolling/display behavior are still pending; those checks require the actual
hardware.
