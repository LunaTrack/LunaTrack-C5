# Setup page redesign

Context for redesigning the setup page: what it is for, what it does today, how it compares to the PC app, and what to add. The findings come from reading the code on 2026-11-04 and were not reproduced on the bench.

The page is [`components/setup_portal/page/index.html`](../../components/setup_portal/page/index.html), served by [`components/setup_portal/setup_portal.cpp`](../../components/setup_portal/setup_portal.cpp). The specification is [`docs/SUPERVISOR.md`](../SUPERVISOR.md), "Setup mode" and "Setup page API".

## What the page is for

The page is the way back when the PC cannot reach the device, and the only place for what must not travel over the unencrypted control channel. The person joins the device's own access point, usually from a phone, and opens `http://lunatrack.local/`.

Setup mode is entered by:

- no stored Wi-Fi credentials (fault 7), the first run of every device;
- an unrecoverable fault (`docs/SUPERVISOR.md`, fault table);
- `ENTER_SETUP` from the PC, to change the Wi-Fi network;
- the BOOT button held for 3 s.

## Constraints

- **Phone first.** It opens in a phone browser or a portal sheet. Windows and macOS browsers also use it.
- **One self-contained file.** The access point has no internet, so nothing may load from elsewhere: no CDN, web font or external image. The file is gzipped and embedded in the firmware.
- **Small.** It is 19 KB today, 7 KB gzipped. The PC app's fonts are over 2 MB each, so they do not fit; the page uses the system font stack.
- **Plain HTTP.** There is no secure context, so `navigator.clipboard` is unavailable and copying has a fallback.
- **The radio moves.** Testing a 5 GHz network moves the access point's channel, and the phone may drop off and rejoin. Every call can fail for a while, and a restart ends the page for good. The page must say what happens next at those moments.
- **Long calls.** A scan blocks until it ends. Status polls every 5 s and logs every 2 s, or 200 ms while catching up.

## What the page does today

The redesign keeps all of it.

| Section | Functions |
| --- | --- |
| Global | "Connection lost, retrying" banner; final notice that replaces the page after a restart; light and dark by `prefers-color-scheme` |
| Status | Device name, access point name, setup reason, faults recorded, uptime, boots without a healthy run, reset reason, C5 version, AG32 readiness and version, bitstream, joined stations, each camera's state and chip ID; countdown to the automatic restart into normal mode |
| Wi-Fi | Scan (name, band, channel, signal, lock), tap to fill; SSID; password with show or hide, "unchanged" when the stored one is kept; band (5 GHz only, 2.4 GHz only, both); test connection with address, channel or failure reason; save and restart |
| Device | Name, where empty restores the default; show, hide and copy the device key; generate a new key, which revokes every session and changes the access point password at the next start |
| Logs | Live C5 and AG32 lines, coloured by level, with pause and resume; download `logs.txt`; record the next boot to flash or cancel it; clear stored logs; recording state |
| Firmware | Choose a `.bin`, upload with progress, then restart now; errors for a bad image, an image on trial and a flash failure |
| Actions | Restart in normal mode; factory reset, which keeps the device key |

## Compared to the PC app

The PC app is the everyday tool, and the page should not try to match it. These stay out:

- **Need a live connection or stream:** tracking, camera preview and tuning, streaming stats and counters, calibration. Setup mode never captures.
- **PC-side only:** pairing and connecting, appearance, the simulator.
- **Encryption policy and discovery toggle:** neither locks anyone out. The PC app can connect without encryption, and its Search button finds a device with discovery off.
- **Log level:** C5 debug logs are compiled out, so there is little to gain.
- **Status LED and debug switches:** not needed for recovery.

The page already covers what the PC app deliberately cannot do: Wi-Fi credentials, viewing or regenerating the device key, and factory reset.

## What to add

These four need firmware changes as well as page changes.

### 1. Update outcome

The PC app shows "new firmware being tested", "a failed update was undone", and why. `SetupStatus` in [`setup_portal.hpp`](../../components/setup_portal/setup_portal.hpp) has no trial or rollback fields. After a failed upload the page looks normal, and a trial only shows as a 409 on the next upload.

