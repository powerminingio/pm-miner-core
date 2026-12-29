#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Shared helpers for the static suites that read firmware source as text.

extract_function_body() finds a C++ definition by name and returns its body;
scrub_comments_and_literals() blanks comments and literals so a check does not match prose.
"""

from __future__ import annotations

import os
import pathlib
import re

ROOT_DIR = pathlib.Path(__file__).resolve().parents[1]
# Source roots laid over this repo (tools/run_tests.py). A suite that checks a whole source
# tree goes through SOURCE_ROOTS, so it covers them too.
EXTRA_ROOTS = [pathlib.Path(root) for root in os.environ.get("PM_EXTRA_ROOTS", "").split(os.pathsep) if root]
SOURCE_ROOTS = [ROOT_DIR, *EXTRA_ROOTS]


def relative_path(path: pathlib.Path) -> str:
    """`path` below the source root it is in, with forward slashes."""
    root = next(root for root in SOURCE_ROOTS if path.is_relative_to(root))
    return path.relative_to(root).as_posix()


def _matching_paren(source: str, open_idx: int) -> int:
    """Index of the ")" closing the "(" at open_idx, or -1 if unbalanced."""
    depth = 0
    for idx in range(open_idx, len(source)):
        ch = source[idx]
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0:
                return idx
    return -1


def _definition_brace(source: str, start: int) -> int:
    """Index of the "{" opening the body of the declarator at start, else -1.

    Stepping over the parameter list before looking for the brace is what makes
    a default argument such as "= {}" harmless, and lets a forward declaration
    be told apart from the definition it precedes.
    """
    open_idx = source.find("(", start)
    if open_idx < 0:
        return -1
    close_idx = _matching_paren(source, open_idx)
    if close_idx < 0:
        return -1
    # Trailing qualifiers - const, noexcept, override, a member init list - sit
    # between the parameter list and whatever terminates the declarator.
    for idx in range(close_idx + 1, len(source)):
        if source[idx] == "{":
            return idx
        if source[idx] == ";":
            return -1
    return -1


def extract_function_body(source: str, signature: str | re.Pattern[str]) -> str:
    """Extract a C++ function body by signature (string or regex) using brace matching.

    A string signature is matched on the name alone, up to and including the opening parenthesis;
    the parameter list is deliberately ignored, so adding a parameter or letting clang-format rewrap
    one does not end the test with "signature not found".
    """
    if isinstance(signature, re.Pattern):
        match = signature.search(source)
        if match is None:
            raise AssertionError(f"Function signature not found: {signature.pattern}")
        signature_label = signature.pattern
        brace_start = source.find("{", match.start())
        if brace_start < 0:
            raise AssertionError(f"Opening brace not found for: {signature_label}")
    else:
        key = signature[: signature.index("(") + 1] if "(" in signature else signature
        signature_label = key
        starts = []
        pos = source.find(key)
        while pos >= 0:
            starts.append(pos)
            pos = source.find(key, pos + 1)
        if not starts:
            raise AssertionError(f"Function signature not found: {signature_label}")

        braces = [b for b in (_definition_brace(source, s) for s in starts) if b >= 0]
        if not braces:
            raise AssertionError(f"Opening brace not found for: {signature_label}")
        if len(braces) > 1:
            raise AssertionError(
                f"Ambiguous signature: {signature_label} matches "
                f"{len(braces)} definitions"
            )
        brace_start = braces[0]

    depth = 0
    for idx in range(brace_start, len(source)):
        ch = source[idx]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return source[brace_start + 1 : idx]

    raise AssertionError(f"Unbalanced braces while parsing: {signature_label}")


def scrub_comments_and_literals(text: str) -> str:
    """Strip comments and string/char literals while preserving line layout."""
    result: list[str] = []
    index = 0
    length = len(text)
    state = "code"
    raw_end = None

    while index < length:
        ch = text[index]
        nxt = text[index + 1] if index + 1 < length else ""

        if state == "code":
            if ch == "/" and nxt == "/":
                state = "line_comment"
                result.append(" ")
                result.append(" ")
                index += 2
                continue
            if ch == "/" and nxt == "*":
                state = "block_comment"
                result.append(" ")
                result.append(" ")
                index += 2
                continue
            if ch == '"':
                state = "string"
                result.append(" ")
                index += 1
                continue
            if ch == "'":
                state = "char"
                result.append(" ")
                index += 1
                continue
            # C++ raw string literal: R"delim(... )delim"
            if ch == "R" and nxt == '"':
                marker = index + 2
                while marker < length and text[marker] not in {"(", "\n"}:
                    marker += 1
                if marker < length and text[marker] == "(":
                    delim = text[index + 2 : marker]
                    raw_end = ")" + delim + '"'
                    for token in range(index, marker + 1):
                        result.append("\n" if text[token] == "\n" else " ")
                    index = marker + 1
                    state = "raw_string"
                    continue
            result.append(ch)
            index += 1
            continue

        if state == "line_comment":
            if ch == "\n":
                state = "code"
                result.append("\n")
            else:
                result.append(" ")
            index += 1
            continue

        if state == "block_comment":
            if ch == "*" and nxt == "/":
                state = "code"
                result.append(" ")
                result.append(" ")
                index += 2
            else:
                result.append("\n" if ch == "\n" else " ")
                index += 1
            continue

        if state == "string":
            if ch == "\\":
                result.append(" ")
                if index + 1 < length:
                    result.append(" ")
                    index += 2
                else:
                    index += 1
                continue
            if ch == '"':
                state = "code"
                result.append(" ")
            else:
                result.append("\n" if ch == "\n" else " ")
            index += 1
            continue

        if state == "char":
            if ch == "\\":
                result.append(" ")
                if index + 1 < length:
                    result.append(" ")
                    index += 2
                else:
                    index += 1
                continue
            if ch == "'":
                state = "code"
                result.append(" ")
            else:
                result.append("\n" if ch == "\n" else " ")
            index += 1
            continue

        if state == "raw_string":
            assert raw_end is not None
            if text.startswith(raw_end, index):
                for token in raw_end:
                    result.append("\n" if token == "\n" else " ")
                index += len(raw_end)
                state = "code"
                raw_end = None
            else:
                result.append("\n" if ch == "\n" else " ")
                index += 1
            continue

    return "".join(result)


def _helper_definition_body(source: str, name: str) -> str:
    """Body of the file-local function name, defined at the start of a line in source."""
    pattern = re.compile(r"^(?:static\s+)?[A-Za-z_][^\n;(){}=]*\b" + re.escape(name) + r"\(", re.M)
    braces = [b for b in (_definition_brace(source, m.start()) for m in pattern.finditer(source))
              if b >= 0]
    if len(braces) != 1:
        raise AssertionError(f"{name}: {len(braces)} definitions found, expected 1")
    depth = 0
    for idx in range(braces[0], len(source)):
        if source[idx] == "{":
            depth += 1
        elif source[idx] == "}":
            depth -= 1
            if depth == 0:
                return source[braces[0] + 1 : idx]
    raise AssertionError(f"Unbalanced braces while parsing: {name}")


def inline_helper_calls(body: str, source: str, helpers: tuple[str, ...]) -> str:
    """body with each call to one of helpers replaced by that helper's body, recursively.

    A function split into step helpers stays checkable as one sequence: an order rule
    between two statements still holds when they now sit in different helpers, because
    each helper's text lands where it is called. helpers are file-local functions of
    source, defined at the start of a line; a helper nobody calls stays out of the
    result, so a pin on its text fails.
    """
    call = re.compile(r"(?<![\w.>:])(" + "|".join(re.escape(h) for h in helpers) + r")\(")
    for _ in range(4 * len(helpers) + 1):
        match = call.search(body)
        if match is None:
            return body
        close = _matching_paren(body, match.end() - 1)
        if close < 0:
            raise AssertionError(f"Unbalanced call to {match.group(1)}")
        inlined = _helper_definition_body(source, match.group(1))
        body = body[: match.start()] + "{" + inlined + "}" + body[close + 1 :]
    raise AssertionError("inline_helper_calls: helpers call each other in a cycle")
