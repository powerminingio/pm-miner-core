#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""
Generate embedded IANA timezone catalog with POSIX TZ strings for ESP32 setenv/tzset.

Uses Python zoneinfo (tzdata) at build time only; firmware stores a compact flash table.
The zone list is fetched from https://timeapi.io on every run (30 s timeout); when that
fails it falls back to the zones zoneinfo/tzdata know.
"""

from __future__ import annotations

import argparse
import calendar
import functools
import http.client
import json
import re
import sys
import urllib.request
from datetime import datetime, timedelta, timezone
from pathlib import Path

try:
    from zoneinfo import ZoneInfo, available_timezones
except ImportError:  # pragma: no cover - Python < 3.9
    ZoneInfo = None  # type: ignore[misc, assignment]
    available_timezones = lambda: set()  # type: ignore[assignment]


SCRIPT_DIR = Path(__file__).resolve().parent
PROJECT_ROOT = SCRIPT_DIR.parent
DEFAULT_OUTPUT = PROJECT_ROOT / "components" / "core" / "generated" / "timezone_catalog_generated.h"

# Year whose offsets and DST transitions become the POSIX rules. Fixed rather than the
# build date so the generated catalog does not change on its own. A zone whose rules
# changed during this year gets the rule in force at its end, read from the year after.
REFERENCE_YEAR = 2024

# Canonical IANA zones used for wall clocks (excludes deprecated 3-letter aliases).
SKIP_ZONES = frozenset(
    {
        "GMT",
        "GMT+0",
        "GMT-0",
        "GMT0",
        "Greenwich",
        "UCT",
        "UTC",
        "Universal",
        "Zulu",
        "localtime",
    }
)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Generate timezone catalog header")
    parser.add_argument(
        "--output",
        type=Path,
        default=DEFAULT_OUTPUT,
        help="Output header path",
    )
    return parser.parse_args()


def posix_hours_from_offset_minutes(offset_minutes: int) -> str:
    # POSIX TZ uses positive values west of Greenwich (opposite of UTC offset sign).
    posix_minutes = -offset_minutes
    if posix_minutes == 0:
        return "0"
    sign = ""
    if posix_minutes < 0:
        sign = "-"
    total = abs(posix_minutes)
    hours = total // 60
    minutes = total % 60
    if minutes == 0:
        return f"{sign}{hours}"
    return f"{sign}{hours}:{minutes:02d}"


@functools.lru_cache(maxsize=None)
def sanitize_abbr(abbr: str) -> str:
    # POSIX TZ zone names: an unquoted name is letters only; any other name, such as
    # tzdata's numeric "-04" or "+0530", goes in angle brackets. picolibc's tzset()
    # (ESP-IDF v6.1) takes 3 to 10 letters unquoted, or 3 to 10 letters, digits, '+' and
    # '-' quoted, and rejects the whole string otherwise.
    cleaned = re.sub(r"[^A-Za-z0-9+-]", "", abbr or "")[:10]
    if len(cleaned) < 3:
        return "UTC"
    if cleaned.isalpha():
        return cleaned
    return f"<{cleaned}>"


def offset_key(tz: "ZoneInfo", instant: datetime) -> tuple[int, str]:
    local = instant.astimezone(tz)
    off = local.utcoffset()
    off_min = int(off.total_seconds() // 60) if off is not None else 0
    return (off_min, sanitize_abbr(local.tzname() or "UTC"))


def find_transition_points(zone_name: str, year: int) -> list[tuple[datetime, int, str, int, str]]:
    # Scans UTC day by day; a day whose end differs from its start is scanned hour by hour
    # and each change bisected to the second. A day whose offset changes and changes back
    # is not seen (no zone does that). Each transition is reported as the naive local wall
    # time just before it, in the offset in force before it: local standard time for a
    # DST start, local daylight time for a DST end, which is what a POSIX Mm.n.d/time rule
    # means.
    tz = ZoneInfo(zone_name)
    transitions: list[tuple[datetime, int, str, int, str]] = []
    day = timedelta(days=1)
    step = timedelta(hours=1)
    day_start = datetime(year, 1, 1, tzinfo=timezone.utc)
    end = datetime(year + 1, 1, 1, tzinfo=timezone.utc)
    prev_key = offset_key(tz, day_start)
    while day_start < end:
        day_end = day_start + day
        if offset_key(tz, day_end) == prev_key:
            day_start = day_end
            continue
        instant = day_start
        while instant < day_end:
            following = instant + step
            key = offset_key(tz, following)
            if key != prev_key:
                low = 0
                high = int(step.total_seconds())
                while high - low > 1:
                    mid = (low + high) // 2
                    if offset_key(tz, instant + timedelta(seconds=mid)) == prev_key:
                        low = mid
                    else:
                        high = mid
                change = instant + timedelta(seconds=high)
                local_before = (change + timedelta(minutes=prev_key[0])).replace(tzinfo=None)
                transitions.append((local_before, prev_key[0], prev_key[1], key[0], key[1]))
                prev_key = key
            instant = following
        day_start = day_end
    return transitions


def m_rule_from_datetime(dt: datetime) -> str:
    # POSIX: Mm.n.d[/time] where n=1..5 is the n-th occurrence of weekday d in the month
    # (5 = the last one), d=0..6 weekday (Sun=0); time defaults to 02:00:00.
    month = dt.month
    weekday = (dt.weekday() + 1) % 7
    week = (dt.day - 1) // 7 + 1
    if dt.day + 7 > calendar.monthrange(dt.year, month)[1]:
        week = 5
    rule = f"M{month}.{week}.{weekday}"
    if dt.hour == 2 and dt.minute == 0 and dt.second == 0:
        return rule
    if dt.second != 0:
        return f"{rule}/{dt.hour}:{dt.minute:02d}:{dt.second:02d}"
    if dt.minute != 0:
        return f"{rule}/{dt.hour}:{dt.minute:02d}"
    return f"{rule}/{dt.hour}"


def posix_rule_for_year(zone_name: str, year: int) -> str:
    # The zone's POSIX rule as `year` shows it, or "" when the year's offset changes are
    # not one rule: a rule has either no change in the year, or exactly one DST start and
    # one DST end between the January and July offsets. A zone that moved to a new offset
    # or new rules during the year, or suspends DST for Ramadan, gives "".
    tz = ZoneInfo(zone_name)
    jan = datetime(year, 1, 15, 12, 0, 0, tzinfo=tz)
    jul = datetime(year, 7, 15, 12, 0, 0, tzinfo=tz)

    def offset_minutes(dt: datetime) -> int:
        off = dt.utcoffset()
        return int(off.total_seconds() // 60) if off is not None else 0

    jan_off = offset_minutes(jan)
    jul_off = offset_minutes(jul)
    jan_abbr = sanitize_abbr(jan.tzname() or "UTC")
    jul_abbr = sanitize_abbr(jul.tzname() or "UTC")
    transitions = find_transition_points(zone_name, year)

    if jan_off == jul_off:
        if transitions:
            return ""
        posix_off = posix_hours_from_offset_minutes(jan_off)
        return f"{jan_abbr}{posix_off}"

    std_off = min(jan_off, jul_off)
    dst_off = max(jan_off, jul_off)
    std_abbr = jan_abbr if jan_off <= jul_off else jul_abbr
    dst_abbr = jul_abbr if dst_off == jul_off else jan_abbr
    std_posix = posix_hours_from_offset_minutes(std_off)

    start_rule = ""
    end_rule = ""
    for dt, from_off, _from_abbr, to_off, _to_abbr in transitions:
        if from_off == std_off and to_off == dst_off:
            start_rule = m_rule_from_datetime(dt)
        elif from_off == dst_off and to_off == std_off:
            end_rule = m_rule_from_datetime(dt)

    # Without both rules picolibc applies its default DST rule to a DST name.
    if start_rule == "" or end_rule == "" or len(transitions) != 2:
        return ""

    if dst_off - std_off == 60:
        return f"{std_abbr}{std_posix}{dst_abbr},{start_rule},{end_rule}"

    dst_posix = posix_hours_from_offset_minutes(dst_off)
    return f"{std_abbr}{std_posix}{dst_abbr}{dst_posix},{start_rule},{end_rule}"


def prevailing_offset_rule(zone_name: str, year: int) -> str:
    # Fixed-offset rule for the offset (and name) in force for most of `year`: the closest
    # single rule for a zone no POSIX rule describes, such as Casablanca's +01 outside
    # Ramadan.
    tz = ZoneInfo(zone_name)
    start = datetime(year, 1, 1, tzinfo=timezone.utc)
    end = datetime(year + 1, 1, 1, tzinfo=timezone.utc)
    key = offset_key(tz, start)
    held: dict[tuple[int, str], float] = {}
    for local_before, from_off, _from_abbr, to_off, to_abbr in find_transition_points(zone_name, year):
        change = (local_before - timedelta(minutes=from_off)).replace(tzinfo=timezone.utc)
        held[key] = held.get(key, 0.0) + (change - start).total_seconds()
        start = change
        key = (to_off, to_abbr)
    held[key] = held.get(key, 0.0) + (end - start).total_seconds()
    off_min, abbr = max(held.items(), key=lambda item: item[1])[0]
    return f"{abbr}{posix_hours_from_offset_minutes(off_min)}"


def iana_to_posix(zone_name: str) -> str:
    if ZoneInfo is None:
        return "UTC0"
    try:
        ZoneInfo(zone_name)
    except Exception:
        return ""

    rule = posix_rule_for_year(zone_name, REFERENCE_YEAR)
    if rule != "":
        return rule
    # The zone changed during the reference year: take the rule in force at its end, as
    # the year after shows it.
    rule = posix_rule_for_year(zone_name, REFERENCE_YEAR + 1)
    if rule != "":
        return rule
    return prevailing_offset_rule(zone_name, REFERENCE_YEAR + 1)


def is_valid_iana_zone(zone: str) -> bool:
    if zone in SKIP_ZONES:
        return False
    if zone == "" or "/" not in zone:
        return False
    if "__" in zone or zone.endswith(".py") or zone.endswith(".pyc"):
        return False
    return re.fullmatch(r"[A-Za-z0-9_+-]+(/[A-Za-z0-9_+-]+)*", zone) is not None


def fetch_timeapi_zone_names() -> list[str]:
    zones: list[str] = []
    try:
        with urllib.request.urlopen(
            "https://timeapi.io/api/v1/timezone/availabletimezones",
            timeout=30,
        ) as response:
            payload = json.loads(response.read().decode("utf-8"))
        if isinstance(payload, list):
            for item in payload:
                if isinstance(item, str) and is_valid_iana_zone(item):
                    zones.append(item)
    # OSError covers URLError, timeouts and a reset or closed connection (RemoteDisconnected,
    # raised while reading the answer, is not wrapped in a URLError); ValueError a bad body.
    except (OSError, http.client.HTTPException, ValueError) as exc:
        print(f"WARNING: unable to fetch timeapi.io zone list: {exc}", file=sys.stderr)
    return sorted(set(zones))


def load_zone_names() -> list[str]:
    zones = fetch_timeapi_zone_names()
    if zones:
        return zones

    discovered: set[str] = set()
    for zone in available_timezones():
        if is_valid_iana_zone(zone):
            discovered.add(zone)

    try:
        import tzdata  # type: ignore[import-not-found]

        zoneinfo_root = Path(tzdata.__path__[0]) / "zoneinfo"
        if zoneinfo_root.is_dir():
            for path in zoneinfo_root.rglob("*"):
                if not path.is_file():
                    continue
                rel = path.relative_to(zoneinfo_root).as_posix()
                if is_valid_iana_zone(rel):
                    discovered.add(rel)
    except ImportError:
        pass

    return sorted(discovered)


def collect_catalog() -> list[tuple[str, str]]:
    entries: list[tuple[str, str]] = []
    for zone in load_zone_names():
        if not is_valid_iana_zone(zone):
            continue
        posix = iana_to_posix(zone)
        if posix == "":
            continue
        entries.append((zone, posix))
    return entries


TZ_DATA_DIR = Path(__file__).resolve().parent / "data" / "tz"
# Countries whose usual clock is 12-hour (CLDR's preferred hour cycle): the Bitcube's
# "auto" clock format follows the time zone's country.
CLOCK12_COUNTRIES = frozenset({"US", "CA", "AU", "NZ", "IN", "PH", "PK", "BD", "EG", "SA", "MY", "KR", "MX", "CO"})


def load_zone_countries() -> dict[str, str]:
    """Zone (or an old name for one) to its ISO country code, from the vendored tz tables."""
    countries: dict[str, str] = {}
    for line in (TZ_DATA_DIR / "zone.tab").read_text(encoding="utf-8").splitlines():
        if line.startswith("#") or not line.strip():
            continue
        fields = line.split("\t")
        if len(fields) >= 3:
            countries[fields[2]] = fields[0]
    for line in (TZ_DATA_DIR / "links.tab").read_text(encoding="utf-8").splitlines():
        fields = line.split()
        if len(fields) == 3 and fields[0] == "L" and fields[1] in countries:
            countries.setdefault(fields[2], countries[fields[1]])
    return countries


def uses_12_hour(zone: str, countries: dict[str, str]) -> bool:
    return countries.get(zone, "") in CLOCK12_COUNTRIES


def c_escape(value: str) -> str:
    return value.replace("\\", "\\\\").replace('"', '\\"')


def emit_header(entries: list[tuple[str, str]]) -> str:
    countries = load_zone_countries()
    lines: list[str] = [
        "/**",
        " * @file timezone_catalog_generated.h",
        " * @brief Build-generated IANA timezone catalog (POSIX TZ strings)",
        " *",
        " * @note Generated by tools/generate_timezone_assets.py — do not edit.",
        " */",
        "",
        "#pragma once",
        "",
        "#include <cstddef>",
        "#include <cstring>",
        "",
        "namespace PMCore",
        "{",
        "",
        "struct TimezoneCatalogEntry",
        "{",
        "    const char *iana;",
        "    const char *posix;",
        "    bool clock12;  ///< the zone's country usually shows a 12-hour clock",
        "};",
        "",
        f"static constexpr size_t kTimezoneCatalogCount = {len(entries)}U;",
        "",
        "static constexpr TimezoneCatalogEntry kTimezoneCatalog[kTimezoneCatalogCount] =",
        "{",
    ]

    for iana, posix in entries:
        clock12 = "true" if uses_12_hour(iana, countries) else "false"
        lines.append(f'    {{"{c_escape(iana)}", "{c_escape(posix)}", {clock12}}},')

    lines.extend(
        [
            "};",
            "",
            "/** @p iana's catalog entry, or nullptr. */",
            "inline const TimezoneCatalogEntry *timezoneCatalogFind(const char *iana)",
            "{",
            "    if (iana == nullptr)",
            "    {",
            "        return nullptr;",
            "    }",
            "",
            "    size_t left = 0U;",
            "    size_t right = kTimezoneCatalogCount;",
            "    while (left < right)",
            "    {",
            "        const size_t mid = left + ((right - left) / 2U);",
            "        const int cmp = std::strcmp(kTimezoneCatalog[mid].iana, iana);",
            "        if (cmp == 0)",
            "        {",
            "            return &kTimezoneCatalog[mid];",
            "        }",
            "        if (cmp < 0)",
            "        {",
            "            left = mid + 1U;",
            "        }",
            "        else",
            "        {",
            "            right = mid;",
            "        }",
            "    }",
            "    return nullptr;",
            "}",
            "",
            "inline const char *timezoneCatalogLookupPosix(const char *iana)",
            "{",
            "    const TimezoneCatalogEntry *entry = timezoneCatalogFind(iana);",
            "    return (entry != nullptr) ? entry->posix : nullptr;",
            "}",
            "",
            "/** Whether @p iana's country usually shows a 12-hour clock (false for unknown zones). */",
            "inline bool timezoneCatalogUses12Hour(const char *iana)",
            "{",
            "    const TimezoneCatalogEntry *entry = timezoneCatalogFind(iana);",
            "    return (entry != nullptr) && entry->clock12;",
            "}",
            "",
            "inline bool timezoneCatalogIsKnown(const char *iana)",
            "{",
            "    return timezoneCatalogLookupPosix(iana) != nullptr;",
            "}",
            "",
            "inline size_t timezoneCatalogSearch(",
            "    const char *prefix, size_t offset, size_t limit,",
            "    const char *out_iana[], size_t out_capacity)",
            "{",
            "    if (out_iana == nullptr || out_capacity == 0U)",
            "    {",
            "        return 0U;",
            "    }",
            "",
            "    const size_t prefix_len = (prefix != nullptr) ? std::strlen(prefix) : 0U;",
            "    size_t matched = 0U;",
            "    size_t written = 0U;",
            "    for (size_t i = 0U; i < kTimezoneCatalogCount; ++i)",
            "    {",
            "        const char *iana = kTimezoneCatalog[i].iana;",
            "        if (prefix_len > 0U)",
            "        {",
            "            if (std::strncmp(iana, prefix, prefix_len) != 0)",
            "            {",
            "                continue;",
            "            }",
            "        }",
            "        if (matched < offset)",
            "        {",
            "            ++matched;",
            "            continue;",
            "        }",
            "        if (written >= limit || written >= out_capacity)",
            "        {",
            "            break;",
            "        }",
            "        out_iana[written] = iana;",
            "        ++written;",
            "        ++matched;",
            "    }",
            "    return written;",
            "}",
            "",
            "} // namespace PMCore",
            "",
        ]
    )
    return "\n".join(lines)


def write_if_changed(path: Path, content: str) -> bool:
    if path.exists():
        existing = path.read_text(encoding="utf-8")
        if existing == content:
            return False
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8", newline="\n")
    return True


def main() -> int:
    args = parse_args()
    entries = collect_catalog()
    if not entries:
        print("ERROR: timezone catalog is empty", file=sys.stderr)
        return 1

    output = emit_header(entries)
    changed = write_if_changed(args.output, output)
    action = "Generated" if changed else "Up to date"
    print(f"{action} {args.output} ({len(entries)} zones)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
