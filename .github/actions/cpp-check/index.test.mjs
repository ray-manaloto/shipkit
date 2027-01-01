// The parts that need no compiler. tests/check-faults plants real faults for the rest.
import assert from "node:assert/strict";
import { spawn, spawnSync } from "node:child_process";
import { once } from "node:events";
import {
  chmodSync,
  mkdirSync,
  mkdtempSync,
  readFileSync,
  readdirSync,
  realpathSync,
  rmSync,
  symlinkSync,
  utimesSync,
  writeFileSync,
} from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { after, test } from "node:test";
import {
  check,
  checkNinja,
  counts,
  covered,
  findings,
  finish,
  interpreter,
  leakCheckOff,
  logOf,
  replacesReports,
  sanitizers,
  startedBy,
  testStep,
  toolPath,
  trackedBelow,
  weaker,
} from "./check.mjs";

const all = mkdtempSync(join(tmpdir(), "cpp-check-test-"));
after(() => rmSync(all, { recursive: true, force: true }));
const folder = () => mkdtempSync(join(all, "x-"));
function program(path, text = "") {
  writeFileSync(path, `#!/bin/sh\n${text}\n`);
  chmodSync(path, 0o755);
  return path;
}

test("a tool from outside the mise lock is refused with its path", () => {
  const [pinned, other] = [folder(), folder()];
  const tool = program(join(pinned, "cmake"));
  program(join(other, "cmake"));
  const which = () => tool;
  assert.equal(toolPath("cmake", { PATH: `${pinned}:${other}` }, which), tool);
  assert.throws(
    () => toolPath("cmake", { PATH: `${other}:${pinned}` }, which),
    new RegExp(`cmake comes from ${other}/cmake, not from the mise lock`),
  );
  assert.throws(() => toolPath("cmake", { PATH: folder() }, which), /cmake is not on PATH/);
});

test("a mise shim counts as the tool it starts", () => {
  const [home, shims] = [folder(), folder()];
  symlinkSync(program(join(home, "mise")), join(shims, "cmake"));
  assert.equal(
    toolPath("cmake", { PATH: shims }, () => "/pinned/cmake"),
    "/pinned/cmake",
  );
});

test("a gcovr that runs in another Python is refused", () => {
  const [installs, other] = [folder(), folder()];
  const script = join(folder(), "gcovr");
  writeFileSync(script, `#!${program(join(installs, "python"))}\n`);
  assert.equal(interpreter(script, installs), realpathSync(join(installs, "python")));
  writeFileSync(script, `#!${program(join(other, "python"))}\n`);
  assert.throws(() => interpreter(script, installs), /gcovr runs in .*, not in a Python from/);
  writeFileSync(script, "import sys\n");
  assert.throws(() => interpreter(script, installs), /names no interpreter/);
});

const workflow = (...steps) =>
  steps
    .map((step, index) => {
      const [type, text = ""] = step;
      return `Executing workflow step ${index + 1} of ${steps.length}: ${type} preset "${type}-x"\n\n${text}\n`;
    })
    .join("");
const ctest = (...lines) => ["test", `Test project /b/x y\n    Start 1: a\n${lines.join("\n")}\n`];
const PASSED = "1/2 Test #1: a b ...........   Passed    0.01 sec";

test("the test step names the build folder and the tests that passed", () => {
  const skipped = "2/2 Test #2: c .............***Skipped   0.00 sec";
  assert.deepEqual(testStep(workflow(["configure"], ["build"], ctest(PASSED, skipped))), {
    preset: "test-x",
    build: "/b/x y",
    passed: new Set([1]),
    others: ["c"],
    ran: new Set([1, 2]),
  });
  const twin = "2/2 Test #2: a b ...........***Skipped   0.00 sec";
  assert.deepEqual(testStep(workflow(ctest(PASSED, twin))).others, ["a b"]);
  const dots = "1/1 Test #1: wait ... then go ...........   Passed    0.01 sec";
  assert.deepEqual(testStep(workflow(ctest(dots))).passed, new Set([1]));
  // CTest prints no counter for a repeat that passes: its last line counts.
  const repeat = [
    "1/2 Test #1: a b .............***Failed    0.09 sec",
    "    Test #1: a b .............   Passed    0.01 sec",
    "2/2 Test #2: c ...............***Failed    0.01 sec",
  ];
  const repeated = testStep(workflow(ctest(...repeat)));
  assert.deepEqual([repeated.passed, repeated.others], [new Set([1]), ["c"]]);
  // A test that passes on its second try counts as passed, a nested project in the build step does not count.
  const again = "    Test #1: a b ...........***Failed    0.01 sec\n";
  const nested = [
    "build",
    `-- Build files have been written to: /sub\nTest project /sub\n${PASSED}`,
  ];
  assert.equal(testStep(workflow(nested, ctest(again, PASSED))).build, "/b/x y");
});

