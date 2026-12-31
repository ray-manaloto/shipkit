// The parts that need no compiler. tests/check-faults plants real faults for the rest.
import assert from "node:assert/strict";
import {
  chmodSync,
  mkdtempSync,
  realpathSync,
  symlinkSync,
  utimesSync,
  mkdirSync,
  writeFileSync,
} from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { test } from "node:test";
import {
  buildFolder,
  check,
  covered,
  findings,
  finish,
  interpreter,
  testLog,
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

test("the last build folder that CMake names counts", () => {
  const line = "-- Build files have been written to: ";
  assert.equal(buildFolder(`${line}/a\n${line}/b c\n`), "/b c");
  assert.throws(() => buildFolder("-- Configuring done\n"), /named no build folder/);
});

test("only a passed test of this run counts", () => {
  const build = folder();
  assert.throws(() => testLog(build, 0), /ran no test/);
  mkdirSync(join(build, "Testing", "Temporary"), { recursive: true });
  const log = join(build, "Testing", "Temporary", "LastTest.log");
  writeFileSync(log, "Start testing\nEnd testing\n");
  assert.throws(() => testLog(build, 0), /ran no test/);
  writeFileSync(log, "Output:\nTest Passed.\n");
  assert.match(testLog(build, 0), /Test Passed/);
  utimesSync(log, 1000, 1000);
  assert.throws(() => testLog(build, 2_000_000), /ran no test/);
});

test("a finding counts in a report file and in the test log", () => {
  const reports = folder();
  findings(reports, "all fine");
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
