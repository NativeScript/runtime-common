// Type-checks every configuration under every pinned TypeScript.
import { spawnSync } from "node:child_process";
import { readFileSync } from "node:fs";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";

const here = dirname(fileURLToPath(import.meta.url));
const modules = join(here, "..", "node_modules");

const compilers = ["typescript", "typescript-5.4"];
const configs = ["common", "ios", "android", "ios-android", "ios-android-dom"];

let failed = 0;
for (const compiler of compilers) {
  const tsc = join(modules, compiler, "bin", "tsc");
  const { version } = JSON.parse(readFileSync(join(modules, compiler, "package.json"), "utf8"));
  for (const config of configs) {
    const project = join(here, `tsconfig.${config}.json`);
    const result = spawnSync(process.execPath, [tsc, "-p", project], { encoding: "utf8" });
    const ok = result.status === 0;
    console.log(`${ok ? "ok  " : "FAIL"} TypeScript ${version}  ${config}`);
    if (!ok) {
      failed++;
      process.stdout.write(result.stdout + result.stderr);
    }
  }
}
process.exit(failed ? 1 : 0);
