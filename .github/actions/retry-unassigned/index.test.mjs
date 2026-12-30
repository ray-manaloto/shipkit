// Port of toolchains/tests/test_retry_macos.py, including its REST projections.
import assert from "node:assert/strict";
import { test } from "node:test";
import { retry, report } from "./policy.mjs";
import trial from "./macos-jobs.json" with { type: "json" };
import recorded from "./shipkit.json" with { type: "json" };

function fixture() {
  const { run, attempt, pull, history, annotations } = structuredClone(recorded);
  // GitHub returned the archived run after #66 closed. Rewind only the PR
  // association, its state and the list of runs known at the time.
  pull.state = "open";
  run.pull_requests = [{ number: pull.number }];
  const newer = history.shift();
  const env = { GITHUB_REPOSITORY: run.head_repository.full_name, WORKFLOW: "ci.yml" };
  const job = attempt.jobs.find((j) => j.id === recorded.check.id);
  const live = { ...run };
  const branch = { commit: { sha: run.head_sha } };
  const timeline = { nodes: [] };
  const writes = [];
  const post = (...args) => writes.push(args);
  function get(path) {
    const root = `actions/runs/${run.id}`;
    if (path === `${root}/attempts/${run.run_attempt}/jobs?per_page=100`) return attempt;
    if (path === `check-runs/${job.id}/annotations`) return annotations;
    if (path === `actions/workflows/${run.workflow_id}/runs?head_sha=${run.head_sha}&per_page=100`)
      return {
        total_count: history.length,
        workflow_runs: history.map((item) => ({ ...run, ...item })),
      };
    if (path === root) return live;
    if (path === `pulls/${pull.number}`) return pull;
    if (path === "graphql")
      return {
        data: {
          node: {
            headRefOid: pull.head.sha,
            state: "OPEN",
            isDraft: false,
            autoMergeRequest: null,
            timelineItems: timeline,
          },
        },
      };
    if (path === "branches/main" || path === "branches/wt%2Fdarwin-stage1-trial") return branch;
    assert.fail("Unexpected GET " + path);
  }
  function check(expected = false) {
    const result = retry(run, env, get, post);
    assert.deepEqual(writes, expected ? [[`actions/runs/${run.id}/rerun-failed-jobs`]] : []);
    return result;
  }
  return {
    run,
    attempt,
    pull,
    history,
    annotations,
    newer,
    env,
    job,
    live,
    branch,
    timeline,
    get,
    post,
    writes,
    check,
  };
}

test("shipkit 52777683116 retries the unassigned job, not the whole run", () => {
  fixture().check(true);
});

test("a later run on the same head supersedes 52777683116 before it can retry", () => {
  const f = fixture();
  f.history.push(f.newer);
  f.check();
});

for (const [reason, change] of Object.entries({
  "mixed failure": (f) => (f.attempt.jobs[0].conclusion = "failure"),
  "job started": (f) => f.job.steps.push({ name: "Set up job" }),
  "missing steps": (f) => (f.job.steps = null),
  "assigned runner": (f) => (f.job.runner_id = 1),
  "named runner": (f) => (f.job.runner_name = "assigned"),
  "failed job": (f) => (f.job.conclusion = "failure"),
  "self-hosted": (f) => (f.job.labels = ["self-hosted", "macos-26"]),
  "missing labels": (f) => (f.job.labels = []),
  "manual cancellation": (f) => f.annotations.splice(0),
  "capacity notice only": (f) => f.annotations.shift(),
  "superseded in queue": (f) => f.annotations.splice(0, 2, ...trial.replaced),
  "no unique PR": (f) => (f.run.pull_requests = []),
  "ambiguous PR": (f) => f.run.pull_requests.push({ number: 7 }),
  "closed PR": (f) => (f.pull.state = "closed"),
  "moved head": (f) => (f.pull.head.sha = "a".repeat(40)),
  "fork run": (f) => (f.run.head_repository.full_name = "fork/tools"),
  "fork PR": (f) => (f.pull.head.repo.full_name = "fork/tools"),
  "wrong path": (f) => (f.run.path = ".github/workflows/other.yml"),
  "push off main": (f) => (f.run.event = f.live.event = "push"),
  "new attempt": (f) => f.live.run_attempt++,
  "new attempt in history": (f) => f.history[0].run_attempt++,
  "active attempt": (f) => (f.live.status = "in_progress"),
  "different head on run": (f) => (f.live.head_sha = "b".repeat(40)),
  "unexpected skipped sibling": (f) => (f.attempt.jobs[0].conclusion = "skipped"),
  "no failed jobs": (f) => (f.job.conclusion = "success"),
  "no run in history": (f) => f.history.shift(),
})) {
  test("no restart: " + reason, () => {
    const f = fixture();
    change(f);
    f.check();
  });
}

