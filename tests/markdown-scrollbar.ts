// The Markdown canvas uses the same Windows page scrollbar as a PDF.
import { mkdirSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { ControlClient, ControlCommand, withControlledSumatra } from "./control.ts";
import { IS_WIN } from "./host.ts";
import { EXE, pollUntil, runStandalone, USE_NG, writeAppdata } from "./util.ts";
import { findCanvas, waitForFrame } from "./win-automation.ts";
import { getScrollInfo, getWindowLong, GWL_STYLE, sendMessage } from "./winapi.ts";

const WM_VSCROLL = 0x115;
const WS_VSCROLL = 0x00200000;
const SB_PAGEDOWN = 3;
const SB_TOP = 6;
const SB_BOTTOM = 7;

async function documentY(client: ControlClient): Promise<number> {
  const [code, result] = await client.request(ControlCommand.TestMarkdownTocNavigate, [0, 0]);
  const match = /^OK scrollX=\d+ scrollY=(\d+)/.exec(String(result));
  return code === 0 && match ? Number(match[1]) : -1;
}

export async function testit(): Promise<void> {
  if (!IS_WIN || USE_NG) return;
  const dir = writeAppdata(
    "markdown-scrollbar",
    "UiLanguage = en\nUseTabs = true\nScrollbars = windows\nRestoreSession = false\nMarkdownUI [\n UseFixedPageUI = false\n]",
  );
  // Keep the documents in separate folders so each has its own Markdown TOC.
  mkdirSync(join(dir, "short"));
  mkdirSync(join(dir, "long"));
  const short = join(dir, "short", "short.md");
  const long = join(dir, "long", "long.md");
  writeFileSync(short, "# Short page\n");
  writeFileSync(long, ["# Long page", ...Array.from({ length: 180 }, (_, i) => `Paragraph ${i + 1}.`)].join("\n\n"));

  await withControlledSumatra(
    EXE,
    async (client, proc) => {
      const canvas = findCanvas(await waitForFrame(proc.pid));
      if (!canvas) throw new Error("No Markdown canvas");
      const hasBar = () => (getWindowLong(canvas, GWL_STYLE) & WS_VSCROLL) !== 0;
      const hasRange = () => {
        const { max, page } = getScrollInfo(canvas);
        return hasBar() && page > 0 && max > page;
      };
      await pollUntil(hasRange, Boolean, { error: "Long Markdown page has no native vertical scrollbar" });
      sendMessage(canvas, WM_VSCROLL, SB_PAGEDOWN, 0);
      const pageY = await pollUntil(
        () => documentY(client),
        (y) => y > 0,
        { error: "Page Down did not scroll the document" },
      );
      sendMessage(canvas, WM_VSCROLL, SB_BOTTOM, 0);
      await pollUntil(
        () => documentY(client),
        (y) => y > pageY,
        { error: "Bottom did not advance the document" },
      );
      await pollUntil(
        () => getScrollInfo(canvas),
        ({ max, page, pos }) => Math.abs(max - page + 1 - pos) <= 1,
        { error: "The native thumb did not reach the bottom" },
      );
      sendMessage(canvas, WM_VSCROLL, SB_TOP, 0);
      await pollUntil(
        () => documentY(client),
        (y) => y === 0 && getScrollInfo(canvas).pos === 0,
        {
          error: "Top did not reset both the document and the thumb",
        },
      );

      const { idx } = await client.selectTab();
      if (idx < 1) throw new Error("Expected the long document after the short tab");
      await client.selectTab(idx - 1);
      await pollUntil(
        () => documentY(client),
        (y) => y === 0 && !hasBar(),
        {
          error: "Short Markdown page retained the previous tab's scrollbar",
        },
      );
      await client.selectTab(idx);
      await pollUntil(hasRange, Boolean, { error: "The long tab did not recover its scrollbar" });
    },
    ["-appdata", dir, short, long],
    { env: { WEBVIEW2_USER_DATA_FOLDER: join(dir, "webview") } },
  );
}

if (import.meta.main) {
  await runStandalone(testit);
}
