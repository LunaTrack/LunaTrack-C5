# Setup page plan

How the redesign in [README.md](README.md) gets built. The approved design is the canvas; this file cuts the work so that each piece can be done on its own.

## Review without flashing

`tools/setup_mock.mjs` serves the page files as they are, with a mock of the device's API, and needs only Node:

```bash
node tools/setup_mock.mjs
```

Open `http://localhost:8080/` in the browser's responsive design mode, and `http://localhost:8080/__mock` in another tab to switch the device's state: why it is in setup mode, the update outcome, a lost connection, test results and sample firmware files. Reload to see a page change.

## Layout

The firmware still embeds one file. The sources are split so that sections do not collide, and `page/pack_page.py` inlines them and gzips the result at build time.

| File under `components/setup_portal/page/` | Holds |
| --- | --- |
| `index.html` | Header, dock, sheet and done containers |
| `setup.css` | All styling, from the canvas |
| `js/app.js` | `App`: API calls, polling, tabs, the connection banner, sheets, the done screen, shared wording |
| `js/status.js`, `wifi.js`, `device.js`, `logs.js`, `update.js` | One section each, registered with `App.section` |

## Milestones

### M1: Foundation

Done 2026-11-05. One piece of work, since everything else builds on it.

- Split the page, write `pack_page.py` and update the component's `CMakeLists.txt`.
- `setup.css`, `index.html` and `js/app.js`.
- The mock server, including the API that M3 adds.

### M2: Sections

Done 2026-11-05, reviewed by the user. Independent. Each one touches only its own file, and asks for a CSS or `App` change rather than making it.

| Work | File | Scope |
| --- | --- | --- |
| Status | `js/status.js` | Hero per setup reason, update notices, tiles, cameras, about this device |
| Wi-Fi | `js/wifi.js` | Scan and list, form, band, transmit power, test with its results, save |
| Device | `js/device.js` | Name, device key, paired PCs, restart and resets |
| Logs | `js/logs.js` | Live log with pause, download, record, clear |
| Update | `js/update.js` | File check, upload, restart, device information |

The user reviews the result in the browser before M3.

### M3: Firmware API

Implemented 2026-11-05, on top of `feature/session-names`; built, not bench-tested. Written as one piece in the end, since nearly all of it lands in `setup_portal.cpp`.

| Work | Where | Scope |
| --- | --- | --- |
| Update outcome | `SetupStatus`, `main/main.cpp`, `handle_status` | `update` in `/api/status` |
| Reset camera settings | `setup_portal.cpp` | `POST /api/capture/reset` with `erase_capture()` |
| Transmit power | `setup_portal.cpp`, `wifi_link` | `tx_power` in `/api/status` and `POST /api/wifi`; the test uses the saved power |
| Paired PCs | `setup_portal.cpp` | `GET /api/sessions`, `POST /api/sessions/remove` |

### M4: Integration

The bench run passed, the access point and firmware file renames included.

- Build, check the embedded size and update `docs/SUPERVISOR.md`.
- Bench: join the access point from a phone and go through each section, a Wi-Fi test on 5 GHz included.

## API added by M3

The mock answers these too. `docs/SUPERVISOR.md` is the reference.

`GET /api/status` gains:

```json
{
  "ap_ssid_next": "LunaTrack-1A2B-Setup",
  "wifi": { "stored": true, "ssid": "home", "band": 0, "tx_power": 20 },
  "update": { "trial": false, "rolled_back": true, "error": 11, "detail": 1 }
}
```

`ap_ssid_next` is the access point's name after the next restart, which differs from `ap_ssid` once the device is renamed. `error` and `detail` are the `UPDATE_STATUS` values of the control protocol: 0 for no error, and `detail` is a camera index for a camera regression, 255 when none applies.

| Method and path | Request | Response |
| --- | --- | --- |
| `POST /api/wifi` | also `tx_power`, 2 to 20 | as before |
| `POST /api/wifi/test` | also `tx_power`, 2 to 20 | as before |
| `POST /api/capture/reset` | `confirm=reset` | `{"ok":true}`; applies at the next restart |
| `GET /api/sessions` | | `{"sessions":[{"id":"16 hex digits","pc_name":"..."}]}`, most recently used first; `pc_name` is empty when not known |
| `POST /api/sessions/remove` | `id=16 hex digits`, or `all=1` | `{"ok":true}`; an unknown id is not an error |
