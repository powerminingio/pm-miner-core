# Formatting And Naming Guide

## C/C++

- Braces: Allman style (`BreakBeforeBraces: Allman` via `.clang-format`)
- Classes / structs / enums / typedef-like types: `UpperCamelCase`
- Variables, parameters, and members: `snake_case`; private and protected members end in `_`
- Constants (`const` / `constexpr`): `kCamelCase` or `UPPER_SNAKE_CASE`, matching the file
- `#define` macros: `UPPER_SNAKE_CASE`

Transition note:
- Both constant styles are in use; within one file, follow the style already there.
- A new file may use either; do not convert existing constants just to change style.

## Tools

- Formatter config: `.clang-format`. Run `clang-format -i <file>` on files you change; no test
  enforces it.
- Naming policy config: `.clang-tidy` (`readability-identifier-naming`), for use with clang-tidy
  or clangd in the editor. Not enforced by a test either.
- MISRA lexical subset: `test/test_misra_compliance.py` fails on forbidden constructs and on runtime
  allocation in `components/` and `main/` (generated and vendored code excluded). It runs as part of
  `python tools/run_tests.py --tier static`; see [docs/TEST_PLAN.md](docs/TEST_PLAN.md).
