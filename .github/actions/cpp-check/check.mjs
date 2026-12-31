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
const FINDING =
  /(?:(?:\S+:\d+(?::\d+)?|<unknown>): runtime error|(?:ERROR|WARNING|FATAL): (?:Address|Leak|Thread|UndefinedBehavior)Sanitizer): .*/;
const SUPPRESSED = /^-+\nSuppressions used:\n[^\n]*\n(?: *\d+ +\d+ [^\n]*\n)+-+\n*$/;
const INTERFACE = /\.(?:cppm|ccm|cxxm|c\+\+m|ixx|mpp)$/i;
const UNIT = /\.(?:c|cc|cpp|cxx|c\+\+|cppm|ccm|cxxm|c\+\+m|ixx|mpp)$/i;
const HEADER = /\.(?:h|hh|hpp|hxx|h\+\+|inl|ipp)$/i;
// Ways to take code out of the counters without a word in the report.
const HIDING_FLAG =
  /(?<= )-f(?:profile-(?:list|exclude-files|filter-files|prefix-map)|file-prefix-map|coverage-prefix-map)=\S*/;
const HIDING_ATTRIBUTE = /no_profile_instrument_function|skipprofile/;
const SANITIZER_ATTRIBUTE = /no_sanitize|disable_sanitizer_instrumentation/;
// Files that nm can read: ELF, Mach-O and a universal Mach-O.
const BINARY = ["7f454c46", "cffaedfe", "cafebabe"];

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

const whichIn = (env) => (tool) => read("mise", ["which", tool], { env }).trim();

