// Per-instrument viewport scale for LABSoft websocket pages (independent per page).
(function () {
  "use strict";

  var cfg = window.LABSOFT_VIEWPORT_SCALE_CONFIG || {};
  var MIN_SCALE = typeof cfg.min === "number" ? cfg.min : 0.72;
  var MAX_SCALE = typeof cfg.max === "number" ? cfg.max : 1.35;
  var REF_WIDTH = typeof cfg.refWidth === "number" ? cfg.refWidth : 1920;
  var REF_HEIGHT = typeof cfg.refHeight === "number" ? cfg.refHeight : 1080;
  var BOOST = typeof cfg.boost === "number" ? cfg.boost : 1.1;
  var CSS_VAR = cfg.cssVar || "--page-ui-scale";
  var PAGE_CSS_VAR = cfg.pageCssVar || "--page-ui-scale";
  var STORAGE_KEY = cfg.storageKey || null;
  var INSTRUMENT_ID = cfg.id || "page";

  var manualScale = null;

  function clamp(value) {
    return Math.min(MAX_SCALE, Math.max(MIN_SCALE, value));
  }

  function readStoredScale() {
    if (!STORAGE_KEY) {
      return null;
    }
    try {
      var raw = window.localStorage.getItem(STORAGE_KEY);
      if (raw === null || raw === "") {
        return null;
      }
      var parsed = parseFloat(raw);
      return Number.isFinite(parsed) ? clamp(parsed) : null;
    } catch (e) {
      return null;
    }
  }

  function writeStoredScale(scale) {
    if (!STORAGE_KEY) {
      return;
    }
    try {
      if (scale === null) {
        window.localStorage.removeItem(STORAGE_KEY);
      } else {
        window.localStorage.setItem(STORAGE_KEY, String(scale));
      }
    } catch (e) { /* ignore */ }
  }

  function computeAutoScale() {
    var w = window.innerWidth || REF_WIDTH;
    var h = window.innerHeight || REF_HEIGHT;
    var raw = Math.min(w / REF_WIDTH, h / REF_HEIGHT) * BOOST;
    return clamp(raw);
  }

  function getEffectiveScale() {
    if (manualScale !== null) {
      return manualScale;
    }
    return computeAutoScale();
  }

  function applyScale() {
    var scale = getEffectiveScale();
    var root = document.documentElement;
    root.style.setProperty(CSS_VAR, String(scale));
    root.style.setProperty(PAGE_CSS_VAR, String(scale));
    window.dispatchEvent(
      new CustomEvent("labsoft-ui-scale-change", {
        detail: { scale: scale, id: INSTRUMENT_ID, manual: manualScale !== null },
      })
    );
    if (typeof window.LABSOFT_onUiScaleChange === "function") {
      window.LABSOFT_onUiScaleChange(scale);
    }
    if (typeof window.LABSOFT_fgOnUiScaleChange === "function") {
      window.LABSOFT_fgOnUiScaleChange(scale);
    }
  }

  function setManualScale(scale) {
    manualScale = clamp(scale);
    writeStoredScale(manualScale);
    applyScale();
  }

  function adjustManualScale(factor) {
    var base = manualScale !== null ? manualScale : computeAutoScale();
    setManualScale(base * factor);
  }

  function resetManualScale() {
    manualScale = null;
    writeStoredScale(null);
    applyScale();
  }

  manualScale = readStoredScale();

  window.LABSOFT_getUiScale = function () {
    var value = getComputedStyle(document.documentElement).getPropertyValue(CSS_VAR);
    var parsed = parseFloat(value);
    return Number.isFinite(parsed) ? parsed : BOOST;
  };

  window.LABSOFT_setUiScale = setManualScale;
  window.LABSOFT_resetUiScale = resetManualScale;

  window.addEventListener("resize", function () {
    if (manualScale === null) {
      applyScale();
    }
  });
  window.addEventListener("orientationchange", function () {
    if (manualScale === null) {
      applyScale();
    }
  });

  window.addEventListener("keydown", function (event) {
    if (!event.ctrlKey || event.altKey || event.metaKey) {
      return;
    }
    var key = event.key;
    if (key === "+" || key === "=") {
      event.preventDefault();
      adjustManualScale(1.08);
      return;
    }
    if (key === "-" || key === "_") {
      event.preventDefault();
      adjustManualScale(1 / 1.08);
      return;
    }
    if (key === "0") {
      event.preventDefault();
      resetManualScale();
    }
  });

  applyScale();
})();
