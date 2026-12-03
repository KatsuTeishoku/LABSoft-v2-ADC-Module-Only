// Shared Light / Dark Mode toggle for LABSoft UI pages (Oscilloscope, Function Generator, etc.).
(function () {
  const THEME_KEY = "LABSOFT_UI_THEME";

  function currentTheme() {
    return document.documentElement.getAttribute("data-theme") === "dark" ? "dark" : "light";
  }

  function notifyThemeChange(theme) {
    window.dispatchEvent(new CustomEvent("labsoft-theme-change", { detail: { theme: theme } }));
    if (typeof window.LABSOFT_onThemeChange === "function") {
      window.LABSOFT_onThemeChange(theme);
    }
    if (typeof window.LABSOFT_fgOnThemeChange === "function") {
      window.LABSOFT_fgOnThemeChange(theme);
    }
  }

  function applyTheme(theme, options) {
    const opts = options || {};
    if (theme === "dark") {
      document.documentElement.setAttribute("data-theme", "dark");
    } else {
      document.documentElement.removeAttribute("data-theme");
    }
    const toggle = document.getElementById("Theme_Toggle");
    if (toggle) {
      const next = theme === "dark" ? "light" : "dark";
      toggle.setAttribute("aria-label", "Switch to " + next + " mode");
      toggle.title = "Switch to " + next + " mode";
    }
    if (!opts.fromStorage) {
      try {
        window.localStorage.setItem(THEME_KEY, theme);
      } catch (e) {
        // Ignore storage failures in private browsing.
      }
    }
    if (!opts.silent) {
      notifyThemeChange(theme);
    }
  }

  function initThemeToggle() {
    let saved = null;
    try {
      saved = window.localStorage.getItem(THEME_KEY);
    } catch (e) {
      saved = null;
    }
    applyTheme(saved === "light" ? "light" : "dark", { silent: true });

    const toggle = document.getElementById("Theme_Toggle");
    if (toggle && !toggle.dataset.themeBound) {
      toggle.dataset.themeBound = "1";
      toggle.addEventListener("click", function () {
        applyTheme(currentTheme() === "dark" ? "light" : "dark");
      });
    }

    window.addEventListener("storage", function (event) {
      if (event.key !== THEME_KEY || !event.newValue) {
        return;
      }
      if (event.newValue === "light" || event.newValue === "dark") {
        applyTheme(event.newValue, { fromStorage: true });
      }
    });
  }

  window.LABSOFT_applyTheme = applyTheme;
  window.LABSOFT_currentTheme = currentTheme;

  if (document.readyState === "loading") {
    document.addEventListener("DOMContentLoaded", initThemeToggle);
  } else {
    initThemeToggle();
  }
})();
