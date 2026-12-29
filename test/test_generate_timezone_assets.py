#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Tests for tools/generate_timezone_assets.py."""

from __future__ import annotations

import calendar
import importlib.util
import pathlib
import re
import sys
import tempfile
import unittest
from datetime import datetime, timedelta, timezone
from unittest import mock
from zoneinfo import ZoneInfo, available_timezones


ROOT_DIR = pathlib.Path(__file__).resolve().parents[1]
SCRIPT_PATH = ROOT_DIR / "tools" / "generate_timezone_assets.py"

_SPEC = importlib.util.spec_from_file_location("generate_timezone_assets", SCRIPT_PATH)
if _SPEC is None or _SPEC.loader is None:
    raise RuntimeError(f"Unable to load {SCRIPT_PATH}")

generator = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(generator)

_UTC = timezone.utc
_POSIX_TIME = r"[+-]?\d+(?::\d+){0,2}"
# Zone names as picolibc's tzset() (ESP-IDF v6.1) accepts them: 3 to 10 letters, or 3 to
# 10 letters, digits, '+' and '-' inside angle brackets. Anything else leaves TZ unparsed
# and the device on UTC.
_POSIX_NAME = r"<[-+0-9A-Za-z]{3,10}>|[A-Za-z]{3,10}"
_POSIX_RE = re.compile(
    rf"^(?P<std>{_POSIX_NAME})(?P<std_off>{_POSIX_TIME})"
    rf"(?:(?P<dst>{_POSIX_NAME})(?P<dst_off>{_POSIX_TIME})?"
    rf"(?:,(?P<start>M\d+\.\d\.\d(?:/{_POSIX_TIME})?),(?P<end>M\d+\.\d\.\d(?:/{_POSIX_TIME})?))?)?$"
)


def _posix_seconds(text: str) -> int:
    sign = -1 if text.startswith("-") else 1
    parts = [int(part) for part in text.lstrip("+-").split(":")]
    parts += [0] * (3 - len(parts))
    return sign * (parts[0] * 3600 + parts[1] * 60 + parts[2])


def _posix_rule_local(rule: str, year: int) -> datetime:
    """Local wall time (naive) of an Mm.n.d[/time] rule in `year`."""
    date_part, _, time_part = rule[1:].partition("/")
    month, week, weekday = (int(field) for field in date_part.split("."))
    first_weekday = (calendar.weekday(year, month, 1) + 1) % 7  # Sunday = 0
    day = 1 + ((weekday - first_weekday) % 7) + 7 * (week - 1)
    days_in_month = calendar.monthrange(year, month)[1]
    while day > days_in_month:
        day -= 7
    seconds = _posix_seconds(time_part) if time_part != "" else 7200
    return datetime(year, month, day) + timedelta(seconds=seconds)


def _posix_transitions(posix: str, year: int) -> tuple[int, list[tuple[datetime, int, int]]]:
    """Simulate a POSIX TZ string as newlib/picolibc reads it: (offset at the start of
    `year` in seconds east of UTC, [(utc instant, from offset, to offset), ...])."""
    match = _POSIX_RE.match(posix)
    if match is None:
        raise ValueError(f"unparseable POSIX TZ string {posix!r}")
    std_off = -_posix_seconds(match["std_off"])
    if match["dst"] is None:
        return std_off, []
    dst_off = -_posix_seconds(match["dst_off"]) if match["dst_off"] else std_off + 3600
    if match["start"] is None:
        raise ValueError(f"DST without rules in {posix!r}")
    start = (_posix_rule_local(match["start"], year) - timedelta(seconds=std_off)).replace(tzinfo=_UTC)
    end = (_posix_rule_local(match["end"], year) - timedelta(seconds=dst_off)).replace(tzinfo=_UTC)
    transitions = sorted([(start, std_off, dst_off), (end, dst_off, std_off)])
    initial = dst_off if start > end else std_off
    return initial, transitions


def _offset_seconds(tz: ZoneInfo, instant: datetime) -> int:
    offset = instant.astimezone(tz).utcoffset()
    return int(offset.total_seconds()) if offset is not None else 0