test("a workflow without a passed test, or with two test steps, is refused", () => {
  const disabled = "1/1 Test #1: a .............***Not Run (Disabled)   0.00 sec";
  for (const output of [
    "",
    workflow(["configure"], ["build", `Test project /sub\n${PASSED}`]),
    workflow(["test", "Test project /b\nNo tests were found!!!"]),
    workflow(ctest(disabled)),
    workflow(["test", PASSED]),
  ])
    assert.throws(() => testStep(output), /ran no test/);
  assert.throws(() => testStep(workflow(ctest(PASSED), ctest(PASSED))), /more than one test step/);
});

test("the last sanitizer option of a command counts", () => {
  const of = (command) => {
    const { on, off } = sanitizers(command);
    return [[...on], [...off]];
  };
  assert.deepEqual(of("g++ -fsanitize=address,undefined -c a.cpp"), [["address", "undefined"], []]);
  assert.deepEqual(of("g++ -fsanitize=address -fsanitize=undefined -fno-sanitize=null -c a.cpp"), [
    ["address", "undefined"],
    ["null"],
  ]);
  assert.deepEqual(of("g++ -fsanitize=address -fno-sanitize=all -c a.cpp"), [[], ["all"]]);
  assert.deepEqual(of("g++ -fno-sanitize-recover=undefined -c a.cpp"), [[], []]);
  for (const off of [
    '"-fno-sanitize=undefined"',
    "'-fno-sanitize=undefined'",
    "-fno-'sanitize=undefined'",
  ])
    assert.deepEqual(of(`clang++ -fsanitize=address,undefined ${off} -c a.cpp`), [
      ["address"],
      ["undefined"],
    ]);
  assert.deepEqual(of('g++ "-DTEXT=\\"a -fsanitize=thread b\\"" -c a.cpp'), [[], []]);
  assert.deepEqual(of('clang++ -fsanitize=thread "-fsanitize-ignorelist=/a/list.txt" -c a.cpp'), [
    ["thread"],
    ["sanitize-ignorelist=/a/list.txt"],
  ]);
});

test("a finding counts in a report file and in the test log", () => {
  const reports = folder();
  assert.equal(findings(reports, "ok: rejects 'runtime error: bad token'"), false);
  for (const line of [
    "x.cpp:3:5: runtime error: signed integer overflow",
    "==7==ERROR: AddressSanitizer: heap-buffer-overflow",
    "==7==ERROR: LeakSanitizer: detected memory leaks",
    "WARNING: ThreadSanitizer: data race (pid=7)",
  ])
    assert.throws(() => findings(reports, line), /although the tests passed/);
  // Long output without a space must not take long: the time may grow with the length, not with its square.
  const start = performance.now();
  assert.equal(findings(reports, `${"a".repeat(60_000)}:7`), false);
  assert.ok(performance.now() - start < 2000);
  writeFileSync(join(reports, "asan.7"), "");
  assert.throws(() => findings(reports, ""), /although the tests passed/);
});

test("a used suppression is no finding, but it hides none either", () => {
  const reports = folder();
  const used = `${"-".repeat(53)}\nSuppressions used:\n  count      bytes template\n      1         64 known\n${"-".repeat(53)}\n\n`;
  writeFileSync(join(reports, "asan.7"), used);
  assert.equal(findings(reports, ""), true);
  const fault = "==7==ERROR: LeakSanitizer: detected memory leaks\n";
  for (const text of [fault + used, used + fault]) {
    writeFileSync(join(reports, "asan.7"), text);
    assert.throws(() => findings(reports, ""), /detected memory leaks/);
  }
});

