// Runs the C++ check on each planted fault: node tests/check-faults/faults.mjs [asan] [tsan] [coverage]
// CXX names the compiler, GCOV its gcov tool. Each fault has to be refused with its own message.
import { spawnSync } from "node:child_process";
import { mkdtempSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { check, KINDS, Refused } from "../../.github/actions/cpp-check/check.mjs";

// [check, fault, workflow preset, expected message or null, does plain CMake let it pass?, source folders]
const FAULT = /a sanitizer reported a fault although the tests passed/;
const failed = (finding) => new RegExp(`the workflow preset \\S+ failed: .*${finding}`);
const cases = [
  ["asan", "none", "asan", null, true],
  ["asan", "known-leak", "asan", null, true],
  ["asan", "heap", "asan", failed("heap-buffer-overflow"), false],
  ["asan", "leak", "asan", failed("detected memory leaks"), false],
  ["asan", "overflow", "asan", failed("signed integer overflow"), false],
  ["asan", "child", "asan", FAULT, true],
  ["asan", "none", "asan-own-options", /asan-own-options replaces ASAN_OPTIONS/, true],
  ["asan", "test-options", "asan", /the test faults replaces the sanitizer options/, true],
  ["asan", "test-modification", "asan", /the test faults replaces the sanitizer options/, true],
  ["asan", "argument", "asan", /no passed test starts a program of this build/, true],
  ["asan", "uninstrumented", "asan", /was built without address and undefined/, true],
  ["asan", "address-only", "asan", /was built without undefined/, true],
  ["asan", "plain-library", "asan", /library\.cpp was built without address and undefined/, true],
  ["asan", "no-test", "asan", /the preset ran no test/, true],
  ["asan", "none", "asan-no-test-step", /the preset ran no test/, true],
  ["asan", "skipped", "asan", /no passed test starts a program/, true],
  ["asan", "none", "asan-two-test-steps", /more than one test step/, true],
  ["asan", "none", "missing", /the workflow preset missing failed$/, false],
  ["tsan", "none", "tsan", null, true],
  ["tsan", "known-race", "tsan", null, true],
  ["tsan", "race", "tsan", failed("data race"), false],
  ["tsan", "uninstrumented", "tsan", /was built without thread/, true],
  ["coverage", "none", "coverage", null, true, "covered"],
  [
    "coverage",
    "uncovered",
    "coverage",
    /uncovered lines:\n.*covered\.cpp: 1 of \d+/,
    true,
    "covered",
  ],
  [
    "coverage",
    "none",
    "coverage",
    /not built with coverage: unbuilt\/unbuilt\.cpp/,
    true,
    "covered unbuilt",
  ],
  [
    "coverage",
    "uninstrumented",
    "coverage",
    /not built with coverage: covered\/covered\.cpp/,
    true,
    "covered",
  ],
  [
    "coverage",
    "none",
    "coverage",
    /no measured line in inactive\/inactive\.cpp/,
    true,
    "covered inactive",
  ],
  [
    "coverage",
    "none",
    "coverage",
    /taken out of the coverage in hidden\/hidden\.cpp/,
    true,
    "covered hidden",
  ],
  [
    "coverage",
    "prefix-map",
    "coverage",
    /covered\.cpp is built with -ffile-prefix-map=/,
    true,
    "covered",
  ],
  ["coverage", "old-counters", "coverage", /is older than this run/, true, "covered"],
];

process.chdir(import.meta.dirname);
const kinds = process.argv.slice(2);
if (kinds.some((kind) => !KINDS.includes(kind))) throw new Error(`unknown check in ${kinds}`);
let wrong = 0;
for (const [kind, fault, preset, expected, passesPlain, sources] of cases) {
  if (kinds.length && !kinds.includes(kind)) continue;
  // Apple's AddressSanitizer has no leak check.
  if (/leak/.test(fault) && process.platform === "darwin") continue;
  const folder = mkdtempSync(join(process.env.RUNNER_TEMP || tmpdir(), "check-faults-"));
  const env = { ...process.env, FAULT: fault, KIND: kind, PRESET: preset, SOURCES: sources };
  try {
    const plain = spawnSync("cmake", ["--workflow", "--preset", preset], {
      env: { ...env, FAULTS_BUILD: join(folder, "plain") },
    });
    let message = null;
    try {
      check({ ...env, FAULTS_BUILD: join(folder, fault === "old-counters" ? "plain" : "checked") });
    } catch (error) {
      if (!(error instanceof Refused)) throw error;
      message = error.message;
    }
    const caught = expected ? expected.test(message ?? "") : message === null;
    const ok = caught && (plain.status === 0) === passesPlain;
    wrong += ok ? 0 : 1;
    console.log(
      `::${ok ? "notice" : "error"}::${ok ? "ok" : "WRONG"} ${preset} with ${fault}${sources ? ` in ${sources}` : ""}: CMake alone exit ${plain.status}, check: ${message?.split("\n")[0] ?? "passed"}`,
    );
  } finally {
    rmSync(folder, { recursive: true, force: true });
  }
}
process.exitCode = wrong ? 1 : 0;