test("incomplete or inconsistent evidence cannot authorize a write", () => {
  for (const change of [
    (p) => Object.assign(p, { total_count: 0, jobs: [] }),
    (p) => (p.total_count = 101),
    (p) => (p.jobs[0].status = "queued"),
    (p) => (p.jobs[0] = p.jobs[1]),
  ]) {
    const f = fixture();
    change(f.attempt);
    assert.throws(() => retry(f.run, f.env, f.get, f.post), /Incomplete/);
    assert.deepEqual(f.writes, []);
  }
});

test("different hosted labels on PRs and the current main branch", () => {
  for (const label of ["ubuntu-26.04", "windows-latest", "xcode-27", "other-hosted-pool"]) {
    const f = fixture();
    f.run.event = f.live.event = "push";
    f.run.head_branch = f.live.head_branch = "main";
    f.job.labels = [label];
    f.check(true);
  }
  const f = fixture();
  f.run.event = f.live.event = "push";
  f.run.head_branch = f.live.head_branch = "main";
  f.branch.commit.sha = "b".repeat(40);
  f.check();
});

test("last allowed retry, then report after six attempts across run IDs", () => {
  for (const prior of [0, 1, 2]) {
    const f = fixture();
    f.attempt.jobs = [f.job];
    f.attempt.total_count = 1;
    f.run.conclusion = f.live.conclusion = "cancelled";
    f.run.run_attempt = f.live.run_attempt = f.job.run_attempt = f.history[0].run_attempt = 5;
    if (!prior) f.history.pop();
    else f.history[1].run_attempt = prior;
    const result = f.check(!prior);
    if (prior) assert.deepEqual(result, { exhausted: true, pr: 66 });
  }
  const f = fixture();
  f.run.run_attempt = f.live.run_attempt = f.job.run_attempt = f.history[0].run_attempt = 6;
  f.history.pop();
  assert.deepEqual(f.check(), { exhausted: true, pr: 66 });
  f.pull.state = "closed";
  assert.equal(f.check()?.exhausted, undefined);
});

test("a dispatch on this commit counts towards the same head limit", () => {
  const f = fixture();
  Object.assign(f.history[1], { event: "workflow_dispatch", run_attempt: 5 });
  assert.deepEqual(f.check(), { exhausted: true, pr: 66 });
});

test("malformed skip input cannot authorize a partial name match", () => {
  const f = fixture();
  Object.assign(f.attempt.jobs[0], { conclusion: "skipped", name: "Verify" });
  f.env.SKIPPED = '"Verify archives"';
  assert.throws(() => retry(f.run, f.env, f.get, f.post), /JSON array/);
  assert.deepEqual(f.writes, []);
});

