# tz database extracts

Used by `tools/generate_timezone_assets.py` to give each catalog zone its country, for the
Bitcube's automatic 12/24-hour clock (`display.clock_format` `auto`).

- `zone.tab`: the tz database's zone-to-country table, as published.
- `links.tab`: the database's links (old names for a zone, `L <zone> <alias>`), taken from
  `tzdata.zi`.

Source: the IANA tz database, version 2026f (https://www.iana.org/time-zones). The tz database
is in the public domain. To refresh: copy `/usr/share/zoneinfo/zone.tab`, and the `L` lines of
`/usr/share/zoneinfo/tzdata.zi` into `links.tab`, from an up-to-date tzdata package.
