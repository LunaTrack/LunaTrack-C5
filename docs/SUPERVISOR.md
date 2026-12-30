# C5 supervisor, fault policy and setup mode

The production C5 firmware runs a supervisor that brings the board up, decides
when a fault is unrecoverable, and falls back to a setup mode or, as a last
resort, to a blinking failure indication. The protocols it uses are in the
hdl repo: `protocol/v2/CONTROL_UDP.md`,
`protocol/v2/CONFIG_PARAMS.md`, `protocol/uart/CONTROL_UART.md` and
`docs/FIRMWARE_UPDATE.md`. The plan is `docs/PRODUCTION_FIRMWARE_PLAN.md`
there.

## Modes

| Mode | Purpose | Network |
| --- | --- | --- |
| `BOOT` | Bring up NVS, the AG32 and the cameras | none |
| `RUN` | Normal operation: discovery, PC sessions, data forwarding | Wi-Fi station |
| `SETUP` | Configuration and diagnosis by a person | SoftAP with the setup page |
| `FAILSAFE` | Setup mode could not start | none; status LED blink code |

## Boot sequence

1. **Crash-loop check.** A boot counter in RTC no-init memory, with a magic
   value, counts boots that did not reach a healthy run. It is incremented at
   start and cleared after 60 s in `RUN`. At 3 the C5 records the fault
   *crash loop* and enters `SETUP`. A power-on reset clears RTC memory and
   therefore the count, so unplugging the board always allows another normal
   attempt.
2. **NVS and identity.** Open NVS. If there is no device key, generate one
   (below) and print it on the USB console. Derive `device_id` from the base
   MAC.
3. **AG32 bring-up.** Reset the AG32, send `HELLO`, compare it with the
   embedded AG32 images and program the AG32 over SWD if needed
   (`docs/FIRMWARE_UPDATE.md`). Then send `SET_LOG_LEVEL` and the saved
   capture profile.
4. **Cameras.** A camera is ready when it reports present and configured in
   `HELLO`, without a fault. A camera that is not ready is retried by resetting
   the AG32, since it may come up the next time: once while other cameras are
   ready (each reset costs about 2.5 s), up to 3 times when none is. A camera that
   stays bad is no fault: the AG32 leaves it out of capture, reports it
   (`CAMERA_FAULT`, the `STATUS` camera bytes) and goes on trying it, and the C5
   only logs a warning. The same holds for a camera that is lost later
   (`CAMERA_RECONNECT`); the C5 only forwards these events. Only when no camera
   is ready after the bring-up does the C5 record the camera fault, because
   there is nothing to capture then.
5. **Wi-Fi.** Without stored credentials, record *no Wi-Fi credentials* and
   enter `SETUP`. Otherwise start the station on the configured band.
6. **RUN.** Once the station has an address, start the control server and
   discovery.
7. **Self-test.** An image booted for the first time after an update (on
   trial) runs the self-test of the hdl repo's `docs/FIRMWARE_UPDATE.md`
   alongside steps 3 to 6, in `RUN` or in `SETUP`, and is either marked valid
   or rolled back within 60 s. Meanwhile faults do not escalate to `SETUP`.
   The 60 s healthy run only clears the crash-loop count; it no longer decides
   whether an update stays.

### External debug probe

A probe on J1 clocks SWCLK; the C5 counts its edges with the pulse counter.
While a probe was active within the last 10 s the AG32 manager leaves the
AG32 alone: no reset, no `HELLO` that ends in a reset, no programming, and
no fault for an AG32 that stopped answering. `DEVICE_INFO` shows it in its
image flags. Ten seconds after the probe goes quiet, the next bring-up resets
the AG32 and pairs it again, programming it back if the probe left other
images.

## Faults

Recoverable faults are handled in `RUN` without leaving it:

| Fault | Handling |
| --- | --- |
| A single panic or watchdog reset | Restart; counted by the crash-loop check. |
| Wi-Fi disconnect | Reconnect in the background, with a pause of 5 s before each try once the access point has refused 3; the PC reconnects with `PROBE`. A router that restarts refuses stations for a while, so refusals after the first address are never a fault. |
| AG32 capture `FAULT` | Send `RESTART_CAPTURE` if a PC is streaming, otherwise leave it latched until the next `START_CAPTURE`. |
| Wi-Fi too slow, or stalled | Records wait for a free TX buffer for 10 ms at most and are dropped after that, so the AG32 queues do not overrun and capture goes on. |
| AG32 stops answering, or reports a new `boot_id` | Reset it, `HELLO`, resend the profile; send `EVENT` `AG32_REBOOTED`; end an encrypted connection. The first bring-up of a boot sends the event too, for a PC that connected before it was done. |
| PC lost | End the connection and resume discovery. |

