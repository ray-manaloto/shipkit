// Port of toolchains/tests/test_retry_macos.py, including its REST projections.
import assert from "node:assert/strict";
import { test } from "node:test";
import { retry, retryWithWaits, report } from "./policy.mjs";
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

// Return independent API snapshots and record the requested delays without sleeping.
function replay(f, change) {
  const waits = [];
  const reads = [];
  const get = (path) => {
    const page = structuredClone(f.get(path));
    reads.push(path);
    change(page, path, waits);
    return page;
  };
  const check = () => retryWithWaits(f.run, f.env, get, f.post, (ms) => waits.push(ms));
  return { check, waits, reads };
}

test("wait 10, 30 and 60 seconds for the last job to finish before retrying", async () => {
  const f = fixture();
  const { check, waits } = replay(f, (page, path, elapsed) => {
    if (page.jobs && elapsed.length < 3) page.jobs[0].status = "in_progress";
  });
  await check();
  assert.deepEqual(waits, [10000, 30000, 60000]);
  assert.deepEqual(f.writes, [[`actions/runs/${f.run.id}/rerun-failed-jobs`]]);
});

for (const key of ["jobs", "workflow_runs"]) {
  test(`incomplete ${key} never authorize a restart or report`, async () => {
    for (const breakList of [
      (page) => page.total_count++,
      (page) => page.total_count--,
      (page) => (page[key][0].id = page[key][1].id),
      (page) => (page[key][0].id = 0),
      (page) => delete page.total_count,
      (page) => delete page[key],
    ]) {
      for (const make of [fixture, () => publication(1)]) {
        const f = make();
        const { check, waits } = replay(f, (page) => {
          if (page[key]) breakList(page);
        });
        await assert.rejects(check, /Incomplete/);
        assert.deepEqual(waits, [10000, 30000, 60000]);
        assert.deepEqual(f.writes, []);
      }
    }
  });
}

test("unknown run identity cannot silently lower the total attempts", async () => {
  for (const field of ["head_repository", "head_branch", "event", "run_number", "run_attempt"]) {
    const f = fixture();
    const { check, waits } = replay(f, (page) => {
      if (page.workflow_runs) delete page.workflow_runs[1][field];
    });
    await assert.rejects(check, /Incomplete workflow history/);
    assert.deepEqual(waits, [10000, 30000, 60000]);
    assert.deepEqual(f.writes, []);
  }
});

test("no restart: no run in history after the last wait logs the missing attempt", async (t) => {
  const log = t.mock.method(console, "log", () => {});
  for (const remaining of [1, 0]) {
    const f = fixture();
    f.history.shift();
    f.history.length = remaining;
    const { check, waits } = replay(f, () => {});
    assert.equal(await check(), undefined);
    assert.deepEqual(waits, [10000, 30000, 60000]);
    assert.deepEqual(f.writes, []);
    assert.equal(log.mock.callCount(), 1);
    assert.match(log.mock.calls[0].arguments[0], /run 52777683116, attempt 1 .*history/);
    log.mock.resetCalls();
  }
});

test("stale history waits for the missing run or its current attempt", async () => {
  for (const f of [fixture(), publication(2)]) {
    const { check, waits } = replay(f, (page, path, elapsed) => {
      if (!page.workflow_runs || elapsed.length) return;
      if (f.run.run_attempt === 2) page.workflow_runs[0].run_attempt--;
      else {
        page.workflow_runs.shift();
        page.total_count--;
      }
    });
    await check();
    assert.deepEqual(waits, [10000]);
    assert.deepEqual(f.writes, [[`actions/runs/${f.run.id}/rerun-failed-jobs`]]);
  }
});

