# Firmware architecture

The Arduino task owns hardware sampling, application drawing callbacks, web requests, buttons,
OTA, settings and all feed refreshes. Application work is deliberately sequential. A separate
display task owns LCD transfers, loading animation and clock ticks, using copied pixels,
rectangles and time-zone offsets/abbreviations.
It never reads ArduinoJson settings, Strings, feeds, sensors or SD files. Network requests can
pause application drawing while loading indicators keep moving and clock seconds advance.

## Feed refresh

`loop()` runs at most one due or forced feed per 200 ms, calls its `xUpdate()` inline, and repaints
before returning to normal loop duties. The next feed waits until OTA, web requests, buttons and
sampling have had another turn. Each `xUpdate()` still uses the existing Fetch + Commit snapshot
API so an unsuccessful response can retain previous useful data. All of these APIs must be called
on the Arduino task; they do not provide general thread safety.

Repeated KEY presses and Wi-Fi reconnects coalesce through boolean force flags. Only a
KEY-requested round arms the completion chime. Startup and scheduled refreshes remain silent.
The speaker closes before a fetch starts and the last feed finishes before the completion chime.

Do not handle web requests recursively inside a fetch, or reintroduce a background worker without
redesigning ownership of settings, feed snapshots, Strings, SD operations and TLS allocations.

## Display regions

`src/display/region_renderer.*` provides a callback canvas and a fixed registry of up to 24
regions. `registerScreenRegions()` in the sketch defines each rectangle, its FPS, its drawing
callback and an optional visibility predicate. All LCD drawing, including weather primitives and
popups, uses a `RegionCanvas`. Coordinates start at `(0, 0)` inside that region; drawing is clipped
to its bounds. A nested `canvas.drawRegion(...)` also takes local coordinates and restores the
parent clip, font and color when it returns.

For example, after constructing the renderer with the display and transfer callback:

```cpp
screen.add({12, 38, 178, 44}, 0.1f, [](RegionCanvas &canvas) {
  canvas.setFont(u8g2_font_6x13_tf);
  canvas.drawStr(0, 14, "Local origin");  // screen position (12, 52)
});
```

FPS accepts fractional values: `1` is once a second, `0.1f` once every 10 seconds, and
`1.0f / 60` once a minute. `0` draws only when explicitly invalidated or when another damaged
region intersects it. Current registrations use 1 FPS for the clock, footer and popups; 0.1 FPS
for sensors, battery/SD status, documents and to-do lists; once a minute for weather and usage;
and 0 FPS for separators. These are display rates; feed fetching and hardware sampling keep
their own intervals. The clock shows `HH:MM:SS` in both selected time zones.

`screen.update(millis())` runs on the Arduino task. It redraws due regions, coalesces overlapping
damage, and publishes pixels from the retained full framebuffer to the display task. A delayed
loop draws one current frame rather than replaying missed frames. Sensor samples and feed commits
explicitly invalidate their affected rectangles. `drawScreen()` forces a complete redraw for
startup, view changes and SD reloads. Wi-Fi and OTA
redraw hooks explicitly invalidate their own regions while the loop is blocked.

Registration order defines layering. Every visible layer intersecting damage is repainted in
order, even if its own timer is not due, so updating beneath a popup preserves the popup. Visibility
changes rebuild the whole frame to remove the old view or overlay. Callbacks should only draw
cached state; they must not fetch data, mutate the registry, or assume exactly one invocation per
scheduled frame. Registration captures must remain valid for the lifetime of the renderer.

`ST7305_U8g2::updateRegion()` converts logical pixels through the configured rotation before
calling U8g2's native-tile partial-transfer API. Transfers expand to 8-pixel tiles and the ST7305's
12-pixel column address groups, preserving neighboring pixels from the framebuffer. The renderer
finishes all application drawing before publishing a snapshot. This does not change panel power mode.
The configured `MADCTL=0x48` decrements controller columns: buffer group 0 goes to `0x2A`,
not `0x12`. Partial column windows must mirror their group indices just like a full write does.
Ignoring that direction sends header updates to the bottom and footer updates to the top in R1.

### Weather carousel

