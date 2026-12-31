// The parts that need no compiler. tests/check-faults plants real faults for the rest.
import assert from "node:assert/strict";
import { chmodSync, mkdtempSync, realpathSync, symlinkSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { test } from "node:test";
import {
  check,
  covered,
  findings,
  finish,
  interpreter,
  leakCheckOff,
  replacesReports,
  sanitizers,
  startedBy,
  testStep,
  toolPath,
} from "./check.mjs";

const folder = () => mkdtempSync(join(tmpdir(), "cpp-check-test-"));
function program(path) {
  writeFileSync(path, "#!/bin/sh\n");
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
    passed: new Set(["a b"]),
    others: ["c"],
  });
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

test("ThreadSanitizer's own table is no finding", () => {
  const reports = folder();
  const used = "ThreadSanitizer: Matched 2 suppressions (pid=7):\n2 race:known\n";
  writeFileSync(join(reports, "tsan.7"), used);
  assert.equal(findings(reports, ""), true);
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

test("unusable inputs are refused before anything runs", () => {
  assert.throws(() => check({ KIND: "msan", PRESET: "a" }), /unknown check "msan"/);
  for (const PRESET of ["", undefined, "--fresh", "../a", "a b"])
    assert.throws(() => check({ KIND: "asan", PRESET }), /is no preset name/);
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
});