function toolchains(n = 1) {
  const f = fixture();
  const data = structuredClone(trial);
  Object.assign(f.run, data.run, { run_attempt: n, conclusion: n === 5 ? "success" : "failure" });
  Object.assign(f.live, f.run);
  f.env.GITHUB_REPOSITORY = f.run.head_repository.full_name;
  f.env.WORKFLOW = "darwin-stage1-trial.yml";
  f.history.splice(0, 2, f.run);
  f.pull.number = 5;
  f.pull.head = { ...data.pull.head, repo: f.run.head_repository, ref: f.run.head_branch };
  Object.assign(f.branch, data.branch);
  const page = data.attempts[n - 1];
  const target = page.jobs.find((j) => j.conclusion === "cancelled") ?? page.jobs[0];
  Object.assign(f.job, target, { run_attempt: n, run_id: f.run.id, head_sha: f.run.head_sha });
  f.attempt.jobs = page.jobs.map((job) => (job === target ? f.job : job));
  f.attempt.total_count = page.total_count;
  f.annotations[0].message = data.unassigned[0].message;
  return f;
}

test("toolchains 52175732774 had four unassigned attempts followed by success", () => {
  for (let n = 1; n <= 5; n++) toolchains(n).check(n < 5);
});

test("recorded started cancellations, real failures and superseded jobs stay stopped", () => {
  for (const job of trial.shipkit) {
    const f = fixture();
    Object.assign(f.job, job);
    if (!job.steps.length) f.annotations.splice(0, 2, ...trial.replaced);
    f.check();
  }
});

test("trial dispatch must be enabled and still at the original branch tip", () => {
  const f = toolchains();
  f.run.event = f.live.event = "workflow_dispatch";
  f.check();
  f.env.ALLOW_DISPATCH = "true";
  f.branch.commit.sha = "d".repeat(40);
  f.check();
  f.branch.commit.sha = f.run.head_sha;
  f.check(true);
});

test("publish can skip its draft and dependent jobs, never a real failure or arbitrary skip", () => {
  const skips = [
    "Stage local draft",
    "Verify archives",
    "Test verified Mac archive",
    "Sign archives",
    "Publish release",
  ];
  for (const smoke of [true, false]) {
    const f = toolchains();
    Object.assign(f.run, {
      event: "workflow_dispatch",
      path: ".github/workflows/publish.yml",
      head_branch: "main",
    });
    Object.assign(f.live, f.run);
    const skipped = smoke ? [skips[0], ...skips.slice(3)] : skips;
    Object.assign(f.env, {
      WORKFLOW: "publish.yml",
      ALLOW_DISPATCH: "true",
      SKIPPED: JSON.stringify(skips),
    });
    if (smoke) f.job.name = skips[2];
    f.attempt.jobs.push(
      ...skipped.map((name, i) => ({
        id: i + 1,
        name,
        status: "completed",
        conclusion: "skipped",
      })),
    );
    f.attempt.total_count = f.attempt.jobs.length;
    const last = f.attempt.jobs.at(-1);
    last.name = "unexpected";
    f.check();
    Object.assign(last, { name: "Publish release", conclusion: "failure" });
    f.check();
    last.conclusion = "skipped";
    f.job.conclusion = "success";
    f.check();
    f.job.conclusion = "cancelled";
    f.check(true);
  }
});

function upgrade() {
  const f = fixture();
  f.env.UPGRADE_GROUPS = '["vcpkg-ut"]';
  f.run.head_branch = f.live.head_branch = f.pull.head.ref = "mise/upgrade-vcpkg-ut";
  f.run.conclusion = f.live.conclusion = "success";
  f.pull.auto_merge = null;
  f.pull.node_id = "test-pr";
  f.pull.base = { ref: "main", repo: f.pull.head.repo };
  f.pull.user = { type: "Bot", login: "ray-manaloto-mise-upgrade[bot]", node_id: "upgrade-bot" };
  return f;
}

test("green CI asks the upgrade workflow to arm the exact unarmed head, without publishing", () => {
  const f = upgrade();
  retry(f.run, f.env, f.get, f.post);
  assert.deepEqual(f.writes, [
    [
      "actions/workflows/mise-upgrade.yml/dispatches",
      {
        ref: "main",
        inputs: { group: "vcpkg-ut", recover_sha: f.run.head_sha },
      },
    ],
  ]);
});

