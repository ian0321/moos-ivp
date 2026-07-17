# pMarineViewer — Web Map & View Enhancements

This branch adds a live online basemap to pMarineViewer plus a few
view/interaction improvements. Everything is off or inert unless you opt in,
so existing missions behave exactly as before.

## What changed

1. **Online basemap (`web_map`)** — fetch Google slippy-map tiles for the
   current view in the background and cache them to disk, as an alternative to
   the pre-baked local `tiff_file`. With no network it falls back to the flat
   grey background and never blocks the GUI.
2. **Layer toggle (backtick `` ` ``)** — in web-map mode the backtick key
   switches the online layer between **satellite** and **street** (in tiff mode
   it still cycles the configured tiff images, as before).
3. **Scale bar** — a Leaflet-style scale bar in the lower-right corner showing a
   round distance sized to the current zoom. Works in both tiff and web-map
   modes.
4. **Click-and-drag panning** — hold the left mouse button and drag to pan the
   view, like a web map. A plain click still works as before (pokes / context
   actions); modified clicks (SHIFT/ALT drop points, CTRL right-click) are
   unchanged.
5. **Active-vehicle centering fix** — `center_view = active` now actually
   centers the view on the active (focused) vehicle and follows it; it was
   previously a no-op that always fell through. Related, the `v` key that cycles
   which vehicle is active now works (it was passing the wrong sentinel to the
   ledger). Both live under the **Vehicles** menu. Not web-map specific, but
   part of the same view-interaction cleanup on this branch.

## Requirements

- **libcurl** dev headers (`sudo apt install libcurl4-gnutls-dev`), a new
  dependency used only by the web-map tile downloader.
- Network access for live tiles. Once cached, previously viewed areas render
  offline from `~/.moos-ivp-tilecache`.

## pMarineViewer minimal config block

```
ProcessConfig = pMarineViewer
{
  AppTick    = 4
  CommsTick  = 4

  // --- Online basemap (alternative to tiff_file) ---
  web_map              = true              // default false; false = old behavior
  web_map_provider     = google_satellite  // or google_roadmap (street)
  web_map_cache_dir    = ~/.moos-ivp-tilecache   // optional

  scale_viewable       = true              // lower-right scale bar (default true)

  set_pan_x            = -90
  set_pan_y            = -280
  zoom                 = 0.65
}
```

`LatOrigin` / `LongOrigin` must be set (in the mission's global config), since
tiles are placed via the geodesy. A coastal datum is a good demo, e.g. the
included `s1_alpha_webmap` mission.

## Config parameters

| Parameter | Default | Meaning |
|---|---|---|
| `web_map` | `false` | `true` uses online tiles instead of `tiff_file`. |
| `web_map_provider` | `google_satellite` | `google_satellite` or `google_roadmap`. |
| `web_map_cache_dir` | `~/.moos-ivp-tilecache` | Per-layer disk cache directory. |
| `scale_viewable` | `true` | Show the lower-right scale bar. |

`web_map_provider` only sets which layer the mission *opens* on — it is the
startup default, not a fixed setting. At runtime the backtick (`` ` ``) key
toggles between satellite and street regardless of the configured value. So
`web_map_provider = google_satellite` just means "open this mission showing the
satellite layer," and you can press `` ` `` in the viewer to flip to the street
map. (Any value other than `google_roadmap` falls back to satellite.)

## Controls

| Input | Action |
|---|---|
| `` ` `` (backtick) | Web-map: toggle satellite ↔ street. Tiff: cycle tiff images. |
| left-drag | Pan the view. |
| `e` | Toggle the scale bar (also under the BackView menu). |
| mouse wheel | Zoom (unchanged). |
| `v` | Cycle which vehicle is the active (focused) one. |
| CTRL-`c` | Center the view on the active vehicle and follow it (`center_view = active`). |
| `c` | Center the view on the fleet average (`center_view = average`). |

## Running the example

```bash
cd ivp/missions/s1_alpha_webmap
./launch.sh 10          # numeric arg = MOOS time warp
```

Then try the backtick key to switch layers, drag to pan, and watch the scale
bar update as you zoom.

## Note on the tile source

The Google `mt{0-3}.google.com/vt` endpoint is unofficial and unlicensed — fine
for prototyping or internal use, but do not ship or commercialize on it. A real
deployment should move to a licensed source (Mapbox, MapTiler, Esri World
Imagery, or NOAA/USGS charts). `WebTileEngine::tileURL()` and `cachePath()` are
the only provider-aware code.