// The tool that a plain command starts has to be the one from the mise lock.
export function toolPath(name, env, which = whichIn(env), found = onPath(name, env)) {
  const pinned = which(name);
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

// The one test step of a workflow. CTest keeps only the log of the last one, so a second step would hide the first.
export function testStep(output) {
  const steps = output
    .split(/^(?=Executing workflow step \d+ of \d+: )/m)
    .map((text) => ({ preset: /^Executing .*: test preset "(.+)"$/m.exec(text)?.[1], text }))
    .filter(({ preset }) => preset);
  if (steps.length > 1) refuse("the workflow has more than one test step");
  const [{ preset, text } = { text: "" }] = steps;
  const build = /^Test project (.+)$/m.exec(text)?.[1];
  const tests = [
    ...text.matchAll(
      /^ *\d+\/\d+ +Test +#\d+: (.+?) \.{3,} *(?:\*{3})?(\S.*?) +[\d.]+ sec(?: .*)?$/gm,
    ),
  ];
  const passed = new Set(tests.filter(([, , state]) => state === "Passed").map(([, name]) => name));
  const others = new Set(tests.map(([, name]) => name).filter((name) => !passed.has(name)));
  if (!build || !passed.size) refuse("the preset ran no test");
  return { preset, build, passed, others: [...others] };
}

const isProgram = (file) => {
  if (!statSync(file).isFile()) return false;
  return BINARY.includes(readFileSync(file).subarray(0, 4).toString("hex"));
};

// Sanitizers that a compiler command switches on, and those it leaves out.
export function sanitizers(command) {
  const [on, off] = [new Set(), new Set()];
  for (const [, no, names] of command.matchAll(/ -f(no-)?sanitize=([\w,-]+)/g))
    for (const name of names.split(",")) {
      if (no && name === "all") on.clear();
      (no ? on : off).delete(name);
      (no ? off : on).add(name);
    }
  return { on, off };
}

// Which source files of this repository did the build compile, and how?
function compiled(build, root) {
  const file = join(build, "compile_commands.json");
  if (!existsSync(file)) refuse("the preset does not set CMAKE_EXPORT_COMPILE_COMMANDS");
  const tracked = new Set(read("git", ["ls-files", "-z"]).split("\0"));
  const own = JSON.parse(readFileSync(file, "utf8"))
    .map((entry) => ({
      ...entry,
      name: relative(root, realpathSync(resolve(entry.directory, entry.file))),
    }))
    .filter(({ name }) => tracked.has(name));
  if (!own.length)
    refuse("the preset built no source file of this repository (a unity build hides them)");
  return own;
}

function instrumented(kind, { build, preset, passed }, env) {
  const needed = kind === "asan" ? ["address", "undefined"] : ["thread"];
  const left = new Set();
  for (const { name, command } of compiled(build, realpathSync("."))) {
    const { on, off } = sanitizers(command);
    const missing = needed.filter((sanitizer) => !on.has(sanitizer));
    if (missing.length) refuse(`${name} was built without ${missing.join(" and ")}`);
    for (const check of off) left.add(check);
  }
  const { tests } = JSON.parse(read("ctest", ["--preset", preset, "--show-only=json-v1"], { env }));
  const ran = tests.filter((test) => passed.has(test.name));
  const own = ran.find((test) =>
    test.properties?.some(
      ({ name, value }) =>
        name === "ENVIRONMENT" &&
        [value].flat().some((word) => /^(?:ASAN|UBSAN|TSAN)_OPTIONS=/.test(word)),
    ),
  );
  if (own) refuse(`the test ${own.name} replaces the sanitizer options`);
  const programs = new Set(
    ran
      .flatMap((test) => test.command ?? [])
      .map((word) => resolve(build, word))
      .filter((file) => existsSync(file) && inside(realpathSync(build), realpathSync(file)))
      .filter(isProgram),
  );
  if (!programs.size) refuse("no passed test starts a program from the build folder");
  for (const program of programs)
    if (!read("nm", [program]).includes(`__${kind}_init`))
      refuse(`${relative(build, program)} was linked without ${kind}`);
  const spared = read("git", ["ls-files", "-z"])
    .split("\0")
    .filter((file) => (UNIT.test(file) || HEADER.test(file)) && existsSync(file))
    .filter((file) => SANITIZER_ATTRIBUTE.test(readFileSync(file, "utf8")));
  return { programs: programs.size, left: [...left], spared };
}

// CTest resolves the preset itself: does a test still get the report path? Returns the options that it gets.
function reportPaths(preset, options, scratch, env) {
  const script = join(scratch, "options.cmake");
  const target = join(scratch, "options.json");
  const names = Object.keys(options);
  const fields = names.map((name) => `"$ENV{${name}}"`).join(" ");
  writeFileSync(
    script,
    `foreach(value ${fields})\n  file(APPEND "${target}" "\${value}\\n")\nendforeach()\n`,
  );
  read("ctest", ["--preset", preset, "-S", script], { env });
  const values = readFileSync(target, "utf8").split("\n");
  names.forEach((name, index) => {
    const last = [...values[index].matchAll(/(?:^|[:, ])log_path=([^:, ]*)/g)].at(-1)?.[1];
    if (last !== options[name])
      refuse(`the test preset ${preset} replaces ${name}: end it with $penv{${name}}`);
  });
  return values;
}

// Returns whether a suppression was used. Anything else in a report file counts as a fault.
export function findings(folder, log) {
  const reports = readdirSync(folder).map((name) => readFileSync(join(folder, name), "utf8"));
  const faults = reports.filter((text) => !SUPPRESSED.test(text));
  if (FINDING.test(log)) faults.push(log);
  if (faults.length) {
    const text = faults.join("\n");
    console.log(text);
    const first = FINDING.exec(text)?.[0] ?? text.slice(0, 500);
    refuse(`a sanitizer reported a fault although the tests passed: ${first.trim()}`);
  }
  return reports.length > 0;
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
  // A header or a module interface can hold declarations only.
  const unmeasured = files.filter((file) => !rows.has(file));
  const empty = unmeasured.filter((file) => UNIT.test(file) && !INTERFACE.test(file));
  if (empty.length) refuse(`no measured line in ${empty.join(", ")}`);
  return { lines, unmeasured };
}

const cached = (build, name) =>
  new RegExp(`^${name}:[^=]*=(.*)$`, "m").exec(
    readFileSync(join(build, "CMakeCache.txt"), "utf8"),
  )?.[1] ?? "";

function coverage(build, sources, scratch, tool, started) {
  const root = realpathSync(".");
  const folders = sources.split(/\s+/).filter(Boolean);
  if (!folders.length) refuse("sources is empty");
  for (const folder of folders)
    if (!existsSync(folder) || !statSync(folder).isDirectory() || !inside(root, resolve(folder)))
      refuse(`${folder} is not a folder of this repository`);
  const files = read("git", ["ls-files", "-z", "--", ...folders])
    .split("\0")
    .filter((file) => UNIT.test(file) || HEADER.test(file));
  if (!files.length) refuse(`no C++ file below ${folders.join(" ")}`);
  const hiding = files.filter((file) => HIDING_ATTRIBUTE.test(readFileSync(file, "utf8")));
  if (hiding.length) refuse(`code taken out of the coverage in ${hiding.join(", ")}`);
  const gcov = cached(build, "COVERAGE_COMMAND");
  if (!gcov || gcov.endsWith("NOTFOUND")) refuse("the preset sets no COVERAGE_COMMAND");
  // The counters of an earlier run would add to those of this one.
  const old = readdirSync(build, { recursive: true }).find(
    (name) => name.endsWith(".gcda") && statSync(join(build, name)).birthtimeMs < started,
  );
  if (old) refuse(`${old} is older than this run: use a new build folder`);
  const own = compiled(build, root);
  for (const { name, command } of own) {
    const flag = HIDING_FLAG.exec(command)?.[0];
    if (flag) refuse(`${name} is built with ${flag}, which hides code from the coverage`);
  }
  const units = new Set(
    own
      .filter(
        ({ directory, output }) =>
          output && existsSync(resolve(directory, output).replace(/\.(?:o|obj)$/, ".gcno")),
      )
      .map(({ name }) => name),
  );
  const summary = join(scratch, "summary.json");
  const config = join(scratch, "gcovr.cfg");
  writeFileSync(config, "");
  const escaped = (path) => path.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
  const args = ["--config", config, "--root", root, "--gcov-executable", gcov]
    .concat(["--no-markers", "--exclude-noncode-lines"])
    .concat(["--gcov-exclude-directories", ".*/CMakeFiles/[0-9][0-9.]*(/.*)?$"])
    .concat(["--json-summary", summary, "--txt", "-"])
    .concat(folders.flatMap((folder) => ["--filter", `${escaped(realpathSync(folder))}/`]))
    .concat([build]);
  const run = spawnSync(tool, args, { stdio: "inherit" });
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
  const paths = Object.fromEntries(
    ["ASAN", "UBSAN", "TSAN"].map((name) => [`${name}_OPTIONS`, join(reports, name.toLowerCase())]),
  );
  // The caller's own options stay, the report path comes last.
  const options = Object.entries(paths).map(([name, path]) => [
    name,
    `${env[name] ? `${env[name]}:` : ""}log_path=${path}`,
  ]);
  const own = { ...env, ...Object.fromEntries(options) };
  const started = Date.now();
  const run = spawnSync("cmake", ["--workflow", "--preset", preset], {
    env: own,
    encoding: "utf8",
    maxBuffer: 1 << 28,
    stdio: ["ignore", "pipe", "inherit"],
  });
  const output = run.stdout ?? "";
  process.stdout.write(output);
  const logOf = (build) => join(build, "Testing", "Temporary", "LastTest.log");
  if (run.status !== 0) {
    const texts = readdirSync(reports).map((name) => readFileSync(join(reports, name), "utf8"));
    console.log(texts.join("\n"));
    const build = [...output.matchAll(/^Test project (.+)$/gm)].at(-1)?.[1];
    if (build && existsSync(logOf(build))) texts.push(readFileSync(logOf(build), "utf8"));
    const finding = FINDING.exec(texts.join("\n"))?.[0].trim();
    refuse(`the workflow preset ${preset} failed${finding ? `: ${finding}` : ""}`);
  }
  const step = testStep(output);
  const { build, passed, others } = step;
  const file = statSync(logOf(build), { throwIfNoEntry: false });
  if (!file || file.mtimeMs < Math.floor(started / 1000) * 1000)
    refuse("CTest left no log of this run");
  // Read it now: the later ctest calls write a new one.
  const log = readFileSync(logOf(build), "utf8");
  const generator = cached(build, "CMAKE_GENERATOR");
  if (!generator.startsWith("Ninja")) refuse(`the preset builds with ${generator}, not with Ninja`);
  toolPath("ninja", env, whichIn(env), cached(build, "CMAKE_MAKE_PROGRAM"));

  const notes = others.length ? [`Not run: ${others.join(", ")}`] : [];
  if (kind === "coverage") {
    const { lines, unmeasured } = coverage(build, sources, scratch, tools.gcovr, started);
    if (unmeasured.length) notes.push(`Without a measured line: ${unmeasured.join(", ")}`);
    return [`${lines} lines, all covered by ${passed.size} test(s)`, ...notes].join(". ");
  }
  const { programs, left, spared } = instrumented(kind, step, own);
  const [asanOptions] = reportPaths(step.preset, paths, scratch, own);
  const leaks = [...asanOptions.matchAll(/detect_leaks=(\w+)/g)].at(-1)?.[1];
  if (kind === "asan" && ["0", "false", "no"].includes(leaks)) notes.push("Leak check off");
  if (findings(reports, log)) notes.push("Suppressions were used");
  if (spared.length) notes.push(`Switched off in the source: ${spared.join(", ")}`);
  if (left.length) notes.push(`Switched off: ${left.join(", ")}`);
  return [
    `${passed.size} test(s) with ${programs} instrumented program(s), no finding`,
    ...notes,
  ].join(". ");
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
      if (typeof found[0].result !== "string" || !found[0].result.trim())
        refuse(`${kind} ${preset} left a result without text`);
      lines.push(`- ${kind} \`${preset}\`: ${found[0].result}`);
    }
    if (reason) lines.push(`- ${kind}, not checked: ${reason}`);
    expected += presets.length;
  }
  if (results.length !== expected) refuse(`${results.length} results for ${expected} jobs`);
  return lines;
}
