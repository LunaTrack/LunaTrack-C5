# Third-party files

The files and parts below come from other people. The licence in
[LICENSE](LICENSE) does not cover them; each has its own.

## In this repository

| File or part | Source | Licence |
|---|---|---|
| `components/device_key/eff_large_wordlist.txt` | "EFF's Long Wordlist" by Joseph Bonneau, Electronic Frontier Foundation, <https://www.eff.org/dice>. Changed: the dice numbers are removed, the words are the same. | [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/), as [EFF states](https://www.eff.org/copyright) for its own material |
| The five tab icons in `components/setup_portal/page/index.html` | [Feather](https://github.com/feathericons/feather): `activity`, `wifi`, `cpu`, `list` and `download`. Changed: lines written as paths. | MIT, text below |
| `.devcontainer/` | Template of Espressif's [ESP-IDF extension for VS Code](https://github.com/espressif/vscode-esp-idf-extension) | Apache-2.0, same text as [LICENSE](LICENSE) |

## In the built firmware

The build adds the libraries below, which are not in this repository. Anyone who
distributes a built image must also pass on their licence texts, together with
the notices above. The texts are in ESP-IDF v6.0; paths are relative to its
`components/` folder.

| Library | Licence | Text |
|---|---|---|
| ESP-IDF, with its Wi-Fi and PHY libraries | Apache-2.0 | `../LICENSE` |
| `espressif/mdns` | Apache-2.0 | `LICENSE` of the component |
| FreeRTOS | MIT | `freertos/FreeRTOS-Kernel/LICENSE.md` |
| lwIP | BSD | `lwip/lwip/COPYING` |
| wpa_supplicant | BSD | `wpa_supplicant/README` |
| Mbed TLS and TF-PSA-Crypto | Apache-2.0 or GPL-2.0-or-later; used here under Apache-2.0 | `mbedtls/mbedtls/LICENSE` |
| http_parser | MIT | `http_parser/LICENSE.txt` |
| TLSF allocator | BSD-3-Clause | `heap/tlsf/tlsf.c` |
| picolibc | BSD and similar | `esp_libc/COPYING.picolibc` |
| libgcc and libstdc++ | GPL-3.0 with the GCC Runtime Library Exception | GCC toolchain |

ESP-IDF's `docs/en/COPYRIGHT.rst` has the complete list for ESP-IDF.

The image also contains the AG32 firmware, bitstream and loader from the hardware
repository; `THIRD_PARTY_NOTICES.md` there has the details.

The AG32 firmware image contains parts of AGM Micro's AgRV SDK. The copyright in
those parts belongs to AGM Micro. They are included only to run the firmware on
genuine AGM Micro chips. AGM Micro states no licence for the SDK, so LunaTrack's
licence does not cover those parts and gives no rights to them.

## Feather licence

```
The MIT License (MIT)

Copyright (c) 2013-2023 Cole Bemis

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```
