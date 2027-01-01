// Runs one workflow preset and refuses every way in which it can pass without having checked anything.
import { spawn, spawnSync } from "node:child_process";
import { once } from "node:events";
import {
  accessSync,
  closeSync,
  constants,
  existsSync,
  mkdtempSync,
  openSync,
  readFileSync,
  readSync,
  readdirSync,
  realpathSync,
  rmSync,
  statSync,
  writeFileSync,
} from "node:fs";
import { tmpdir } from "node:os";
import { basename, delimiter, dirname, join, relative, resolve, sep } from "node:path";

export const KINDS = ["asan", "tsan", "coverage"];
const FINDING =
  /(?:(?::\d+(?::\d+)?|<unknown>): runtime error|(?:ERROR|WARNING|FATAL): (?:Address|Leak|Thread|UndefinedBehavior)Sanitizer): .*/;
// The tables of LeakSanitizer and ThreadSanitizer, and nothing else in the file. On macOS TSan writes its table twice.
const SUPPRESSED = [
  /^-+\nSuppressions used:\n[^\n]*\n(?: *\d+ +\d+ [^\n]*\n)+-+\n*$/,
  /^(?:ThreadSanitizer: Matched \d+ suppressions \(pid=\d+\):\n(?:\d+ \w+:[^\n]*\n)+\n*)+$/,
];
const INTERFACE = /\.(?:cppm|ccm|cxxm|c\+\+m|ixx|mpp)$/i;
const UNIT = /\.(?:c|cc|cpp|cxx|c\+\+|cppm|ccm|cxxm|c\+\+m|ixx|mpp)$/i;
const HEADER = /\.(?:h|hh|hpp|hxx|h\+\+|inl|ipp|tpp|txx|tcc)$/i;
// Ways to take code out of the counters without a word in the report.
const HIDING_FLAG =
  /^-f(?:profile-(?:list|exclude-files|filter-files|prefix-map)|file-prefix-map|coverage-prefix-map)=/;
const HIDING_ATTRIBUTE = /no_profile_instrument_function|skipprofile/;
// Only named in the result: both have honest uses, and a diff shows them.
const HIDING_HINT = /no_profile_instrument_function|skipprofile|\bnodebug\b|^[ \t]*#[ \t]*line\b/m;
const SANITIZER_ATTRIBUTE =
  /no_sanitize|disable_sanitizer_instrumentation|__(?:asan|lsan|tsan|ubsan)_(?:default_options|default_suppressions|disable|is_turned_off)/;
// Options that change how a sanitizer reports, and those that only make it less strict. Any other could hide a finding.
const HARMLESS =
  /^(?:log_path|log_exe_name|suppressions|exitcode|(?:halt|abort)_on_error|print_(?:stacktrace|summary)|second_deadlock_stack|symbolize|external_symbolizer_path|color|stack_trace_format|strip_path_prefix|malloc_context_size|fast_unwind_on_(?:malloc|fatal)|history_size)$/;
const WEAKER =
  /^(?:(?:detect|check|strict)_\w+|allocator_may_return_null|quarantine_size_mb|(?:new_delete_type|alloc_dealloc)_mismatch)$/;
// A unity build compiles generated files that include the sources.
const UNITY = /(?:^|\/)Unity\/unity_\d+_\w+\.\w+$/;
// Files that nm can read: ELF, Mach-O and a universal Mach-O.
const BINARY = ["7f454c46", "cffaedfe", "cafebabe"];

