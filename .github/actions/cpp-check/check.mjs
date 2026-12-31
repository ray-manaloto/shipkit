// Runs one workflow preset and refuses every way in which it can pass without having checked anything.
import { spawnSync } from "node:child_process";
import {
  accessSync,
  constants,
  existsSync,
  mkdtempSync,
  readFileSync,
  readdirSync,
  realpathSync,
  statSync,
  writeFileSync,
} from "node:fs";
import { tmpdir } from "node:os";
import { basename, delimiter, dirname, join, relative, resolve, sep } from "node:path";

export const KINDS = ["asan", "tsan", "coverage"];
const FINDING = /(?:runtime error|ERROR: (?:Address|Leak)Sanitizer|WARNING: ThreadSanitizer): .*/;
const UNIT = /\.(?:c|cc|cpp|cxx|c\+\+|cppm|ixx)$/i;
const HEADER = /\.(?:h|hh|hpp|hxx|h\+\+|inl|ipp)$/i;

export class Refused extends Error {}
const refuse = (message) => {
  throw new Refused(message);
};
const inside = (folder, path) => path === folder || path.startsWith(folder + sep);

function read(command, args, options = {}) {
  const run = spawnSync(command, args, { encoding: "utf8", maxBuffer: 1 << 28, ...options });
  if (run.error || run.status !== 0)
    refuse(
      `${basename(command)} ${args.join(" ")} failed: ${run.error?.message ?? run.stderr.trim()}`,
    );
  return run.stdout;
}

function onPath(name, env) {
  for (const folder of (env.PATH ?? "").split(delimiter)) {
    const file = join(folder || ".", name);
    try {
      accessSync(file, constants.X_OK);
      if (statSync(file).isFile()) return file;
    } catch {}
  }
  return refuse(`${name} is not on PATH`);
}

// The tool that a plain command starts has to be the one from the mise lock.
export function toolPath(
  name,
  env,
  which = (tool) => read("mise", ["which", tool], { env }).trim(),
) {
  const pinned = which(name);
  const found = onPath(name, env);
  const isShim = basename(realpathSync(found)) === "mise";
  if (!isShim && realpathSync(found) !== realpathSync(pinned))
    refuse(`${name} comes from ${found}, not from the mise lock (${pinned})`);
  return pinned;
}

// gcovr is a Python program: its interpreter has to come from the mise lock as well.
export function interpreter(script, installs) {
  const line = readFileSync(realpathSync(script), "utf8").split("\n", 1)[0];
  const python = /^#!(\S+)$/.exec(line)?.[1] ?? refuse(`${script} names no interpreter`);
  const real = realpathSync(python);
  if (!inside(realpathSync(installs), real))
    refuse(`gcovr runs in ${real}, not in a Python from ${installs}`);
  return real;
}

export function buildFolder(output) {
  const folders = [...output.matchAll(/^-- Build files have been written to: (.+)$/gm)];
  return folders.length ? folders.at(-1)[1] : refuse("CMake named no build folder");
}

// CTest's own log: a workflow preset without a test step, or without tests, leaves none.
export function testLog(build, started) {
  const file = join(build, "Testing", "Temporary", "LastTest.log");
  const log =
    existsSync(file) && statSync(file).mtimeMs >= started ? readFileSync(file, "utf8") : "";
  if (!/^Test Passed\.$/m.test(log)) refuse("the preset ran no test");
  return log;
}

function sanitized(kind, build) {
  const { tests } = JSON.parse(read("ctest", ["--test-dir", build, "--show-only=json-v1"]));
  const files = new Set(
    tests
      .flatMap((test) => test.command ?? [])
      .filter((word) => inside(build, resolve(build, word)) && existsSync(resolve(build, word))),
  );
  const programs = [...files]
    .map((word) => resolve(build, word))
    .filter((file) => statSync(file).isFile() && (statSync(file).mode & 0o111) !== 0);
  if (!programs.length) refuse("no test starts a program from the build folder");
  for (const program of programs)
    if (!read("nm", [program]).includes(`__${kind}_init`))
      refuse(`${relative(build, program)} was built without ${kind}`);
  return programs.length;
}

