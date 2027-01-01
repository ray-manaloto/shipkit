// index.mjs: run one check and leave its result. index.mjs finish: compare all results with the lists.
import {
  appendFileSync,
  existsSync,
  mkdirSync,
  readFileSync,
  readdirSync,
  writeFileSync,
} from "node:fs";
import { join } from "node:path";
import { check, finish, KINDS, Refused } from "./check.mjs";

const { env } = process;
const byKind = (prefix) =>
  Object.fromEntries(KINDS.map((kind) => [kind, env[`${prefix}_${kind.toUpperCase()}`]]));

try {
  let summary;
  if (process.argv[2] === "finish") {
    // Without any job there is no folder; finish() then misses the results that the lists ask for.
    const names = existsSync(env.RESULTS) ? readdirSync(env.RESULTS, { recursive: true }) : [];
    const results = names
      .filter((name) => name.endsWith(".json"))
      .map((name) => {
        let result;
        try {
          result = JSON.parse(readFileSync(join(env.RESULTS, name), "utf8"));
        } catch {}
        if (!result) throw new Refused(`${name} holds no result`);
        return result;
      });
    summary = finish({
      lists: byKind("LIST"),
      reasons: byKind("NONE"),
      jobs: byKind("JOB"),
      results,
    });
  } else {
    const { KIND: kind, PRESET: preset } = env;
    const result = await check(env);
    // One folder per check: a job can run several. The path is the one inside a container job.
    const folder = join(env.RUNNER_TEMP, "cpp-check-result", `${kind}-${preset}`);
    mkdirSync(folder, { recursive: true });
    writeFileSync(join(folder, `${kind}-${preset}.json`), JSON.stringify({ kind, preset, result }));
    if (env.GITHUB_OUTPUT) appendFileSync(env.GITHUB_OUTPUT, `result=${folder}\n`);
    summary = [`- ${kind} \`${preset}\`: ${result}`];
  }
  console.log(summary.join("\n"));
  if (env.GITHUB_STEP_SUMMARY) appendFileSync(env.GITHUB_STEP_SUMMARY, `${summary.join("\n")}\n`);
} catch (error) {
  if (!(error instanceof Refused)) throw error;
  const text = error.message.replace(/%/g, "%25").replace(/\r/g, "%0D").replace(/\n/g, "%0A");
  console.log(`::error title=C++ check::${text}`);
  if (env.GITHUB_OUTPUT && process.argv[2] !== "finish")
    appendFileSync(env.GITHUB_OUTPUT, `refusal=${error.message.split("\n")[0]}\n`);
  process.exitCode = 1;
}