Unrecoverable faults record their code and enter `SETUP`. The codes are shared
with `DEVICE_INFO`:

| Code | Fault | Condition |
| ---: | --- | --- |
| 1 | Crash loop | 3 boots in a row without 60 s of healthy `RUN` |
| 2 | Wi-Fi station failure | No address 120 s after starting with stored credentials, or 5 authentication failures before the first address. A `WIFI_BAND` change at runtime is not a fault: without an address within 30 s the previous band comes back |
| 3 | AG32 unreachable | No `HELLO` after 3 resets and after programming |
| 4 | AG32 programming failed | SWD programming failed twice. On a new board: its AG32 was not prepared with a debugger yet (`docs/FIRMWARE_UPDATE.md` in the hdl repo, *Flash layout*) |
| 5 | Camera fault | No camera ready after 3 AG32 resets (one or two bad cameras are left out of capture, not a fault) |
| 6 | Capture fault loop | 5 AG32 capture faults within 60 s, or `START_CAPTURE` unacknowledged 3 times in a row. `QUEUE_OVERRUN` is not counted: it means the records did not leave in time, which setup mode cannot help |
| 7 | No Wi-Fi credentials | Nothing stored |

The fault record in NVS keeps the last code, its time in uptime and boot
count, and a running total. NVS is written only when a fault is recorded or
cleared, not in the recovery loops.

## Setup mode

- **Access point.** SoftAP on 2.4 GHz, so that phones without 5 GHz support
  can join. The SSID is the device name followed by `-Setup`, the name cut to
  fit 32 bytes, so `LunaTrack-XXXX-Setup` for a device with no stored name,
  where `XXXX` is the last two `device_id` bytes in hexadecimal. A new name
  applies at the next restart. WPA2-PSK with the device key as the passphrase.
- **Web server.** `esp_http_server` at `192.168.4.1` with a captive-portal
  DNS that answers every name with that address. The page is a single HTML
  file, gzip-compressed and embedded in the firmware, talking to a JSON API
  under `/api/`.
- **Captive portal.** The page's name is `http://lunatrack.local/`. An mDNS
  responder answers for `lunatrack.local`, since phones resolve `.local` by
  mDNS; the captive DNS answers it too, for those that ask it instead. Every
  redirect points there. Joining needs only the WPA2 key; the portal adds
  no second sign-in.
- **Portal sheet.** Phones check for internet access by fetching a known
  URL. The DNS sends that request to the C5, which answers with a redirect
  to the page, so a phone may open its portal sheet on its own. Whether it
  does is up to the phone: a Samsung phone receives the redirect for
  `/generate_204` but shows no sheet, and the page then has to be opened by
  hand. This is accepted. DHCP offers no captive-portal option (114): RFC
  8910 makes it the URL of an RFC 8908 API, which must be HTTPS, and while
  the option was offered the same phone sent no probe at all. With debug
  logging, the first 48 DNS queries of a boot and every redirect are
  logged.
- **Page sections.**
  - Status: mode, fault code and description, uptime, boot and fault history,
    C5 and AG32 versions, bitstream hash, camera status.
  - Wi-Fi: scan results on both bands, SSID and password, station band, and a
    test connection that reports success or the failure reason without
    leaving setup mode.
  - Device: name; show the device key; generate a new key, which revokes every
    session and changes the access point password at the next start.
  - Logs: the C5 and AG32 log ring, refreshed by polling.
  - Firmware: upload an update image (`docs/FIRMWARE_UPDATE.md`).
  - Actions: restart in normal mode, factory reset.
- **Entry.** An unrecoverable fault, no credentials, `DEVICE_ACTION`
  `ENTER_SETUP` from a PC, or the BOOT button SW3 (GPIO28) held for 3 s while
  running. The requested mode is kept in RTC memory across the restart into
  setup mode.
- **Leaving.** Saving Wi-Fi settings or pressing restart restarts into
  `BOOT`. If setup mode was entered because of a fault that can be
  transient (codes 2, 3, 5 and 6 with stored credentials) and no station has
  joined the access point for 10 min, the C5 restarts and tries normal
  operation again. For codes 1, 4 and 7 it stays in setup mode.
