# Software Triggering & WebClient — Design and Implementation

This document describes the WebClient data path and the software-triggering algorithm used by the LABSoft WebGL oscilloscope. It contains a formal explanation, the key equations, block diagrams, and concise implementation notes mapped to the code in the workspace.

**Formal Explanation**

- Data flow: The Raspberry Pi (or other ADC server) streams binary frames over a WebSocket. The WASM client `stream_webClient.wasm` (compiled from `stream_webClient_wasm.go`) creates a WebSocket, sets `binaryType = "arraybuffer"`, and forwards incoming ArrayBuffer messages to the JS entrypoint `window.ingestWebSocketFrame(arrayBuffer)`.

- Parsing & buffering: `ingestWebSocketFrame` (in `Oscilloscope.js`) creates a `DataView` of the ArrayBuffer and validates the frame header. It computes three sizes: the total available samples (`packetCount`), how many samples may be scanned for a trigger (`searchCount` = min(packetCount, acquisitionSampleCount, triggerSearchRunway)), and how many samples will be rendered (`renderCount` = min(packetCount, displaySampleCount)).

- Trigger search: If trigger mode is enabled, `findTriggerIndexFromPacket` scans up to `searchCount` samples in the packet (decoding packed ADC words directly from the DataView) and evaluates each sample in *display space* (after applying channel scale and offset). The algorithm uses an "arming" phase, a hysteresis band, interpolation on the crossing, and a holdoff timer:
  - Arming: the trigger becomes armed only after the signal enters the opposite side of the hysteresis band (avoids false positives due to noise).
  - Hysteresis: a band of ±ΔV around the threshold prevents rapid toggling when the signal hovers near threshold.
  - Interpolation: when a crossing is detected between two adjacent samples, the fractional index is computed by linear interpolation to increase timing accuracy.
  - Holdoff: after a valid trigger the algorithm disables triggering for a fixed number of samples to avoid retriggering on the same event.

- Single-frame buffering: The code fills a pre-allocated single-element "frame bucket" (`nextFrameBuffer`) with Float32Arrays for each channel and sets `nextFrameBuffer.ready = true` and increments `nextFrameBuffer.sequence`. The render loop (driven by `requestAnimationFrame`) consumes the frame only when `ready` and `sequence` is new, then draws into WebglPlot lines.

- Display windowing: The client displays a smaller window (default 500 samples) taken out of the acquired block (default 2000 samples) leaving a runway for the trigger search. The trigger point determines the start index inside the acquired block so the visible window is the segment starting at `startIndex`.

**Key Equations**

- ADC → Voltage (per sample):

$$V_n = \frac{ADC_n}{2^{12}} \times V_{ref} = \frac{ADC_n}{4096} \times V_{ref}$$

(12-bit ADC packed into 32-bit words — refer to parsing in `Oscilloscope.js`.)

- Display-space mapping (per channel):

$$V_{display}(n) = scale_{ch} \times V_n + offset_{ch}$$

(where `scale_ch` and `offset_ch` are channel configuration values.)

- Hysteresis band (threshold ± Δ):

$$lower = V_{th} - \Delta V\\
upper = V_{th} + \Delta V$$

Arm logic (rising-edge): the algorithm sets `armed = true` when sample <= lower; when armed and previous < threshold and sample >= threshold → trigger detected.

- Linear interpolation to estimate fractional trigger index between samples i and i+1:

$$t = \frac{V_{th} - V_i}{V_{i+1} - V_i}\\
index_{trigger} = i + t$$

If denominator is zero or numeric issues occur, fallback to using integer index.

- Holdoff and Auto-fallback:

Holdoff is measured in samples: after a trigger, `holdoffRemaining` is set (e.g., 12 samples) and decremented each packet. While >0, new triggers are suppressed.

Auto-mode uses a wall-clock timer: if no trigger is found within `autoFallbackMs` (e.g., 40 ms) the algorithm returns a `fallbackIndex` (typically 0) so the display advances.

**Block Diagrams**

Sequence (high-level):

