# USB-Ethernet RNDIS & WebSocket Throughput

Reference: `rpi_adc_stream_web.c` v0.62, LABSoft WebClient (`Oscilloscope.js`).

---

## 1. Application-layer payload (ADCS)

One ADCS WebSocket binary message:

```latex
B_{\mathrm{frame}} = 16 + 4N + 32 = 48 + 4N \quad \text{bytes}
```

Frame rate (capture side):

```latex
f_{\mathrm{frame}} = \frac{R_{\mathrm{applied}}}{N} \quad \text{fps}
```

**Theoretical ADCS payload throughput** (what the WebClient sees in `arrayBuffer.byteLength` for ADCS frames):

```latex
\dot{B}_{\mathrm{ADCS,theory}} = f_{\mathrm{frame}} \cdot B_{\mathrm{frame}}
= \frac{R_{\mathrm{applied}}}{N} \cdot (48 + 4N)
= R_{\mathrm{applied}} \left(4 + \frac{48}{N}\right) \quad \text{bytes/s}
```

```latex
R_{\mathrm{ADCS,theory,Mbps}} = \frac{8 \cdot \dot{B}_{\mathrm{ADCS,theory}}}{10^{6}}
```

### Worked example: 200 kHz, N = 2000, ~100 fps

```latex
\dot{B}_{\mathrm{ADCS,theory}} = 200{,}000 \left(4 + \frac{48}{2000}\right)
= 200{,}000 \times 4.024 = 804{,}800 \ \text{bytes/s}
```

```latex
R_{\mathrm{ADCS,theory,Mbps}} = \frac{8 \times 804{,}800}{10^{6}} \approx 6.44 \ \mathrm{Mbps}
```

```latex
\dot{B}_{\mathrm{ADCS,theory,KB/s}} = \frac{804{,}800}{1024} \approx 786 \ \mathrm{KB/s}
```

---

## 2. WebSocket + TCP/IP overhead (wire estimate)

Browser `arrayBuffer` is **WebSocket payload only** (no WS frame header). On the USB-Ethernet link, each message also carries:

```latex
B_{\mathrm{wire,frame}} \approx B_{\mathrm{WS,payload}} + h_{\mathrm{WS}} + h_{\mathrm{TCP}} + h_{\mathrm{IP}} + h_{\mathrm{Eth}}
```

Typical server→client (no WS mask):

```latex
h_{\mathrm{WS}} \approx 2\text{–}10\ \text{bytes}, \quad
h_{\mathrm{TCP+IP+Eth}} \approx 54\text{–}66\ \text{bytes}
```

```latex
\dot{B}_{\mathrm{link,theory}} \approx \dot{B}_{\mathrm{ADCS,theory}} \left(1 + \frac{h_{\mathrm{ov}}}{B_{\mathrm{frame}}}\right)
+ \dot{B}_{\mathrm{STATUS+ctrl}}
```

At 200 kHz / N=2000 / 100 fps, \(h_{\mathrm{ov}} \approx 60\) B, \(B_{\mathrm{frame}} = 8048\):

```latex
\frac{h_{\mathrm{ov}}}{B_{\mathrm{frame}}} \approx 0.75\% \quad \Rightarrow \quad \text{link} \approx 6.5\ \mathrm{Mbps}
```

---

## 3. USB 2.0 RNDIS theoretical ceiling

```latex
R_{\mathrm{USB2,raw}} = 480 \ \mathrm{Mbps} \quad \text{(High-Speed signaling rate)}
```

Effective bulk payload (protocol overhead ~20–35%):

```latex
R_{\mathrm{USB2,eff}} \approx (0.65\text{–}0.80) \times 480 \approx 310\text{–}385 \ \mathrm{Mbps}
```

RNDIS adds Ethernet + NDIS framing:

```latex
R_{\mathrm{RNDIS,max}} \lesssim R_{\mathrm{USB2,eff}} \approx 250\text{–}350 \ \mathrm{Mbps}
\quad \text{(ideal lab conditions)}
```

Pi Zero USB gadget practical sustained:

```latex
R_{\mathrm{RNDIS,Pi,typical}} \approx 30\text{–}120 \ \mathrm{Mbps}
\quad \text{(host OS, cable, CPU load dependent)}
```

**Headroom check** for oscilloscope stream:

```latex
\frac{R_{\mathrm{ADCS,theory,Mbps}}}{R_{\mathrm{RNDIS,max}}} \ll 1
\quad \Rightarrow \quad 6.4 / 250 \approx 2.6\%
```

So at 200 kHz the stream is **not USB-limited**; drops usually come from **WebSocket delivery / client decode-render**, not RNDIS bandwidth.

---

## 4. Measured throughput (where to read it)

| Metric | Where | Formula |
|--------|-------|---------|
| Client WS RX (ADCS) | WebClient `ingestWebSocketFrame` | \(\dot{B}_{\mathrm{meas}} = \Delta B_{\mathrm{ADCS}} / \Delta t\) |
| Client WS RX (total) | WASM `routeWebSocketMessage` | includes STATUS + ADCS |
| Server link TX | STATUS `rndis_tx_bps` (v0.62+) | Pi `/sys/class/net/usb0/statistics/tx_bytes` |
| Server link RX | STATUS `rndis_rx_bps` | Pi `rx_bytes` (METRICS, SET, TCP ACKs) |

```latex
R_{\mathrm{Mbps}} = \frac{8 \cdot \Delta B}{\Delta t \cdot 10^{6}}
```

