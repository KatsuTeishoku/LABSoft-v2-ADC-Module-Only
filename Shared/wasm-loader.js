(function () {
  if (!("WebAssembly" in window)) {
    console.error("WebAssembly is not supported in this browser.");
    return;
  }

  const wasmUrl = window.LABSOFT_WASM_URL || "stream_webClient.wasm?v=5";
  const go = new Go();

  async function loadWasm() {
    try {
      if (WebAssembly.instantiateStreaming) {
        const result = await WebAssembly.instantiateStreaming(
          fetch(wasmUrl),
          go.importObject
        );
        await go.run(result.instance);
        return;
      }
    } catch (err) {
      console.warn("instantiateStreaming failed, falling back:", err);
    }

    try {
      const response = await fetch(wasmUrl);
      const bytes = await response.arrayBuffer();
      const result = await WebAssembly.instantiate(bytes, go.importObject);
      await go.run(result.instance);
    } catch (err) {
      console.error("WASM load failed:", err);
    }
  }

  loadWasm();
})();
