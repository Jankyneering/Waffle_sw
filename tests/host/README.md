# Host tests

Run from the repository root:

```bash
.venv/bin/python tests/host/run_tests.py
```

The runner uses `$CXX` or a system `c++` when available. Otherwise it uses the
`ziglang` Python package (`python -m pip install ziglang`). Set `SANITIZE=0` to
disable ASan/UBSan for toolchains that do not provide those runtimes.

Coverage includes:

- Native execution of the real POCSAG encoder with independent BCH/parity
  checks, text decoding, every frame position, multi-batch boundaries, random
  messages, invalid inputs, and serialization capacity/guard checks.
- Factory-data privacy guards for every release channel, channel tag grammar,
  workflow branch sanitizing, and workflow shell syntax.
- Source invariants for shared-SPI TX exclusion, register-error handling,
  frequency retuning, ordered ntfy retries, long-message buffers, and workflow
  credential/preflight safeguards.

These are host and static checks only. They do not verify SX1278 register
behavior, over-air waveform/timing, ntfy WiFi behavior, or on-pager RX/TX state.
Those checks require the actual hardware.
