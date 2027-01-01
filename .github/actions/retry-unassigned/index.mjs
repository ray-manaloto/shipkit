import assert from "node:assert/strict";
import { appendFileSync, readFileSync } from "node:fs";
import { get, write } from "../github.mjs";
import { report, retryWithWaits } from "./policy.mjs";

const env = process.env;
assert.equal(env.GITHUB_EVENT_NAME, "workflow_run");
const { workflow_run: run, repository } = JSON.parse(readFileSync(env.GITHUB_EVENT_PATH, "utf8"));
assert.equal(env.GITHUB_REF, "refs/heads/" + repository.default_branch);
assert.equal(run.head_repository.full_name, env.GITHUB_REPOSITORY);
if (env.REPORT_PR) {
  const pr = Number(env.REPORT_PR);
  assert(Number.isSafeInteger(pr) && pr >= 0);
  report(run, pr, get, write, env.MAX_ATTEMPTS);
  appendFileSync(env.GITHUB_OUTPUT, "exhausted=true\n");
  console.error("::error::Hosted runner attempt limit reached. See the tracking issue.");
  process.exitCode = 1;
} else {
  const result = await retryWithWaits(run, env, get, (route, data) => {
    write(route, data);
    console.log(`Requested ${route} for run ${run.id}, attempt ${run.run_attempt}.`);
  });
  if (result?.exhausted) appendFileSync(env.GITHUB_OUTPUT, `pr=${result.pr}\n`);
}
