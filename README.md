# Ambient Sync

A Windows utility that captures the selected monitor, reduces the frame on the GPU into a fine grid of zones, applies color correction and smoothing, and sends RGB lighting to a wired keyboard `258A:0049` over HID.

Runs in the background: a system tray icon, the **Start / Pause / Stop / Settings / Exit** menu, and a settings window with a live preview. The full screen frame is never copied to the CPU: only the `64×24` grid result is read back.

## Requirements

- Windows 10/11 x64.
- A GPU and driver with Direct3D 11, DXGI Desktop Duplication, and `cs_5_0` compute shaders.
- A **wired USB keyboard only** with `VID 0x258A`, `PID 0x0049`, interface `MI_01`, and HID collections:
  - `col05` — commands;
  - `col06` — configuration (1032-byte feature report);
  - `col08` — RGB stream (feature report at least 382 bytes).
- The keyboard firmware must support switching to PC mode through `col05`/`col06`.
- The folder containing `ambient_sync.exe` must be writable: `settings.json` is created and updated next to the EXE.

The EXE is statically linked (`-static`, `-static-libgcc`, `-static-libstdc++`), so MinGW and the Visual C++ Runtime are not needed on the target PC.

**USB only.** The utility works only over a direct USB connection. Wireless 2.4 GHz receivers and Bluetooth are not supported.

## Build

From the project root:

```bat
build.bat
```

`build.bat`:

- adds `C:\tools\winlibs\mingw64\bin` to `PATH` — change this line if MinGW is installed elsewhere;
- compiles `src/app.rc` with `windres` into `build/app.res.o` (the `RCDATA 101` resource embeds `src/downscale.hlsl`);
- builds the 64-bit `ambient_sync.exe` with `-std=c++20 -O2 -mwindows -municode`;
- links `d3d11`, `dxgi`, `d3dcompiler`, `hid`, `setupapi`, `ole32`, `uuid`, `user32`, `gdi32`, `shell32`, `winpthread`.

The build output is `ambient_sync.exe` in the project root. The `build/` directory and `*.exe` files are build artifacts and are not meant to be committed.

## Running

```text
ambient_sync.exe
```

Starts the app without a console; control it through the tray icon.

Diagnostics:

```text
ambient_sync.exe --diagnostics
```

Prints one line per second with capture FPS, HID FPS and error, GPU/color/HID-write timings, dropped frames, and missed ticks. Stop with `Ctrl+C`.

On first launch without `settings.json`, default values are used. The settings file is read from and saved next to the EXE; saving is atomic: write to a temporary `settings.json.tmp`, then replace via `MoveFileExW`. If the JSON is corrupted or unreadable, defaults are used.

When moving the folder to another PC, `settings.json` may still contain the monitor identifier from the previous computer. Open **Settings**, choose **Primary (automatic)** or the desired monitor, and click **Apply & save**.

## `settings.json` Options

The format is a flat JSON object. Unknown fields are ignored; missing fields get their default values. Values are normalized on load and save.

| Field | Type | Valid range | Default | Purpose |
|---|---|---|---|---|
| `monitor` | string | Device ID, e.g. `\\.\DISPLAY1` | empty string | Empty string selects the primary monitor. |
| `grid` | int | `0..2` | `0` | **Preview** grid only: `0` = 21×6, `1` = 18×7, `2` = 16×8. Does not affect the actual lighting. |
| `left`, `top`, `right`, `bottom` | int | `0..100` | `0, 0, 100, 100` | Crop in percent; `right > left`, `bottom > top`. |
| `brightness` | int | `0..100` | `80` | Brightness, %. |
| `gamma` | int | `20..400` | `100` | Gamma, where `100` = 1.0. |
| `saturation` | int | `0..200` | `100` | Saturation, %. |
| `contrast` | int | `0..200` | `100` | Contrast, %. |
| `blackStrength` | int | `0..100` | `25` | Near-black suppression: `0` — pure black only, `25` — normal behavior, `100` — maximum. |
| `attack` | int | `1..3000` | `65` | EMA rise time, ms. |
| `release` | int | `1..3000` | `180` | EMA fall time, ms. |
| `fps` | int | `28..30` | `30` | HID frame send rate. |

Example (default values):

