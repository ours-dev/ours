import { createHash } from "node:crypto";
import { globSync, readFileSync } from "node:fs";
import react from "@vitejs/plugin-react";
import { defineConfig, type Plugin } from "vite";

// What the page is built from. `../dist/SOURCES.json` holds the hash of each, and
// tools/ours/tests/test_monitor_page.py works them out again: `dist` is checked
// in, so that `./ours monitor` needs no Node, and must not fall behind.
const SOURCES = ["index.html", "package.json", "package-lock.json", "tsconfig.json",
  "vite.config.ts", "src/**/*"];

function sources(): Plugin {
  return {
    name: "sources",
    generateBundle() {
      const files = globSync(SOURCES, { withFileTypes: false })
        .filter((file) => /\.(html|json|tsx?|css)$/.test(file) && !file.endsWith(".test.ts"))
        .sort();
      const hashes = Object.fromEntries(files.map((file) =>
        [file, createHash("sha256").update(readFileSync(file)).digest("hex")]));
      this.emitFile({ type: "asset", fileName: "SOURCES.json",
        source: `${JSON.stringify(hashes, null, 2)}\n` });
    },
  };
}

// `npm run dev` shows the data of a monitor that runs already.
const monitor = process.env.OURS_MONITOR ?? "http://127.0.0.1:8771";

export default defineConfig({
  plugins: [react(), sources()],
  server: { proxy: { "/data": monitor, "/profile": monitor, "/run": monitor, "/tasks": monitor } },
  build: {
    outDir: "../dist",
    emptyOutDir: true,
    license: { fileName: "LICENSES.md" },
    chunkSizeWarningLimit: 1200,
    rolldownOptions: {
      output: {
        entryFileNames: "app.js",
        assetFileNames: "app.[ext]",
        codeSplitting: false,
      },
    },
  },
});