def _zoneinfo_transitions(zone: str, year: int) -> tuple[int, list[tuple[datetime, int, int]]]:
    """Offset changes in `year` straight from zoneinfo (6-hour scan, bisected to the second)."""
    tz = ZoneInfo(zone)
    instant = datetime(year, 1, 1, tzinfo=_UTC)
    end = datetime(year + 1, 1, 1, tzinfo=_UTC)
    initial = _offset_seconds(tz, instant)
    previous = initial
    transitions: list[tuple[datetime, int, int]] = []
    step = timedelta(hours=6)
    while instant < end:
        following = instant + step
        current = _offset_seconds(tz, following)
        if current != previous:
            low = 0
            high = int(step.total_seconds())
            while high - low > 1:
                mid = (low + high) // 2
                if _offset_seconds(tz, instant + timedelta(seconds=mid)) == previous:
                    low = mid
                else:
                    high = mid
            transitions.append((instant + timedelta(seconds=high), previous, current))
            previous = current
        instant = following
    return initial, [entry for entry in transitions if entry[0] < end]


def _hourly_transition_points(zone: str, year: int) -> list[tuple[datetime, int, str, int, str]]:
    """find_transition_points() as an unskipped hourly scan: the reference for its day skip."""
    tz = ZoneInfo(zone)
    transitions: list[tuple[datetime, int, str, int, str]] = []
    step = timedelta(hours=1)
    instant = datetime(year, 1, 1, tzinfo=_UTC)
    end = datetime(year + 1, 1, 1, tzinfo=_UTC)
    prev_key = generator.offset_key(tz, instant)
    while instant < end:
        following = instant + step
        key = generator.offset_key(tz, following)
        if key != prev_key:
            low = 0
            high = int(step.total_seconds())
            while high - low > 1:
                mid = (low + high) // 2
                if generator.offset_key(tz, instant + timedelta(seconds=mid)) == prev_key:
                    low = mid
                else:
                    high = mid
            change = instant + timedelta(seconds=high)
            local_before = (change + timedelta(minutes=prev_key[0])).replace(tzinfo=None)
            transitions.append((local_before, prev_key[0], prev_key[1], key[0], key[1]))
            prev_key = key
        instant = following
    return transitions


def _catalog_rule_mismatches(zones: list[str], year: int) -> dict[str, str]:
    mismatches: dict[str, str] = {}
    for zone in zones:
        posix = generator.iana_to_posix(zone)
        expected = _zoneinfo_transitions(zone, year)
        try:
            actual = _posix_transitions(posix, year)
        except ValueError as exc:
            mismatches[zone] = str(exc)
            continue
        if actual != expected:
            mismatches[zone] = posix
    return mismatches


# Zones whose rules changed during the reference year. The catalog holds the rule in force
# at its end, so they differ from zoneinfo in the reference year and match the year after.
CHANGED_IN_REFERENCE_YEAR: dict[str, str] = {
    "America/Scoresbysund": "moved from -01/+00 to -02/-01 in March 2024",
    "Asia/Almaty": "moved from +06 to +05 on 2024-03-01",
    "Asia/Qostanay": "moved from +06 to +05 on 2024-03-01",
}

# Zones whose offsets one POSIX rule cannot express in any year; the catalog holds the
# offset in force for most of the year. Each must still differ, so the list cannot go
# stale silently.
KNOWN_INEXPRESSIBLE_ZONES: dict[str, str] = {
    "Africa/Casablanca": "Ramadan suspends +01 for a month: two changes outside a DST pair",
    "Africa/El_Aaiun": "Ramadan suspends +01 for a month: two changes outside a DST pair",
}