```json
{
  "monitor": "",
  "grid": 0,
  "left": 0,
  "top": 0,
  "right": 100,
  "bottom": 100,
  "brightness": 80,
  "gamma": 100,
  "saturation": 100,
  "contrast": 100,
  "blackStrength": 25,
  "attack": 65,
  "release": 180,
  "fps": 30
}
```

`settings.json` is a per-PC local file; it is excluded in `.gitignore`.

## HID Protocol

- The device is discovered by HID interfaces matching `vid_258a&pid_0049`. The `col05`, `col06`, and `col08` collections are grouped by the same device instance.
- On connect, the keyboard is switched to PC mode:
  1. The announce command `05 83 B6 00 00 00` is sent to `col05` (length taken from the collection's feature report, at least 6 bytes).
  2. A 1032-byte feature report is read from `col06`; header `06 83 B6 00` and signature `5A A5` at bytes 14–15 are verified.
  3. In the received buffer, `report[1] = 0x03`, `report[20] = 0x00`, `report[21] = 0x04` are set; the tail after the 8-byte header and 254 live bytes is zeroed.
  4. The buffer is written to `col06` via `HidD_SetFeature`, then the mode is verified by reading it back.
- The lighting stream is sent to `col08` as a single feature report:

```text
08 0A 7A 01 | R0 G0 B0 | R1 G1 B1 | ... | R125 G125 B125
```

  - header — 4 bytes: `08 0A 7A 01`;
  - payload — 378 bytes: 126 RGB slots of 3 bytes each;
  - total — 382 bytes;
  - transport — `HidD_SetFeature`.

- Send rate is 28–30 frames per second. One open `col08` handle and one reused report buffer are used. The timer is a high-resolution waitable timer with fallback to a regular waitable timer; late ticks are skipped, so no queue builds up.
- On a write error the handle is closed and reconnection is retried at most once every 750 ms. While the keyboard is not found or the utility is stopped, zero frames are sent to the lighting (smooth fade-out).

Key slots and sampling areas are defined in `src/key_layout.hpp` for an ANSI 60% layout. A key's color is the weighted average over its area; the space bar uses only its centered 11 mm window.

## Architecture

- `src/capture.cpp` — DXGI Desktop Duplication and GDI `BitBlt` fallback; reopens capture when resolution, rotation, or monitor changes.
- `src/gpu_reduce.cpp` + `src/downscale.hlsl` — compute shader reduces the frame into a `64×24` grid (1536 zones) and returns only that to the CPU.
- `src/color.cpp` — color correction, `blackStrength`, EMA with separate `attack`/`release`, sampling for key areas and the preview.
- `src/pipeline.cpp` — four threads: capture, GPU, color/smoothing, HID; data is exchanged via `Latest<T>` (triple buffering, latest-frame-wins, no queues in the hot loop).
- `src/hid.cpp` — collection discovery, PC mode enable, `col08` streaming, reconnection, frame timer.
- `src/settings.cpp` — reading/writing JSON next to the EXE and normalization.
- `src/ui.cpp` — tray icon, settings window, preview, metrics.
- `src/main.cpp` — entry point and `--diagnostics` mode.

## Limitations

- **USB only:** works only with a directly connected wired USB keyboard `258A:0049` with the collections listed above. Other models, Bluetooth, and the 2.4 GHz receiver `25A7:FA70` are not supported: on the receiver, `col08` has a zero-length feature report and `col06` is only 8 bytes.
- The keyboard must support switching to PC mode; incompatible firmware will fail to connect.
- Only one selected monitor is captured at a time.
- When DXGI is unavailable, GDI fallback is used: it is slower, loads the CPU, and periodically retries DXGI.
- The **Preview grid** setting changes only the preview window grid. Actual lighting is always computed from the `64×24` grid and 126 slots.
- Key geometry approximates an ANSI 60% layout; non-standard layouts may have matching inaccuracies.
- In `Program Files` without write permissions, `settings.json` cannot be saved next to the EXE; run the utility from a regular user folder.
- `build.bat` contains a local MinGW path `C:\tools\winlibs\mingw64\bin`; change it when building on another machine.
- `pomosh/` contains reference material and `screen_sync.cpp` is an old separate project; neither is part of the `ambient_sync.exe` build or used at runtime.
- The utility does not use the network, contains no telemetry, and does not require administrator rights for normal operation.

## License

MIT. See `LICENSE`. The license covers the original project files and does not automatically extend to the reference material in `pomosh/`.
