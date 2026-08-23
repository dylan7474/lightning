# lightning

A terminal-based, real-time global lightning strike map. Connects to the
[Blitzortung.org](https://www.blitzortung.org/) community lightning-detection
network over a WebSocket and plots strikes as they happen on a full-screen
ncurses map, with a real [OpenStreetMap](https://www.openstreetmap.org/)
coastline background so you can actually tell where they are.

![lightning running in a terminal, showing a world map with strike markers](screenshot.png)

## Features

- **Live global strike data** — no API key, no signup, straight from
  Blitzortung's community-run sensor network.
- **Real map background** — a small OpenStreetMap tile mosaic, rendered as
  ANSI-256-color half-block art, in the same Web Mercator projection OSM
  itself uses so strikes land in the right place relative to the
  coastlines.
- **Age-based fading** — strikes flash bright on arrival and fade out over
  a few minutes, giving a rolling picture of where storms are active.
- **Home-location alerts** — mark your own coordinates, get a terminal bell
  and an on-screen alert when a strike lands inside your radius.
- **Graceful degradation** — no network for the map tile, no color
  terminal, no `--home` given? Everything just falls back sensibly; you
  always still get the strikes.

## Requirements

- A C11 compiler (`gcc`/`clang`) and `make`
- `ncursesw`, `libwebsockets`, `json-c`, `libcurl`, `libpng` (dev packages)

On Arch:

```sh
sudo pacman -S ncurses libwebsockets json-c curl libpng
```

On Debian/Ubuntu:

```sh
sudo apt install libncursesw5-dev libwebsockets-dev libjson-c-dev libcurl4-openssl-dev libpng-dev
```

On macOS (Homebrew):

```sh
brew install ncurses libwebsockets json-c curl libpng
```

## Build & run

```sh
make
./lightning
```

```sh
./lightning <lat> <lon> [radius_km]   # mark a home location, alert within radius_km (default 100)
./lightning --help                    # fade-timing flags, --no-map
```

Controls: `q` to quit.

## How it works

Blitzortung's live-data protocol is **unofficial and undocumented** — there's
no public API, no key, no formal spec. This client's understanding of the
wire format was reverse-engineered directly from the JavaScript on
Blitzortung's own live map (`lbr.js` / `live_lightning_maps.js`):

1. Open a TLS WebSocket to one of Blitzortung's community mirrors on port
   443, send `{"a":111}` to subscribe.
2. Each incoming message is one strike, compressed with a small per-message
   LZW variant — decompressed here with a straight C port of the site's own
   `decode()` before it's valid JSON.
3. Mirrors are cycled through on any connection error, so a single mirror
   outage doesn't stop the feed.

**This protocol can and has changed without notice** (it moved from port
3000 to 443, and the subscribe payload changed, at some point before this
was written) — if strikes stop appearing, the likely fix is re-deriving the
current protocol from Blitzortung's live map JS rather than assuming
something else broke. Set `LIGHTNING_DEBUG_LOG=/path/to/file` to dump
connection events and raw/decoded frames for exactly that kind of
debugging, without it corrupting the ncurses screen.

## Map tiles & attribution

The background is a small [OpenStreetMap](https://www.openstreetmap.org/)
tile mosaic (currently a 2x2, 512x512px whole-world image), fetched once and
cached to disk for 30 days under `$XDG_CACHE_HOME` (or `~/.cache`) — a
deliberately light, heavily-cached touch on OSM's shared tile
infrastructure, per their
[tile usage policy](https://operations.osmfoundation.org/policies/tiles/).
Map data © [OpenStreetMap](https://www.openstreetmap.org/copyright)
contributors, shown on-screen as required by that policy. Pass `--no-map`
to skip the fetch entirely and use a plain lat/lon grid instead.

## Disclaimer

This is a personal hobby project, not affiliated with, endorsed by, or
supported by Blitzortung.org or OpenStreetMap. It relies on an unofficial,
reverse-engineered protocol and may break if that protocol changes.

## License

MIT — see [LICENSE](LICENSE).
