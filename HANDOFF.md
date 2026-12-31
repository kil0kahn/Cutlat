Goal

Polish Cutlat Audio Bridge & 2.1 DSP Windows GDI+ UI to match user mockups, fix Bluetooth pairing/auto-reconnect hiccup, and maintain low-latency Wi-Fi UDP + WinUSB Intel AX211 BT A2DP (LDAC/aptX HD) bridge.

Verified Findings & Decisions

• Constraints: Use only `R:\music\Cutlat-main`; never compile locally (user builds via GitHub Actions).
• Stack: C++17 + native Win32/GDI+ (no Rust/GPUI); pure GDI+ vector icons, `BS_OWNERDRAW` `#76B900` green checkboxes/radios, rounded borderless `EDIT` boxes.
• Hardware: Realme GT2 (Android 13 unrooted, `C4:DF:39:66:31:00`, LDAC locked 24-bit/48 kHz/660 kbps), Intel AX211 (`VID 8087 / PID 0033`, WinUSB), Realtek ALC4080 (5.1 24-bit/48 kHz WASAPI Exclusive).
• ALC4080 volume: Windows master slider controls output even in Exclusive mode; BT AVRCP Absolute Volume wired to `IAudioEndpointVolume` callback while 64-bit DSP stays at unity `1.0`.
• BT pairing glitch: After initial pairing from the phone, the endpoint disappears from list and requires manual BT toggle + re-tap to enter audio streaming mode. Current mitigation persists `last_bt_device.txt` and calls `a2dp_sink_establish_stream`; still needs further polish to eliminate manual BT toggle / reconnect friction on pairing and stream startup.
• BT underruns: `29` underruns at `25.0 ms` in `Capture5.PNG` caused by tight buffer vs ~20 ms LDAC transmit bursts/2.4 GHz RF retransmissions and Android silence gap before `AVDTP SUSPEND` (`bt_receiver.cpp:641-645`). Steady-state target is `40-45 ms` BT buffer for `0` underruns.
• Wi-Fi UDP (`CTLT`): 48 kHz/16-bit PCM, default `7.5 ms` packet (`360` frames, `1452 B` single-MTU), DTX silence keepalive, smart Wi-Fi lock release after 5 s silence, 30-min idle auto-stop.
• UI polish (v2.5): Taller `76 px` header, off-screen double-buffered `PaintWindow`, telemetry dirty-check, `DT_NOPREFIX`, hover tooltips via `ChildWindowFromPointEx` + custom rect hit-testing, compact `Codec` pill, ping-pong `Now Playing` marquee.
• Known MSVC detail: `namespace Gdiplus { using std::min; using std::max; }` before `#include <gdiplus.h>` with `NOMINMAX`; link `gdiplus.lib` and `ws2_32.lib`.

Modified Files

• `R:\music\Cutlat-main\linein_passthrough.cpp` — GDI+ vector icons (tabs/buttons), `#76B900` owner-draw checks/radios (`customChecked`), `CreateRoundedEdit` borderless edits (`y+5, h-8` optical centering, `#76B900` focus highlight, `hBrushDisabledEdit`), `SS_CENTERIMAGE` labels, `BN_CLICKED` guard for owner-draw buttons, `BT` button text optical offset, Tab 2 DSP card header dedupe + uniform card/browse row spacing, telemetry footer (`Target: Keep Underruns (U) and Overruns (O) at 0 during steady playback.`).
• `R:\music\Cutlat-main\bt_sink\aptxhd_sink.c` — Disabled `hci_dump.pklg` unless `--log`, pairing/auto-reconnect (`last_bt_device.txt` + `a2dp_sink_establish_stream`), dynamic Sniff Mode toggle, AVRCP Controller Now Playing + stdin commands (`PLAY/PAUSE/TOGGLE/NEXT/PREV/CONNECT/DISCONNECT`), AVRCP Target Absolute Volume (`avrcp_target_support_event` + `avrcp_target_volume_changed`).
• `R:\music\Cutlat-main\bt_sink\intel_fw_loader.h`, `R:\music\Cutlat-main\bt_sink\intel_fw_loader.c` — `0xFC05` TLV cold-boot check + AX211 `ibt-0040-0041.sfi`/`.ddc` loader.
• `R:\music\Cutlat-main\bt_sink\wasapi_out.h`, `R:\music\Cutlat-main\bt_sink\wasapi_out.c` — `--buffer`, `--exclusive`, `--pipe` `"CBTP"` 32-bit float stereo Named Pipe bridge into Cutlat.
• `R:\music\Cutlat-main\bt_receiver.h`, `R:\music\Cutlat-main\bt_receiver.cpp` — Hidden `aptxhd_sink.exe` process in Job Object, Named Pipe SPSC ring + Hermite resampler + PLC, stdin command sender, `IAudioEndpointVolume` hardware volume callback, `CoInitializeEx`/`CoUninitialize` in `StdoutReadLoop`.
• `R:\music\Cutlat-main\udp_receiver.h`, `R:\music\Cutlat-main\udp_receiver.cpp` — Winsock2 passive `:9090` listener, 16-slot reorder window, heap-allocated 16384-frame SPSC ring, 4-pt Hermite PI drift resampler, PLC, 1 Hz telemetry.
• `R:\music\Cutlat-main\.github\workflows\build.yml` — 3 jobs: `build-bt-sink` (MSYS2 MinGW64 + firmware), `build-windows` (MSVC x64 + bundled DLLs/firmware), `build-android` (signed release APK).

Next Step

• Push `linein_passthrough.cpp` (plus `bt_sink/aptxhd_sink.c`, `bt_receiver.h`, `bt_receiver.cpp` if not yet pushed) to GitHub Actions; verify Tab 1/2 alignment and BT `Buffer (ms)` at `40-45 ms`.
• Audit and polish the Bluetooth pairing/auto-reconnect state machine in `R:\music\Cutlat-main\bt_sink\aptxhd_sink.c` so newly paired phones stay visible/connectable and enter A2DP streaming without manually toggling BT on the phone.