test("an empty final job list for a cancelled run waits for the same jobs", async () => {
  for (const changed of [false, true]) {
    const f = fixture();
    f.run.conclusion = f.live.conclusion = "cancelled";
    let jobs = 0;
    const { check, waits } = replay(f, (page) => {
      if (!page.jobs) return;
      if (++jobs === 2) Object.assign(page, { jobs: [], total_count: 0 });
      if (jobs === 3 && changed) page.jobs[0].conclusion = "failure";
    });
    await check();
    assert.deepEqual(waits, [10000]);
    assert.deepEqual(f.writes, changed ? [] : [[`actions/runs/${f.run.id}/rerun-failed-jobs`]]);
  }
});

test("stale history and an empty final job list share at most 100 seconds", async () => {
  const f = publication(2);
  f.run.conclusion = f.live.conclusion = "cancelled";
  let classified = false;
  const { check, waits } = replay(f, (page, path, elapsed) => {
    if (path.endsWith("/annotations")) classified = true;
    if (!classified) return;
    if (page.jobs && elapsed.length === 1) Object.assign(page, { jobs: [], total_count: 0 });
    if (page.workflow_runs) page.workflow_runs[0].run_attempt--;
  });
  assert.equal(await check(), undefined);
  assert.deepEqual(waits, [10000, 30000, 60000]);
  assert.deepEqual(f.writes, []);
});

test("jobs and history share one wait budget even at the report limit", async () => {
  for (const resolves of [true, false]) {
    const f = fixture();
    f.env.MAX_ATTEMPTS = "2";
    const { check, waits } = replay(f, (page, path, elapsed) => {
      if (page.jobs && elapsed.length === 0) page.total_count++;
      if (page.workflow_runs && (!resolves || elapsed.length < 3)) page.total_count++;
    });
    if (resolves) assert.deepEqual(await check(), { exhausted: true, pr: 66 });
    else await assert.rejects(check, /Incomplete workflow history/);
    assert.deepEqual(waits, [10000, 30000, 60000]);
    assert.deepEqual(f.writes, []);
  }
});

test("a failed test on the second job page cannot be missed", async () => {
  const f = caller(
    "macos",
    Array.from({ length: 100 }, (_, i) => `test ${i}`),
  );
  f.attempt.jobs[100].conclusion = "failure";
  const { check, waits, reads } = replay(f, (page) => {
    if (page.jobs) page.jobs = page.jobs.slice(0, 100);
  });
  await assert.rejects(check, /100/);
  assert.equal(reads.length, 1);
  assert.deepEqual(waits, []);
  assert.deepEqual(f.writes, []);
});

test("a moving page boundary cannot hide a newer workflow run", async () => {
  const f = fixture();
  while (f.history.length < 101) {
    const previous = f.history.at(-1);
    f.history.push({
      ...previous,
      id: previous.id - 1,
      run_number: previous.run_number - 1,
      head_repository: { full_name: "fork/tools" },
    });
  }
  const { check, waits, reads } = replay(f, (page) => {
    if (!page.workflow_runs) return;
    page.workflow_runs = page.workflow_runs.slice(0, 100);
    // Between pages a new run pushes the old last entry onto page two.
    f.history.unshift(f.newer);
  });
  await assert.rejects(check, /100/);
  assert.equal(reads.filter((path) => path.includes("/runs?")).length, 1);
  assert.deepEqual(waits, []);
  assert.deepEqual(f.writes, []);
});

test("even a matching count cannot authorize more than 100 jobs or runs", async () => {
  for (const key of ["jobs", "workflow_runs"]) {
    for (const count of [100, 101]) {
      const f = publication(1);
      const { check } = replay(f, (page) => {
        if (!page[key]) return;
        while (page[key].length < count) {
          const last = page[key].at(-1);
          page[key].push({ ...last, id: last.id + 1000 });
        }
        page.total_count = count;
      });
      if (count === 100) {
        await check();
        assert.deepEqual(f.writes, [[`actions/runs/${f.run.id}/rerun-failed-jobs`]]);
      } else {
        await assert.rejects(check, /100/);
        assert.deepEqual(f.writes, []);
      }
    }
  }
});

