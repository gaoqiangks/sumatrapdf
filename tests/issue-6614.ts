// #6614: TeX math in Markdown ($...$, $$...$$, ```math, and LaTeX's own
// delimiters) is typeset with KaTeX.
// The page's resource requests show katex.min.js, katex.css and math-run.js
// loaded, which also means the CSP allowed them. A page without math loads
// none of them. The markdown parsing is covered by MarkdownToc_UnitTestMath.
import { mkdirSync, rmSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { ControlClient, ControlCommand, withControlledSumatra } from "./control";
import { IS_MAC } from "./host";
import { EXE, runStandalone, SLOW_BUILD_FACTOR, tmpPath, USE_NG } from "./util";
import { sleep } from "./winapi";

const MD = `# Math

Inline $\\int_0^\\infty x \\, dx$ and a price of $5.

$$\\left( \\sum_{k=1}^n a_k b_k \\right)^2 \\leq \\left( \\sum_{k=1}^n a_k^2 \\right) \\left( \\sum_{k=1}^n b_k^2 \\right)$$

\`\`\`math
V_{sphere} = \\frac{4}{3}\\pi r^3
\`\`\`
`;

const LATEX_MD =
  "# LaTeX delimiters\n\nMath in text \\(f(x)=x^2\\).\n\n\\[\n\\begin{aligned}\n x &= 1 \\\\\n y &= 2\n\\end{aligned}\n\\]";
const EQUATION_MD = "# Equation environment\n\n\\begin{equation*}\n u = \\frac{1}{2}\n\\end{equation*}";
const ALIGN_MD = `# LaTeX math

Inline \\(f(x) = \\frac{1}{2}\\) here.

\\begin{align}
a &= b \\\\
c &= d
\\end{align}
`;
const NO_MATH_MD =
  "# No math\n\nCosts $5 and $10. An escaped \\$x\\$ and \\\\(x\\\\).\n\n`\\(x\\) $y$`.\n\n```tex\n\\(x\\)\n\\begin{equation}\nx\n\\end{equation}\n```";

const MATH_URLS = ["katex.min.js", "katex.css", "math-run.js"];

async function served(client: ControlClient): Promise<string> {
  return String((await client.request(ControlCommand.TestMarkdownServed, []))[1] ?? "");
}

async function waitServed(client: ControlClient, names: string[]): Promise<string> {
  const deadline = Date.now() + 15_000 * SLOW_BUILD_FACTOR;
  for (;;) {
    const s = await served(client);
    if (names.every((n) => s.includes(n))) {
      return s;
    }
    if (Date.now() > deadline) {
      throw new Error(`issue-6614: page did not load ${names.join(", ")}; served:\n${s}`);
    }
    await sleep(100);
  }
}

export async function testit(): Promise<void> {
  if (IS_MAC || USE_NG) {
    console.log("SKIP issue-6614: orig WebView2 markdown view only");
    return;
  }
  const dir = tmpPath("issue-6614");
  rmSync(dir, { recursive: true, force: true });
  mkdirSync(dir, { recursive: true });
  for (const [name, markdown] of [
    ["math.md", MD],
    ["latex.md", LATEX_MD],
    ["equation.markdown", EQUATION_MD],
    ["latex-math.md", ALIGN_MD],
  ] as const) {
    const path = join(dir, name);
    writeFileSync(path, markdown);
    await withControlledSumatra(EXE, (client) => waitServed(client, MATH_URLS), [path]);
  }

  const noMathPath = join(dir, "no-math.md");
  writeFileSync(noMathPath, NO_MATH_MD);

  await withControlledSumatra(
    EXE,
    async (client) => {
      const s = await waitServed(client, ["no-math"]);
      // give a page that wrongly asked for KaTeX time to request it
      await sleep(1000);
      const after = await served(client);
      const loaded = MATH_URLS.filter((n) => after.includes(n));
      if (loaded.length > 0) {
        throw new Error(`issue-6614: page without math loaded ${loaded.join(", ")}; served:\n${s}`);
      }
    },
    [noMathPath],
  );
  console.log("issue-6614: OK");
}

if (import.meta.main) {
  await runStandalone(testit);
}
