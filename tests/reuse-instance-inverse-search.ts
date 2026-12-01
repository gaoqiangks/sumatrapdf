// Reusing a window must replace its inverse-search command, including quoted
// editor arguments. A later invocation that omits the option must retain it.
import { mkdtempSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { ControlClient, ControlCommand } from "./control.ts";
import { IS_WIN } from "./host.ts";
import { EXE, ROOT, SLOW_BUILD_FACTOR, USE_NG, runStandalone, tmpPath } from "./util.ts";
import { killAndWait, launchControlled, waitForExit } from "./win-automation.ts";

async function checkCommand(client: ControlClient, expected: string): Promise<void> {
  const [code, snapshot] = await client.request(ControlCommand.TestSettingsSnapshot, []);
  const actual = /^InverseSearchCmdLine\s*=\s*(.*)$/m.exec(String(snapshot))?.[1]?.trimEnd();
  if (code !== 0 || actual !== expected) {
    throw new Error(`Expected inverse search ${JSON.stringify(expected)}, got ${JSON.stringify(actual)}`);
  }
}

export async function testit(): Promise<void> {
  if (!IS_WIN || USE_NG) {
    return;
  }
  const dir = mkdtempSync(tmpPath("reuse-inverse-search-"));
  const pdf = join(ROOT, "tests", "issue-1189.pdf");
  const oldCommand = '"Test Editor.exe" --session 1 "%f" %l';
  const newCommand = '"Test Editor.exe" --session 2 "%f" %l';
  writeFileSync(
    join(dir, "SumatraPDF-settings.txt"),
    "ReuseInstance = false\nRestoreSession = false\nCheckForUpdates = false\n",
  );

  const app = await launchControlled(["-appdata", dir, "-inverse-search", oldCommand, pdf], { saveSettings: true });
  try {
    await checkCommand(app.client, oldCommand);
    for (const options of [["-inverse-search", newCommand], []]) {
      const sender = Bun.spawn([EXE, "-appdata", dir, "-reuse-instance", ...options, pdf], {
        stdout: "ignore",
        stderr: "ignore",
      });
      try {
        if (!(await waitForExit(sender, 10000 * SLOW_BUILD_FACTOR))) {
          throw new Error("The command-line process did not reuse the running instance");
        }
      } finally {
        await killAndWait(sender);
      }
      await checkCommand(app.client, newCommand);
    }
  } finally {
    app.client.close();
    await killAndWait(app.proc);
  }
}

if (import.meta.main) {
  await runStandalone(testit);
}