test("a coloured report is a finding, a refused allocation is none", () => {
  const empty = folder();
  const colour =
    "\u001b[1ma.cpp:5:59:\u001b[1m\u001b[31m runtime error: \u001b[1m\u001b[0mx\u001b[0m\n";
  assert.throws(() => findings(empty, colour), /a\.cpp:5:59: runtime error: x/);
  const refusal = "==7==WARNING: AddressSanitizer failed to allocate 0x400000000000 bytes\n";
  writeFileSync(join(empty, "asan.7"), refusal);
  assert.equal(findings(empty, ""), false);
  const used = "ThreadSanitizer: Matched 1 suppressions (pid=7):\n1 race:known\n";
  writeFileSync(join(empty, "asan.7"), refusal + used);
  assert.equal(findings(empty, ""), true);
  writeFileSync(join(empty, "asan.7"), `${refusal}something else\n`);
  assert.throws(() => findings(empty, ""), /something else/);
});

test("ThreadSanitizer's own table is no finding", () => {
  const reports = folder();
  const used = "ThreadSanitizer: Matched 2 suppressions (pid=7):\n2 race:known\n";
  for (const text of [used, used + used]) {
    writeFileSync(join(reports, "tsan.7"), text);
    assert.equal(findings(reports, ""), true);
  }
  writeFileSync(join(reports, "tsan.7"), `WARNING: ThreadSanitizer: data race (pid=7)\n${used}`);
  assert.throws(() => findings(reports, ""), /data race/);
});

test("only the program that a test starts counts", () => {
  assert.equal(startedBy(["/b/t", "-v"]), "/b/t");
  assert.equal(startedBy(["/bin/cmake", "-E", "echo", "/b/t"]), "/bin/cmake");
  const env = ["/bin/cmake", "-E", "env"];
  assert.equal(
    startedBy([...env, "A=1", "--unset=B", "--modify", "C=set:1", "--", "/b/t", "D=2"]),
    "/b/t",
  );
  assert.equal(startedBy(env), undefined);
  assert.equal(startedBy([]), undefined);
});

test("a test may add to the sanitizer options, not replace them", () => {
  for (const word of [
    "ASAN_OPTIONS=halt_on_error=1",
    "TSAN_OPTIONS=set:halt_on_error=1",
    "UBSAN_OPTIONS=unset:",
    "LSAN_OPTIONS=log_path=/x",
    "--unset=ASAN_OPTIONS",
    "ASAN_OPTIONS=string_append::log_path=/x",
  ])
    assert.equal(replacesReports(word), true, word);
  for (const word of [
    "TSAN_OPTIONS=path_list_prepend:suppressions=/x",
    "LSAN_OPTIONS=suppressions=/x",
    "MY_OPTIONS=set:1",
    "/b/t",
  ])
    assert.equal(replacesReports(word), false, word);
});

test("an unknown sanitizer option is refused, a weaker one is named", () => {
  for (const text of [
    "TSAN_OPTIONS=report_bugs=0:log_path=/x",
    "LSAN_OPTIONS=print_suppressions=0",
    "ASAN_OPTIONS=verbosity=1",
    "ASAN_OPTIONS=string_append::include=/x",
  ])
    assert.throws(() => weaker([text]), /could hide a finding/, text);
  assert.deepEqual(
    weaker([
      "ASAN_OPTIONS=halt_on_error=1:detect_leaks=0:strict_string_checks=1 check_initialization_order=0,log_path='/a b:c'",
      "TSAN_OPTIONS=path_list_prepend:suppressions=/x",
      "UBSAN_OPTIONS=print_stacktrace=1:suppressions=/x",
      "LSAN_OPTIONS=",
      "TSAN_OPTIONS=print_suppressions=1",
      "ASAN_OPTIONS=suppressions=/x",
    ]),
    ["check_initialization_order=0", "UBSan suppressions", "ASan suppressions"],
  );
});