The weather region cycles through the ordered city list in pairs every five seconds. An odd
final page contains one city, with the second row cleared, then the carousel returns to the first
pair. `WeatherCarousel` in `src/weather/carousel.h` owns only frontend paging/timing state; the
sketch invalidates the weather region when its page changes. City edits/reloads increment
`weatherCitiesRevision()` and reset to the first pair. Returning from another view also restarts
the first page for five seconds. Timer arithmetic handles `millis()` rollover and skips missed
pages after a blocked loop, without replaying them rapidly.

`weatherFetch()` now requests all configured cities (up to 16) together with Open-Meteo's
[multi-location forecast API](https://open-meteo.com/en/docs). It stages a forecast per city and
keeps the existing 16 KB body cap. A successful 16-location check returned 9,928 bytes. TLS buffers
are released before parsing the combined response. Malformed/oversized responses retain prior
useful data; the staging revision prevents an old snapshot from being assigned to an edited list.
Newly added cities are fetched even when they belong to a later page. Page changes use cached
forecasts, so sliding does not trigger network requests. Content paging runs on the Arduino task
and can be delayed by blocking requests; the loading-square animation remains independent.

### Loading animation and display ownership

`RefreshScope` in `src/refresh/` notifies a frontend hook before and after backend work, including
early returns. Scopes cover feed updates (including boot and web-triggered updates), weather
geocoding, settings loads, sensor/battery reads, SD text/mount operations, history reads, Wi-Fi,
time synchronization and asset downloads. Nested operations reference-count each affected region;
an inner SD operation cannot clear an outer refresh. Feature operations target their own panels;
storage, Wi-Fi and time operations target their corresponding bars.

The frontend hook changes refresh metadata and publishes existing pixels without running any
application drawing or visibility callbacks. This is essential when a scope is nested inside a
configuration mutation: drawing callbacks must not observe that intermediate state. Completion
invalidates affected regions for the next normal compositor update. Indicators are centered in
each visible affected registration, with underlying indicators hidden beneath popups. Registration
accepts `screen.add(region, fps, draw, visible, refreshIndicator)`, with the last argument defaulting
to `true`. Set it to `false` to disable the square for that region. The clock, battery/SD status,
bottom Wi-Fi bar, temperature/humidity panel and separators opt out; their data and scheduled
drawing still refresh normally.

`DisplayPresenter` maintains a published framebuffer and a private presentation framebuffer
(15,200 bytes each, preferably in PSRAM) behind a short snapshot mutex. A 4 KB task on core 0 copies
the snapshot, draws loading squares and the clock, and transfers damaged areas. No application callbacks,
SD reads or networking run on that task. A blocking fetch or SD operation never holds the display
mutex. The task wakes at each UTC second boundary for the clock, or every 250 ms while loading.

Clock rendering uses copied UTC offsets and zone abbreviations from the last Arduino-task draw.
`gmtime_r()` advances both local times and the date without accessing or changing the process-wide
TZ environment. The Arduino task refreshes offsets/abbreviations after settings or DST changes;
if a blocking request spans a DST transition, that offset change appears when the request returns.
Cached visible layers above the clock are published as occlusion rectangles, so partially covering
popups retain their pixels while uncovered clock text continues ticking. Each presentation starts
from the clean snapshot and redraws the current clock, including after unrelated content updates.

The centered square shows exactly two adjacent edges per frame: top+left, top+right, bottom+right,
bottom+left. It animates at 4 FPS independently of the registered content FPS. Each frame starts
from unmodified published pixels, so moving edges and finished indicators restore their original
backgrounds. Coalesced pending damage and previous/current indicator rectangles keep partial
transfers correct when data changes during animation.

LCD initialization runs before the display task starts; afterward, only that task uses SPI.
Its U8g2 surface and framebuffer are separate from the Arduino task's drawing surface. SPI
transactions begin/end on their owning task instead of holding a setup-time bus lock forever.
If allocating buffers or starting the task fails, an error is logged and synchronous transfers
remain available, without independent loading animation or clock ticks.

Run the host regression checks with `python3 tests/run-region-tests.py`. They use the installed
U8g2 library (override its root with `U8G2_DIR`) and fake SPI/GPIO, checking local coordinates,
nested clipping, fractional FPS, timer rollover, overlay restoration, and partial/full transfer
equivalence for all four rotations under address and undefined-behavior sanitizers. The panel fake
reads MADCTL and honors its address direction; an independent per-pixel RAM oracle and actual
screen-section draw/erase cases catch mirrored header/footer writes, rather than merely comparing
two streams produced by the same driver. Host FreeRTOS
fakes also exercise the real presenter on a separate thread: with the caller blocked and no event
pumping, both indicators traverse all four reference frames; only the worker writes SPI, the
application buffer stays free of spinner pixels, publishing changed content preserves animation,
and stopping restores the latest background. Clock checks hold the caller idle with and without
loading indicators, verify advancing seconds, preserve a partially covering popup, and leave the
application buffer unchanged. Formatting covers a minute/day rollover and a half-hour offset. Physical
panel appearance and battery savings still need on-device validation.
Carousel checks cover five-second boundaries, odd/empty/single-page lists, edits/reordering,
view changes, all 16 cities, missed intervals and timer rollover.

## Memory and watchdogs

The N16R8 module needs `PSRAM=opi` to initialize its 8 MB of octal RAM. The older
`PSRAM=enabled` setting selects QSPI and left this board with zero usable external RAM.
Verify `psram_size` after flashing; the serial boot log also flags missing PSRAM.

Two live TLS sessions can exhaust the board's internal heap. Feed requests run sequentially and
release their session before parsing JSON. Feed response bodies, including Google Doc exports,
are capped at 16 KB; oversized or incomplete responses are rejected. The UI keeps the previous
useful data. The release checksum response is capped at 512 bytes; firmware and web assets still
stream directly to flash or SD.

The loop has a 16 KB stack. It sleeps one tick per iteration; bounded response writes and large
history scans also sleep periodically so idle tasks can run. Watchdogs remain enabled.

## Restart diagnostics

Read `http://<device>/diagnostics` after a restart. In addition to the original numeric reset reason
and panic core dump, it reports:

- `reset_reason_name`: readable reason, including brownout, panic and watchdog.
- `refresh_mode`: `sequential`, identifying this scheduling implementation.
- `previous_operation` and `previous_operation_started_ms`: last operation retained in RTC RAM
  from the previous warm boot. These are breadcrumbs, not proof that the named operation caused
  the reset. They are null after power loss or brownout; retention is not trusted in those cases.
- `boot_count`: boots since retained state was initialized, not a lifetime total.
- `internal_heap_free`, `internal_heap_min_free`, `internal_heap_largest_block`: internal RAM
  headroom, excluding PSRAM.
- `loop_stack_min_free`: minimum unused loop stack in bytes during this boot.
- `psram_size` and `psram_free`: whether external RAM initialized and its available capacity.

The breadcrumb records only fixed operation names, never URLs, tokens or cookies. It uses no SD
or flash writes. Stored panic core dumps can predate the latest reset or firmware; interpret them
together with the reset reason and firmware version.

The 2026-10-18 investigation on hardware found reset reason 6 (task watchdog), with the
stored panic naming `fetch` and a starved `IDLE0`. The old image's minimum free heap was
76 bytes. A diagnostic build using the old QSPI setting reported zero PSRAM; switching
to OPI initialized all 8 MB. With sequential refreshes and OPI RAM, startup and web/history
checks retained over 60 KB minimum free internal heap and over 11 KB of unused loop stack.

A successful compile cannot establish that an intermittent restart is fixed. Validate on the board
with repeated refreshes, page/history loads, token relays, Wi-Fi reconnects and an extended idle run,
checking that uptime grows and stack/internal heap headroom remain healthy. Compare USB and battery
power if the reset reason indicates brownout.

## Source layout

`hd-esp32-s3.ino` contains `setup()`, `loop()`, the screen compositor, buttons, chimes and refresh
scheduling. Backend features live in folders under `src/`; Arduino recursively compiles that
directory. Hand-written board drivers are in `src/bsp/`, while `src/ExternLib/` contains vendored
Espressif codec components and must not be edited as project source.

For the module inventory, pin map, persistence details, and BSP conventions, see
[AGENTS.md](../AGENTS.md).