test("only a live, unarmed upgrade App PR gets a recovery dispatch", () => {
  for (const change of [
    (f) => (f.env.UPGRADE_GROUPS = "[]"),
    (f) => (f.pull.user.login = "other[bot]"),
    (f) => (f.pull.base.ref = "other"),
    (f) => (f.pull.auto_merge = {}),
    (f) =>
      f.timeline.nodes.push({
        __typename: "AutoMergeDisabledEvent",
        actor: {},
      }),
    (f) => f.timeline.nodes.push({ __typename: "AutoMergeDisabledEvent", actor: null }),
    (f) => f.timeline.nodes.push({ __typename: "AutoMergeEnabledEvent" }),
    (f) => (f.pull.head.sha = "d".repeat(40)),
    (f) => (f.pull.state = "closed"),
    (f) => f.live.run_attempt++,
    (f) => (f.run.event = f.live.event = "push"),
  ]) {
    const f = upgrade();
    change(f);
    f.check();
  }
});

test("the upgrade App can recover after its own disarm", () => {
  const f = upgrade();
  f.timeline.nodes.push({
    __typename: "AutoMergeDisabledEvent",
    actor: { id: f.pull.user.node_id },
  });
  retry(f.run, f.env, f.get, f.post);
  assert.equal(f.writes.length, 1);
});

test("recovery refuses an incomplete timeline or a changed PR on the final read", () => {
  for (const change of [
    { headRefOid: "0".repeat(40) },
    { state: "CLOSED" },
    { isDraft: true },
    { autoMergeRequest: {} },
    { timelineItems: { nodes: "" } },
  ]) {
    const f = upgrade();
    const get = (path, ...args) => {
      const response = f.get(path, ...args);
      if (path === "graphql") Object.assign(response.data.node, change);
      return response;
    };
    retry(f.run, f.env, get, f.post);
    assert.deepEqual(f.writes, []);
  }
});

test("the limit opens one issue for the board and links it on the PR, even on redelivery", () => {
  const issues = [],
    comments = [];
  const get = (route) => {
    if (route.startsWith("issues?")) return [issues];
    // Deleted accounts can leave comments without an author.
    if (route.startsWith("issues/66/comments?")) return [[{ user: null }], comments];
    assert.fail(route);
  };
  const post = (route, data, method) => {
    if (route === "issues/81") {
      assert.equal(method, "PATCH");
      assert.equal(issues[0].state, "closed");
      return Object.assign(issues[0], data);
    }
    const item = { ...data, user: { id: 41898282 }, number: 81 };
    if (route === "issues") issues.push(item);
    else if (route === "issues/66/comments") comments.push(item);
    else assert.fail(route);
    return item;
  };
  for (let i = 0; i < 2; i++) report(recorded.run, 66, get, post);
  assert.equal(issues.length, 1);
  assert.equal(comments.length, 1);
  assert.match(issues[0].title, /6 attempts/);
  assert.match(issues[0].body, /52777683116/);
  assert.match(comments[0].body, /#81/);
  report({ ...recorded.run, id: 52780661764 }, 66, get, post);
  assert.equal(issues.length, 1);
  assert.equal(comments.length, 1);
  Object.assign(issues[0], { state: "closed", closed_at: "2026-12-30T15:30:00Z" });
  report({ ...recorded.run, updated_at: "2026-12-30T15:25:51Z" }, 66, get, post);
  assert.equal(issues[0].state, "closed");
  const later = { ...recorded.run, run_attempt: 2, updated_at: "2026-12-30T16:00:00Z" };
  report(later, 66, get, post);
  report(later, 66, get, post);
  assert.equal(issues[0].state, "open");
  assert.equal(issues.length, 1);
  assert.equal(comments.length, 1);
  report({ ...recorded.run, event: "push", head_sha: "c".repeat(40) }, 0, get, post);
  assert.equal(issues.length, 2);
  assert.equal(comments.length, 1);
});