test("a failed restart request is never replayed by the list retry loop", async () => {
  const f = fixture();
  const waits = [];
  const post = (route) => {
    f.post(route);
    throw new Error("Incomplete response from POST");
  };
  await assert.rejects(
    retryWithWaits(f.run, f.env, f.get, post, (ms) => waits.push(ms)),
    /POST/,
  );
  assert.deepEqual(waits, []);
  assert.deepEqual(f.writes, [[`actions/runs/${f.run.id}/rerun-failed-jobs`]]);
});

function replaced() {
  // cpp-core 52816037980: a newer push replaced the waiting run before GitHub created its jobs.
  const f = fixture();
  Object.assign(f.run, {
    id: 52816037980,
    event: "push",
    head_branch: "main",
    head_sha: "de70e8803bd048206f685565034535c63c877ffe",
    conclusion: "cancelled",
    run_attempt: 1,
    pull_requests: [],
  });
  Object.assign(f.live, f.run);
  Object.assign(f.attempt, { total_count: 0, jobs: [] });
  f.env.AGGREGATES = '["ci"]';
  return f;
}

test("cpp-core 52816037980: a run cancelled before it had jobs has nothing to restart", () => {
  for (const attempt of [1, 6]) {
    const f = replaced();
    f.run.run_attempt = f.live.run_attempt = attempt;
    // Undefined also means that no attempt limit is reported.
    assert.equal(f.check(), undefined);
  }
});

