// Runs the C++ check on each planted fault: node tests/check-faults/faults.mjs [asan] [tsan] [coverage]
// CXX names the compiler, GCOV its gcov tool. Each fault has to be refused with its own message.
import { spawnSync } from "node:child_process";
import { readdirSync } from "node:fs";
import { join } from "node:path";
import { check, KINDS, Refused, withFolder } from "../../.github/actions/cpp-check/check.mjs";

// [check, fault, workflow preset, expected refusal or passes(expected result), does plain CMake let it pass?, source folders]
const passes = (result) => ({ result });
const FAULT = /a sanitizer reported a fault although the tests passed/;
const failed = (finding) => new RegExp(`the workflow preset \\S+ failed: .*${finding}`);
const cases = [
  [
    "asan",
    "none",
    "asan",
    passes(/^1 test\(s\) with 1 .* no finding\. .*in the source: sanitized\/library\.cpp$/),
    true,
  ],
  ["asan", "no-null", "asan", passes(/Switched off: null$/), true],
  [
    "asan",
    "more-tests",
    "asan",
    passes(/Not run: idle\. .*Starts no program of this build: smoke/),
    true,
  ],
  [
    "asan",
    "more-tests",
    "asan-less",
    passes(
      /Left out by the preset: smoke\. .*detect_stack_use_after_return=0\. Starts no .*: debug-only/,
    ),
    true,
  ],
  [
    "asan",
    "unity",
    "asan",
    /Unity\/unity_0_cxx\.cxx was built without address and undefined/,
    true,
  ],
  [
    "asan",
    "above",
    "asan",
    /^\.\.\/check-faults-above\/above\.cpp was built without address and undefined/,
    true,
  ],
  ["asan", "other-program", "asan", /^other was linked without asan/, true],
  ["asan", "test-unset", "asan", /the test faults replaces the sanitizer options/, true],
  ["asan", "known-leak", "asan", passes(/Suppressions were used/), true],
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
  ["asan", "twin", "asan", /no passed test starts a program/, true],
  ["asan", "skipped-options", "asan", /the test idle replaces the sanitizer options/, true],
  ["asan", "none", "asan-two-test-steps", /more than one test step/, true],
  ["asan", "none", "missing", /the workflow preset missing failed$/, false],
  ["tsan", "none", "tsan", passes(/^1 test\(s\) with 1 .* no finding/), true],
  ["tsan", "race", "tsan-silent", /option report_bugs=0 could hide a finding/, true],
  ["tsan", "known-race", "tsan", passes(/Suppressions were used/), true],
  ["tsan", "race", "tsan", failed("data race"), false],
  ["tsan", "uninstrumented", "tsan", /was built without thread/, true],
  [
    "coverage",
    "none",
    "coverage",
    passes(
      /^\d+ lines \(a template line counts once\), all covered by 1 test\(s\)\. Can hide .*: hidden\/hidden\.cpp, hidden\/moved\.cpp, hidden\/nodebug\.cpp\. Without a measured line: covered\/types\.hpp$/,
    ),
    true,
    "covered",
  ],
  ["coverage", "one-type", "coverage", passes(/^\d+ lines \(a template/), true, "covered"],
  [
    "coverage",
    "no-type",
    "coverage",
    /uncovered lines:\n.*covered\.cpp: 1 of \d+/,
    true,
    "covered",
  ],
  ["coverage", "debug-map", "coverage", passes(/-fdebug-prefix-map=/), true, "covered"],
  [
    "coverage",
    "runs-in-build",
    "coverage",
    passes(/Also counted while building: covered/),
    true,
    "covered",
  ],
  ["coverage", "no-gcov", "coverage", /the preset sets no COVERAGE_COMMAND/, true, "covered"],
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
  await withFolder(process.env.RUNNER_TEMP, "check-faults-", async (folder) => {
    const env = { ...process.env, FAULT: fault, KIND: kind, PRESET: preset, SOURCES: sources };
    const plain = spawnSync("cmake", ["--workflow", "--preset", preset], {
      env: { ...env, FAULTS_BUILD: join(folder, "plain") },
      maxBuffer: 1 << 28,
    });
    if (plain.status === null) throw plain.error ?? new Error(`CMake ended by ${plain.signal}`);
    env.FAULTS_BUILD = join(folder, fault === "old-counters" ? "plain" : "checked");
    let result = "";
    let refusal = "";
    try {
      result = await check({ ...env, RUNNER_TEMP: folder });
    } catch (error) {
      if (!(error instanceof Refused)) throw error;
      refusal = error.message;
    }
    const caught = expected.result ? expected.result.test(result) : expected.test(refusal);
    const left = readdirSync(folder).filter((name) => name.startsWith("cpp-check-"));
    const ok = caught && !left.length && (plain.status === 0) === passesPlain;
    wrong += ok ? 0 : 1;
    const text = refusal ? `refused: ${refusal.split("\n")[0]}` : `passed: ${result}`;
    console.log(
      `::${ok ? "notice" : "error"}::${ok ? "ok" : "WRONG"} ${preset} with ${fault}${sources ? ` in ${sources}` : ""}: CMake alone exit ${plain.status}, check ${text}${left.length ? `, left ${left}` : ""}`,
    );
  });
}
process.exitCode = wrong ? 1 : 0;