- **Security.** Only people who know the device key can join. The page never
  shows the Wi-Fi password once stored; it shows the device key because the
  person reading it already used it to join.

## Setup page API

The HTTP server answers on port 80 at `192.168.4.1`, under the name
`lunatrack.local`. Every response carries
`Cache-Control: no-store`. JSON responses use `Content-Type:
application/json`; strings are UTF-8 with `"`, `\` and control characters
escaped. POST bodies are `application/x-www-form-urlencoded` (no JSON
parser on the device), at most 512 bytes; a larger or malformed body gets
`400` with `{"error":"..."}`. Errors that are the request's fault answer
`400`, device failures `500`, both with an `error` text. A setting that could
not be saved answers `500` with `flash error`, and no restart follows.

The captive DNS gives every name the device's address, so a web page left open
on a joined phone could reach this API under its own name. Every call under
`/api/`, and `/logs.txt`, therefore answers `403` unless the `Host` is
`lunatrack.local` or `192.168.4.1` (any port) or absent. A `POST` with an
`Origin` that is not `http://` and one of these two answers `403` as well.

| Method and path | Request | Response |
| --- | --- | --- |
| `GET /` | | The page, `text/html`, `Content-Encoding: gzip`, when the `Host` is `lunatrack.local` or `192.168.4.1` (any port) or absent; otherwise the redirect below |
| `GET /api/status` | | See below |
| `GET /api/scan` | | `{"networks":[{"ssid","rssi","channel","band":"2.4"\|"5","auth":"open"\|"wep"\|"wpa"\|"wpa2"\|"wpa3"\|"other"}]}`, at most 24, strongest first; blocks for the scan |
| `POST /api/wifi` | `ssid`, `password`, `band` (0 5 GHz, 1 2.4 GHz, 2 both), `keep_password` (1: keep the stored password, allowed only when `ssid` equals the stored SSID), optional `tx_power` (2 to 19 dBm; absent keeps the saved power; either way lowered to the limit of `band`, 18 dBm unless `band` is 2.4 GHz) | `{"ok":true}` once saved, then the restart into `BOOT` |
| `POST /api/wifi/test` | `ssid`, `password`, `keep_password` as above, optional `tx_power` (absent uses the saved power). The test allows both bands, and the radio goes back to its previous power when it ends | `{"ok":true}`, or `409` while a test runs |
| `GET /api/wifi/test` | | `{"state":"idle"\|"running"\|"connected"\|"failed","reason":N,"address":"a.b.c.d","channel":N}` |
| `POST /api/device` | `name` (1–32 bytes, printable ASCII; empty restores the default) | `{"ok":true,"name":"..."}` |
| `GET /api/key` | | `{"key":"..."}` |
| `POST /api/key` | `confirm=regenerate` | `{"key":"..."}`: the new key, saved; every session is revoked; the access point keeps the old password until the next start |
| `GET /api/sessions` | | `{"sessions":[{"id":"16 hex digits","pc_name":"..."}]}`, most recently used first; `pc_name` is empty when not known |
| `POST /api/sessions/remove` | `id` (16 hex digits), or `all=1` | `{"ok":true}`; an unknown id is not an error |
| `POST /api/capture/reset` | `confirm=reset` | `{"ok":true}`: the saved capture settings are erased, and the defaults apply at the next restart |
| `GET /api/logs?cursor=N` | `cursor` from the previous `next`, absent for the oldest line kept | `{"next":N,"skipped":N,"lines":[{"seq","t":ms,"src":"C5"\|"AG32","level":0-3,"text"}]}`, at most 32 lines |
| `POST /api/firmware` | Raw `application/octet-stream` body, the C5 `.bin` image (not form-encoded; exempt from the 512-byte form limit, streamed to the inactive OTA slot; no SHA-256 is sent because the access point is WPA2-protected) | `{"ok":true,"bytes":N}`; `400` (`image does not fit`, `invalid image`, `upload incomplete`), `409` (`upload running`, or `running firmware is on trial` while the running image has not passed its self-test: a restart rolls back, then the upload works), `500` (`flash error`). The new image boots after `POST /api/restart`, which first records the self-test baseline |
| `POST /api/restart` | | `{"ok":true}`, then the restart into `BOOT` |
| `POST /api/factory_reset` | `confirm=reset` | The reset (the device key stays), then `{"ok":true}` and the restart |
| any other path | | `302` to `http://lunatrack.local/` with a short HTML body (iOS ignores an empty redirect). This answers the connectivity probes of Android (`/generate_204`, `/gen_204`), Apple (`/hotspot-detect.html`, `/library/test/success.html`), Windows (`/connecttest.txt`, `/ncsi.txt`, `/redirect`) and Firefox (`/canonical.html`, `/success.txt`), so each opens its portal sheet. The connection is closed after a request with a body, since the body is left unread |