export function findings(folder, log) {
  const reports = readdirSync(folder).map((name) => readFileSync(join(folder, name), "utf8"));
  if (FINDING.test(log)) reports.push(log);
  if (reports.length)
    refuse(`a sanitizer reported a fault although the tests passed\n${reports.join("\n")}`);
}

// Counts, not a percentage: 9,999 of 10,000 lines is not 100 %.
export function covered(files, units, summary) {
  const rows = new Map(summary.files.map((row) => [row.filename, row]));
  const open = [...rows.values()].filter((row) => row.line_covered !== row.line_total);
  if (open.length)
    refuse(
      `uncovered lines:\n${open.map((row) => `${row.filename}: ${row.line_total - row.line_covered} of ${row.line_total}`).join("\n")}`,
    );
  const unbuilt = files.filter((file) => UNIT.test(file) && !units.has(file));
  if (unbuilt.length) refuse(`not built with coverage: ${unbuilt.join(", ")}`);
  const lines = [...rows.values()].reduce((sum, row) => sum + row.line_total, 0);
  if (!lines) refuse("the coverage report holds no line");
  return { lines, unmeasured: files.filter((file) => !rows.has(file)) };
}

function coverage(build, sources, scratch, tool) {
  const root = realpathSync(".");
  const folders = sources.split(/\s+/).filter(Boolean);
  if (!folders.length) refuse("sources is empty");
  for (const folder of folders)
    if (!inside(root, resolve(folder)) || !existsSync(folder))
      refuse(`${folder} is not a folder of this repository`);
  const files = read("git", ["ls-files", "-z", "--", ...folders])
    .split("\0")
    .filter((file) => UNIT.test(file) || HEADER.test(file));
  if (!files.some((file) => UNIT.test(file))) refuse(`no C++ source below ${folders.join(" ")}`);
  const gcov =
    /^COVERAGE_COMMAND:[^=]*=(.+)$/m.exec(
      readFileSync(join(build, "CMakeCache.txt"), "utf8"),
    )?.[1] ?? "";
  if (!gcov || gcov.endsWith("NOTFOUND")) refuse("the preset sets no COVERAGE_COMMAND");
  const database = JSON.parse(readFileSync(join(build, "compile_commands.json"), "utf8"));
  const units = new Set(
    database
      .filter(
        ({ directory, output }) =>
          output && existsSync(resolve(directory, output).replace(/\.(?:o|obj)$/, ".gcno")),
      )
      .map(({ directory, file }) => relative(root, realpathSync(resolve(directory, file)))),
  );
  const summary = join(scratch, "summary.json");
  const config = join(scratch, "gcovr.cfg");
  writeFileSync(config, "");
  const escaped = (path) => path.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
  const run = spawnSync(
    tool,
    [
      "--config",
      config,
      "--root",
      root,
      "--gcov-executable",
      gcov,
      "--no-markers",
      "--exclude-noncode-lines",
    ]
      .concat([
        "--gcov-exclude-directories",
        ".*/CMakeFiles/[0-9][0-9.]*(/.*)?$",
        "--json-summary",
        summary,
        "--txt",
        "-",
      ])
      .concat(
        folders.flatMap((folder) => ["--filter", `${escaped(realpathSync(folder))}/`]),
        [build],
      ),
    { stdio: "inherit" },
  );
  if (run.status !== 0) refuse(`gcovr failed with exit code ${run.status}`);
  return covered(files, units, JSON.parse(readFileSync(summary, "utf8")));
}