// A sanitizer says this when allocator_may_return_null is on. It is no fault.
const REFUSED_ALLOCATION = /^==\d+==WARNING: \w+Sanitizer failed to allocate \w+ bytes\n/gm;
const plain = (text) => text.replaceAll(/\u001b\[[\d;]*m/g, "");

// The first finding with the start of its line, which names the file. A pattern for both would take quadratic time.
function firstFinding(text) {
  const match = FINDING.exec(text);
  if (!match) return undefined;
  const line = text.lastIndexOf("\n", match.index) + 1;
  return text.slice(line, match.index + match[0].length).trim();
}

export class Refused extends Error {}
const refuse = (message) => {
  throw new Refused(message);
};

// Scratch folders are gone after a pass, a refusal and an interrupt.
const folders = new Set();
let running;
const remove = (folder) => rmSync(folder, { recursive: true, force: true, maxRetries: 5 });
function stop(signal) {
  try {
    if (running) process.kill(-running.pid, signal);
  } catch {}
  for (const folder of folders) remove(folder);
  process.exit(signal === "SIGINT" ? 130 : 143);
}
export async function withFolder(base, prefix, use) {
  const folder = mkdtempSync(join(base || tmpdir(), prefix));
  if (!folders.size) for (const signal of ["SIGINT", "SIGTERM"]) process.on(signal, stop);
  folders.add(folder);
  try {
    return await use(folder);
  } finally {
    remove(folder);
    folders.delete(folder);
    if (!folders.size) for (const signal of ["SIGINT", "SIGTERM"]) process.off(signal, stop);
  }
}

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
  const steps = plain(output)
    .split(/^(?=Executing workflow step \d+ of \d+: )/m)
    .map((text) => ({ preset: /^Executing .*: test preset "(.+)"$/m.exec(text)?.[1], text }))
    .filter(({ preset }) => preset);
  if (steps.length > 1) refuse("the workflow has more than one test step");
  const [{ preset, text } = { text: "" }] = steps;
  const build = /^Test project (.+)$/m.exec(text)?.[1];
  // The last line of each number counts: a repeated test has several, and two tests can have the same name.
  const tests = new Map();
  for (const [, number, name, state] of text.matchAll(
    /^ *(?:\d+\/\d+)? +Test +#(\d+): (.+) \.{3,} *(?:\*{3})?(\S.*?) +[\d.]+ sec(?: .*)?$/gm,
  ))
    tests.set(Number(number), { name, hasPassed: state === "Passed" });
  const passed = new Set([...tests].filter(([, { hasPassed }]) => hasPassed).map(([id]) => id));
  const others = [...tests.values()].filter(({ hasPassed }) => !hasPassed).map(({ name }) => name);
  if (!build || !passed.size)
    refuse("the preset ran no test (or hides it with output.quiet or output.debug)");
  return { preset, build, passed, others, ran: new Set(tests.keys()) };
}

// All tests of the build folder, also those that the preset leaves out. CTest numbers them in this order.
function allTests({ build, preset }, env) {
  const list = (...args) =>
    JSON.parse(read("ctest", [...args, "--show-only=json-v1"], { env })).tests;
  // The configuration of the preset decides which tests exist.
  const config = list("--preset", preset)[0]?.config;
  return list("--test-dir", build, ...(config ? ["-C", config] : [])).map((test, index) => ({
    ...test,
    number: index + 1,
  }));
}

