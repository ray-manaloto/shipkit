import assert from "node:assert/strict";
import { canRecover, unassigned, upgradeLogin } from "../retry-unassigned/policy.mjs";

function names(value) {
  const list = JSON.parse(value);
  assert(
    Array.isArray(list) && list.length && list.every((s) => typeof s === "string" && s.trim()),
    "Missing pins or checks",
  );
  return list;
}

// The App's push preserves auto-merge. Re-read the PR on each side of publication.
export function decide(
  phase,
  {
    GITHUB_REPOSITORY: repo,
    GROUP,
    EXPECTED_APP_SLUG,
    APP_SLUG,
    PINS,
    CHECKS,
    RECOVER_SHA,
    RETRY_UNASSIGNED,
    AUTO_MERGE,
    MERGE_METHOD,
  },
  get,
  merge,
) {
  assert(phase === "disarm" || phase === "arm", "Unknown phase");
  assert(AUTO_MERGE === "true" || AUTO_MERGE === "false", "auto_merge must be true or false");
  assert(
    ["squash", "merge", "rebase"].includes(MERGE_METHOD),
    "merge_method must be squash, merge or rebase",
  );
  const pins = names(PINS),
    checks = names(CHECKS);
  const retries = RETRY_UNASSIGNED === "true";
  assert(!RECOVER_SHA || (retries && phase === "arm"), "Recovery requires the retry listener");
  // Recovery only arms. Fail, so that the listener's needless dispatches are noticed.
  assert(
    !RECOVER_SHA || AUTO_MERGE === "true",
    "auto_merge is false: nothing to recover. Leave this group out of the listener's upgrade_groups",
  );
  const login = upgradeLogin(EXPECTED_APP_SLUG);
  assert(APP_SLUG === EXPECTED_APP_SLUG, "Unexpected upgrade App");
  assert(/^vcpkg-[a-z0-9]+(-[a-z0-9]+)*$/.test(GROUP), "Unexpected group");
  const branch = "mise/upgrade-" + GROUP;
  const pulls = get(`pulls?state=open&head=${repo.split("/")[0]}:${branch}&per_page=2`);
  assert(Array.isArray(pulls) && pulls.length <= 1, "Ambiguous upgrade PR");
  if (pulls.length === 0) return;
  const { number } = pulls[0];
  assert(Number.isSafeInteger(number) && number > 0, "Missing PR number");
  const pr = get(`pulls/${number}`);
  assert(
    pr.state === "open" &&
      pr.number === number &&
      pr.base.repo.full_name === repo &&
      pr.base.ref === "main" &&
      pr.head.repo.full_name === repo &&
      pr.head.ref === branch &&
      pr.user.type === "Bot" &&
      pr.user.login === login,
    "Unexpected PR origin",
  );

  // A request appearing during publication was never authorized for this tip.
  assert(Object.hasOwn(pr, "auto_merge"), "Missing auto-merge state");
  // Recovery never publishes or disarms. Another run may already have armed
  // this PR, or replaced the commit whose CI completion triggered us.
  if (RECOVER_SHA && (pr.head.sha !== RECOVER_SHA || pr.auto_merge !== null)) return;
  if (pr.auto_merge !== null) {
    merge(number, "--disable-auto");
    assert(get(`pulls/${number}`).auto_merge === null, "PR still armed");
    assert(phase === "disarm", "PR unexpectedly armed during publication");
  }
  if (phase === "disarm") return;

  assert(pr.draft === false && pr.commits === 1, "Ineligible PR");
  const { sha } = pr.head;
  assert(/^[a-f0-9]{40}$/.test(sha), "Missing PR head");
  const tip = get(`commits/${sha}`);
  const trailers = tip.commit.message.trimEnd().split("\n");
  assert(
    tip.sha === sha &&
      tip.parents.length === 1 &&
      trailers.at(-3) === "Mise-Upgrade-Group: " + GROUP &&
      trailers.at(-2) === "Mise-Upgrade-Branch: " + branch &&
      trailers.at(-1) === "Mise-Upgrade-Tree: " + tip.commit.tree.sha,
    "Expected mise's own commit",
  );
  assert(
    tip.files.length > 0 &&
      tip.files.length === pr.changed_files &&
      tip.files.every((file) => file.status === "modified" && pins.includes(file.filename)),
    "Unexpected change",
  );

  // gh --auto may merge immediately if main is unprotected. Require every
  // named check from GitHub Actions, even when no run has been created yet.
  const rules = get("rules/branches/main");
  const required = rules
    .filter((rule) => rule.type === "required_status_checks")
    .flatMap((rule) => rule.parameters.required_status_checks);
  const actions = 15368;
  assert(
    checks.every((name) =>
      required.some((r) => r.context === name && r.integration_id === actions),
    ),
    "Missing required GitHub Actions checks",
  );
  const pages = get(`commits/${sha}/check-runs?per_page=100`, "--paginate", "--slurp");
  const runs = pages.flatMap((page) => page.check_runs);
  assert(
    pages.length &&
      pages.every((page) => page.total_count === runs.length) &&
      new Set(runs.map((run) => run.id)).size === runs.length,
    "Incomplete checks",
  );
  for (const run of runs) {
    if (
      !checks.includes(run.name) ||
      run.app.id !== actions ||
      run.status !== "completed" ||
      run.conclusion === "success"
    )
      continue;
    // The verified main rules still require the restarted check to pass.
    if (
      retries &&
      run.conclusion === "cancelled" &&
      run.head_sha === sha &&
      Number.isSafeInteger(run.id)
    ) {
      const job = get(`actions/jobs/${run.id}`);
      if (
        job.id === run.id &&
        job.head_sha === sha &&
        job.name === run.name &&
        unassigned(job, get)
      )
        continue;
    }
    assert.fail("Check did not pass: " + run.name);
  }
  if (RECOVER_SHA && !canRecover(pr, get)) return;
  if (AUTO_MERGE === "false") {
    console.log(`Checked #${number} at ${sha}. auto_merge is false: no merge requested.`);
    return;
  }
  merge(number, "--auto", "--" + MERGE_METHOD, "--match-head-commit", sha);
}
