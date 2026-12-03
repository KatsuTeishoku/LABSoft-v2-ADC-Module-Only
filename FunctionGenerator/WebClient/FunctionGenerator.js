(function () {
  "use strict";

  const FG_MIN_HZ = 0.1;
  const FG_MAX_HZ = 12500000;
  const PREVIEW_OFFSET_V = 0;
  const PREVIEW_AMP_V = 1;
  const PREVIEW_Y_MIN = -2.5;
  const PREVIEW_Y_MAX = 2.5;
  const CHANNEL = typeof window.LABSOFT_FG_CHANNEL === "number" ? window.LABSOFT_FG_CHANNEL : 0;
  const WS_URL = window.LABSOFT_FG_WS_URL || "ws://lab2pi0host.local:8080/ws";

  const runButton = document.getElementById("FG_Run_Button");
  const statusEl = document.getElementById("FG_Status");
  const freqInput = document.getElementById("FG_Frequency");
  const periodInput = document.getElementById("FG_Period");
  const previewCanvas = document.getElementById("fg_preview_canvas");
  const runningBadge = document.getElementById("fg_running_badge");
  const outputLabel = document.getElementById("fg_output_label");
  const waveButtons = Array.from(document.querySelectorAll(".fg_wave_btn"));

  let ws = null;
  let reconnectTimer = null;
  let reconnectDelayMs = 1000;
  let syncingFromServer = false;
  let lastError = "";

  const state = {
    enabled: false,
    waveType: "sine",
    frequency: 100,
    period: 0.01,
  };

  function getUiScale() {
    if (typeof window.LABSOFT_getUiScale === "function") {
      return window.LABSOFT_getUiScale();
    }
    return 1.1;
  }

  function getFgFontScale() {
    const root = document.querySelector(".fg_parent");
    if (!root) {
      return 1.2;
    }
    const scale = parseFloat(getComputedStyle(root).getPropertyValue("--fg-font-scale"));
    return Number.isFinite(scale) && scale > 0 ? scale : 1.2;
  }

  function getPreviewUiScale() {
    return getUiScale() * getFgFontScale();
  }

  function getPreviewLabelScale() {
    const root = document.querySelector(".fg_parent");
    if (!root) {
      return 1.3;
    }
    const scale = parseFloat(getComputedStyle(root).getPropertyValue("--fg-preview-label-scale"));
    return Number.isFinite(scale) && scale > 0 ? scale : 1.3;
  }

  function getPreviewLabelFontPx() {
    return 14 * getPreviewUiScale() * (getPreviewLabelScale() / 1.3);
  }

  function getTraceColor() {
    const value = getComputedStyle(document.documentElement).getPropertyValue("--ui-ch1").trim();
    return value || "#ffd700";
  }

  function formatNumber(value) {
    if (!Number.isFinite(value)) {
      return "0";
    }
    const abs = Math.abs(value);
    if (abs >= 100) {
      return value.toFixed(0);
    }
    if (abs >= 10) {
      return value.toFixed(1).replace(/\.0$/, "");
    }
    if (abs >= 1) {
      return value.toFixed(2).replace(/\.00$/, "").replace(/(\.\d)0$/, "$1");
    }
    return value.toFixed(3).replace(/\.?0+$/, "");
  }

  function parseFrequency(value) {
    if (value === undefined || value === null || value === "") {
      return NaN;
    }
    const text = String(value).trim().toLowerCase().replace(/\s+/g, "");
    const match = text.match(/-?\d+(\.\d+)?/);
    if (!match) {
      return NaN;
    }
    const numeric = parseFloat(match[0]);
    if (!Number.isFinite(numeric) || numeric <= 0) {
      return NaN;
    }
    if (text.includes("mhz")) {
      return numeric * 1e6;
    }
    if (text.includes("khz")) {
      return numeric * 1e3;
    }
    if (text.includes("hz")) {
      return numeric;
    }
    return numeric;
  }

  function formatFrequency(hz) {
    if (!Number.isFinite(hz) || hz <= 0) {
      return "0 Hz";
    }
    if (hz >= 1e6) {
      return `${formatNumber(hz / 1e6)} MHz`;
    }
    if (hz >= 1e3) {
      return `${formatNumber(hz / 1e3)} kHz`;
    }
    return `${formatNumber(hz)} Hz`;
  }

  function parsePeriod(value) {
    if (!value) {
      return NaN;
    }
    const text = String(value).trim().toLowerCase().replace(/\s+/g, "");
    const match = text.match(/-?\d+(\.\d+)?/);
    if (!match) {
      return NaN;
    }
    const num = parseFloat(match[0]);
    if (!Number.isFinite(num) || num <= 0) {
      return NaN;
    }
    if (text.includes("ms")) {
      return num * 1e-3;
    }
    if (text.includes("us")) {
      return num * 1e-6;
    }
    if (text.includes("ns")) {
      return num * 1e-9;
    }
    if (text.includes("s")) {
      return num;
    }
    return num;
  }

  function formatPeriod(seconds) {
    if (!Number.isFinite(seconds) || seconds <= 0) {
      return "0 s";
    }
    if (seconds >= 1) {
      return `${formatNumber(seconds)} s`;
    }
    if (seconds >= 1e-3) {
      return `${formatNumber(seconds * 1e3)} ms`;
    }
    if (seconds >= 1e-6) {
      return `${formatNumber(seconds * 1e6)} us`;
    }
    return `${formatNumber(seconds * 1e9)} ns`;
  }

  function isFrequencyInRange(hz) {
    return Number.isFinite(hz) && hz >= FG_MIN_HZ && hz <= FG_MAX_HZ;
  }

  function scopeFieldToNumber(kind, value) {
    if (value === undefined || value === null || value === "") {
      return NaN;
    }
    if (kind === "frequency") {
      return parseFrequency(value);
    }
    if (kind === "period") {
      return parsePeriod(value);
    }
    const n = parseFloat(value);
    return Number.isFinite(n) ? n : NaN;
  }

  function findCanonicalStepIndex(current, steps) {
    if (!Number.isFinite(current) || steps.length === 0) {
      return -1;
    }
    let bestIndex = 0;
    let bestDistance = Infinity;
    for (let i = 0; i < steps.length; i++) {
      const distance = Math.abs(steps[i].num - current);
      if (distance < bestDistance) {
        bestDistance = distance;
        bestIndex = i;
      }
    }
    return bestIndex;
  }

  function setupScopeField(input, onCommit) {
    if (!input) {
      return;
    }
    const kind = input.dataset.fieldKind || "";
    const steps = (input.dataset.stepValues || "")
      .split(",")
      .map((label) => label.trim())
      .filter(Boolean)
      .map((label) => ({ label, num: scopeFieldToNumber(kind, label) }))
      .filter((entry) => Number.isFinite(entry.num))
      .sort((a, b) => a.num - b.num);

    const clampMin = Number.isFinite(parseFloat(input.dataset.min)) ? parseFloat(input.dataset.min) : -Infinity;
    const clampMax = Number.isFinite(parseFloat(input.dataset.max)) ? parseFloat(input.dataset.max) : Infinity;

    function markValidity() {
      const num = scopeFieldToNumber(kind, input.value);
      let valid = Number.isFinite(num);
      if (kind === "frequency") {
        valid = isFrequencyInRange(num);
      } else if (kind === "period") {
        valid = Number.isFinite(num) && num > 0 && isFrequencyInRange(1 / num);
      }
      input.classList.toggle("invalid", !valid);
      return num;
    }

    function clampTyped() {
      const num = scopeFieldToNumber(kind, input.value);
      if (!Number.isFinite(num)) {
        return num;
      }
      let clamped = Math.min(clampMax, Math.max(clampMin, num));
      if (kind === "frequency") {
        clamped = Math.min(FG_MAX_HZ, Math.max(FG_MIN_HZ, clamped));
        input.value = formatFrequency(clamped);
      } else if (kind === "period") {
        const freq = 1 / clamped;
        if (isFrequencyInRange(freq)) {
          input.value = formatPeriod(clamped);
        }
      }
      return scopeFieldToNumber(kind, input.value);
    }

    function commit() {
      clampTyped();
      const num = markValidity();
      if (!Number.isFinite(num)) {
        return;
      }
      if (kind === "frequency" && !isFrequencyInRange(num)) {
        return;
      }
      if (kind === "period") {
        const freq = 1 / num;
        if (!isFrequencyInRange(freq)) {
          return;
        }
      }
      if (typeof onCommit === "function") {
        onCommit(num);
      }
    }

    function step(direction) {
      const current = scopeFieldToNumber(kind, input.value);
      if (steps.length === 0) {
        return;
      }
      let targetIndex;
      if (!Number.isFinite(current)) {
        targetIndex = direction > 0 ? 0 : steps.length - 1;
      } else {
        let currentIndex = steps.findIndex((entry) => Math.abs(entry.num - current) < 1e-9);
        if (currentIndex === -1) {
          currentIndex = findCanonicalStepIndex(current, steps);
        }
        if (direction > 0) {
          targetIndex = steps[currentIndex].num <= current + 1e-9
            ? Math.min(steps.length - 1, currentIndex + 1)
            : currentIndex;
        } else {
          targetIndex = steps[currentIndex].num >= current - 1e-9
            ? Math.max(0, currentIndex - 1)
            : currentIndex;
        }
      }
      input.value = steps[targetIndex].label;
      markValidity();
      commit();
    }

    input.addEventListener("wheel", function (event) {
      if (document.activeElement !== input) {
        return;
      }
      event.preventDefault();
      step(event.deltaY < 0 ? 1 : -1);
    }, { passive: false });

    input.addEventListener("change", commit);
    input.addEventListener("input", markValidity);
    input.addEventListener("keydown", function (event) {
      if (event.key === "Enter") {
        event.preventDefault();
        commit();
        input.blur();
      } else if (event.key === "ArrowUp") {
        event.preventDefault();
        step(1);
      } else if (event.key === "ArrowDown") {
        event.preventDefault();
        step(-1);
      }
    });

    markValidity();
  }

  function setStatus(text) {
    if (!statusEl) {
      return;
    }
    const parts = [text];
    if (lastError) {
      parts.push("Error: " + lastError);
    }
    parts.push("Channel " + CHANNEL);
    statusEl.textContent = parts.join(" · ");
  }

  function sendCommand(payload) {
    if (!ws || ws.readyState !== WebSocket.OPEN) {
      lastError = "Not connected";
      setStatus("Disconnected");
      return false;
    }
    try {
      ws.send(JSON.stringify(payload));
      lastError = "";
      return true;
    } catch (err) {
      lastError = err.message || String(err);
      setStatus("Send failed");
      return false;
    }
  }

  function connectWebSocket() {
    if (ws && (ws.readyState === WebSocket.OPEN || ws.readyState === WebSocket.CONNECTING)) {
      return;
    }
    setStatus("Connecting…");
    try {
      ws = new WebSocket(WS_URL);
    } catch (err) {
      lastError = err.message || String(err);
      scheduleReconnect();
      return;
    }

    ws.addEventListener("open", function () {
      reconnectDelayMs = 1000;
      lastError = "";
      setStatus("Connected");
      sendCommand({ cmd: "fg.getState", channel: CHANNEL });
    });

    ws.addEventListener("message", function (event) {
      if (typeof event.data !== "string") {
        return;
      }
      let msg;
      try {
        msg = JSON.parse(event.data);
      } catch (err) {
        return;
      }
      if (msg && msg.type === "fg.state") {
        if (typeof msg.channel === "number" && msg.channel !== CHANNEL) {
          return;
        }
        applyServerState(msg);
      }
    });

    ws.addEventListener("close", function () {
      setStatus("Disconnected");
      scheduleReconnect();
    });

    ws.addEventListener("error", function () {
      lastError = "WebSocket error";
      setStatus("Connection error");
    });
  }

  function scheduleReconnect() {
    if (reconnectTimer) {
      return;
    }
    reconnectTimer = setTimeout(function () {
      reconnectTimer = null;
      connectWebSocket();
    }, reconnectDelayMs);
    reconnectDelayMs = Math.min(reconnectDelayMs * 2, 15000);
  }

  function applyServerState(msg) {
    syncingFromServer = true;
    try {
      if (typeof msg.enabled === "boolean") {
        state.enabled = msg.enabled;
        updateRunButton();
      }
      if (typeof msg.waveType === "string" && msg.waveType) {
        state.waveType = msg.waveType;
        updateWaveButtons();
      }
      if (Number.isFinite(msg.frequency) && msg.frequency > 0) {
        state.frequency = msg.frequency;
        state.period = 1 / msg.frequency;
        if (freqInput) {
          freqInput.value = formatFrequency(state.frequency);
          freqInput.classList.remove("invalid");
        }
        if (periodInput) {
          periodInput.value = formatPeriod(state.period);
          periodInput.classList.remove("invalid");
        }
      } else if (Number.isFinite(msg.period) && msg.period > 0) {
        state.period = msg.period;
        state.frequency = 1 / msg.period;
        if (freqInput) {
          freqInput.value = formatFrequency(state.frequency);
          freqInput.classList.remove("invalid");
        }
        if (periodInput) {
          periodInput.value = formatPeriod(state.period);
          periodInput.classList.remove("invalid");
        }
      }
      updateOutputLabel();
      drawPreview();
    } finally {
      syncingFromServer = false;
    }
  }

  function updateRunButton() {
    if (!runButton) {
      return;
    }
    const running = state.enabled;
    runButton.textContent = running ? "Stop" : "Run";
    runButton.classList.toggle("scope_run_btn_run", running);
    runButton.classList.toggle("scope_run_btn_stop", !running);
    runButton.setAttribute("aria-pressed", running ? "true" : "false");
    if (runningBadge) {
      runningBadge.textContent = running ? "Running" : "Stop";
      runningBadge.classList.toggle("fg_state_running", running);
      runningBadge.classList.toggle("fg_state_stop", !running);
    }
    waveButtons.forEach(function (btn) {
      btn.classList.toggle("running", running);
    });
  }

  function updateWaveButtons() {
    waveButtons.forEach(function (btn) {
      const wave = btn.dataset.wave;
      const selected = wave === state.waveType;
      btn.classList.toggle("selected", selected);
      btn.setAttribute("aria-pressed", selected ? "true" : "false");
    });
  }

  function updateOutputLabel() {
    if (outputLabel) {
      outputLabel.textContent = "Output " + formatFrequency(state.frequency);
    }
  }

  function onFrequencyCommit(hz) {
    if (syncingFromServer || !isFrequencyInRange(hz)) {
      return;
    }
    state.frequency = hz;
    state.period = 1 / hz;
    syncingFromServer = true;
    if (periodInput) {
      periodInput.value = formatPeriod(state.period);
      periodInput.classList.remove("invalid");
    }
    syncingFromServer = false;
    updateOutputLabel();
    drawPreview();
    sendCommand({ cmd: "fg.setFrequency", channel: CHANNEL, frequency: hz });
  }

  function onPeriodCommit(seconds) {
    if (syncingFromServer) {
      return;
    }
    const hz = 1 / seconds;
    if (!isFrequencyInRange(hz)) {
      return;
    }
    state.period = seconds;
    state.frequency = hz;
    syncingFromServer = true;
    if (freqInput) {
      freqInput.value = formatFrequency(state.frequency);
      freqInput.classList.remove("invalid");
    }
    syncingFromServer = false;
    updateOutputLabel();
    drawPreview();
    sendCommand({ cmd: "fg.setPeriod", channel: CHANNEL, period: seconds });
  }

  function waveVoltageAt(t, frequency, waveType) {
    const f = frequency;
    const offset = PREVIEW_OFFSET_V;
    const amp = PREVIEW_AMP_V;

    if (waveType === "dc") {
      return offset;
    }

    const period = 1 / f;
    const tNorm = (t % period + period) % period;
    const frac = tNorm / period;

    if (waveType === "sine") {
      return offset + amp * Math.sin(2 * Math.PI * f * t);
    }
    if (waveType === "triangle") {
      if (frac < 0.5) {
        return offset - amp + (4 * amp * frac);
      }
      return offset + amp - (4 * amp * (frac - 0.5));
    }
    if (waveType === "square") {
      return frac < 0.5 ? offset + amp : offset - amp;
    }
    return offset;
  }

  function getPreviewWindowSec() {
    const f = state.frequency;
    if (!Number.isFinite(f) || f <= 0) {
      return 0.02;
    }
    return Math.max(2 / f, 0.02);
  }

  function chooseTimeUnit(spanSeconds) {
    if (spanSeconds >= 1) {
      return { unit: "s", scale: 1 };
    }
    if (spanSeconds >= 1e-3) {
      return { unit: "ms", scale: 1e-3 };
    }
    return { unit: "us", scale: 1e-6 };
  }

  function drawPreview() {
    if (!previewCanvas) {
      return;
    }
    const frame = previewCanvas.parentElement;
    const rect = frame ? frame.getBoundingClientRect() : previewCanvas.getBoundingClientRect();
    const dpr = window.devicePixelRatio || 1;
    const width = Math.max(1, Math.floor(rect.width));
    const height = Math.max(1, Math.floor(rect.height));

    if (previewCanvas.width !== Math.floor(width * dpr) || previewCanvas.height !== Math.floor(height * dpr)) {
      previewCanvas.width = Math.floor(width * dpr);
      previewCanvas.height = Math.floor(height * dpr);
      previewCanvas.style.width = width + "px";
      previewCanvas.style.height = height + "px";
    }

    const ctx = previewCanvas.getContext("2d");
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.fillStyle = "#000";
    ctx.fillRect(0, 0, width, height);

    const ui = getPreviewUiScale();
    const labelPx = getPreviewLabelFontPx();
    const padLeft = Math.max(44 * ui, labelPx * 3.4);
    const padRight = 40 * ui;
    const padTop = Math.max(52 * ui, labelPx * 3.8);
    const padBottom = Math.max(28 * ui, labelPx * 2.1);
    const plotW = width - padLeft - padRight;
    const plotH = height - padTop - padBottom;
    if (plotW <= 0 || plotH <= 0) {
      return;
    }

    const windowSec = getPreviewWindowSec();
    const timeInfo = chooseTimeUnit(windowSec);
    const yMin = PREVIEW_Y_MIN;
    const yMax = PREVIEW_Y_MAX;
    const ySpan = yMax - yMin;
    const traceColor = getTraceColor();

    function xForTime(t) {
      return padLeft + (t / windowSec) * plotW;
    }
    function yForVolts(v) {
      return padTop + (1 - (v - yMin) / ySpan) * plotH;
    }

    const isDark = document.documentElement.getAttribute("data-theme") === "dark";
    const gridColor = isDark ? "rgba(180,180,180,0.35)" : "rgba(120,120,120,0.45)";
    const labelColor = isDark ? "#aaa" : "#888";

    ctx.save();
    ctx.strokeStyle = gridColor;
    ctx.lineWidth = 1 * ui;
    ctx.setLineDash([2, 4]);

    for (let v = yMin; v <= yMax + 0.001; v += 0.5) {
      const y = yForVolts(v);
      ctx.beginPath();
      ctx.moveTo(padLeft, y);
      ctx.lineTo(padLeft + plotW, y);
      ctx.stroke();
    }

    const majorTimeStep = windowSec / 10;
    for (let i = 0; i <= 10; i++) {
      const t = i * majorTimeStep;
      const x = xForTime(t);
      ctx.beginPath();
      ctx.moveTo(x, padTop);
      ctx.lineTo(x, padTop + plotH);
      ctx.stroke();
    }
    ctx.setLineDash([]);
    ctx.restore();

    ctx.fillStyle = labelColor;
    ctx.font = getPreviewLabelFontPx() + "px monospace";
    ctx.textAlign = "right";
    ctx.textBaseline = "middle";
    for (let v = yMin; v <= yMax + 0.001; v += 1) {
      ctx.fillText(v + " V", padLeft - 6 * ui, yForVolts(v));
    }

    ctx.textAlign = "center";
    ctx.textBaseline = "top";
    for (let i = 0; i <= 10; i += 2) {
      const t = i * majorTimeStep;
      const displayT = t / timeInfo.scale;
      ctx.fillText(formatNumber(displayT) + " " + timeInfo.unit, xForTime(t), padTop + plotH + 6 * ui);
    }

    ctx.save();
    ctx.beginPath();
    ctx.rect(padLeft, padTop, plotW, plotH);
    ctx.clip();

    ctx.strokeStyle = traceColor;
    ctx.lineWidth = 2 * ui;
    ctx.beginPath();
    const samples = Math.max(200, Math.floor(plotW));
    for (let i = 0; i <= samples; i++) {
      const t = (i / samples) * windowSec;
      const v = waveVoltageAt(t, state.frequency, state.waveType);
      const x = xForTime(t);
      const y = yForVolts(v);
      if (i === 0) {
        ctx.moveTo(x, y);
      } else {
        ctx.lineTo(x, y);
      }
    }
    ctx.stroke();
    ctx.restore();

    ctx.strokeStyle = "#555";
    ctx.lineWidth = 1 * ui;
    ctx.strokeRect(padLeft, padTop, plotW, plotH);
  }

  if (runButton) {
    runButton.addEventListener("click", function () {
      if (state.enabled) {
        state.enabled = false;
        updateRunButton();
        sendCommand({ cmd: "fg.stop", channel: CHANNEL });
      } else {
        state.enabled = true;
        updateRunButton();
        sendCommand({ cmd: "fg.run", channel: CHANNEL });
      }
    });
  }

  waveButtons.forEach(function (btn) {
    btn.addEventListener("click", function () {
      const wave = btn.dataset.wave;
      if (!wave || wave === state.waveType) {
        return;
      }
      state.waveType = wave;
      updateWaveButtons();
      drawPreview();
      sendCommand({ cmd: "fg.setWaveType", channel: CHANNEL, waveType: wave });
    });
  });

  setupScopeField(freqInput, onFrequencyCommit);
  setupScopeField(periodInput, onPeriodCommit);

  if (previewCanvas && previewCanvas.parentElement && typeof ResizeObserver !== "undefined") {
    const ro = new ResizeObserver(function () {
      drawPreview();
    });
    ro.observe(previewCanvas.parentElement);
  } else {
    window.addEventListener("resize", drawPreview);
  }

  window.addEventListener("labsoft-ui-scale-change", drawPreview);
  window.LABSOFT_fgOnThemeChange = drawPreview;
  window.LABSOFT_fgOnUiScaleChange = drawPreview;

  updateRunButton();
  updateWaveButtons();
  updateOutputLabel();
  drawPreview();
  connectWebSocket();
})();