Add both states and the reason to `/api/status` and show them in Status. The reasons are the error codes the PC app already words in its `updateErrorText`.

### 2. Reset settings but keep Wi-Fi

The only way to clear a bad saved capture profile without a PC connection is factory reset. That also erases Wi-Fi and sessions, so every PC has to pair again. This matters most for fault 6 (capture fault loop), where the page offers no other way out.

Add a "Reset capture settings" action. `ConfigStore::erase_capture()` already exists.

### 3. Wi-Fi settings the test does not check

The test connection always allows both bands, and its handler never reads the saved TX power. It can pass while the saved 5 GHz-only band or a low saved power then fails, and the device comes back with fault 2 after 120 s. The PC app sets TX power and follows a band change until it succeeds or reverts; the page cannot change TX power at all.

Add TX power to the Wi-Fi section, test with the saved power, and warn when the test connects on a band the selected setting excludes. A channel above 14 is 5 GHz.

### 4. Paired PCs

The PC app lists stored sessions and revokes them, but only while connected. Add the same to the page, called "Paired PCs": each PC's name, "Unknown" when it gave none, with its order of use and the first 8 hexadecimal digits of its session ID as the second line, a remove action per PC and one for all. The page has no "this PC", since no PC is connected in setup mode.

The device stores the name from each session's last handshake. That is the fifth control v2 amendment, on `feature/session-names` in all three repositories; this page needs it merged first. It shows the order of use and not a time: the PC app's "last connected" time is known only for the current boot, and setup mode has no connections.

A PC's name comes from the network, so the page writes it as text and never as HTML.

## Confirmations

Every action that needs a confirmation opens a popup: a sheet from the bottom edge on a phone, centred on a wider screen. The PC app's two-click `ConfirmButton` is not used here, because a button that changes its label and size is poor on touch. A button keeps its label and size, and the result shows as text beside it.

This covers factory reset, a new device key, resetting camera settings, removing paired PCs, recording the next startup, and clearing saved logs.

## Polish

These are page changes only.

- **Plain wording.** Messages use words a user knows, without being wordy or talking down: "camera controller" and not "AG32" or "capture chip", "paired PCs" and not "sessions", no boot numbers or fault codes. "Transmit power" and "self-test" stay as they are. The one exception is the Device information panel on the Update page, which holds the technical rows: versions, bitstream, camera chips, setup reason, faults and boots without a healthy run. The live log stays as the device writes it.
- **Firmware file check.** The PC app reads the image's identity first and warns when it is the same or older. The page can do this in a few lines of JavaScript: magic `0xE9` at byte 0, app description magic `0xABCD5432` at byte 32, version at byte 48. It can also reject a wrong `.bin` before the full upload.
- **Naming.** The page, its redirect and mDNS name, and the app are all "LunaTrack".
- **Countdown.** "Restarting into normal mode in 6:52" misleads. The 10 min timer restarts for as long as a station is joined, so whoever reads the page holds it at about 10:00, and it only runs out after they leave. Say that in a sentence instead, and keep `timeout_s` only to know whether the device times out at all.

## Visual language

The PC app's `docs/design.md` describes "moonlit instrument": flat surfaces separated by tone, lavender `--moon` for where you are, gold `--star` for the one primary action. Its colours are small enough to reuse here; its fonts are not.

| Token | Value | Use |
| --- | --- | --- |
| `--night` | `#1c1a2a` | page background |
| `--dusk` | `#262436` | panels |
| `--twilight` | `#322f45` | raised controls, selection |
| `--void` | `#12111b` | log and key wells |
| `--moon` | `#cdc2da` | selection, focus |
| `--star` / `--star-ink` | `#ecd9a6` / `#2a2234` | primary action and its text |
| `--ink` / `--ink-dim` / `--ink-faint` | `#ece9f1` / `#a29eb3` / `#6f6b84` | text levels |
| `--ok` / `--warn` / `--bad` | `#96cfb5` / `#e6b88d` / `#df95a3` | state |

The PC app is dark only. The page follows the phone's setting today, so whether to keep a light theme is a design decision.