`GET /api/status`:

```json
{
  "mode": "setup",
  "fault": { "code": 2, "total": 5, "uptime_s": 121 },
  "uptime_s": 340,
  "boots": 0,
  "reset_reason": 3,
  "timeout_s": 412,
  "c5_version": "0.1.0+gcd1a83e.3fa81c02",
  "ag32": { "ready": true, "version": "...", "bitstream": "0123456789abcdef",
            "cameras": [ { "status": 3, "chip_id": 155 }, ... ] },
  "device_name": "LunaTrack-1A2B",
  "ap_ssid": "LunaTrack-1A2B-Setup",
  "ap_ssid_next": "LunaTrack-1A2B-Setup",
  "wifi": { "stored": true, "ssid": "home", "band": 0, "tx_power": 18 },
  "update": { "trial": false, "rolled_back": true, "error": 11, "detail": 1 },
  "stations": 1
}
```

`fault.code` 0 means setup mode was requested (SW3 or `ENTER_SETUP`).
`timeout_s` 0 means setup mode does not time out. The stored Wi-Fi password
is never returned. `update.trial` means the running image has not passed its
self-test. `update.rolled_back` means the last update did not stick, and stays
until the next update; `error` and `detail` are those of `UPDATE_STATUS`.

## Failsafe

If the SoftAP or the web server fails to start, the C5 enters `FAILSAFE`: it
shows a red blink code on the status LED, keeps writing its logs to the USB
console, and stays there until it is reset or powered off. The blink code is
the fault code (or 8 for "setup mode failed" when no fault code applies):
that many short red flashes, a 2 s pause, repeating.

## Status LED

D2, an SK6812 on GPIO25 driven through a level shifter, is driven by the RMT
`led_strip` driver. GPIO25 is a C5 strapping pin, but it only selects the SDIO
clock edge mode; SDIO is unused, and the pin is an output with a pull-down on
the data line, so driving it is safe.

| State | Indication |
| --- | --- |
| Booting | blue, steady |
| AG32 programming, or a firmware update from `UPDATE_BEGIN` until the restart into the new image | purple, pulsing |
| Updated image on trial | purple, breathing, from boot until the self-test passed or the rollback restarts; overrides booting, Wi-Fi connecting and setup mode, only AG32 programming keeps its purple pulse; never blanked by `STATUS_LED_CAPTURE_OFF` |
| Wi-Fi connecting | blue, blinking |
| Idle, no PC connected | green, breathing from dark to full brightness and back every 5 s |
| PC connected, streaming | green |
| Setup mode | amber, pulsing |
| Failsafe | red blink code |

The device settings `STATUS_LED_BRIGHTNESS` and `STATUS_LED_CAPTURE_OFF`
apply only to the idle and streaming indications. With
`STATUS_LED_CAPTURE_OFF` set, the LED is dark while capture is `RUNNING`.
Every other indication uses full brightness and ignores both settings,
because those states need attention.

## Device key provisioning

The device key authenticates PC pairing and is the setup access point
password (`protocol/v2/CONTROL_UDP.md`, *Device key*): eight words from the
EFF large wordlist, each capitalised, concatenated, at most 63 bytes.

- `tools/provision.py` generates the key with the operating system's random
  generator, optionally takes Wi-Fi credentials, builds an NVS partition image
  with `nvs_partition_gen.py`, flashes it, and prints the key once so it can
  go on a label. The key is not stored on the PC.
- If NVS holds no key, the firmware generates one with the hardware random
  number generator from the same embedded wordlist and prints it on the USB
  console.
- In setup mode without stored Wi-Fi credentials, the firmware prints the key
  on the USB console every 5 s until a device joins the setup access point.
  This gives nothing away: whoever has the USB port can read the key from the
  flash too.
- The setup page can generate a new key.

`components/wifi_link/secrets.hpp` no longer holds credentials for the
production firmware. It stays git-ignored and may be used only as an input
to the provisioning tool during development.