test("a source above the working directory belongs to the repository too", () => {
  const top = folder();
  mkdirSync(join(top, "sub"));
  for (const name of ["a.cpp", "sub/b.cpp", "new.cpp"]) writeFileSync(join(top, name), "");
  for (const args of [
    ["init", "-q"],
    ["add", "a.cpp", "sub/b.cpp"],
  ])
    assert.equal(spawnSync("git", args, { cwd: top }).status, 0);
  assert.deepEqual(trackedBelow(realpathSync(join(top, "sub"))), new Set(["../a.cpp", "b.cpp"]));
});

test("a unity file counts, an assembly file and a file from elsewhere do not", () => {
  const tracked = new Set(["a.cpp", "a.s", "m.cppm"]);
  const names = ["a.cpp", "a.s", "m.cppm", "b.cpp"];
  assert.deepEqual(
    names.filter((name) => counts(name, tracked)),
    [names[0], names[2]],
  );
  // A unity file of a dependency holds no source of this repository.
  const root = realpathSync(folder());
  const unity = "b/CMakeFiles/x.dir/Unity/unity_0_cxx.cxx";
  mkdirSync(join(root, "b/CMakeFiles/x.dir/Unity"), { recursive: true });
  for (const name of ["a.cpp", "b.cpp"]) writeFileSync(join(root, name), "");
  const holds = (...lines) => {
    writeFileSync(join(root, unity), `/* generated by CMake */\n\n${lines.join("\n")}\n`);
    return counts(unity, tracked, root);
  };
  assert.equal(holds(`#include "${root}/b.cpp"`), false);
  assert.equal(holds(`#include "${root}/b.cpp"`, `#include "${root}/a.cpp"`), true);
  assert.equal(holds('#include "../../../../a.cpp"'), true);
});

test("only Ninja from the lock and the log of this run count", () => {
  const build = folder();
  const ninja = program(join(folder(), "ninja"));
  const cache = (generator, path) =>
    writeFileSync(
      join(build, "CMakeCache.txt"),
      `CMAKE_GENERATOR:INTERNAL=${generator}\nCMAKE_MAKE_PROGRAM:FILEPATH=${path}\n`,
    );
  const pinned = () => ninja;
  cache("Ninja", ninja);
  checkNinja(build, { PATH: "" }, pinned);
  cache("Ninja Multi-Config", ninja);
  assert.throws(() => checkNinja(build, {}, pinned), /builds with Ninja Multi-Config, not/);
  cache("Ninja", program(join(folder(), "ninja")));
  assert.throws(() => checkNinja(build, {}, pinned), /ninja comes from .*, not from the mise lock/);

  assert.throws(() => logOf(build, 0), /left no log of this run/);
  mkdirSync(join(build, "Testing", "Temporary"), { recursive: true });
  const log = join(build, "Testing", "Temporary", "LastTest.log");
  writeFileSync(log, "text");
  utimesSync(log, 1000, 1000);
  assert.equal(logOf(build, 1_000_900), "text");
  assert.throws(() => logOf(build, 1_001_000), /left no log of this run/);
});

test("the result says when no leak check ran", () => {
  assert.equal(leakCheckOff(["ASAN_OPTIONS=log_path=/x", ""], "linux"), false);
  assert.equal(leakCheckOff(["log_path=/x", "LSAN_OPTIONS=detect_leaks=0"], "linux"), true);
  assert.equal(leakCheckOff(["log_path=/x"], "darwin"), true);
  assert.equal(leakCheckOff(["detect_leaks=1:log_path=/x"], "darwin"), false);
});

test("coverage compares counts, and every source file has to be built", () => {
  const row = (filename, line_covered, line_total) => ({ filename, line_covered, line_total });
  const files = ["src/a.cpp", "include/a.hpp", "include/types.hpp"];
  const full = { files: [row("src/a.cpp", 5, 5), row("include/a.hpp", 2, 2)] };
  assert.deepEqual(covered(files, new Set(["src/a.cpp"]), full), {
    lines: 7,
    unmeasured: ["include/types.hpp"],
  });
  const almost = { files: [row("src/a.cpp", 99_999, 100_000)] };
  assert.throws(() => covered(files, new Set(files), almost), /src\/a\.cpp: 1 of 100000/);
  assert.throws(() => covered(files, new Set(), full), /not built with coverage: src\/a\.cpp/);
  assert.throws(() => covered(files, new Set(files), { files: [] }), /holds no line/);
  const more = [...files, "src/b.cpp", "src/m.cppm"];
  const zero = { files: [...full.files, row("src/b.cpp", 0, 0)] };
  assert.throws(() => covered(more, new Set(more), zero), /no measured line in src\/b\.cpp$/);
  assert.throws(() => covered(more, new Set(more), full), /no measured line in src\/b\.cpp$/);
});

