import { rmSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { ControlClient } from "./control.ts";
import { IS_WIN } from "./host.ts";
import { EXE, makeOnePagePdf, runStandalone, SLOW_BUILD_FACTOR, USE_NG, writeAppdata } from "./util.ts";
import { FRAME_CLASS, killAndWait } from "./win-automation.ts";
import {
  captureWindowDCRegionPixels,
  findChildWindow,
  findTopWindow,
  getWindowCloaking,
  getWindowRect,
  isWindowVisible,
} from "./winapi.ts";

function sample(frame: number, className: string) {
  const hwnd = findChildWindow(frame, className);
  if (!hwnd || !isWindowVisible(hwnd)) {
    return { w: 0, h: 0, ink: 0 };
  }
  const rect = getWindowRect(hwnd);
  const w = rect.right - rect.left,
    h = rect.bottom - rect.top;
  const dx = Math.min(320, w),
    dy = Math.min(80, h);
  const pixels = captureWindowDCRegionPixels(hwnd, 0, 0, dx, dy);
  let ink = 0;
  if (pixels) {
    // Contrast inside the row picks out glyphs and icons even in dark themes.
    // Ignore the control borders, which are visible even when the row is blank.
    for (let y = 4; y < dy - 4; y += 2) {
      for (let x = 3; x < dx - 3; x += 2) {
        const i = 4 * (y * dx + x);
        if (Math.abs(pixels[i]! - pixels[i + 8]!) > 40) ink++;
      }
    }
  }
  return { w, h, ink };
}

export async function testit(): Promise<void> {
  if (!IS_WIN || USE_NG) {
    console.log("SKIP startup-window-chrome: native Win32 window composition");
    return;
  }
  const dir = writeAppdata(
    "startup-window-chrome-" + process.pid,
    [
      "UiLanguage = en",
      "Theme = Light",
      "ShowToolbar = true",
      "Toolbar = show",
      "UseTabs = true",
      "WindowState = 2",
      "WindowPos = 20 30 640 480",
      "CheckForUpdates = false",
    ].join("\n"),
  );
  const pdf = join(dir, "startup.pdf");
  writeFileSync(pdf, makeOnePagePdf());
  const pipe = "startup-window-chrome-" + crypto.randomUUID();
  const proc = Bun.spawn([EXE, "-for-testing", "-appdata", dir, "-dbg-control", pipe, pdf], {
    stdout: "ignore",
    stderr: "ignore",
  });
  const classes = ["SUMATRA_VIRT_TOOLBAR", "SumatraTabsCtrlClass"];
  let client: ControlClient | undefined;
  try {
    const deadline = Date.now() + 15000 * SLOW_BUILD_FACTOR;
    let frame = 0;
    for (;;) {
      if (!frame) frame = findTopWindow(proc.pid, FRAME_CLASS);
      if (frame && isWindowVisible(frame)) {
        const cloak = getWindowCloaking(frame);
        if (cloak === null) {
          console.log("SKIP startup-window-chrome: compositor cloaking state unavailable");
          return;
        }
        if (cloak === 0) break;
      }
      if (Date.now() >= deadline) throw new Error("The startup window was never presented");
      await Bun.sleep(2);
    }
    // Read the backing pixels. PrintWindow or a synchronous message here would
    // let the app paint before we observe the first on-screen frame.
    const first = classes.map((name) => sample(frame, name));
    client = await ControlClient.connect(pipe);
    await client.waitForRenderIdle();
    const settled = classes.map((name) => sample(frame, name));
    for (let i = 0; i < classes.length; i++) {
      const a = first[i]!,
        b = settled[i]!;
      if (!b.ink || a.w !== b.w || a.h !== b.h || a.ink < b.ink / 2) {
        throw new Error(classes[i] + " first=" + JSON.stringify(a) + " settled=" + JSON.stringify(b));
      }
    }
  } finally {
    client?.close();
    await killAndWait(proc);
    rmSync(dir, { recursive: true, force: true });
  }
}

if (import.meta.main) {
  await runStandalone(testit);
}