```mermaid
flowchart LR
  A[WebSocket: ArrayBuffer] --> B[WASM forwarder]
  B --> C[ingestWebSocketFrame (JS)]
  C --> D[Parser: DataView -> unpack ADC words]
  D --> E[Trigger Search: findTriggerIndexFromPacket]
  E -->|found| F[Copy render window -> nextFrameBuffer]
  E -->|not found| G[Auto/Normal handling -> fallbackIndex]
  F --> H[RAF render loop consumes nextFrameBuffer]
  H --> I[WebglPlot update]
```

Detailed trigger search internals:

```mermaid
flowchart LR
  subgraph PacketScan
    D1[Read word i] --> D2[Extract adc1, adc2]
    D2 --> D3[Map adc -> volts -> displayV]
    D3 --> D4[Compare to hysteresis band]
    D4 --> D5[Arming state update]
    D5 --> D6[Detect crossing? -> interpolate index]
  end
```

**Implementation Notes**

- Key files and functions:
  - `stream_webClient_wasm.go`: creates WebSocket and forwards incoming `ArrayBuffer` to `ingestWebSocketFrame` (`onmessage` handler). See [stream_webClient_wasm.go](stream_webClient_wasm.go).
  - `Oscilloscope.js`:
    - `ingestWebSocketFrame(arrayBuffer)`: DataView parsing, computes `searchCount` / `renderCount`, calls trigger search and fills `nextFrameBuffer`.
    - `findTriggerIndexFromPacket(frameView, count, mode, slope, thresholdVolts, hysteresisVolts, sourceConfig)`: packet scan with arming, hysteresis, interpolation, holdoff and Auto/Normal logic.
    - `interpolateTriggerIndex(previousSample, currentSample, thresholdVolts, previousIndex, currentIndex)`: compute fractional index.
    - `renderFrameBuffer(frame)`: convert per-sample volts to display Y via `voltsToY()` and write into `WebglPlot` lines.
    - `nextFrameBuffer`: single-element bucket: pre-allocated Float32Arrays minimize GC and reduce stutter.
  - `Oscilloscope.html`: UI controls (Trigger Mode, Source, Slope, Level, Slider) bind to the functions above.

- Performance recommendations:
  - Keep the parsing/triggering work in the same thread as the WebSocket message (the code already avoids expensive allocations by decoding using `DataView` and writing into pre-allocated `Float32Array`s). If more speed is needed consider moving the entire search/decoding into WASM (Go) and pass a single typed view to JS — but avoid copying across the JS/WASM boundary frequently.
  - Minimize per-sample function calls in the hot loop. Inline simple math where possible and avoid object creation. The current code converts adc→volts and then applies `toDisplayedVolts` during the packet scan; grouping arithmetic helps.

- Tuning parameters (defaults in code):
  - `displaySampleCount` = 500 (visible samples)
  - `acquisitionSampleCount` = 2000 (acquired per frame)
  - `triggerConfig.hysteresisVolts` = 0.02 V
  - `triggerConfig.holdoffSamples` = 12
  - `triggerConfig.autoFallbackMs` = 40 ms

- Robustness notes:
  - Ensure the WebSocket `binaryType` is `arraybuffer` (WASM sets this already). If using a non-WASM client, ensure the client sends raw ArrayBuffer messages with the same binary framing (see `dataMagic` constant).
  - The comparator runs in display-voltage coordinates so UI channel scaling/offset must be applied consistently (see `toDisplayedVolts` and `voltsToY`). That prevents grid/marker mismatches.
  - For UI exposure, consider adding controls for hysteresis and holdoff to allow users to tune behavior on noisy signals.

**Quick code pointers**
- Trigger search and ingestion: [Oscilloscope.js](Oscilloscope.js)
- WASM forwarding: [stream_webClient_wasm.go](stream_webClient_wasm.go)
- WebSocket default URL: defined in `stream_webClient_wasm.go` fallback to `ws://lab2pi0host.local:8080/ws` and can be overridden by `window.LABSOFT_WS_URL`.

---

If you want, I can also:
- Add an annotated sequence diagram with sample indices showing where the visible window sits relative to the trigger point.
- Add UI screenshots or a step-by-step reproduction checklist.


