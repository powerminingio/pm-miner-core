# Contributing

Bug reports, fixes and new boards or drivers are welcome.

## Terms

> PowerMining also ships closed firmware built on this code. By submitting a change you confirm that
> you wrote it or have the right to submit it. You license it to everyone under GPL-3.0-only, and you
> also give PowerMining a permanent, worldwide, free and irrevocable right to use, change and
> distribute it under any other terms, including in closed products. You keep your copyright. Accept
> this by adding `Signed-off-by: Your Name <email>` to every commit (`git commit -s`).
> Do not submit code copied from other projects. Open an issue that names the source instead.

A pull request is merged only when every commit has that line. There is nothing else to sign.

## Before you open a pull request

1. Read [AGENTS.md](AGENTS.md): the engineering rules, and the contracts that must not change.
2. A bug fix comes with a test that fails without it.
3. Run `python tools/run_tests.py`, and build the boards your change touches
   (`python tools/build_pipeline.py <board>`). This repository has no CI, so say in the pull request what
   you ran and on which hardware.
4. New files start with `SPDX-License-Identifier: GPL-3.0-only` in a comment.

[DEVELOPER.md](DEVELOPER.md) section 13 explains how to add a board, a driver or a setting.

## Reporting a problem

Say which board and firmware version (`status.system.firmware_version` in `GET /api/status`), and add the
output of `GET /api/logs` and `GET /api/faults`. They hold no passwords, but they do show your pool user
and network name: remove what you do not want to publish.