test("unusable inputs are refused before anything runs", async () => {
  await assert.rejects(check({ KIND: "msan", PRESET: "a" }), /unknown check "msan"/);
  for (const PRESET of ["", undefined, "--fresh", "../a", "a b"])
    await assert.rejects(check({ KIND: "asan", PRESET }), /is no preset name/);
});

const done = (over = {}) => ({
  lists: { asan: '["gcc","clang"]', tsan: "[]", coverage: '["gcc"]' },
  reasons: { tsan: "no threads", coverage: "" },
  jobs: { asan: "success", tsan: "skipped", coverage: "success" },
  results: [
    { kind: "asan", preset: "gcc", result: "ok" },
    { kind: "asan", preset: "clang", result: "ok" },
    { kind: "coverage", preset: "gcc", result: "12 lines, all covered" },
  ],
  ...over,
});

test("the last job shows every result and every reason", () => {
  assert.deepEqual(finish(done()), [
    "- asan `gcc`: ok",
    "- asan `clang`: ok",
    "- tsan, not checked: no threads",
    "- coverage `gcc`: 12 lines, all covered",
  ]);
});

test("a reason beside a list explains what is left out", () => {
  const lines = finish(done({ reasons: { tsan: "no threads", asan: "no AppleClang" } }));
  assert.equal(lines[2], "- asan, left out: no AppleClang");
});

test("the last job refuses an empty list without a reason", () => {
  for (const tsan of [undefined, "", "  \t\n"])
    assert.throws(() => finish(done({ reasons: { tsan } })), /tsan has no preset and no reason/);
});

test("the last job refuses failed, cancelled, skipped and missing jobs", () => {
  for (const asan of ["failure", "cancelled", "skipped", "", undefined])
    assert.throws(() => finish(done({ jobs: { ...done().jobs, asan } })), /the asan jobs ended as/);
  const { results } = done();
  assert.throws(() => finish(done({ results: results.slice(1) })), /asan gcc left 0 results/);
  const silent = [{ kind: "asan", preset: "gcc" }, ...results.slice(1)];
  assert.throws(() => finish(done({ results: silent })), /asan gcc left a result without text/);
  assert.throws(
    () => finish(done({ results: [...results, results[0]] })),
    /asan gcc left 2 results/,
  );
  const extra = { kind: "tsan", preset: "gcc", result: "ok" };
  assert.throws(() => finish(done({ results: [...results, extra] })), /4 results for 3 jobs/);
});

test("the last job refuses a list that is no list of names", () => {
  for (const asan of ["", "gcc", '{"a":1}', "[1]", '[" "]', undefined])
    assert.throws(
      () => finish(done({ lists: { ...done().lists, asan } })),
      /asan is not a JSON list/,
    );
  const twice = { ...done().lists, asan: '["gcc","gcc"]' };
  assert.throws(() => finish(done({ lists: twice })), /asan names a preset twice/);
  const nothing = {
    lists: { asan: "[]", tsan: "[]", coverage: "[]" },
    reasons: { asan: "later", tsan: "later", coverage: "later" },
    jobs: { asan: "skipped", tsan: "skipped", coverage: "skipped" },
    results: [],
  };
  assert.throws(() => finish(nothing), /no check ran at all/);
});

const index = join(import.meta.dirname, "index.mjs");
const start = (args, env) =>
  spawnSync(process.execPath, [index, ...args], { env, encoding: "utf8", timeout: 20_000 });

// Tools that only say their name. Text for one of them replaces it.
function stubs(texts = {}) {
  const bin = folder();
  for (const name of ["cmake", "ctest", "ninja", "gcovr"])
    program(join(bin, name), texts[name] ?? `echo ${name}`);
  if (texts.node) program(join(bin, "node"), texts.node);
  else symlinkSync(process.execPath, join(bin, "node"));
  program(join(bin, "mise"), `[ "$1" = where ] && echo "${bin}/python" || echo "${bin}/$2"`);
  return { PATH: `${bin}:/usr/bin:/bin`, RUNNER_TEMP: folder(), KIND: "asan", PRESET: "a" };
}

