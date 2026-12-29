# Vendored espressif/mdns

- Upstream: `espressif/mdns` 1.15.1 from the ESP Component Registry
  (`espressif/esp-protocols`, `components/mdns`, commit `587888b46aa6a6fd31d69144a6d36079b7adcbb0`).
  All 110 files matched the registry's `CHECKSUMS.json` before they were copied (updated from
  1.14.0 on 2026-11-11).
- Licence: Apache-2.0 (`LICENSE`). `tests/` and `examples/` were left out.
- Upstream documentation and tooling files (CHANGELOG.md, refactoring_details.md, refactor_2025.md,
  mdns_diagram.md, .cz.yaml) are removed; the sources are otherwise verbatim.
- It replaces the managed dependency `espressif/mdns: ^1.14.0` that `components/wifi` used to declare.
  `components/wifi` still says `REQUIRES mdns`, and this directory provides that name through
  `EXTRA_COMPONENT_DIRS` (`CMakeLists.txt`).

## Modification

One change: `resolve_probe_tiebreak()`, defined in the added `private_include/mdns_probe_tiebreak.h`
and called in `mdns_receive.c` after `check_a_collision()` and `check_aaaa_collision()`. The file
header records it. It lives in its own header so `test/test_mdns_probe_tiebreak.cpp` can test it.

Upstream applies the address tie-break from RFC 6762 section 8.2 to every conflicting A/AAAA record. Section 8.2
reserves that tie-break for two hosts that probe for the same name at the same time. As a result, a newcomer whose
IP compared higher kept a name that another host already owned, and both answered for `<name>.local`.
This was measured on a Bitcube on 2026-10-06: a claimant at .250 made the miner rename, a claimant at .100 did not.
With the fix:

- if we are probing and hear an answer that is not a probe, we lose and rename to `<name>-2` (section 8.1);
- if the name is already ours and we hear another host's probe, we defend it by answering;
- if both hosts are probing, the address tie-break still decides (section 8.2).

None of the upstream releases up to and including 1.15.1, nor master as of 2026-11-11, fix this.
Open PR #1159 only limits which hostname gets mangled. Drop this copy once an upstream release fixes it.

## Updating

Download the new release from the registry and check it against its `CHECKSUMS.json`. Copy it over this directory,
keeping `manifest.yaml` and this file, then re-apply the modification above. This directory is excluded from the
MISRA audit like the other vendored code (`test/test_misra_compliance.py`).
