# Host tests

Run from the repository root:

```bash
python tests/host/run_tests.py
```

The runner uses the active Python interpreter and no third-party Python
packages. Workflow tests also invoke Bash and `sed`, so both executables must
be on `PATH`. A host C++ compiler (`c++`, `g++`, or `clang++`) or Zig is required
for the compiled repeater-name behavior test. The test also finds Zig in the
project's `.venv` when present. On Windows, use Git Bash or WSL; Windows test
execution is not verified by repository automation.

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
- Documentation links, PlatformIO environment names, upload examples,
  serial-command coverage, generated UI hashes/images, compiler-path
  portability, and the unchanged License & Acknowledgements block.

The real UI renderer has a separate test suite that needs a host C++ compiler.
See [the renderer guide](../../tools/ui_docs/README.md).

These are host checks, not hardware verification. They do not verify SX1278
register behavior, over-air reception, RSSI expiry, WiFi loss, or on-pager state.
Those checks require the actual hardware.