```latex
\eta_{\mathrm{payload}} = \frac{\dot{B}_{\mathrm{ADCS,meas}}}{\dot{B}_{\mathrm{ADCS,theory}}} \times 100\%
```

---

## 5. STATUS extension (v0.62, WS_FEAT_RNDIS = 0x80)

| Offset | Field | Type |
|--------|-------|------|
| 0 | magic `'ADCC'` | u32 BE |
| 44 | features | u32 BE |
| 48 | requested_rate | u32 BE (if 0x40) |
| 52 | achieved_rate | u32 BE (if 0x40) |
| 56 | rndis_tx_bps | u32 BE (if 0x80) — server TX = traffic toward client |
| 60 | rndis_rx_bps | u32 BE (if 0x80) — server RX = traffic from client |

Minimum STATUS length with RNDIS: **64 bytes**.

Server picks first available iface: `usb0` → `eth0` → `wlan0`.

---

## 6. WebClient agent prompt (complete)

Copy this to the LABSoft WebClient agent:

---

**Task:** Add WebSocket receive throughput to the oscilloscope acquisition info panel.

**Context:**
- Repo: LABSoft WebGL WebClient (`Oscilloscope.js`, `stream_webClient_wasm.go`, `Oscilloscope.html`)
- Server: `rpi_adc_stream_web` v0.62+ (`WS_FEAT_RNDIS` 0x80 in STATUS)
- ADCS frames: WASM `routeWebSocketMessage` → `ingestWebSocketFrame(arrayBuffer)`
- Frame size: `16 + N×4 + 32` bytes (N = sample count in ADCS header)
- Rolling counters exist for ingest fps (`recordIngestFps`, ~500 ms window)

**Requirements:**

1. **Byte counters** on the WebSocket data path:
   - In `ingestWebSocketFrame`: add `arrayBuffer.byteLength` to **ADCS-only** counter
   - In WASM `routeWebSocketMessage`: add `len(buf)` to **total WS RX** counter (includes ADCC STATUS)
   - Do not double-count: count once per incoming WS message in WASM, or only in JS if WASM passes length once

2. **Rolling throughput** (~500 ms, same pattern as ingest fps):
   - `adcsBps`, `totalBps`, `adcsMbps = adcsBps × 8 / 1e6`
   - Also show KB/s: `adcsBps / 1024`

3. **Display in `updateAcquisitionInfo()`**, e.g.:
   ```
   Ingest: 98.2 fps
   WS RX (ADCS): 6.38 Mbps (783 KB/s)
   WS RX (total): 6.41 Mbps (787 KB/s)
   Theory ADCS: 6.44 Mbps (786 KB/s) @ 200000 Hz, N=2000 (99%)
   RNDIS TX (server→client): 6.52 Mbps | RNDIS RX (client→server): 0.08 Mbps
   ```

4. **Theoretical comparison** from current applied rate and N:
   ```javascript
   theoreticalAdcsBps = appliedRate * (4 + 48 / N);
   utilizationPct = 100 * adcsBps / theoreticalAdcsBps;
   ```
   Use **appliedRate** from STATUS/ADCS header, not UI slider alone.

5. **Parse STATUS RNDIS fields** (server v0.62+):
   - If `(features & 0x80) && buf.length >= 64`:
     - `rndisTxBps` @ offset 56 (server TX = bytes toward client)
     - `rndisRxBps` @ offset 60
   - Show only when non-zero or feature present

6. **Do not break** METRICS, STATUS sync, ingest fps, or render path.

7. **Bump** `Oscilloscope.js` cache version query string in `Oscilloscope.html`.

**Acceptance:**
- At 200 kHz, N=2000, ~100 ingest fps → WS ADCS throughput ≈ **6.4–6.5 Mbps**
- Throughput tracks sampling rate when ingest keeps up; falls when drops increase or client lags
- Hard refresh shows updated panel
- RNDIS line appears when connected to v0.62+ Pi over usb0

**Also show (recommended):**
- `% of theory` utilization
- Separate **ADCS** vs **total WS** (STATUS adds ~56–64 B per ACK)
- Optional: outbound METRICS bytes (small, client→server)

**Do NOT conflate:**
- **WS RX ADCS** (application payload) vs **RNDIS TX** (all IP traffic on usb0, includes TCP ACK overhead and non-WS traffic)
- **Ingest fps** vs **link Mbps** — fps can drop while Mbps stays high (fewer but full frames) or vice versa

---

## 7. Master LaTeX block (copy all)

```latex
% ADCS application throughput
B_{\mathrm{frame}} = 48 + 4N
f_{\mathrm{frame}} = R_{\mathrm{applied}} / N
\dot{B}_{\mathrm{ADCS,theory}} = R_{\mathrm{applied}} \left(4 + \frac{48}{N}\right)
R_{\mathrm{ADCS,Mbps}} = \frac{8 \cdot \dot{B}_{\mathrm{ADCS,theory}}}{10^{6}}

% Measured (client)
R_{\mathrm{Mbps,meas}} = \frac{8 \cdot \Delta B_{\mathrm{ADCS}}}{\Delta t \cdot 10^{6}}
\eta = \frac{\dot{B}_{\mathrm{ADCS,meas}}}{\dot{B}_{\mathrm{ADCS,theory}}} \times 100\%

% USB RNDIS ceiling
R_{\mathrm{USB2,raw}} = 480\ \mathrm{Mbps}
R_{\mathrm{RNDIS,max}} \lesssim 250\text{–}350\ \mathrm{Mbps}
R_{\mathrm{RNDIS,Pi,typical}} \approx 30\text{–}120\ \mathrm{Mbps}
```