class GenerateTimezoneAssetsTests(unittest.TestCase):
    def test_generated_catalog_header_has_entries(self):
        # Generated into a temporary directory: components/core/generated/ is gitignored
        # build output, absent on a fresh clone.
        with tempfile.TemporaryDirectory() as tmp:
            header_path = pathlib.Path(tmp) / "timezone_catalog_generated.h"
            argv = [str(SCRIPT_PATH), "--output", str(header_path)]
            with mock.patch.object(sys, "argv", argv):
                self.assertEqual(generator.main(), 0)
            self.assertTrue(header_path.is_file(), msg=str(header_path))
            text = header_path.read_text(encoding="utf-8")
        self.assertIn("kTimezoneCatalogCount", text)
        self.assertIn("timezoneCatalogLookupPosix", text)
        self.assertIn("Europe/Berlin", text)

    def test_an_unreachable_zone_list_falls_back_to_tzdata(self):
        # v0.3.0-rc.7's release tests failed: timeapi.io closed the connection before answering
        # (http.client.RemoteDisconnected, not a URLError), which escaped the fallback.
        import http.client
        import urllib.error

        failures = (
            http.client.RemoteDisconnected("Remote end closed connection without response"),
            http.client.IncompleteRead(b"[\"Europe/Ri"),
            ConnectionResetError(104, "Connection reset by peer"),
            urllib.error.URLError("no route"),
            TimeoutError("timed out"),
        )
        for failure in failures:
            with self.subTest(type(failure).__name__), \
                    mock.patch.object(generator.urllib.request, "urlopen", side_effect=failure), \
                    mock.patch("sys.stderr"):
                self.assertEqual(generator.fetch_timeapi_zone_names(), [])
        with mock.patch.object(generator.urllib.request, "urlopen",
                               side_effect=http.client.RemoteDisconnected("closed")), mock.patch("sys.stderr"):
            zones = generator.load_zone_names()
        self.assertIn("Europe/Riga", zones)

    def test_posix_sign_for_east_of_utc(self):
        posix = generator.iana_to_posix("Europe/Berlin")
        self.assertIn("-1", posix)
        self.assertIn("CEST", posix)

    def test_posix_sign_for_west_of_utc(self):
        posix = generator.iana_to_posix("America/New_York")
        self.assertTrue(posix.startswith("EST") or "EST" in posix)
        self.assertIn("5", posix)

    def test_collect_catalog_sorted_unique(self):
        entries = generator.collect_catalog()
        self.assertGreater(len(entries), 100)
        names = [entry[0] for entry in entries]
        self.assertEqual(names, sorted(names))
        self.assertEqual(len(names), len(set(names)))

    def test_clock_format_follows_the_zones_country(self):
        countries = generator.load_zone_countries()
        for zone in ("America/New_York", "America/Los_Angeles", "America/Toronto", "Australia/Sydney",
                     "Asia/Kolkata", "US/Eastern", "America/Montreal", "Australia/Canberra"):
            with self.subTest(zone):
                self.assertTrue(generator.uses_12_hour(zone, countries))
        for zone in ("Europe/Riga", "Europe/London", "America/Sao_Paulo", "Asia/Tokyo", "Etc/UTC", "UTC"):
            with self.subTest(zone):
                self.assertFalse(generator.uses_12_hour(zone, countries))

    def test_is_valid_iana_zone_rejects_garbage(self):
        self.assertFalse(generator.is_valid_iana_zone("Antarctica/__init__.py"))
        self.assertTrue(generator.is_valid_iana_zone("Europe/Berlin"))

    def test_dst_rules_match_tzdata(self):
        # The DST start time is local standard time and the end time local daylight time;
        # the week is the n-th occurrence of the weekday (5 = last); 02:00 is the default.
        expected = {
            "America/New_York": "EST5EDT,M3.2.0,M11.1.0",
            "Europe/Berlin": "CET-1CEST,M3.5.0,M10.5.0/3",
            "Europe/London": "GMT0BST,M3.5.0/1,M10.5.0",
            "Australia/Sydney": "AEST-10AEDT,M10.1.0,M4.1.0/3",
            "Europe/Riga": "EET-2EEST,M3.5.0/3,M10.5.0/4",
            "Pacific/Auckland": "NZST-12NZDT,M9.5.0,M4.1.0/3",
            "Asia/Tokyo": "JST-9",
        }
        for zone, posix in expected.items():
            with self.subTest(zone=zone):
                self.assertEqual(generator.iana_to_posix(zone), posix)

    def test_numeric_abbreviations_are_quoted(self):
        # tzdata names many zones by their offset ("+04", "-03", "+0530"). POSIX puts such
        # names in angle brackets; unquoted, the device's tzset() rejects the string and
        # stays on UTC. Alphabetic names stay unquoted.
        expected = {
            "Asia/Dubai": "<+04>-4",
            "America/Santiago": "<-04>4<-03>,M9.2.0/0,M4.1.0/0",
            "Asia/Colombo": "<+0530>-5:30",
            "Asia/Kathmandu": "<+0545>-5:45",
            "Asia/Kolkata": "IST-5:30",
        }
        for zone, posix in expected.items():
            with self.subTest(zone=zone):
                self.assertEqual(generator.iana_to_posix(zone), posix)

    def test_zones_that_changed_in_reference_year_get_current_rule(self):
        # Almaty and Qostanay left +06 for +05 in March 2024; Scoresbysund moved to -02/-01 with EU
        # transition instants. The catalog holds the rule in force at the end of 2024. Casablanca
        # and El Aaiun keep +01, their offset outside Ramadan.
        expected = {
            "Asia/Almaty": "<+05>-5",
            "Asia/Qostanay": "<+05>-5",
            "America/Scoresbysund": "<-02>2<-01>,M3.5.6/23,M10.5.0/0",
            "Africa/Casablanca": "<+01>-1",
            "Africa/El_Aaiun": "<+01>-1",
        }
        for zone, posix in expected.items():
            with self.subTest(zone=zone):
                self.assertEqual(generator.iana_to_posix(zone), posix)

    def test_no_dst_name_without_rules(self):
        # A DST name with no ",start,end" rules makes picolibc apply its default DST rule: Almaty as
        # "<+05>-5<+06>" would run at UTC+6.
        zones = sorted(zone for zone in available_timezones() if generator.is_valid_iana_zone(zone))
        bare = {}
        for zone in zones:
            posix = generator.iana_to_posix(zone)
            match = _POSIX_RE.match(posix)
            if match is None or (match["dst"] is not None and match["start"] is None):
                bare[zone] = posix
        self.assertEqual(bare, {})

    def test_day_skipping_scan_matches_hourly_scan(self):
        # find_transition_points() skips days whose offset does not change; it must find
        # exactly what an hourly scan finds, including half-hour DST (Lord_Howe), two-hour
        # DST (Troll), Ramadan suspensions (Casablanca) and mid-year rule changes.
        zones = (
            "Africa/Casablanca",
            "America/New_York",
            "America/Scoresbysund",
            "Antarctica/Troll",
            "Asia/Almaty",
            "Australia/Lord_Howe",
            "Australia/Sydney",
            "Europe/Berlin",
            "Pacific/Chatham",
        )
        for zone in zones:
            for year in (generator.REFERENCE_YEAR, generator.REFERENCE_YEAR + 1):
                with self.subTest(zone=zone, year=year):
                    self.assertEqual(
                        generator.find_transition_points(zone, year),
                        _hourly_transition_points(zone, year),
                    )

    def test_every_zone_reproduces_zoneinfo_transitions(self):
        # Simulates each zone's POSIX rule for the reference year and compares the offset
        # changes with zoneinfo's. Zones that changed rules during the reference year are
        # compared with the year after it.
        zones = sorted(zone for zone in available_timezones() if generator.is_valid_iana_zone(zone))
        self.assertGreater(len(zones), 100)
        year = generator.REFERENCE_YEAR
        mismatches = _catalog_rule_mismatches(zones, year)
        unexpected = {
            zone: posix
            for zone, posix in mismatches.items()
            if zone not in KNOWN_INEXPRESSIBLE_ZONES and zone not in CHANGED_IN_REFERENCE_YEAR
        }
        self.assertEqual(unexpected, {}, msg=f"{len(unexpected)} of {len(zones)} zones differ")
        for zone in list(KNOWN_INEXPRESSIBLE_ZONES) + list(CHANGED_IN_REFERENCE_YEAR):
            with self.subTest(zone=zone, year=year):
                self.assertIn(zone, mismatches)

        next_year = year + 1
        changed = _catalog_rule_mismatches(sorted(CHANGED_IN_REFERENCE_YEAR), next_year)
        self.assertEqual(changed, {}, msg=f"differ from zoneinfo in {next_year}")
        inexpressible = _catalog_rule_mismatches(sorted(KNOWN_INEXPRESSIBLE_ZONES), next_year)
        for zone in KNOWN_INEXPRESSIBLE_ZONES:
            with self.subTest(zone=zone, year=next_year):
                self.assertIn(zone, inexpressible)


if __name__ == "__main__":
    unittest.main()
