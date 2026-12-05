// Opening a PDF must not open other history files just to decide which Home thumbnails to make.
import { mkdirSync, rmSync, writeFileSync } from "node:fs";
import { createServer } from "node:net";
import { join } from "node:path";
import { IS_WIN } from "./host.ts";
import { makeOnePagePdf, makePng, runStandalone, writeAppdata } from "./util.ts";
import { killAndWait, launchControlled } from "./win-automation.ts";

export async function testit(): Promise<void> {
  if (!IS_WIN) {
    console.log("SKIP startup-cached-history: uses a Windows named pipe");
    return;
  }
  // A named pipe records even an open for metadata. The thumbnail already
  // exists, so neither the UI nor the thumbnail worker needs its source.
  const path = "\\\\.\\pipe\\sumatra-cached-history-" + crypto.randomUUID() + ".pdf";
  const settings = [
    "CheckForUpdates = false",
    "RestoreSession = false",
    "ReuseInstance = false",
    "ShowStartPage = true",
    "FileStates [",
    "  [",
    "    FilePath = " + path,
    "    OpenCount = 1",
    "  ]",
    "]",
  ];
  const dir = writeAppdata("startup-cached-history-" + process.pid, settings.join("\n"));
  const cache = join(dir, "sumatrapdfcache");
  mkdirSync(cache);
  const hash = new Bun.CryptoHasher("md5").update(path).digest("hex");
  writeFileSync(join(cache, hash + ".png"), makePng(2, 2, [12, 56, 87]));
  const pdf = join(dir, "open.pdf");
  writeFileSync(pdf, makeOnePagePdf());

  let opens = 0;
  const server = createServer((socket) => {
    opens++;
    socket.destroy();
  });
  await new Promise<void>((resolve, reject) => server.once("error", reject).listen(path, resolve));
  try {
    // A normal startup runs thumbnail regeneration. -for-testing skips it.
    const { proc, client } = await launchControlled(["-appdata", dir, pdf], { saveSettings: true });
    try {
      const render = await client.waitForRenderIdle();
      if (!render.includes("ready=1")) {
        throw new Error("The startup PDF did not render: " + render);
      }
      if (opens > 0) {
        throw new Error("Startup opened a cached history file " + opens + " time(s)");
      }
    } finally {
      client.close();
      await killAndWait(proc);
    }
  } finally {
    server.close();
    rmSync(dir, { recursive: true, force: true });
  }
}

if (import.meta.main) {
  await runStandalone(testit);
}