// The words of a command as the shell passes them on.
const wordsOf = (command) =>
  (command.match(/(?:\\.|"(?:\\.|[^"\\])*"|'[^']*'|[^\s"'\\])+/g) ?? []).map((word) =>
    word.replaceAll(
      /\\(.)|"((?:\\.|[^"\\])*)"|'([^']*)'/g,
      (_, one, double, single) => one ?? single ?? double.replaceAll(/\\(["\\$`])/g, "$1"),
    ),
  );

// Sanitizers that a compiler command switches on, and those it leaves out.
export function sanitizers(command) {
  const [on, off] = [new Set(), new Set()];
  for (const word of wordsOf(command)) {
    const [, no, names] = /^-f(no-)?sanitize=(.+)$/.exec(word) ?? [];
    for (const name of names?.split(",") ?? []) {
      if (no && name === "all") on.clear();
      (no ? on : off).delete(name);
      (no ? off : on).add(name);
    }
    if (/^-fsanitize-(?:ignorelist|blacklist)=/.test(word)) off.add(word.slice(2));
  }
  return { on, off };
}

const trackedSources = () =>
  [...trackedBelow(realpathSync("."))].filter(
    (file) => (UNIT.test(file) || HEADER.test(file)) && existsSync(file),
  );

// The files that Git knows in the whole repository, relative to the working directory.
export function trackedBelow(root) {
  const top = read("git", ["rev-parse", "--show-toplevel"], { cwd: root }).trim();
  const files = read("git", ["-C", top, "ls-files", "-z"]).split("\0").filter(Boolean);
  return new Set(files.map((file) => relative(root, join(realpathSync(top), file))));
}

export function counts(name, tracked, root) {
  if (!UNITY.test(name)) return UNIT.test(name) && tracked.has(name);
  const file = join(root, name);
  return [...readFileSync(file, "utf8").matchAll(/^#include "(.+)"$/gm)].some(([, path]) =>
    tracked.has(relative(root, realpathSync(resolve(dirname(file), path)))),
  );
}

// Which source files of this repository did the build compile, and how? Ninja knows every target, also one that
// CMake leaves out of compile_commands.json. Some of them were not built.
function compiled(build, root) {
  const tracked = trackedBelow(root);
  const own = JSON.parse(read("ninja", ["-C", build, "-t", "compdb", "-x"]))
    .filter(
      ({ directory, file, output }) =>
        /\.(?:o|obj)$/.test(output) &&
        existsSync(resolve(directory, output)) &&
        existsSync(resolve(directory, file)),
    )
    .map((entry) => ({
      ...entry,
      name: relative(root, realpathSync(resolve(entry.directory, entry.file))),
    }))
    .filter(({ name }) => counts(name, tracked, root));
  if (!own.length) refuse("the preset built no source file of this repository");
  return own;
}

function instrumented(kind, step, env) {
  const { build, passed, ran } = step;
  const needed = kind === "asan" ? ["address", "undefined"] : ["thread"];
  const left = new Set();
  for (const { name, command } of compiled(build, realpathSync("."))) {
    const { on, off } = sanitizers(command);
    const missing = needed.filter((sanitizer) => !on.has(sanitizer));
    if (missing.length) refuse(`${name} was built without ${missing.join(" and ")}`);
    for (const check of off) left.add(check);
  }
  const tests = allTests(step, env).filter(({ number }) => ran.has(number));
  const settings = [];
  // A test that was skipped may have run before, so its options count too.
  for (const test of tests) {
    const words = (test.properties ?? [])
      .filter(({ name }) => /^ENVIRONMENT(?:_MODIFICATION)?$/.test(name))
      .flatMap(({ value }) => value)
      .concat(test.command ?? []);
    if (words.some(replacesReports)) refuse(`the test ${test.name} replaces the sanitizer options`);
    settings.push(...words.filter((word) => /^\w*SAN_OPTIONS=/.test(word)));
  }
  const programs = new Set();
  const elsewhere = [];
  for (const test of tests.filter(({ number }) => passed.has(number))) {
    const file = resolve(build, startedBy(test.command ?? []) ?? ".");
    if (isOwnProgram(build, file)) programs.add(file);
    else elsewhere.push(test.name);
  }
  if (!programs.size) refuse("no passed test starts a program of this build");
  for (const program of programs) {
    const loads = (...args) => read("nm", [...args, program]).includes(`__${kind}_init`);
    // A stripped program keeps only its dynamic symbols.
    if (!loads() && !(process.platform === "linux" && loads("-D")))
      refuse(`${relative(build, program)} was linked without ${kind}`);
  }
  const spared = trackedSources().filter((file) =>
    SANITIZER_ATTRIBUTE.test(readFileSync(file, "utf8")),
  );
  return { programs: programs.size, left: [...left], spared, elsewhere, settings };
}

// The program that a test starts, also behind "cmake -E env NAME=value".
export function startedBy(words) {
  const isEnv = /^cmake/.test(basename(words[0] ?? "")) && words[1] === "-E" && words[2] === "env";
  if (!isEnv) return words[0];
  let index = 3;
  while (/^(?:--.*|[^=]+=.*)$/.test(words[index] ?? ""))
    index += words[index] === "--modify" ? 2 : 1;
  return words[index];
}

function isOwnProgram(build, file) {
  if (!existsSync(file) || !statSync(file).isFile()) return false;
  const real = realpathSync(file);
  if (!inside(realpathSync(build), real) || real.includes(`${sep}vcpkg_installed${sep}`))
    return false;
  // Every test asks, and a test program can be large.
  const start = Buffer.alloc(4);
  const handle = openSync(real);
  readSync(handle, start);
  closeSync(handle);
  return BINARY.includes(start.toString("hex"));
}

// Would this setting of one test send the reports elsewhere? Adding to the options is fine.
export function replacesReports(word) {
  if (/^\w*SAN_OPTIONS=.*log_path=|^--unset=\w*SAN_OPTIONS$/.test(word)) return true;
  const adds = /^\w+=(?:string|path_list|cmake_list)_(?:append|prepend):/;
  return /^(?:ASAN|UBSAN|TSAN)_OPTIONS=/.test(word) && !adds.test(word);
}

// CTest resolves the preset itself: does a test still get the report path? Returns the options that it gets.
function reportPaths(preset, options, scratch, env) {
  const script = join(scratch, "options.cmake");
  const target = join(scratch, "options.txt");
  const names = [...Object.keys(options), "LSAN_OPTIONS"];
  const fields = names.map((name) => `"$ENV{${name}}"`).join(" ");
  writeFileSync(
    script,
    `foreach(value ${fields})\n  file(APPEND "${target}" "\${value}\\n")\nendforeach()\n`,
  );
  read("ctest", ["--preset", preset, "-S", script], { env });
  const values = readFileSync(target, "utf8").split("\n").slice(0, names.length);
  names.forEach((name, index) => {
    const last = [...values[index].matchAll(/(?:^|[:, ])log_path=([^:, ]*)/g)].at(-1)?.[1];
    if (last !== options[name])
      refuse(`the test preset ${preset} replaces ${name}: end it with $penv{${name}}`);
  });
  return names.map((name, index) => `${name}=${values[index]}`);
}

// Apple's AddressSanitizer looks for leaks only when it is told to.
export function leakCheckOff(settings, platform = process.platform) {
  const values = settings.flatMap((text) => [...text.matchAll(/detect_leaks=(\w+)/g)]);
  const isOff = ([, value]) => ["0", "false", "no"].includes(value);
  return values.some(isOff) || (platform === "darwin" && !values.length);
}

// What the options leave out, for the result. An option that nobody checked could hide a finding, so it is refused.
export function weaker(settings) {
  const notes = new Set();
  const start =
    /^(\w*)SAN_OPTIONS=(?:(?:set|(?:string|path_list|cmake_list)_(?:append|prepend)):)?/;
  for (const text of settings)
    for (const [, name, value] of text
      .replace(start, "")
      .matchAll(/([^\s:,=]+)=("[^"]*"|'[^']*'|[^\s:,]*)/g)) {
      if (name === "print_suppressions" && /^(?:1|true|yes)$/.test(value)) continue;
      if (!HARMLESS.test(name) && !WEAKER.test(name))
        refuse(`the sanitizer option ${name}=${value} could hide a finding`);
      const isStricter = /^(?:detect|check|strict)_/.test(name) && /^(?:1|true|yes)$/.test(value);
      if (WEAKER.test(name) && name !== "detect_leaks" && !isStricter)
        notes.add(`${name}=${value}`);
      // These two never say which suppressions they used.
      const own = start.exec(text)?.[1];
      if (name === "suppressions" && (own === "UB" || own === "A"))
        notes.add(`${own}San suppressions`);
    }
  return [...notes];
}

// Returns whether a suppression was used. Anything else in a report file counts as a fault.
export function findings(folder, log) {
  const reports = readdirSync(folder)
    .map((name) => plain(readFileSync(join(folder, name), "utf8")))
    .map((text) => ({ text, rest: text.replaceAll(REFUSED_ALLOCATION, "") }))
    // An empty report counts: the sanitizer had something to say.
    .filter(({ text, rest }) => !text || rest)
    .map(({ rest }) => rest);
  const faults = reports.filter((text) => !SUPPRESSED.some((table) => table.test(text)));
  if (FINDING.test(plain(log))) faults.push(plain(log));
  if (faults.length) {
    const text = faults.join("\n");
    console.log(text);
    const first = firstFinding(text) ?? text.slice(0, 500).trim();
    refuse(`a sanitizer reported a fault although the tests passed: ${first}`);
  }
  return reports.length > 0;
}

// Counts, not a percentage: 9,999 of 10,000 lines is not 100 %.
export function covered(files, units, summary) {
  const measured = summary.files.filter((row) => row.line_total > 0);
  const rows = new Map(measured.map((row) => [row.filename, row]));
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
  const macros = trackedSources().filter((file) => HIDING_HINT.test(readFileSync(file, "utf8")));
  const gcov = cached(build, "COVERAGE_COMMAND");
  if (!gcov || gcov.endsWith("NOTFOUND")) refuse("the preset sets no COVERAGE_COMMAND");
  // The counters of an earlier run would add to those of this one.
  const born = readdirSync(build, { recursive: true })
    .filter((name) => name.endsWith(".gcda"))
    .map((name) => [name, statSync(join(build, name)).birthtimeMs]);
  const old = born.find(([, time]) => time < started)?.[0];
  if (old) refuse(`${old} is older than this run: use a new build folder`);
  // CTest starts its log with the first test.
  const early = born.filter(([, time]) => time < statSync(logPath(build)).birthtimeMs);
  const own = compiled(build, root);
  for (const { name, command } of own) {
    const words = wordsOf(command);
    const flag =
      words.find((word) => HIDING_FLAG.test(word)) ?? HIDING_ATTRIBUTE.exec(command)?.[0];
    if (flag) refuse(`${name} is built with ${flag}, which hides code from the coverage`);
    const debug = words.find((word) => word.startsWith("-fdebug-prefix-map="));
    if (debug && !macros.includes(debug)) macros.push(debug);
  }
  const units = new Set(
    own
      .filter(({ directory, output }) =>
        existsSync(resolve(directory, output).replace(/\.(?:o|obj)$/, ".gcno")),
      )
      .map(({ name }) => name),
  );
  const summary = join(scratch, "summary.json");
  const config = join(scratch, "gcovr.cfg");
  writeFileSync(config, "");
  const escaped = (path) => path.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
  const args = ["--config", config, "--root", root, "--gcov-executable", gcov]
    // A template line counts once, whatever number of types use it.
    .concat(["--no-markers", "--exclude-noncode-lines", "--merge-lines"])
    .concat(["--gcov-exclude-directories", ".*/CMakeFiles/[0-9][0-9.]*(/.*)?$"])
    .concat(["--json-summary", summary, "--txt", "-"])
    .concat(folders.flatMap((folder) => ["--filter", `${escaped(realpathSync(folder))}/`]))
    .concat([build]);
  const run = spawnSync(tool, args, { stdio: "inherit" });
  if (run.status !== 0) refuse(`gcovr failed with exit code ${run.status}`);
  return {
    ...covered(files, units, JSON.parse(readFileSync(summary, "utf8"))),
    macros,
    early: early.map(([name]) => basename(name, ".gcda")),
  };
}

const logPath = (build) => join(build, "Testing", "Temporary", "LastTest.log");

// Only the log of this run counts.
export function logOf(build, started) {
  const file = statSync(logPath(build), { throwIfNoEntry: false });
  if (!file || file.mtimeMs < Math.floor(started / 1000) * 1000)
    refuse("CTest left no log of this run");
  return readFileSync(logPath(build), "utf8");
}

export function checkNinja(build, env, which = whichIn(env)) {
  const generator = cached(build, "CMAKE_GENERATOR");
  if (generator !== "Ninja") refuse(`the preset builds with ${generator}, not with Ninja`);
  toolPath("ninja", env, which, cached(build, "CMAKE_MAKE_PROGRAM"));
}

async function workflow(preset, env) {
  // Its own process group: a signal then ends the build and the tests as well.
  running = spawn("cmake", ["--workflow", "--preset", preset], {
    env,
    detached: true,
    stdio: ["ignore", "pipe", "inherit"],
  });
  const chunks = [];
  running.stdout.on("data", (chunk) => {
    chunks.push(chunk);
    process.stdout.write(chunk);
  });
  const [status] = await once(running, "close");
  running = undefined;
  return { status, output: Buffer.concat(chunks).toString() };
}

export const check = async (env) =>
  await withFolder(env.RUNNER_TEMP, "cpp-check-", (scratch) => checkIn(scratch, env));

async function checkIn(scratch, env) {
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

  const reports = mkdtempSync(join(scratch, "reports-"));
  const paths = Object.fromEntries(
    ["ASAN", "UBSAN", "TSAN"].map((name) => [`${name}_OPTIONS`, join(reports, name.toLowerCase())]),
  );
  // The caller's own options stay, the report path comes last. TSan names used suppressions only on request.
  const options = Object.entries(paths).map(([name, path]) => [
    name,
    `${env[name] ? `${env[name]}:` : ""}print_suppressions=1:log_path=${path}`,
  ]);
  const own = { ...env, ...Object.fromEntries(options) };
  const started = Date.now();
  const { status, output } = await workflow(preset, own);
  if (status !== 0) {
    const texts = readdirSync(reports).map((name) => readFileSync(join(reports, name), "utf8"));
    console.log(texts.join("\n"));
    const build = [...output.matchAll(/^Test project (.+)$/gm)].at(-1)?.[1];
    if (build && existsSync(logPath(build))) texts.push(readFileSync(logPath(build), "utf8"));
    const finding = firstFinding(plain(texts.join("\n")));
    refuse(`the workflow preset ${preset} failed${finding ? `: ${finding}` : ""}`);
  }
  const step = testStep(output);
  const { build, passed, others, ran } = step;
  // Read it now: the later ctest calls write a new one. They wait for the coverage, which looks at its age.
  const log = logOf(build, started);
  checkNinja(build, env);

  const notes = others.length ? [`Not run: ${others.join(", ")}`] : [];
  const leftOut = () => {
    const rest = allTests(step, own).filter(({ number }) => !ran.has(number));
    if (rest.length)
      notes.push(`Left out by the preset: ${rest.map(({ name }) => name).join(", ")}`);
  };
  if (kind === "coverage") {
    const result = coverage(build, sources, scratch, tools.gcovr, started);
    const { lines, unmeasured, macros, early } = result;
    leftOut();
    if (early.length) notes.push(`Also counted while building: ${early.join(", ")}`);
    if (macros.length) notes.push(`Can hide code from the coverage: ${macros.join(", ")}`);
    if (unmeasured.length) notes.push(`Without a measured line: ${unmeasured.join(", ")}`);
    return [
      `${lines} lines (a template line counts once), all covered by ${passed.size} test(s)`,
      ...notes,
    ].join(". ");
  }
  const { programs, left, spared, elsewhere, settings } = instrumented(kind, step, own);
  settings.push(...reportPaths(step.preset, paths, scratch, own));
  leftOut();
  if (kind === "asan" && leakCheckOff(settings)) notes.push("Leak check off");
  const less = weaker(settings);
  if (less.length) notes.push(`Weaker options: ${less.join(", ")}`);
  if (elsewhere.length) notes.push(`Starts no program of this build: ${elsewhere.join(", ")}`);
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
    if (reason) lines.push(`- ${kind}, ${presets.length ? "left out" : "not checked"}: ${reason}`);
    expected += presets.length;
  }
  if (!expected) refuse("no check ran at all: every list is empty");
  if (results.length !== expected) refuse(`${results.length} results for ${expected} jobs`);
  return lines;
}
