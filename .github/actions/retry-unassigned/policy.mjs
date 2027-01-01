// Moved from toolchains/ci/retry_macos.py (PRs #8 and #10).
import assert from "node:assert/strict";

const MAX_ATTEMPTS = 48;
const NO_RUNNER = "The job was not acquired by Runner of type hosted";
const positive = (id) => Number.isSafeInteger(id) && id > 0;

function attemptLimit(input = "6") {
  const n = Number(input);
  assert(
    positive(n) && n <= MAX_ATTEMPTS && String(n) === input,
    `max_attempts must be a whole number from 1 to ${MAX_ATTEMPTS}`,
  );
  return n;
}

function names(input) {
  const list = JSON.parse(input || "[]");
  assert(
    Array.isArray(list) && list.every((name) => typeof name === "string" && name.trim()),
    "Expected a JSON array of names",
  );
  return list;
}

// started_at is set even while GitHub is searching for a runner. A queued
// cancellation alone can also mean a newer push superseded this run.
export function unassigned(job, get) {
  return (
    positive(job.id) &&
    job.status === "completed" &&
    job.conclusion === "cancelled" &&
    Array.isArray(job.steps) &&
    job.steps.length === 0 &&
    job.runner_id === 0 &&
    !job.runner_name &&
    Array.isArray(job.labels) &&
    job.labels.length > 0 &&
    job.labels.every(
      (label) => typeof label === "string" && label.trim() && label.toLowerCase() !== "self-hosted",
    ) &&
    get(`check-runs/${job.id}/annotations`).some(
      (note) =>
        note.path === ".github" &&
        note.annotation_level === "failure" &&
        note.message.startsWith(NO_RUNNER),
    )
  );
}

function canRetry(run, env, get) {
  const skipped = names(env.SKIPPED);
  const aggregates = names(env.AGGREGATES);
  const { jobs, total_count } = get(
    `actions/runs/${run.id}/attempts/${run.run_attempt}/jobs?per_page=100`,
  );
  // A newer push can cancel a waiting run before GitHub creates its jobs.
  if (run.conclusion === "cancelled" && jobs.length === 0 && total_count === 0) return false;
  assert(
    jobs.length &&
      jobs.length === total_count &&
      new Set(jobs.map((job) => job.id)).size === total_count &&
      jobs.every((job) => positive(job.id) && job.status === "completed"),
    "Incomplete job list. Refusing to retry.",
  );

  for (const name of aggregates) {
    assert(
      jobs.filter((job) => job.name === name).length === 1,
      `Expected exactly one aggregate job named ${JSON.stringify(name)}`,
    );
  }

  // GitHub reruns all failed jobs and their dependents. An always() gate
  // can fail because a prerequisite got no runner. It cannot justify a retry.
  let missingRunner = false;
  for (const job of jobs) {
    if (job.conclusion === "success") continue;
    if (job.conclusion === "skipped" && skipped.includes(job.name)) continue;
    if (
      job.run_id !== run.id ||
      job.run_attempt !== run.run_attempt ||
      job.head_sha !== run.head_sha
    )
      return false;
    if (job.conclusion === "failure" && aggregates.includes(job.name)) continue;
    if (!unassigned(job, get)) return false;
    missingRunner = true;
  }
  return missingRunner;
}

function attempts(run, get) {
  // Separate publications can use the same recipe commit with different
  // dispatch inputs. Only a newer attempt of this run can supersede it.
  if (run.event === "workflow_dispatch") return run.run_attempt;

  // Reopening a PR can create a fresh run ID with run_attempt=1 on the same
  // commit. Count every attempt of this workflow on that head, even across IDs.
  const { workflow_runs: runs, total_count } = get(
    `actions/workflows/${run.workflow_id}/runs?head_sha=${run.head_sha}&per_page=100`,
  );
  assert(
    runs.length === total_count &&
      new Set(runs.map((r) => r.id)).size === total_count &&
      runs.every(
        (r) =>
          positive(r.id) &&
          positive(r.run_number) &&
          positive(r.run_attempt) &&
          r.workflow_id === run.workflow_id &&
          r.head_sha === run.head_sha,
      ),
    "Incomplete workflow history. Refusing to retry.",
  );
  const same = runs.filter((r) => r.head_repository?.full_name === run.head_repository.full_name);
  const sameTrigger = same.filter(
    (r) => r.head_branch === run.head_branch && r.event === run.event,
  );
  const current = sameTrigger.find((r) => r.id === run.id);
  if (
    current?.run_attempt !== run.run_attempt ||
    sameTrigger.some((r) => r.run_number > current.run_number)
  )
    return;
  return same.reduce((sum, r) => sum + r.run_attempt, 0);
}

export function upgradeLogin(slug) {
  assert(typeof slug === "string" && slug && slug === slug.trim(), "Invalid upgrade App slug");
  assert(!slug.endsWith("[bot]"), "Pass the upgrade App slug without the [bot] suffix");
  return slug + "[bot]";
}

// A null auto_merge also describes a deliberate hold. Check this before
// dispatch and again just before arming, using pull-requests: read.
export function canRecover(pr, get) {
  const query = `query($id: ID!) {
    node(id: $id) {
      ... on PullRequest {
        headRefOid state isDraft autoMergeRequest { enabledAt }
        timelineItems(last: 1, itemTypes: [AUTO_MERGE_ENABLED_EVENT, AUTO_MERGE_DISABLED_EVENT]) {
          nodes { __typename ... on AutoMergeDisabledEvent { actor { ... on Bot { id } } } }
        }
      }
    }
  }`;
  const { node } = get("graphql", "-f", `query=${query}`, "-f", `id=${pr.node_id}`).data;
  if (
    node.headRefOid !== pr.head.sha ||
    node.state !== "OPEN" ||
    node.isDraft !== false ||
    node.autoMergeRequest !== null
  )
    return false;
  const { nodes } = node.timelineItems;
  if (!Array.isArray(nodes)) return false;
  // An upgrade can disarm its own previous tip before publishing a new one.
  // REST and GraphQL spell bot logins differently but share the node ID.
  return (
    nodes.length === 0 ||
    (nodes.length === 1 &&
      nodes[0]?.__typename === "AutoMergeDisabledEvent" &&
      typeof pr.user.node_id === "string" &&
      nodes[0].actor?.id === pr.user.node_id)
  );
}