export function check(env) {
  const { KIND: kind, PRESET: preset, SOURCES: sources = "" } = env;
  if (!KINDS.includes(kind)) refuse(`unknown check "${kind}"`);
  if (!/^\w[\w.+-]*$/.test(preset ?? "")) refuse(`"${preset}" is no preset name`);
  const tools = Object.fromEntries(
    ["cmake", "ctest", "ninja", "node", ...(kind === "coverage" ? ["gcovr"] : [])].map((name) => [
      name,
      toolPath(name, env),
    ]),
  );
  for (const [name, path] of Object.entries(tools))
    console.log(`${name}: ${path}, ${read(path, ["--version"]).split("\n")[0]}`);
  if (kind === "coverage") {
    const installs = dirname(dirname(read("mise", ["where", "python"], { env }).trim()));
    const python = interpreter(tools.gcovr, installs);
    console.log(`python of gcovr: ${python}, ${read(python, ["--version"]).trim()}`);
  }
  if (realpathSync(process.execPath) !== realpathSync(tools.node))
    refuse(`this script runs in ${process.execPath}`);

  const scratch = mkdtempSync(join(env.RUNNER_TEMP || tmpdir(), "cpp-check-"));
  const reports = mkdtempSync(join(scratch, "reports-"));
  const options = Object.fromEntries(
    ["ASAN", "UBSAN", "TSAN"].map((name) => [
      `${name}_OPTIONS`,
      `log_path=${join(reports, name.toLowerCase())}`,
    ]),
  );
  const started = Math.floor(Date.now() / 1000) * 1000;
  const run = spawnSync("cmake", ["--workflow", "--preset", preset], {
    env: { ...env, ...options },
    encoding: "utf8",
    maxBuffer: 1 << 28,
    stdio: ["ignore", "pipe", "inherit"],
  });
  process.stdout.write(run.stdout ?? "");
  if (run.status !== 0) {
    const texts = readdirSync(reports).map((name) => readFileSync(join(reports, name), "utf8"));
    console.log(texts.join("\n"));
    const last = /^-- Build files have been written to: (.+)$/m.exec(run.stdout ?? "")?.[1];
    const log = last && join(last, "Testing", "Temporary", "LastTest.log");
    if (log && existsSync(log)) texts.push(readFileSync(log, "utf8"));
    const finding = texts.join("\n").match(FINDING);
    refuse(`the workflow preset ${preset} failed${finding ? `: ${finding[0].trim()}` : ""}`);
  }
  const build = buildFolder(run.stdout);
  const log = testLog(build, started);
  if (kind === "coverage") {
    const { lines, unmeasured } = coverage(build, sources, scratch, tools.gcovr);
    return `${lines} lines, all covered${unmeasured.length ? `. Without a measured line: ${unmeasured.join(", ")}` : ""}`;
  }
  const programs = sanitized(kind, build);
  findings(reports, log);
  return `${programs} instrumented test program(s), no finding`;
}

// The last job: every list has its results or a reason, and no job is missing.
export function finish({ lists, reasons, jobs, results }) {
  const lines = [];
  let expected = 0;
  for (const kind of KINDS) {
    let presets;
    try {
      presets = JSON.parse(lists[kind]);
    } catch {}
    if (!Array.isArray(presets) || presets.some((name) => typeof name !== "string" || !name.trim()))
      refuse(`${kind} is not a JSON list of preset names`);
    if (new Set(presets).size !== presets.length) refuse(`${kind} names a preset twice`);
    const reason = (reasons[kind] ?? "").trim();
    if (!presets.length && !reason) refuse(`${kind} has no preset and no reason`);
    const state = jobs[kind];
    if (state !== (presets.length ? "success" : "skipped"))
      refuse(`the ${kind} jobs ended as "${state}"`);
    for (const preset of presets) {
      const found = results.filter((result) => result.kind === kind && result.preset === preset);
      if (found.length !== 1)
        refuse(`${kind} ${preset} left ${found.length} results instead of one`);
      lines.push(`- ${kind} \`${preset}\`: ${found[0].result}`);
    }
    if (reason) lines.push(`- ${kind}, not checked: ${reason}`);
    expected += presets.length;
  }
  if (results.length !== expected) refuse(`${results.length} results for ${expected} jobs`);
  return lines;
}
