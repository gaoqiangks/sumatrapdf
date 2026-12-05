import { rmSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { ControlClient } from "./control.ts";
import { IS_WIN } from "./host.ts";
import { assemblePdf, EXE, runStandalone, SLOW_BUILD_FACTOR, USE_NG, writeAppdata } from "./util.ts";
import { findCanvas, FRAME_CLASS, killAndWait } from "./win-automation.ts";
import {
  captureWindowDCRegionPixels,
  clientToScreen,
  findChildWindow,
  findTopWindow,
  getWindowCloaking,
  getWindowRect,
  getWorkArea,
  isWindowVisible,
  windowAnimationsEnabled,
} from "./winapi.ts";

function hasBluePage(canvas: number) {
  if (!canvas || !isWindowVisible(canvas)) return false;
  const r = getWindowRect(canvas);
  const x = Math.floor((r.right - r.left) / 2),
    y = Math.floor((r.bottom - r.top) / 2);
  const p = captureWindowDCRegionPixels(canvas, x, y, 1, 1);
  return p && p[0]! > 160 && p[2]! < 80;
}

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
      "ShowThumbnailsIfNoToc = false",
      "DefaultZoom = fit width",
      "UseTabs = true",
      "WindowState = 2",
      "WindowPos = 20 30 640 480",
      "CheckForUpdates = false",
    ].join("\n"),
  );
  const pdf = join(dir, "startup.pdf");
  const paint = "0 0.5 1 rg 0 0 600 600 re f";
  writeFileSync(
    pdf,
    assemblePdf([
      "<< /Type /Catalog /Pages 2 0 R >>",
      "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
      "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 600] /Resources << >> /Contents 4 0 R >>",
      `<< /Length ${paint.length} >>\nstream\n${paint}\nendstream`,
    ]),
  );
  const pipe = "startup-window-chrome-" + crypto.randomUUID();
  const proc = Bun.spawn([EXE, "-for-testing", "-appdata", dir, "-dbg-control", pipe, pdf], {
    stdout: "ignore",
    stderr: "ignore",
  });
  const classes = ["SUMATRA_VIRT_TOOLBAR", "SumatraTabsCtrlClass"];
  let client: ControlClient | undefined;
  try {
    const deadline = Date.now() + 15000 * SLOW_BUILD_FACTOR;
    const animate = windowAnimationsEnabled();
    let frame = 0;
    for (;;) {
      if (!frame) frame = findTopWindow(proc.pid, FRAME_CLASS);
      if (frame && isWindowVisible(frame)) {
        const cloak = getWindowCloaking(frame);
        if (cloak === null) {
          console.log("SKIP startup-window-chrome: compositor cloaking state unavailable");
          return;
        }
        if (animate && cloak & 1) throw new Error("The first show was cloaked, bypassing the native opening animation");
        if (cloak === 0) break;
      }
      if (Date.now() >= deadline) throw new Error("The startup window was never presented");
      await Bun.sleep(2);
    }
    const bounds = classes.map((name) => getWindowRect(findChildWindow(frame, name)));
    // DWM animates a standard caption if the custom client starts below the
    // outer frame. The tabs themselves belong at the top of the work area.
    const outerTop = getWindowRect(frame).top;
    const clientTop = clientToScreen(frame, 0, 0).y;
    const tabsTop = bounds[1]!.top;
    const workTop = getWorkArea().top;
    if (clientTop !== outerTop || tabsTop !== workTop) {
      throw new Error(
        `Maximized startup top: frame=${outerTop}, client=${clientTop}, tabs=${tabsTop}, work area=${workTop}`,
      );
    }
    // WS_VISIBLE precedes the native transition. Sample ink as soon as the
    // document appears, without making the application paint via PrintWindow.
    const canvas = findCanvas(frame);
    while (!hasBluePage(canvas)) {
      if (Date.now() >= deadline) throw new Error("The colored startup page was never painted");
      await Bun.sleep(2);
    }
    const first = classes.map((name) => sample(frame, name));
    client = await ControlClient.connect(pipe);
    await client.waitForRenderIdle();
    const settled = classes.map((name) => sample(frame, name));
    for (let i = 0; i < classes.length; i++) {
      const a = first[i]!,
        b = settled[i]!;
      const rect = bounds[i]!;
      if (
        !b.ink ||
        rect.right - rect.left !== b.w ||
        rect.bottom - rect.top !== b.h ||
        a.w !== b.w ||
        a.h !== b.h ||
        a.ink < b.ink / 2
      ) {
        throw new Error(
          classes[i] +
            " first bounds=" +
            JSON.stringify(rect) +
            " first page=" +
            JSON.stringify(a) +
            " settled=" +
            JSON.stringify(b),
        );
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