export function retry(run, env, get, post) {
  const limit = attemptLimit(env.MAX_ATTEMPTS);
  const repo = env.GITHUB_REPOSITORY;
  if (
    run.status !== "completed" ||
    run.path !== ".github/workflows/" + env.WORKFLOW ||
    run.head_repository?.full_name !== repo ||
    !run.head_branch ||
    !positive(run.id) ||
    !positive(run.workflow_id) ||
    !positive(run.run_attempt) ||
    !/^[a-f0-9]{40}$/.test(run.head_sha)
  )
    return;

  const isPr = run.event === "pull_request";
  if (
    !isPr &&
    !(run.event === "push" && run.head_branch === "main") &&
    !(run.event === "workflow_dispatch" && env.ALLOW_DISPATCH === "true")
  )
    return;

  const group = names(env.UPGRADE_GROUPS).find(
    (name) => run.head_branch === "mise/upgrade-" + name,
  );
  const recover = isPr && run.conclusion === "success" && group;
  if (!recover) {
    if (!["failure", "cancelled"].includes(run.conclusion)) return;
    if (!canRetry(run, env, get)) return;
  }

  // Re-read the run and head after classification. Late deliveries, a
  // concurrent manual retry and a moved/closed PR must all be harmless.
  const count = attempts(run, get);
  if (!count) return;
  const root = `actions/runs/${run.id}`;
  const live = get(root);
  if (
    live.id !== run.id ||
    live.workflow_id !== run.workflow_id ||
    live.event !== run.event ||
    live.head_branch !== run.head_branch ||
    live.status !== "completed" ||
    live.run_attempt !== run.run_attempt ||
    live.conclusion !== run.conclusion ||
    live.head_sha !== run.head_sha
  )
    return;
  let pr;
  if (isPr) {
    if (run.pull_requests.length !== 1 || !positive(run.pull_requests[0].number)) return;
    pr = get(`pulls/${run.pull_requests[0].number}`);
    if (
      pr.number !== run.pull_requests[0].number ||
      pr.state !== "open" ||
      pr.head.repo?.full_name !== repo ||
      pr.head.ref !== run.head_branch ||
      pr.head.sha !== run.head_sha
    )
      return;
  } else {
    const branch = get("branches/" + encodeURIComponent(run.head_branch));
    if (branch.commit.sha !== run.head_sha) return;
  }

  if (recover) {
    // Only the existing upgrade workflow can obtain the upgrade App token.
    if (
      pr.auto_merge !== null ||
      pr.user.type !== "Bot" ||
      pr.user.login !== upgradeLogin(env.EXPECTED_APP_SLUG) ||
      pr.base.repo.full_name !== repo ||
      pr.base.ref !== "main" ||
      !canRecover(pr, get)
    )
      return;
    post("actions/workflows/mise-upgrade.yml/dispatches", {
      ref: "main",
      inputs: { group, recover_sha: run.head_sha },
    });
    return;
  }
  if (count >= limit) return { exhausted: true, pr: pr?.number ?? 0 };
  post(`${root}/rerun-failed-jobs`);
}

// The board imports open repository issues. A separate job holds only
// issues:write, and a redelivered completion can repair a missing comment.
export function report(run, pr, get, write, maxAttempts) {
  const limit = attemptLimit(maxAttempts);
  const scope =
    run.event === "workflow_dispatch"
      ? `run ${run.id}`
      : `workflow ${run.workflow_id}, ${run.head_sha}`;
  const title = (n) => `No hosted runner after ${n} attempt${n === 1 ? "" : "s"} (${scope})`;
  // Keep the first issue and its original limit even if the caller changed
  // the budget between deliveries. Only accept exact titles for this scope.
  const titles = new Map(Array.from({ length: MAX_ATTEMPTS }, (_, i) => [title(i + 1), i + 1]));
  const url = `https://github.com/${run.head_repository.full_name}/actions/runs/${run.id}`;
  const byActions = (item) => item.user?.id === 41898282;
  const list = (route) => get(route, "--paginate", "--slurp").flat();
  const existing = list("issues?state=all&creator=github-actions%5Bbot%5D&per_page=100").find(
    (item) => !item.pull_request && byActions(item) && titles.has(item.title),
  );
  const issue =
    existing ??
    write("issues", {
      title: title(limit),
      body: `[CI run](${url})${pr ? " on #" + pr : ""} could not acquire a hosted runner. Check capacity and the current head before retrying the unassigned jobs manually.`,
    });
  // A manual retry may exhaust the same head again after the issue was
  // closed. Redelivering an older completion must respect that closure.
  if (issue.state === "closed" && Date.parse(run.updated_at) > Date.parse(issue.closed_at))
    write(`issues/${issue.number}`, { state: "open" }, "PATCH");
  if (pr) {
    const reported = titles.get(existing?.title) ?? limit;
    const body = `Automatic restarts stopped at the ${reported}-attempt limit for ${run.head_sha}. See #${issue.number} for the run and next steps.`;
    const route = `issues/${pr}/comments`;
    if (!list(route + "?per_page=100").some((c) => byActions(c) && c.body === body))
      write(route, { body });
  }
}