test("an empty job list is an error unless the run was cancelled and the count is zero", () => {
  for (const change of [
    (f) => (f.run.conclusion = f.live.conclusion = "failure"),
    (f) => (f.attempt.total_count = 1),
    (f) => delete f.attempt.total_count,
    (f) => delete f.attempt.jobs,
  ]) {
    const f = replaced();
    change(f);
    assert.throws(f.check);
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

function mainPush() {
  const f = fixture();
  f.run.event = f.live.event = "push";
  f.run.head_branch = f.live.head_branch = "main";
  return f;
}

test("the final reads see a new PR head, a closed PR or a moved branch", async () => {
  for (const make of [fixture, mainPush, () => publication(1)]) {
    const f = make();
    let tips = 0;
    const { check } = replay(f, (page, path) => {
      if (!path.startsWith("pulls/") && !path.startsWith("branches/")) return;
      if (++tips === 2) (page.head ?? page.commit).sha = "b".repeat(40);
    });
    assert.equal(await check(), undefined);
    assert.deepEqual(f.writes, []);
    assert.equal(tips, 2);
  }
  const f = fixture();
  const { check } = replay(f, (page, path) => {
    if (path.startsWith("pulls/")) f.pull.state = "closed";
  });
  assert.equal(await check(), undefined);
  assert.deepEqual(f.writes, []);
});

test("a newer run or changed attempt count during classification prevents a restart", async () => {
  for (const change of [
    (f) => f.history.push(f.newer),
    (f) => (f.history[0] = f.newer),
    (f) => f.history[0].run_attempt++,
    (f) => f.history[1].run_attempt++,
  ]) {
    const f = fixture();
    const { check, waits } = replay(f, (page, path) => {
      if (path.endsWith("/annotations")) change(f);
    });
    assert.equal(await check(), undefined);
    assert.deepEqual(waits, []);
    assert.deepEqual(f.writes, []);
  }
});

test("a manual restart or changed repository on the live run stops a PR or dispatch", async () => {
  for (const make of [fixture, () => publication(1)]) {
    for (const change of [{ run_attempt: 2 }, { head_repository: { full_name: "fork/tools" } }]) {
      const f = make();
      const { check } = replay(f, (page, path) => {
        if (path === `actions/runs/${f.run.id}`) Object.assign(f.live, change);
      });
      assert.equal(await check(), undefined);
      assert.deepEqual(f.writes, []);
    }
  }
});

test("a skipped restart logs the run, attempt and reason once without waiting or writing", async (t) => {
  const log = t.mock.method(console, "log", () => {});
  for (const [change, reason] of [
    [(f) => f.attempt.jobs[0].id++, "job list changed since the first read"],
    [(f) => f.history[1].run_attempt++, "attempt count changed since the first read"],
    [(f) => f.live.run_attempt++, "a newer run, attempt or tip"],
  ]) {
    const f = fixture();
    log.mock.resetCalls();
    const { check, waits } = replay(f, (page, path) => {
      if (path.endsWith("/annotations")) change(f);
    });
    assert.equal(await check(), undefined);
    assert.deepEqual(waits, []);
    assert.deepEqual(f.writes, []);
    assert.deepEqual(
      log.mock.calls.map((call) => call.arguments),
      [[`Skipping restart for run ${f.run.id}, attempt ${f.run.run_attempt} (${reason}).`]],
    );
  }
});

test("a job that changes after classification vetoes both retry and reporting", async () => {
  for (const limit of ["1", "6"]) {
    for (const change of [
      (f) => (f.attempt.jobs[1].conclusion = "failure"),
      (f) => f.job.steps.push({ name: "Set up job" }),
      (f) => f.attempt.jobs[1].id++,
    ]) {
      const f = caller("macos", ["tests"]);
      f.env.MAX_ATTEMPTS = limit;
      const { check } = replay(f, (page, path) => {
        if (path.endsWith("/annotations")) change(f);
      });
      assert.equal(await check(), undefined);
      assert.deepEqual(f.writes, []);
    }
  }
});

test("an incomplete final list uses only the remaining waits and cannot authorize a write", async () => {
  for (const key of ["jobs", "workflow_runs"]) {
    const f = fixture();
    let classified = false;
    const { check, waits } = replay(f, (page, path, elapsed) => {
      if (path.endsWith("/annotations")) classified = true;
      if (page.jobs && !elapsed.length) page.total_count++;
      if (classified && page[key]) page.total_count++;
    });
    await assert.rejects(check, /Incomplete/);
    assert.deepEqual(waits, [10000, 30000, 60000]);
    assert.deepEqual(f.writes, []);
  }
});

test("a wait on the last read preserves the original jobs and count", async () => {
  for (const change of [
    (f) => f.attempt.jobs[1].id++,
    (f) => f.history[1].run_attempt++,
    (f) => (f.pull.head.sha = "c".repeat(40)),
    undefined,
  ]) {
    const f = caller("macos", ["tests"]);
    let historyReads = 0;
    const { check, waits, reads } = replay(f, (page) => {
      if (page.workflow_runs && ++historyReads === 2) {
        page.total_count++;
        change?.(f);
      }
    });
    assert.equal(await check(), undefined);
    assert.deepEqual(waits, [10000]);
    assert.deepEqual(f.writes, change ? [] : [[`actions/runs/${f.run.id}/rerun-failed-jobs`]]);
    assert.equal(reads.filter((path) => path.endsWith("/annotations")).length, 1);
  }
});

test("only complete jobs, history, live attempt and head reads immediately precede the POST", () => {
  for (const make of [fixture, mainPush, () => publication(1)]) {
    const f = make();
    const calls = [];
    const get = (path) => {
      calls.push(path);
      return f.get(path);
    };
    retry(f.run, f.env, get, (path) => calls.push(path));
    const root = `actions/runs/${f.run.id}`;
    const jobs = `${root}/attempts/1/jobs?per_page=100`;
    const history = `actions/workflows/${f.run.workflow_id}/runs?head_sha=${f.run.head_sha}&per_page=100`;
    const tip = f.run.event === "pull_request" ? "pulls/66" : "branches/main";
    assert.deepEqual(calls, [
      jobs,
      history,
      root,
      tip,
      `check-runs/${f.job.id}/annotations`,
      jobs,
      history,
      root,
      tip,
      `${root}/rerun-failed-jobs`,
    ]);
  }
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

// Replay the acquisition failure against real caller job lists.
function caller(missing, passed, aggregates = [], skipped = []) {
  const f = fixture();
  f.env.AGGREGATES = JSON.stringify(aggregates);
  f.env.SKIPPED = JSON.stringify(skipped);
  f.job.name = missing;
  const jobs = [f.job];
  for (const [conclusion, names] of Object.entries({
    success: passed,
    failure: aggregates,
    skipped,
  })) {
    for (const name of names) {
      jobs.push({
        id: jobs.length,
        run_id: f.run.id,
        run_attempt: f.run.run_attempt,
        head_sha: f.run.head_sha,
        status: "completed",
        name,
        conclusion,
        steps: conclusion === "skipped" ? [] : [{ name: "Set up job" }],
      });
    }
  }
  f.attempt.jobs = jobs;
  f.attempt.total_count = jobs.length;
  return f;
}

function cppCore() {
  // cpp-core 52817666532
  return caller(
    "build and test (p2996-debug)",
    ["audit (verify_audit.py, lock check)", "hk check --all", "build and test (gcc16-debug)"],
    ["ci"],
  );
}

for (const [scenario, missing, failed, aggregates, skipped] of [
  ["skipped dependents", "macos", "tests", [], ["package", "publish"]],
  ["a failed collector", "macos", "tests", ["ci"], []],
  ["a failed job allowed only to skip", "mac gate", "macos", [], ["macos"]],
]) {
  test("no restart: a missing runner and a test failure with " + scenario, () => {
    const f = caller(
      missing,
      [failed],
      aggregates,
      skipped.filter((name) => name !== failed),
    );
    f.env.SKIPPED = JSON.stringify(skipped);
    const testJob = f.attempt.jobs[1];
    testJob.conclusion = "failure";
    assert.equal(f.check(), undefined);
    testJob.conclusion = "success";
    f.check(true);
  });
}

test("a partial rerun retains a failed test beside the newly unassigned Mac job", () => {
  // rust-lang/cargo 46561766175 reran docs on Dec 2. The failed resolver from Dec 1
  // appeared under a new ID and attempt number. Plant it beside a missing Mac.
  const f = caller("macos", ["resolver"]);
  f.run.run_attempt = f.live.run_attempt = f.job.run_attempt = f.history[0].run_attempt = 2;
  f.run.run_started_at = "2026-12-02T00:27:38Z";
  const resolver = f.attempt.jobs[1];
  Object.assign(resolver, {
    id: 143112201583,
    run_attempt: 2,
    completed_at: "2026-12-01T02:34:01Z",
    conclusion: "failure",
    steps: [{ name: "Run cargo test -p resolver-tests", conclusion: "failure" }],
  });
  assert.equal(f.check(), undefined);
  resolver.conclusion = "success";
  f.check(true);
});

test("cpp-core: retry an unassigned build alongside its failed ci collector", () => {
  cppCore().check(true);
});

test("a failed collector never excuses a separate test failure or an unrelated attempt", () => {
  const f = cppCore();
  f.attempt.jobs[2].conclusion = "failure";
  f.check();
  f.attempt.jobs[2].conclusion = "success";
  f.attempt.jobs.at(-1).run_attempt++;
  f.check();
});

test("a collector failing on its own or alongside a started cancellation cannot retry", () => {
  const f = cppCore();
  f.job.conclusion = "success";
  f.check();
  f.job.conclusion = "cancelled";
  f.job.steps.push({ name: "Set up job" });
  f.check();
});

test("an unassigned collector still needs acquisition evidence, even if it is the only cancellation", () => {
  const f = caller("ci", ["audit (verify_audit.py, lock check)"]);
  f.env.AGGREGATES = '["ci"]';
  f.annotations.length = 0;
  f.check();
  f.annotations.push(...recorded.annotations);
  f.check(true);
});

test("unknown, ambiguous or malformed aggregate names stop the listener", () => {
  for (const change of [
    (f) => (f.env.AGGREGATES = '["ci","CI"]'),
    (f) => (f.env.AGGREGATES = '"ci"'),
    (f) => (f.attempt.jobs[1].name = "ci"),
  ]) {
    const f = cppCore();
    change(f);
    assert.throws(f.check, /aggregate|JSON array/);
    assert.deepEqual(f.writes, []);
  }
});

test("dotfiles-v2 52819452918: both collectors can fail behind one missing pytest shard", () => {
  const f = caller(
    "Pytest shard 3",
    [
      "Changes",
      "Lint and gates",
      "Bootstrap Convergence",
      "Pytest shard 1",
      "Compose Config",
      "Pytest shard 2",
      "Pytest shard 4",
      "Image Build (linux/arm64)",
      "Image Build (linux/amd64)",
      "Image Build Health",
    ],
    ["Lint, Gates, and Tests", "Image Build"],
    ["Image Build (${{ matrix.platform }})", "Image Cache Leak Scan (${{ matrix.scope }})"],
  );
  f.env.AGGREGATES = '["Image Build"]';
  f.check();
  f.env.AGGREGATES = '["Lint, Gates, and Tests","Image Build"]';
  f.check(true);
});

test("CI Check collects hk-config 52804774824 and renovate-config 52763653376 only by opt-in", () => {
  for (const name of ["Lint", "Validate"]) {
    const f = caller(name, [], ["CI Check"]);
    delete f.env.AGGREGATES;
    f.check();
    f.env.AGGREGATES = '["CI Check"]';
    f.check(true);
  }
});

test("single jobs in skills, runner-proof-scratch and dotfiles-v2 are not collectors", () => {
  // Runs 52814079730, 52417047501 and 52819452842 respectively.
  for (const name of ["CI Check", "scratch-proof", "Verify actions.lock"]) {
    const f = caller(name, []);
    f.job.conclusion = "failure";
    f.check();
    f.job.conclusion = "cancelled";
    f.check(true);
  }
});

function publication(attempt, smoke = false) {
  // The build names come from toolchains 52806490953. Downstream jobs
  // in publish.yml skip when the build cannot produce all archives.
  const mac = "Build and test darwin-arm64";
  const skipped = [
    "Stage local draft",
    "Verify archives",
    "Test verified Mac archive",
    "Sign archives",
    "Publish release",
  ];
  const passed = ["Build and test linux-amd64", "Build and test linux-arm64"];
  if (smoke) passed.push(mac, "Verify archives");
  const f = caller(
    smoke ? "Test verified Mac archive" : mac,
    passed,
    [],
    smoke ? [skipped[0], ...skipped.slice(3)] : skipped,
  );
  Object.assign(f.env, {
    WORKFLOW: "publish.yml",
    ALLOW_DISPATCH: "true",
    SKIPPED: JSON.stringify(skipped),
  });
  Object.assign(f.run, {
    event: "workflow_dispatch",
    path: ".github/workflows/publish.yml",
    head_branch: "main",
    run_attempt: attempt,
  });
  Object.assign(f.live, f.run);
  for (const job of f.attempt.jobs) job.run_attempt = attempt;
  f.history.length = 0;
  for (let i = 0; i <= 6; i++) {
    f.history.push({
      id: f.run.id - i,
      run_number: f.run.run_number - i,
      run_attempt: i ? 1 : attempt,
    });
  }
  return f;
}

test("toolchains: the seventh publication on one commit gets its own six attempts", () => {
  publication(1).check(true);
  publication(5).check(true);
});

test("a manual run stops at its own sixth attempt, even without head history", () => {
  const f = publication(6);
  f.history.length = 0;
  assert.deepEqual(f.check(), { exhausted: true, pr: 0 });
  assert.deepEqual(publication(6).check(), { exhausted: true, pr: 0 });
});

test("a dispatch must match the live run identity and original branch", () => {
  for (const change of [
    { id: 1 },
    { event: "push" },
    { head_branch: "other" },
    { workflow_id: 1 },
  ]) {
    const f = publication(1);
    f.history.length = 1;
    Object.assign(f.live, change);
    f.check();
  }
});

test("another publication cannot supersede this dispatch but a newer attempt still can", () => {
  const f = publication(1);
  f.history.push(f.newer);
  f.live.run_attempt++;
  f.check();
  f.live.run_attempt--;
  f.check(true);
});

test("exhausted publications on the same commit have separate, deduplicated issues", () => {
  const issues = [];
  const get = () => [issues];
  const create = (path, data) => {
    assert.equal(path, "issues");
    const issue = { ...data, user: { id: 41898282 }, number: issues.length + 1 };
    issues.push(issue);
    return issue;
  };
  const { run } = publication(6);
  for (const id of [run.id, run.id + 1, run.id]) report({ ...run, id }, 0, get, create);
  report(run, 0, get, create, "48");
  assert.equal(issues.length, 2);
  assert.match(issues[1].body, new RegExp("/runs/" + (run.id + 1)));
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

test("shipkit, cpp-core and toolchains still get six attempts by default", () => {
  for (const make of [fixture, cppCore, toolchains]) {
    for (const n of [5, 6]) {
      const f = make();
      f.history.length = 1;
      f.run.run_attempt = f.live.run_attempt = f.history[0].run_attempt = n;
      for (const job of f.attempt.jobs) job.run_attempt = n;
      const result = f.check(n === 5);
      if (n === 6) assert.deepEqual(result, { exhausted: true, pr: f.pull.number });
    }
  }
});

test("max_attempts counts the initial attempt and stops at the configured total", () => {
  for (const [limit, attempt] of [
    [1, 1],
    [48, 47],
    [48, 48],
  ]) {
    const f = publication(attempt);
    f.env.MAX_ATTEMPTS = String(limit);
    const result = f.check(attempt < limit);
    if (attempt === limit) assert.deepEqual(result, { exhausted: true, pr: 0 });
  }
  for (const prior of [46, 47]) {
    const f = fixture();
    f.env.MAX_ATTEMPTS = "48";
    f.history[1].run_attempt = prior;
    const result = f.check(prior === 46);
    if (prior === 47) assert.deepEqual(result, { exhausted: true, pr: 66 });
  }
});

const invalidLimits = ["", "0", "-1", "49", "2.5", "abc", "12x", " 6", "0x10", "1e1"];
const limitError = /max_attempts.*whole number.*1.*48/;

test("invalid max_attempts stops both retry and upgrade recovery before writing", () => {
  for (const value of invalidLimits) {
    for (const make of [fixture, upgrade]) {
      const f = make();
      f.env.MAX_ATTEMPTS = value;
      assert.throws(() => retry(f.run, f.env, f.get, f.post), limitError);
      assert.deepEqual(f.writes, []);
    }
  }
});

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
  for (const smoke of [true, false]) {
    const f = publication(1, smoke);
    f.history.length = 1;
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
  f.env.EXPECTED_APP_SLUG = "ray-manaloto-mise-upgrade";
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

test("recovery requires the exact App configured by the caller", () => {
  const f = upgrade();
  f.pull.user.login = "tools-dependency-updater[bot]";
  f.check();
  f.env.EXPECTED_APP_SLUG = "";
  assert.throws(() => retry(f.run, f.env, f.get, f.post), /App/);
  assert.deepEqual(f.writes, []);
  f.env.EXPECTED_APP_SLUG = "tools-dependency-updater";
  retry(f.run, f.env, f.get, f.post);
  assert.equal(f.writes.length, 1);
  assert.equal(f.writes[0][0], "actions/workflows/mise-upgrade.yml/dispatches");
});

test("recovery names the mistake when the slug is the full bot login", () => {
  const f = upgrade();
  f.pull.user.login = "tools-dependency-updater[bot]";
  f.env.EXPECTED_APP_SLUG = "tools-dependency-updater[bot]";
  assert.throws(() => retry(f.run, f.env, f.get, f.post), /without the \[bot\] suffix/);
  assert.deepEqual(f.writes, []);
});

test("only a live, unarmed upgrade App PR gets a recovery dispatch", () => {
  for (const change of [
    (f) => (f.env.UPGRADE_GROUPS = "[]"),
    (f) => (f.env.EXPECTED_APP_SLUG = "tools-dependency-updater"),
    (f) => (f.pull.user.type = "User"),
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

// auto_merge: false leaves every upgrade PR unarmed. The listener cannot tell this from a
// lost request, so upgrade_groups decides. Recovery never publishes, so it cannot loop.
test("a caller whose PRs a person merges leaves its groups out and gets no recovery", () => {
  const f = upgrade();
  retry(f.run, f.env, f.get, f.post);
  retry(f.run, f.env, f.get, f.post);
  assert.equal(f.writes.length, 2, "a listed group gets one recovery per green CI run");
  f.writes.length = 0;
  delete f.env.UPGRADE_GROUPS;
  f.check();
  f.run.conclusion = f.live.conclusion = "failure";
  f.check(true);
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

function reporter() {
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
  return { get, post, issues, comments };
}

test("invalid max_attempts stops reporting before writing", () => {
  for (const value of invalidLimits) {
    const { get, post, issues, comments } = reporter();
    assert.throws(() => report(recorded.run, 66, get, post, value), limitError);
    assert.deepEqual([issues, comments], [[], []]);
  }
});

test("the issue and exact PR sentence use the limit and all 40 commit digits", () => {
  for (const limit of [1, 6, 48]) {
    const { get, post, issues, comments } = reporter();
    const { workflow_id, head_sha } = recorded.run;
    report(recorded.run, 66, get, post, limit === 6 ? undefined : String(limit));
    assert.equal(
      issues[0].title,
      `No hosted runner after ${limit} attempt${limit === 1 ? "" : "s"} (workflow ${workflow_id}, ${head_sha})`,
    );
    assert.equal(
      comments[0].body,
      `Automatic restarts stopped at the ${limit}-attempt limit for ${head_sha}. See #81 for the run and next steps.`,
    );
  }
});

for (const [first, next] of [
  ["6", "48"],
  ["48", "6"],
]) {
  test(`changing max_attempts from ${first} to ${next} preserves the first report`, () => {
    const { get, post, issues, comments } = reporter();
    report(recorded.run, 66, get, post, first);
    assert.match(comments[0].body, new RegExp(`the ${first}-attempt limit`));
    const original = structuredClone({ issues, comments });
    const later = { ...recorded.run, id: 52780661764, run_attempt: 48 };
    report(later, 66, get, post, next);
    assert.deepEqual({ issues, comments }, original);
    // Also replay a delivery interrupted after creating the issue.
    comments.length = 0;
    report(later, 66, get, post, next);
    assert.deepEqual({ issues, comments }, original);
  });
}

test("only an Actions issue for this workflow and commit supplies a previous limit", () => {
  const { get, post, issues, comments } = reporter();
  const { workflow_id, head_sha } = recorded.run;
  const title = `No hosted runner after 6 attempts (workflow ${workflow_id}, ${head_sha})`;
  const bot = { id: 41898282 };
  issues.push(
    { title, user: { id: 1 } },
    { title, user: bot, pull_request: {} },
    { title: title.replace("6 attempts", "49 attempts"), user: bot },
    { title: title.replace(String(workflow_id), "123"), user: bot },
  );
  report(recorded.run, 66, get, post, "48");
  assert.equal(issues.length, 5);
  assert.match(comments[0].body, /48-attempt/);
});

test("the limit opens one issue for the board and links it on the PR, even on redelivery", () => {
  const { get, post, issues, comments } = reporter();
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
