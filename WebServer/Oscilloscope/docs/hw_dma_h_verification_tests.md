# `-H` Hardware DMA Verification Test Plan

Verify **DMA channel A (PWM)**, **B (SPI RX ping-pong)**, and **C (SPI TX)** on the `-H` path
before trusting waveform or thesis numbers. Reference layout matches iosoft / LABSoft-style
3-DMA oscilloscope capture in `adc_dma_init()` (`rpi_adc_stream_web.c`).

**Important:** Passing **timing** tests does not prove **valid ADC data**. The `-H` path
uses bulk SPI-DMA; v0.52+ ports LABSoft `config_dma_cb()` (11 CBs, `txd=0x0000FFFF`
LE bytes `{FF,FF,00,00}`, PWM CB7–10 with fifo reset). Always run **Test 4 (golden compare)**.

---

## Reference: what each channel should do on `-H`

| Channel | HW # | Role | Pass if |
|---------|------|------|---------|
| **A** | 7 | PWM pacing + SPI trigger (DLEN, CS via CB 7–9) | Sample rate ≈ `-R`; DG1H handoff/fill vs theory |
| **C** | 9 | SPI TX DMA → FIFO (MOSI pattern) | `-T` single-shot returns RX word; no TX stall |
| **B** | 8 | SPI RX DMA → `rxd1[]` / `rxd2[]` ping-pong | `states[0/1]` set; buffers differ per block; no stuck flags |
| **CPU** | — | Poll `states[n]`, publish / CSV | Overruns rare; `-M 1` DG1H rows emitted |

DMA start order in code (must stay this way):

```text
start DMA C (SPI TX) → start DMA B (SPI RX) → start DMA A (PWM trigger)
```

---

## Prerequisites

- Pi with `sudo` ( `/dev/mem` access )
- Built binary: `make` → `rpi_adc_stream_web`
- Known inputs: **GND** and **stable DC** on ADC1/ADC2 (or lab reference)
- Optional: scope on GPIO 11 (SCLK), 10 (MOSI), 8/7 (CE), 18 (PWM)
- Delete old gather CSV before runs (`-E` append mode)

---

## Phase 0 — Baseline (no `-H`)

Confirm hardware before blaming DMA.

### Test 0A — Polled golden read

```bash
sudo ./rpi_adc_stream_web -T -R 10000
```

**Record:** `Polled dual ADC: ADC1=… ADC2=…`

**Pass:** Values stable and plausible (0–4095 range after unpack); change when input changes.

### Test 0B — SPI / PWM clock sanity

Same `-T` output:

- `Testing … MHz SPI frequency` — near `spi_freq_actual` (default ~1 MHz unless `-K`)
- `Testing … Hz PWM frequency` — near `-R` (10000 Hz in example)

**Pass:** Within ~5% of expected.

---

## Phase 1 — Per-channel SPI DMA smoke (`-T`)

Isolates **channel C (+ CPU RX read)** without full A/B ping-pong loop.

```bash
sudo ./rpi_adc_stream_web -T -R 10000
```

### Test 1A — DMA single-shot (channel C + polled FIFO read)

**Record:** `DMA single-shot raw=0x........ ADC1=… ADC2=…`

| Result | Meaning |
|--------|---------|
| `no RX data (timeout)` | **C or SPI path broken** — fix before `-H` block test |
| Raw word present | **C + SPI engine alive** |
| ADC1/ADC2 **match Test 0A** | SPI-DMA data **may** be OK (rare on this board) |
| ADC1/ADC2 **differ from 0A** | **Data invalid** — expected; timing tests still useful |

---

## Phase 2 — Single-buffer `-H` (all three channels, no WebSocket)

Minimal full 3-DMA capture: `adc_dma_init(..., single=1)`.

```bash
sudo ./rpi_adc_stream_web -H -N 100 -R 10000
```

Prints CSV-like sample lines to stdout.

### Test 2A — DMA B buffer fill

**Pass:**

- Program completes without hang
- ~100 lines of output (dual ADC columns)
- Values not all `0` or `0xFFFFFFFF`-like garbage

**Fail:** Hang at `adc_stream_wait()` → B not completing; check DMA B CB chain.

### Test 2B — Compare first 10 samples to golden (Test 0A)

Run 0A once, note ADC1/ADC2 at DC input. Run 2A; first samples should match **within a few LSB** if `-H` data is valid.

**Pass criterion for “`-H` data works”:** mean abs error vs polled batch < **10 LSB** (adjust for noise).

**Expected on this project:** **Fail** data match; **Pass** only timing/completion.

---

## Phase 3 — Ping-pong `-H` (double buffer)

Continuous streaming path used with `-W -H`.

```bash
sudo ./rpi_adc_stream_web -W -H -N 2000 -R 20000 -V 2>&1 | head -30
```

Or non-WS FIFO:

```bash
sudo ./rpi_adc_stream_web -H -N 2000 -R 20000 -F /tmp/adc.fifo
```

### Test 3A — Ping-pong flags (`states[0]` / `states[1]`)

With `-V`, watch stderr for batch messages. Buffers should alternate; no permanent stall.

**Pass:** Multiple batches; `overruns` stay 0 or low in STATUS / stderr.

**Fail:** `overruns` increasing → CPU too slow or B still filling while both flags set.

### Test 3B — Achieved rate vs applied

```bash
sudo ./rpi_adc_stream_web -W -H -N 2000 -R 20000 -V
```

Look for: `Batch: count=2000 applied=20000 achieved=…`

**Pass:** `achieved` within **~2–5%** of `applied` at steady state (may improve with larger N).

**Note:** Good rate proves **A+B+C timing loop** more than data correctness.

---

## Phase 4 — Golden reference compare (`-H` vs `-P`)

