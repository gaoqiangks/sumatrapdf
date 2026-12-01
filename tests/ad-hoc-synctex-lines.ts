// bun tests/ad-hoc-synctex-lines.ts <exe> <tex> <pdf> <expected.json> <report.json>
// Expected regions come from the rendered PDF, independently of SyncTeX.
// The manifest pins both files by SHA-256 and supplies one entry per source line:
// a reason string for lines without a target, or [[page,left,top,right,bottom], ...]
// in PDF points from the top left. Multiple regions may span floats or page breaks.
import { createHash } from "node:crypto";
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";
import { ControlCommand, withControlledSumatra } from "./control.ts";

type Region = [number, number, number, number, number];
type Box = [number, number, number, number];
type Expected = string | Region[];
type Result = { ret: number; page: number; boxes: Box[] };

function isRegion(r: unknown): r is Region {
  return (
    Array.isArray(r) &&
    r.length === 5 &&
    r.every(Number.isFinite) &&
    Number.isInteger(r[0]) &&
    r[0] > 0 &&
    r[1] < r[3] &&
    r[2] < r[4]
  );
}

function parseResult(raw: string): Result {
  const match = /^ret=(-?\d+) page=(\d+) nrects=(\d+) /.exec(raw);
  if (!match) throw new Error(raw);
  const boxes = Array.from(raw.matchAll(/ box=(-?\d+),(-?\d+),(-?\d+),(-?\d+)/g), (m) => m.slice(1).map(Number) as Box);
  if (boxes.length !== Number(match[3]))
    throw new Error("Incomplete rectangles. Build the viewer with TestSynctex rectangle output.");
  return { ret: Number(match[1]), page: Number(match[2]), boxes };
}

// Test the vertical band as well as the page. A tall rectangle that contains
// the target still counts as extra highlighting if it extends far beyond it.
function classify({ ret, page, boxes }: Result, expected: Expected) {
  if (typeof expected === "string") return "no-target";
  if (ret !== 0 || !boxes.length) return "no-result";
  const regions = expected.filter(([p]) => p === page);
  if (!regions.length) return "wrong-page";
  const visible = boxes.filter(([, , w, h]) => w > 0 && h > 0);
  const overlapsX = (x: number, w: number, left: number, right: number) => x < right && x + w > left;
  const hits = visible.some(([x, y, w, h]) =>
    regions.some(
      ([, left, top, right, bottom]) =>
        overlapsX(x, w, left, right) && ((y + h / 2 >= top && y + h / 2 <= bottom) || (y <= top && y + h >= bottom)),
    ),
  );
  if (!hits) return "wrong-position";
  // A small overshoot is normal for glyph ascenders, descenders and rounding.
  const tolerance = 8;
  if (
    visible.some(
      ([x, y, w, h]) =>
        !regions.some(
          ([, left, top, right, bottom]) =>
            overlapsX(x, w, left, right) && y >= top - tolerance && y + h <= bottom + tolerance,
        ),
    )
  )
    return "extra-highlight";
  return "hit";
}

async function main() {
  if (process.argv.length !== 7) throw new Error("Expected <exe> <tex> <pdf> <expected.json> <report.json>");
  const [exe, tex, pdf, expectedFile, output] = process.argv.slice(2).map((p) => resolve(p));
  if ([exe, tex, pdf, expectedFile].some((input) => input.toLowerCase() === output.toLowerCase())) {
    throw new Error("Use a separate output file");
  }
  const manifest = JSON.parse(readFileSync(expectedFile, "utf8"));
  const hash = (file: string) => createHash("sha256").update(readFileSync(file)).digest("hex");
  const sourceSha256 = hash(tex),
    pdfSha256 = hash(pdf);
  if (sourceSha256 !== manifest.sourceSha256 || pdfSha256 !== manifest.pdfSha256)
    throw new Error("Source or PDF has changed");
  const source = readFileSync(tex, "utf8").replace(/\r\n?/g, "\n");
  const lines = source.length ? source.split("\n") : [];
  if (source.endsWith("\n")) lines.pop();
  const expected: Expected[] = manifest.lines;
  if (
    !Array.isArray(expected) ||
    expected.length !== lines.length ||
    !expected.every(
      (e) => (typeof e === "string" && e.length > 0) || (Array.isArray(e) && e.length > 0 && e.every(isRegion)),
    )
  ) {
    throw new Error("Require a region or exclusion reason for every line");
  }
  const settings = mkdtempSync(join(tmpdir(), "sumatra-synctex-lines-"));
  const rows: (Result & { line: number; status: ReturnType<typeof classify>; expected: Expected })[] = [];
  try {
    await withControlledSumatra(
      exe,
      async (client) => {
        for (const [i, target] of expected.entries()) {
          const line = i + 1;
          const [, raw] = await client.request(ControlCommand.TestSynctex, [pdf, tex, line, 1]);
          const result = parseResult(String(raw));
          rows.push({ line, status: classify(result, target), expected: target, ...result });
        }
      },
      ["-lang", "en", "-appdata", settings, pdf],
    );
  } finally {
    rmSync(settings, { recursive: true, force: true });
  }
  if (sourceSha256 !== hash(tex) || pdfSha256 !== hash(pdf)) throw new Error("Inputs changed during the sweep");
  const counts: Record<string, number> = {};
  for (const row of rows) counts[row.status] = (counts[row.status] ?? 0) + 1;
  writeFileSync(output, JSON.stringify({ sourceSha256, pdfSha256, exeSha256: hash(exe), counts, rows }) + "\n");
  console.log(counts);
  if (rows.some((r) => r.status !== "hit" && r.status !== "no-target")) process.exitCode = 1;
}

if (import.meta.main) await main();
