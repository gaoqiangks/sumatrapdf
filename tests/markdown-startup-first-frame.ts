// A freshly started Markdown window stays hidden until its first page can
// paint. Hold an image request open to make the initial navigation observable.
import { writeFileSync } from "node:fs";
import { join } from "node:path";
import { withControlledSumatra } from "./control.ts";
import { IS_WIN } from "./host.ts";
import { EXE, pollUntil, runStandalone, SLOW_BUILD_FACTOR, USE_NG, writeAppdata } from "./util.ts";
import { FRAME_CLASS } from "./win-automation.ts";
import { findTopWindow, getWindowCloaking, isWindowVisible } from "./winapi.ts";

export async function testit(): Promise<void> {
  if (!IS_WIN || USE_NG) {
    console.log("SKIP markdown-startup-first-frame: Win32 WebView2 only");
    return;
  }

  const dir = writeAppdata(
    "markdown-startup-first-frame",
    "UiLanguage = en\nUseTabs = true\nWindowState = 2\nReuseInstance = false\nCheckForUpdates = false",
  );
  const imageGate = Promise.withResolvers<void>();
  let requested = false;
  const server = Bun.serve({
    hostname: "127.0.0.1",
    port: 0,
    async fetch() {
      requested = true;
      await imageGate.promise;
      const svg =
        '<svg xmlns="http://www.w3.org/2000/svg" width="20" height="20"><circle cx="10" cy="10" r="8"/></svg>';
      return new Response(svg, { headers: { "Content-Type": "image/svg+xml" } });
    },
  });

  const first = join(dir, "first.md");
  const selected = join(dir, "selected.md");
  writeFileSync(first, "# First tab\n\nAn ordinary document.");
  writeFileSync(
    selected,
    "# Selected tab\n\nThe fraction $\\frac{1}{2}$ is typeset by KaTeX.\n\n" +
      '<img alt="Delayed image" src="http://127.0.0.1:' +
      server.port +
      '/image.svg">',
  );

  try {
    await withControlledSumatra(
      EXE,
      async (_client, proc) => {
        const frame = await pollUntil(() => (requested ? findTopWindow(proc.pid, FRAME_CLASS) : 0), Boolean, {
          timeoutMs: 8000 * SLOW_BUILD_FACTOR,
          error: "The selected Markdown tab did not request the image",
        });
        const presented = () => isWindowVisible(frame) && getWindowCloaking(frame) === 0;
        if (presented()) throw new Error("Markdown window appeared while the selected tab was still loading");

        imageGate.resolve();
        await pollUntil(presented, Boolean, {
          timeoutMs: 5000 * SLOW_BUILD_FACTOR,
          error: "Markdown window did not appear after the selected tab could paint",
        });
      },
      ["-appdata", dir, first, selected],
      { defaultWindowPos: true, env: { WEBVIEW2_USER_DATA_FOLDER: join(dir, "webview") } },
    );
  } finally {
    imageGate.resolve();
    server.stop(true);
  }
}

if (import.meta.main) {
  await runStandalone(testit);
}