**Definitive data test** for thesis.

### Test 4A — Same N, R, input; compare modes

```bash
# Golden (polled SPI)
sudo ./rpi_adc_stream_web -W -P -N 200 -R 10000 -M 1 -E golden_p.csv

# Under test (-H)
sudo ./rpi_adc_stream_web -W -H -N 200 -R 10000 -M 1 -E hw_h.csv
```

Compare:

- `-P`: filter `DG1`, `capture_mode=2`, mean `adc1_raw`, `adc2_raw`
- `-H`: use first buffer from WebSocket or log `adc1_raw_0` from **DG1H** rows

```bash
grep '^DG1H,' hw_h.csv | head -5
```

**Pass “`-H` data OK”:** Channel means within **10 LSB** of `-P` at same DC input.

**Pass “`-H` timing OK only”:** DG1H `achieved_rate_hz`, `fill_err_pct`, `batch_wall_err_pct` reasonable; **data fails 4A**.

---

## Phase 5 — DG1H timing vs theory (`-M 1`)

Proves **DMA A/B/C timing** against equations (`docs/dg_gather_equations.md` §6 DG1H).

```bash
sudo ./rpi_adc_stream_web -W -H -N 2000 -R 20000 -M 1 -E dg1h.csv
```

Analyze in Excel:

| Metric | Columns | Expected @ 20 kHz, 1 MHz SPI |
|--------|---------|------------------------------|
| Batch rate | `actual_achieved_rate_hz` vs `applied_rate_hz` | ~20000 Hz |
| Fill (B/C proxy) | `actual_fill_us` vs `theory_fill_us` | ~64000 µs for N=2000 (32 µs × N) |
| Handoff (A proxy) | `actual_handoff_us` vs `theory_handoff_us` | ~100000 µs between buffer starts |
| Ping-pong | `actual_pingpong_us` vs `theory_pingpong_us` | ~100000 µs |

**Pass timing:** mean `*_err_pct` < **5%** after first buffer event.

**Pass data:** also run Test 4A.

---

## Phase 6 — WebSocket integration

```bash
sudo ./rpi_adc_stream_web -W -H -N 2000 -R 20000 -M 2 -E hw_batch.csv
```

Connect web client; confirm ADCS frames arrive.

**Pass:** Client plots **shape** (even if wrong amplitude); STATUS `achieved_rate` sane.

**Fail:** No frames → CPU poll / WS path; not necessarily DMA.

---

## Phase 7 — Scope / logic (optional hardware)

| Signal | GPIO | What to check |
|--------|------|----------------|
| SCLK | 11 | Bursts during capture; ~`f_SPI` |
| MOSI | 10 | HIGH half then LOW half per dual sample (polled); DMA may differ |
| CE | 8/7 | Asserts per sample (-H: via AUTO_CS + DMA A) |
| PWM | 18 | Activity when `-H` or `-P` running |

**Pass:** Activity correlates with `run`/`stop`; period ≈ `1/R` for pace-related signals.

---

## Decision matrix

| Tests passed | Verdict |
|--------------|---------|
| 0A, 0B only | Fix wiring/SPI before DMA |
| 1A timeout | **Channel C / SPI DMA broken** |
| 2A hang | **Channel B RX chain broken** |
| 2A completes, 3B rate OK, **4A fails** | **Timing OK, data invalid** (current project expectation) |
| 4A passes | **`-H` fully working** — suitable for oscilloscope backend |
| 5 passes, 4A fails | Use `-H` for **timing thesis** only; **`-P` for waveforms** |

---

## Quick command checklist

```bash
# 0 Baseline
sudo ./rpi_adc_stream_web -T -R 10000

# 1 SPI DMA smoke (part of -T)
# 2 Single-shot -H block
sudo ./rpi_adc_stream_web -H -N 100 -R 10000

# 3 Ping-pong -H + verbose
sudo ./rpi_adc_stream_web -W -H -N 2000 -R 20000 -V

# 4 Golden compare
sudo ./rpi_adc_stream_web -W -P -N 200 -R 10000 -M 1 -E golden_p.csv
sudo ./rpi_adc_stream_web -W -H -N 200 -R 10000 -M 1 -E hw_h.csv

# 5 DG1H timing
sudo ./rpi_adc_stream_web -W -H -N 2000 -R 20000 -M 1 -E dg1h.csv

# 6 WebSocket batch
sudo ./rpi_adc_stream_web -W -H -N 2000 -R 20000 -M 2 -E hw_batch.csv
```

---

## Mapping failures to channels

| Symptom | Likely channel | Next step |
|---------|----------------|-----------|
| `-T` polled OK, DMA single-shot timeout | **C** or SPI CS/DLEN | `disp_spi`, scope MOSI/SCLK |
| Single `-H` hang on wait | **B** RX CBs | Check `states[0]` ever sets |
| Rate wrong, buffers complete | **A** PWM / CB 7–9 | DG1H handoff vs theory |
| Rate OK, wrong voltage | **C+B data path** (TX/RX pattern) | Compare Test 4A; port full LABSoft CB15 |
| Both flags set, overruns | **B** ping-pong + CPU poll | Faster poll or lower `-R` |

---

## Relation to LABSoft reference

To claim parity with `LAB_Oscilloscope.cpp`, after Tests 2–5 pass **timing**, additionally verify:

1. CB count / indices match LABSoft (`cbs[15]`, CB6 TX self-loop, CB7→10 cycle)
2. SPI clock matches LABSoft (`config.txt`, 12.5 MHz if used there)
3. **Test 4A passes** on identical inputs

Until (3) passes, treat pre-v0.52 `-H` as a partial iosoft demo; v0.52+ targets full LABSoft CB parity.
