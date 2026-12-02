// Exercise the real parser and SourceToDoc without depending on a TeX installation.
import { mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { ControlCommand, withControlledSumatra } from "./control.ts";
import { assemblePdf, EXE, makeTopBottomPdf, runStandalone, tmpPath } from "./util.ts";

// Two slides share a heading. Only slide 2 contains the sentence with inline math.
function makeSlides(): string {
  const stream = (data: string) => `<< /Length ${data.length} >>\nstream\n${data}\nendstream`;
  const words = "这两张幻灯片共用标题另外正文含有内联公式";
  const map = [...words].map((ch, i) => `<${(65 + i).toString(16)}> <${ch.charCodeAt(0).toString(16)}>`).join("\n");
  const page = (id: number) =>
    `<< /Type /Page /Parent 2 0 R /MediaBox [0 0 400 400] /Resources << /Font << /F 5 0 R >> >> /Contents ${id} 0 R >>`;
  const heading = "BT /F 14 Tf 20 350 Td (ABCDEFGHIJ) Tj ET";
  return assemblePdf([
    "<< /Type /Catalog /Pages 2 0 R >>",
    "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>",
    page(7),
    page(8),
    "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /ToUnicode 6 0 R >>",
    stream(
      `begincmap\n1 begincodespacerange\n<00> <ff>\nendcodespacerange\n${words.length} beginbfchar\n${map}\nendbfchar\nendcmap`,
    ),
    stream(heading),
    stream(heading + " BT /F 14 Tf 20 200 Td (KLMNOPQRST) Tj ET"),
  ]);
}

function textBox(y: number, left: number, middle: number, right: number, tag = 1): string {
  return [
    `(${tag},${right}:200,${y}:2000,80,20`,
    `x${tag},${left}:250,${y}`,
    `x${tag},${middle}:1200,${y}`,
    `x${tag},${right}:2200,${y}`,
    ")",
  ].join("\n");
}

function sheet(page: number, boxes: string[], shipoutLine = 1): string {
  return [`{${page}`, `[1,${shipoutLine}:0,5000:4000,5000,0`, ...boxes, "]", `}${page}`].join("\n");
}

export async function testit(): Promise<void> {
  const dir = mkdtempSync(tmpPath("synctex-page-break-"));
  try {
    const pdf = join(dir, "doc.pdf");
    const src = join(dir, "doc.tex");
    const child = join(dir, "child.tex");
    const body = [...Array<string>(148).fill("%"), "Body text.", "\\end{remark}"];
    writeFileSync(child, ["\\begin{remark}", ...body].join("\n"));
    writeFileSync(pdf, makeTopBottomPdf(2));
    const sheets = [
      sheet(
        1,
        [
          textBox(1000, 3, 3, 5),
          textBox(1500, 8, 8, 8),
          textBox(2000, 12, 12, 12),
          textBox(3000, 22, 22, 22),
          textBox(3800, 30, 30, 30),
          textBox(4200, 31, 31, 31),
          textBox(4800, 60, 60, 60),
        ],
        60,
      ),
      sheet(2, [
        textBox(600, 5, 5, 5),
        textBox(1000, 7, 7, 7),
        textBox(1500, 8, 8, 8),
        textBox(2000, 9, 9, 9),
        textBox(2500, 12, 12, 12),
        textBox(2800, 20, 20, 20),
        textBox(3000, 22, 22, 22),
        textBox(3200, 24, 24, 24),
        textBox(3600, 29, 29, 29),
        textBox(3800, 30, 30, 30),
        textBox(4200, 31, 31, 31),
        textBox(4500, 32, 32, 32),
        textBox(4600, 60, 60, 60),
        textBox(4700, 150, 150, 150, 2),
      ]),
    ];
    writeFileSync(
      join(dir, "doc.synctex"),
      [
        "SyncTeX Version:1",
        `Input:1:${src}`,
        `Input:2:${child}`,
        "Output:pdf",
        "Magnification:1000",
        "Unit:8192",
        "X Offset:0",
        "Y Offset:0",
        "Content:",
        ...sheets,
        "Postamble:",
        "Count:76",
        "Post scriptum:",
        "",
      ].join("\n"),
    );

    // Line 5 only matches the edge of the page-1 box. Line 8 also matches a
    // running header, but lines 7 and 9 agree. Line 12 is genuinely ambiguous.
    await withControlledSumatra(
      EXE,
      async (client) => {
        for (const [line, expected] of [
          [60, 2], // Page 1 was shipped out while TeX was reading line 60.
          [5, 2],
          [8, 2],
          [12, 1],
          [3, 1],
          [22, 2], // Unmapped lines 21 and 23 separate the two page-2 neighbours.
          [21, 2], // The parser substitutes line 22, which also appears on page 1.
          [30, 1], // Line 31 is ambiguous: do not look past it to line 32.
        ]) {
          const [, result] = await client.request(ControlCommand.TestSynctex, [pdf, src, line]);
          if (!new RegExp(`ret=0 page=${expected} nrects=[1-9]`).test(String(result))) {
            throw new Error(`line ${line}: expected page ${expected}, got ${result}`);
          }
        }

        // The opening line is outside the parser's nearby-line search range.
        for (const line of [1, 150, 151]) {
          const [, raw] = await client.request(ControlCommand.TestSynctex, [pdf, child, line]);
          if (!String(raw).includes("ret=0 page=2")) throw new Error(`unmapped boundary at ${line}: ${raw}`);
        }

        const lines = Array<string>(32).fill("");
        lines[2] = "\\begin{remark}[Note] % paragraph break";
        lines[3] = "  \\label{note}";
        lines[4] = "\\par";
        lines[5] = "% a comment";
        lines[6] = "First paragraph.";
        lines[7] = "Last paragraph.";
        lines[8] = "\\par % end the paragraph";
        lines[9] = "\\end{remark}";
        lines[10] = "\\title{page 2 bottom}";
        lines[11] = "\\begin{empty}";
        lines[12] = "\\end{empty}";
        lines[13] = "\\begin{outer}";
        lines[14] = "\\begin{empty}";
        lines[15] = "\\end{empty}";
        lines[16] = "\\begin{inner}";
        lines[19] = "Nested body.";
        lines[20] = "\\end{inner}";
        lines[21] = "\\end{outer}";
        lines[24] = "\\begin{remark} Inline content.";
        lines[25] = "\\end{remark}";
        lines[26] = "\\begin{verbatim}";
        lines[27] = "\\par";
        lines[28] = "\\end{verbatim}";
        writeFileSync(src, lines.join("\r\n"));
        const target = async (line: number) => {
          const [, result] = await client.request(ControlCommand.TestSynctex, [pdf, src, line, 1]);
          return String(result).replace(/ src=.*? line=\d+/, "");
        };
        for (const [from, to] of [
          [3, 7],
          [9, 8],
          [10, 8],
          [14, 20],
          [22, 20],
          [26, 25],
          [27, 28],
          [29, 28],
        ]) {
          if ((await target(from)) !== (await target(to))) throw new Error(`line ${from} should use body line ${to}`);
        }
        if (!(await target(11)).includes("page=2")) throw new Error("title should match printed text");
        if (!(await target(12)).includes("page=1"))
          throw new Error("empty environment should keep its original target");
        const slides = join(dir, "slides.pdf");
        writeFileSync(slides, makeSlides(), "latin1");
        const slidesSrc = join(dir, "slides.tex");
        writeFileSync(
          slidesSrc,
          [
            "这两张幻灯片共用标题",
            "\\begin{proof}",
            "另外正文含有$x$内联公式",
            "\\end{proof}",
            "\\ifshow",
            "另外正文含有$y$内联公式",
            "\\fi",
            "\\begin{lemma}[这两张幻灯片共用标题]",
            "另外正文含有$x$内联公式",
            "\\end{lemma}",
          ].join("\n"),
        );
        writeFileSync(
          join(dir, "slides.synctex"),
          [
            "SyncTeX Version:1",
            `Input:1:${slidesSrc}`,
            "Output:pdf",
            "Magnification:1000",
            "Unit:8192",
            "X Offset:0",
            "Y Offset:0",
            "Content:",
            sheet(1, [textBox(1000, 1, 1, 1), textBox(1500, 3, 3, 3), textBox(2000, 6, 6, 6), textBox(2500, 9, 9, 9)]),
            sheet(2, [textBox(600, 12, 12, 12)]),
            "Postamble:",
            "Count:16",
            "Post scriptum:",
            "",
          ].join("\n"),
        );
        for (const [line, expected] of [
          [1, 1],
          [2, 2],
          [3, 2],
          [4, 2],
          [6, 1],
          [8, 1],
          [9, 2],
        ]) {
          const [, result] = await client.request(ControlCommand.TestSynctex, [slides, slidesSrc, line, 1]);
          const y = Number(/rect_y=(-?\d+)/.exec(String(result))?.[1]);
          if (!String(result).includes(`page=${expected} `) || (expected === 2 && !(y >= 180 && y <= 205)))
            throw new Error(`slide line ${line} should land on page ${expected}: ${result}`);
        }
      },
      ["-lang", "en", "-appdata", dir, pdf],
    );
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
}

if (import.meta.main) await runStandalone(testit);
