// Vendor the browser build of KaTeX and its WOFF2 fonts for offline Markdown.
import { mkdtempSync, rmdirSync, unlinkSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";

const version = "0.19.1";
const integrity = "jG8uKntjSEcm2EpQOh0XturpPuuC9r3Sq5HLHdsFdWZT27E672SF19QEi+of0/YeOy15lDgRhKvr5614uRrEfA==";
const filename = "katex-" + version + ".tgz";
const response = await fetch("https://registry.npmjs.org/katex/-/" + filename);
if (!response.ok) throw new Error("Downloading KaTeX failed with HTTP " + response.status);
const data = new Uint8Array(await response.arrayBuffer());
if (new Bun.CryptoHasher("sha512").update(data).digest("base64") !== integrity) {
  throw new Error("Unexpected checksum for " + filename);
}

const dir = mkdtempSync(join(tmpdir(), "sumatra-katex-"));
const archive = join(dir, filename);
function extract(path: string): Buffer {
  const result = Bun.spawnSync(["tar", "-xOf", archive, "package/" + path], { stderr: "inherit" });
  if (result.exitCode !== 0) throw new Error("Extracting KaTeX " + path + " failed");
  return result.stdout;
}

try {
  writeFileSync(archive, data);
  const license = extract("LICENSE").toString("utf8").trim();
  const notice = "/*! KaTeX v" + version + " | https://katex.org\n\n" + license + "\n*/\n";
  const js = extract("dist/katex.min.js").toString("utf8");
  const styles = extract("dist/katex.min.css").toString("utf8");
  const fontSources =
    /url\(fonts\/(KaTeX_[\w-]+\.woff2)\) format\("woff2"\),url\(fonts\/[^)]+\.woff\) format\("woff"\),url\(fonts\/[^)]+\.ttf\) format\("truetype"\)/g;
  const css = styles.replace(fontSources, (_match, name: string) => {
    const font = extract("dist/fonts/" + name).toString("base64");
    return "url(data:font/woff2;base64," + font + ') format("woff2")';
  });
  if (css === styles || css.includes("url(fonts/")) throw new Error("KaTeX CSS font URLs changed");

  const ext = join(import.meta.dir, "..", "ext");
  writeFileSync(join(ext, "katex.min.js"), notice + js);
  writeFileSync(join(ext, "katex.css"), notice + css);
} finally {
  unlinkSync(archive);
  rmdirSync(dir);
}