test("a refusal ends with exit code 1, one annotation and no folder", () => {
  const cases = [
    [{ ...stubs(), KIND: "msan" }, 'unknown check "msan"'],
    [stubs({ cmake: "[ $1 = --version ] || exit 3" }), "the workflow preset a failed"],
    [stubs({ node: "echo v1" }), "this script runs in "],
    [{ ...stubs(), KIND: "coverage" }, "gcovr runs in "],
  ];
  for (const [env, text] of cases) {
    const output = join(folder(), "output");
    const run = start([], { ...env, GITHUB_OUTPUT: output });
    assert.equal(run.status, 1, run.stdout + run.stderr);
    assert.match(readFileSync(output, "utf8"), /^refusal=[^\n]+\n$/);
    const annotations = run.stdout.split("\n").filter((line) => line.startsWith("::error"));
    assert.equal(annotations.length, 1, run.stdout);
    assert.ok(annotations[0].startsWith(`::error title=C++ check::${text}`), annotations[0]);
    assert.deepEqual(readdirSync(env.RUNNER_TEMP), []);
  }
});

test("an interrupt ends the workflow and leaves no folder", async () => {
  for (const [signal, code] of [
    ["SIGINT", 130],
    ["SIGTERM", 143],
  ]) {
    const env = stubs({ cmake: "[ $1 = --version ] || { echo pid $$ && exec sleep 60; }" });
    const child = spawn(process.execPath, [index], { env, stdio: ["ignore", "pipe", "inherit"] });
    let output = "";
    for await (const chunk of child.stdout) {
      output += chunk;
      if (/^pid \d+$/m.test(output)) break;
    }
    assert.equal(readdirSync(env.RUNNER_TEMP).length, 1);
    child.kill(signal);
    assert.deepEqual(child.exitCode === null ? await once(child, "exit") : [code, null], [
      code,
      null,
    ]);
    assert.deepEqual(readdirSync(env.RUNNER_TEMP), []);
    const pid = Number(/^pid (\d+)$/m.exec(output)[1]);
    let isAlive = true;
    for (let i = 0; i < 50 && isAlive; ++i) {
      const state = spawnSync("ps", ["-o", "stat=", "-p", String(pid)], {
        encoding: "utf8",
      }).stdout;
      isAlive = state.trim() !== "" && !state.startsWith("Z");
      if (isAlive) await new Promise((done) => setTimeout(done, 100));
    }
    assert.equal(isAlive, false);
  }
});

test("the last job reads lists, reasons, jobs and results from its environment", () => {
  const results = folder();
  const summary = join(folder(), "summary.md");
  const env = {
    PATH: process.env.PATH,
    RESULTS: results,
    GITHUB_STEP_SUMMARY: summary,
    LIST_ASAN: '["gcc"]',
    LIST_TSAN: "[]",
    LIST_COVERAGE: "[]",
    NONE_TSAN: "no threads",
    NONE_COVERAGE: "see #1",
    JOB_ASAN: "success",
    JOB_TSAN: "skipped",
    JOB_COVERAGE: "skipped",
  };
  const file = join(results, "asan-gcc.json");
  writeFileSync(file, JSON.stringify({ kind: "asan", preset: "gcc", result: "ok" }));
  const run = start(["finish"], env);
  const text =
    "- asan `gcc`: ok\n- tsan, not checked: no threads\n- coverage, not checked: see #1\n";
  assert.deepEqual([run.status, run.stdout, readFileSync(summary, "utf8")], [0, text, text]);
  assert.equal(start(["finish"], { ...env, JOB_ASAN: "failure" }).status, 1);
  for (const broken of ['{"kind":', "null"]) {
    writeFileSync(file, broken);
    const bad = start(["finish"], env);
    assert.equal(bad.status, 1);
    assert.match(bad.stdout, /^::error title=C\+\+ check::asan-gcc\.json holds no result$/m);
  }
});
