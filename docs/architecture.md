# Firmware architecture

The Arduino task owns hardware sampling, rendering, web requests, buttons, OTA, settings and all
feed refreshes. Application work is deliberately sequential: a blocking HTTPS request pauses the
UI. This avoids cross-task access to ArduinoJson settings and String data, and prevents feed TLS,
web response buffers, SD hotplug and audio from overlapping.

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
their own intervals.

`screen.update(millis())` runs on the Arduino task. It redraws due regions, coalesces overlapping
damage, and transfers just those areas from the retained full framebuffer. A delayed loop draws
one current frame rather than replaying missed frames. Blocking network requests can still delay
the display. Sensor samples and feed commits explicitly invalidate their affected rectangles;
`drawScreen()` forces a complete redraw for startup, view changes and SD reloads. Wi-Fi and OTA
redraw hooks explicitly invalidate their own regions while the loop is blocked.

Registration order defines layering. Every visible layer intersecting damage is repainted in
order, even if its own timer is not due, so updating beneath a popup preserves the popup. Visibility
changes rebuild the whole frame to remove the old view or overlay. Callbacks should only draw
cached state; they must not fetch data, mutate the registry, or assume exactly one invocation per
scheduled frame. Registration captures must remain valid for the lifetime of the renderer.

`ST7305_U8g2::updateRegion()` converts logical pixels through the configured rotation before
calling U8g2's native-tile partial-transfer API. Transfers expand to 8-pixel tiles and the ST7305's
12-pixel column address groups, preserving neighboring pixels from the framebuffer. The renderer
finishes all drawing before starting any transfer. This does not change panel power mode.

Run the host regression checks with `python3 tests/run-region-tests.py`. They use the installed
U8g2 library (override its root with `U8G2_DIR`) and fake SPI/GPIO, checking local coordinates,
nested clipping, fractional FPS, timer rollover, overlay restoration, and partial/full transfer
equivalence for all four rotations under address and undefined-behavior sanitizers. Physical
panel appearance and battery savings still need on-device validation.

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
