# LABSoft-v2-ADC-Module-Only

The **ADC module** of LABSoft v2: a Raspberry Pi Zero 2W samples two **ADS7883** ADCs over SPI with DMA and streams the data over WebSocket to a browser oscilloscope. This repository covers only that ADC path (server and client). The full LABSoft v2 instrument, with the overall oscilloscope hardware and the function generator, is kept in a separate repository. The function generator pages from the combined project are in `WebClient/FunctionGenerator/`.

```mermaid
flowchart LR
  A[ADS7883 ADC] -->|SPI + DMA| B[Raspberry Pi Zero 2W<br/>WebServer: rpi_adc_stream_web]
  B -->|WebSocket :8080/ws| C[WebClient<br/>Go/WASM + JS + WebGL]
  C --> D[Oscilloscope]
  C --> E[Function Generator]
```

## Repository layout

```text
LABSoft-v2-ADC-Module-Only/
  README.md
  WebClient/
    Oscilloscope/        Browser front end (UI, Go/WASM client, design notes)
    FunctionGenerator/   Early function generator pages from the combined project
    Shared/              Home page, theme, scaling and the WASM loader
  WebServer/
    Oscilloscope/        Raspberry Pi Zero 2W backend (ADC capture and WebSocket)
```

## Quick start

1. **On the Pi:** clone this repository, build, and start the server with WebSocket streaming enabled (see [Development workflow](#development-workflow) and [WebServer](#webserver)).
2. **On your PC:** serve the repository root and open the page (see [WebClient](#webclient)).
3. The client connects to `ws://lab2pi0host.local:8080/ws` by default.

## WebClient

| File | Purpose |
|---|---|
| `WebClient/Shared/LABSoft.html` | Main entry page |
| `WebClient/Shared/ui-theme.css` / `ui-theme.js`, `WebClient/Shared/labsoft-viewport-scale.js` | Light/dark theme and page scaling |
| `WebClient/Shared/wasm_exec.js`, `WebClient/Shared/wasm-loader.js` | Go WASM runtime and loader |
| `WebClient/Oscilloscope/Oscilloscope.html` / `Oscilloscope.js` / `Oscilloscope.css` | Oscilloscope UI (WebGL plot, software triggering, measurement cursors) |
| `WebClient/Oscilloscope/stream_webClient_wasm.go` -> `stream_webClient.wasm` | WebSocket client compiled to WebAssembly |
| `WebClient/Oscilloscope/adc_stream_metrics_client.html` | ADC stream metrics client (standalone page) |
| `WebClient/Oscilloscope/stream_webClient.go` | Native Go console client (not built for the browser). Reads the server URL from the `LABSOFT_WS_URL` environment variable |
| `WebClient/Oscilloscope/DOCS/` | Design notes, e.g. [software triggering and data path](WebClient/Oscilloscope/DOCS/Software_Triggering_and_WebClient.md) |
| `WebClient/FunctionGenerator/Function Generator.html` / `FunctionGenerator.js` / `Function Generator.css` | Function generator UI |
### Run

Serve the repository root with any static web server (the pages link to each other and to `WebClient/Shared/` with relative paths), then open a page in your browser:

```bash
cd LABSoft-v2-ADC-Module-Only
python -m http.server 8000
```

- Main page: <http://localhost:8000/WebClient/Shared/LABSoft.html>
- Oscilloscope: <http://localhost:8000/WebClient/Oscilloscope/Oscilloscope.html>
- Function generator: <http://localhost:8000/WebClient/FunctionGenerator/Function%20Generator.html>

By default the client connects to `ws://lab2pi0host.local:8080/ws`. To use a different address, set it before the scripts load:

```html
<script>window.LABSOFT_WS_URL = "ws://<pi-address>:8080/ws";</script>
```

(`LABSOFT_FG_WS_URL` does the same for the function generator page.)

### Rebuild the WebAssembly client

Only needed after editing `stream_webClient_wasm.go`.

PowerShell:

```powershell
cd WebClient/Oscilloscope
$env:GOOS="js"; $env:GOARCH="wasm"; go build -o stream_webClient.wasm stream_webClient_wasm.go
Remove-Item Env:GOOS, Env:GOARCH
```

Bash:

```bash
cd WebClient/Oscilloscope
GOOS=js GOARCH=wasm go build -o stream_webClient.wasm stream_webClient_wasm.go
```

### Console client (optional)

To check the server without a browser, run the native Go client (PowerShell shown):

```powershell
cd WebClient/Oscilloscope
$env:LABSOFT_WS_URL = "ws://lab2pi0host.local:8080/ws"
go run stream_webClient.go
```

## WebServer

C server for the Raspberry Pi Zero 2W. It samples an **ADS7883** SPI ADC using DMA and streams the data over WebSocket with libwebsockets. See [`WebServer/Oscilloscope/readme.md`](WebServer/Oscilloscope/readme.md) for the data format and RNDIS (USB network) setup, and [`WebServer/Oscilloscope/docs/`](WebServer/Oscilloscope/docs) for measurement notes.

### Build

```bash
sudo apt install build-essential libwebsockets-dev git
git clone https://github.com/KatsuTeishoku/LABSoft-v2-ADC-Module-Only.git
cd LABSoft-v2-ADC-Module-Only/WebServer/Oscilloscope
make
```

`make` builds `rpi_disp_dma`, `rpi_adc_stream` and `rpi_adc_stream_web`. `make clean` removes them.

### Run

```bash
sudo ./rpi_adc_stream_web -W [options]
```

`-W` enables WebSocket streaming, which the WebClient needs. Root is required for DMA and SPI access. The WebSocket port defaults to 8080.

| Option | Meaning |
|---|---|
| `-W` | Enable WebSocket streaming |
| `-P <port>` | WebSocket port (default 8080). `-P` without a number enables the PWM hybrid capture mode |
| `-H` | Hardware DMA capture mode (takes precedence over `-D` and `-P`) |
| `-D` | Paced polled batch capture |
| `-U` | Force single-sample SPI |
| `-K <hz>` | SPI clock in Hz: the 250 MHz core clock divided by an even number. Default 12.5 MHz. See [Choosing the SPI clock](#choosing-the-spi-clock) |
| `-J <0\|1\|2>` | ADC decode shift. Default: automatic from `-K` (1 up to 12.5 MHz, 0 for 16.5 to 21.5 MHz) |
| `-X <ns>` | Per-sample DMA overhead used for the maximum sample rate (default 1250) |
| `-Q <start> <stop> <step>` | Offline rate sweep that measures which sample rates really work for the current `-K` (needs `-H`; feed a sine, triangle or DC input) |
| `-R <rate>` | Initial sample rate in samples/s. The browser can change it unless `-Z` is given |
| `-Z` | Lock the rate to `-R` (ignore sample rate changes from the browser) |
| `-N <count>` | Samples per block |
| `-I <n>` | Number of input channels |
| `-F <n>` | Output data format |
| `-G <fps>` | WebSocket target frame rate |
| `-Y <hz>` | PWM pacing clock in Hz (>= 10000) |
| `-L` | Lockstep streaming |
| `-C` | Continuous single-sample mode |
| `-S <name>` | Stream into a named pipe (FIFO) |
| `-M <1-4>` / `-E <path>` | Data-gather CSV mode and output path |
| `-T` | Test mode |
| `-B`, `-O`, `-V` | Show buffer info, print stream to stdout, verbose hex output |

The authoritative list is the option handling in `main()` in `WebServer/Oscilloscope/rpi_adc_stream_web.c`.

### Typical run setup

**Hardware**

- Raspberry Pi Zero 2 W with two ADS7883 ADCs (5 V) and the 74HC00 multiplexer on SPI0.
- Power the Pi from its own 5 V / 2 A supply on `PWR IN`, and use a data-only cable to the PC. Powering it from the PC's USB data port made it drop offline.
- Test inputs: an Analog Discovery 2 (or any generator) on both channels, for example a 1 kHz sine, 1 V amplitude, 2.5 V offset. Use a sine, triangle or DC signal for rate tests, not a square wave.

**One-time Pi configuration** (`/boot/config.txt`, then reboot)

```text
core_freq=250
core_freq_min=250
enable_uart=0
```

Also remove `console=serial0,115200` from `/boot/cmdline.txt`. The code assumes a 250 MHz core clock, and the UART pins (GPIO14/15) drive the oscilloscope relays. On this OS the boot files are in `/boot`, not `/boot/firmware`.

**Run the server on the Pi**

```bash
cd ~/LABSoft-v2-ADC-Module-Only/WebServer
make && make run
```

`make run` starts `sudo ./rpi_adc_stream_web -W -H -K 12500000 -N 2000 -R 200000` and Ctrl+C stops it. To build or run from the oscilloscope folder directly:

```bash
cd ~/LABSoft-v2-ADC-Module-Only/WebServer/Oscilloscope
sudo ./rpi_adc_stream_web -W -H -K 12500000 -N 2000 -R 200000
```

| Flag | Value used | Meaning |
|---|---|---|
| `-W` | | WebSocket streaming for the WebClient |
| `-H` | | Hardware DMA capture of both ADCs |
| `-K` | `12500000` | SPI clock 12.5 MHz (default, safe up to 250 kHz) |
| `-N` | `2000` | Samples per block |
| `-R` | `200000` | Initial sample rate (200 kHz); the browser can change it |

A healthy start prints:

```text
ADC decode shift J=1 (auto from the SPI clock)
SPI clock: 12500000 Hz (hw max dual-sample rate 250000 Hz)
Capture mode: hardware-DMA (-H demo) | ring=4 | trailer=ADCT | status=ACK
WebSocket server on port 8080 (subprotocol adc-stream)
Hardware max sample rate: 250000 Hz (dual ADS7883 @ 12500000 Hz SPI, 32 clocks/sample)
```

**Open the oscilloscope on the PC**

```bash
cd LABSoft-v2-ADC-Module-Only
python -m http.server 8000
```

Open <http://localhost:8000/WebClient/Oscilloscope/Oscilloscope.html>. Set the **SPI clock** dropdown to the same value as `-K`, then set the sampling rate. A good run shows a clean sine and `Drops: 0` and `Overruns: 0` in the status bar at the bottom.

**Other checks**

- No browser (offline capture, prints decoded values): `sudo ./rpi_adc_stream_web -N 100 -R 20000 -H -K 12500000 -V`
- Faster option: `-K 17857143` (17.857 MHz, up to 307.7 kHz). Set the browser dropdown to 17.857 MHz as well.
- Power check after a capture: `vcgencmd get_throttled` should print `throttled=0x0`.
- Stop the server with `Ctrl+C`.

| Symptom | Likely cause and fix |
|---|---|
| Readings about 2x too high | Wrong decode shift: do not force `-J` unless you are testing, and keep `-K` at a tested clock |
| Single-sample spikes, rising `Drops` or `Overruns` | Rate too high for the clock: lower the sample rate or see the tested table below |
| Browser cannot connect | Server not running, wrong host in `LABSOFT_WS_URL`, or port 8080 blocked |
| Rate shown differs from the box | The server rounds to a rate the PWM can make and caps at the hardware max |
### Choosing the SPI clock

The SPI clock sets the maximum sample rate. One dual sample (both ADCs) takes 32 SPI clock ticks plus a fixed 1250 ns overhead, and the PWM pacing rounds the result down to a rate it can produce:

```text
T_bit    = 1 / f_SCLK
period   = 32 x T_bit + 1250 ns
raw_max  = 1e9 / period                       (Hz)
max_rate = largest 4e6 / n  <=  raw_max       (n = whole PWM range)
```

The ADC data also reaches the Pi about 100 ns late, which is a different number of bits at each SPI clock. The server therefore uses a decode shift `J = 2 - k`, where `k = round(d / T_bit)` and `d` is that delay. Tested results on the hardware:

| `-K` (SPI clock) | `J` (automatic) | Max sample rate | Status |
|---|---|---|---|
| 6.25 to 9.6 MHz | 1 | 153.8 to 210.5 kHz | Works, but glitches appear earlier (not recommended) |
| 10416667 (10.417 MHz) | 1 | 222.2 kHz | Works |
| 12500000 (12.5 MHz, default) | 1 | 250.0 kHz | Recommended. Clean to 266.7 kHz on a DC input |
| 13.9 and 15.6 MHz | none | n/a | Unstable decoding: sine sweeps failed at every rate (at 15.6 MHz ADC1 and ADC2 need different shifts). Do not use |
| 17857143 (17.857 MHz) | 0 | 307.7 kHz | Verified to the cap, with the browser at 285.7 kHz |
| 20833333 (20.833 MHz) | 0 | 333.3 kHz (formula) | Usable only to about 200 to 240 kHz |
| 25 MHz | none | n/a | Not usable: sine sweeps failed at every rate with `-J 0` and `-J 1` |
| 31.25 MHz | none | n/a | Stable but half-scale: the last data bit is lost, so only 11 bits remain. The server cannot decode this yet |
| 41.667 MHz | none | n/a | Not usable: values flip between two levels |

The server prints the chosen `J` at startup and warns for unstable or undecodable clocks. To measure a clock yourself:

```bash
sudo ./rpi_adc_stream_web -H -K 17857143 -Q 100000 340000 20000
```

Above about 200 kHz the PWM can only produce certain rates (for example 235.3, 250, 266.7, 285.7 and 307.7 kHz), so a requested rate is rounded to the nearest one. The SPI clock dropdown in the browser only changes the client's rate estimate; the Pi's real clock is whatever `-K` it was started with, so keep the two the same.

## Development workflow

All code is edited on the PC in this repository and pushed to GitHub. The Raspberry Pi only pulls and builds.

**On the PC:** edit, commit and push as usual.

**On the Raspberry Pi (first time):**

```bash
cd ~
git clone https://github.com/KatsuTeishoku/LABSoft-v2-ADC-Module-Only.git
cd LABSoft-v2-ADC-Module-Only/WebServer/Oscilloscope
make clean && make
```

**On the Raspberry Pi (after each push):**

```bash
cd ~/LABSoft-v2-ADC-Module-Only && git pull --ff-only && cd WebServer/Oscilloscope && make clean && make
```

Do not edit files on the Pi, so a pull never conflicts. Compiled binaries and `.exe` files are not tracked (see `.gitignore`).
## Credits and license

- **LABSoft** by [glenbenatiro](https://github.com/glenbenatiro/LABSoft): the original LABSoft, a C++ GUI application for Lab in a Box (a Raspberry Pi-powered electronics trainer kit). This project builds on it: the LABSoft name, the instrument design and the `LAB_*` / `LABSoft_Presenter_*` source files in `WebServer/Oscilloscope/` come from or follow that work.
- **Raspberry Pi DMA and streaming code** in `WebServer/Oscilloscope/` is adapted from Jeremy P Bentham's Raspberry Pi ADC work (Apache License 2.0), reworked here for the ADS7883. Original copyright and license notices are kept in the source files. Check them before reusing or redistributing that code.
