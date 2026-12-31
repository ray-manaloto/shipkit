import assert from "node:assert/strict";
import { test } from "node:test";
import { decide } from "./policy.mjs";
import recorded from "../retry-unassigned/shipkit.json" with { type: "json" };

const old = "a".repeat(40),
  next = "b".repeat(40),
  tree = "c".repeat(40);
const repo = "example/tools",
  branch = "mise/upgrade-vcpkg-ut";
const settings = {
  GITHUB_REPOSITORY: repo,
  GROUP: "vcpkg-ut",
  PINS: '["ports/ut/portfile.cmake","ports/ut/vcpkg.json"]',
  CHECKS: '["build","test"]',
  EXPECTED_APP_SLUG: "ray-manaloto-mise-upgrade",
  APP_SLUG: "ray-manaloto-mise-upgrade",
  AUTO_MERGE: "true",
  MERGE_METHOD: "squash",
};

function fixture(sha = next) {
  const pr = {
    number: 42,
    node_id: "test-pr",
    state: "open",
    draft: false,
    auto_merge: null,
    commits: 1,
    changed_files: 2,
    user: { type: "Bot", login: settings.APP_SLUG + "[bot]", node_id: "upgrade-bot" },
    head: { repo: { full_name: repo }, ref: branch, sha },
    base: { repo: { full_name: repo }, ref: "main" },
  };
  const tip = {
    sha,
    parents: [{ sha: old }],
    commit: {
      tree: { sha: tree },
      message: `Update\n\nMise-Upgrade-Group: vcpkg-ut\nMise-Upgrade-Branch: ${branch}\nMise-Upgrade-Tree: ${tree}\n`,
    },
    files: JSON.parse(settings.PINS).map((filename) => ({ filename, status: "modified" })),
  };
  const required = ["build", "test"].map((context) => ({ context, integration_id: 15368 }));
  const rules = [
    { type: "required_status_checks", parameters: { required_status_checks: required } },
  ];
  const checks = required.map(({ context: name }, i) => ({
    id: i + 1,
    name,
    app: { id: 15368 },
    status: "completed",
    conclusion: "success",
  }));
  const writes = [];
  const timeline = { nodes: [] };
  function get(route) {
    if (route === "graphql")
      return {
        data: {
          node: {
            headRefOid: pr.head.sha,
            state: "OPEN",
            isDraft: pr.draft,
            autoMergeRequest: pr.auto_merge,
            timelineItems: timeline,
          },
        },
      };
    if (route.startsWith("pulls?")) return [pr];
    if (route === "pulls/42") return structuredClone(pr);
    if (route.startsWith("rules/branches/main")) return rules;
    if (route === `commits/${sha}`) return tip;
    if (route.startsWith(`commits/${sha}/check-runs`))
      return [{ total_count: 2, check_runs: checks }];
    assert.fail("Unexpected GET " + route);
  }
  function merge(...args) {
    writes.push(args);
    pr.auto_merge = args.includes("--disable-auto") ? null : {};
  }
  return {
    pr,
    tip,
    required,
    checks,
    writes,
    timeline,
    get,
    merge,
    run: (phase) => decide(phase, settings, get, merge),
  };
}

test("the default App can disarm before publication and arm the new head", () => {
  const f = fixture();
  f.pr.head.sha = old;
  f.pr.auto_merge = {};
  f.run("disarm");
  assert.equal(f.pr.auto_merge, null);
  f.pr.head.sha = next;
  f.run("arm");
  assert.deepEqual(f.writes, [
    [42, "--disable-auto"],
    [42, "--auto", "--squash", "--match-head-commit", next],
  ]);
});

const callerApp = "tools-dependency-updater";
const caller = { ...settings, EXPECTED_APP_SLUG: callerApp, APP_SLUG: callerApp };

test("a caller can use its own App for both phases and recovery", () => {
  const f = fixture();
  f.pr.user.login = callerApp + "[bot]";
  f.pr.auto_merge = {};
  decide("disarm", caller, f.get, f.merge);
  decide("arm", caller, f.get, f.merge);
  f.pr.auto_merge = null;
  decide("arm", { ...caller, RECOVER_SHA: next, RETRY_UNASSIGNED: "true" }, f.get, f.merge);
  assert.deepEqual(f.writes, [
    [42, "--disable-auto"],
    [42, "--auto", "--squash", "--match-head-commit", next],
    [42, "--auto", "--squash", "--match-head-commit", next],
  ]);
});

test("reject empty, unknown and mismatched App identities even before a PR exists", () => {
  for (const [expected, actual] of [
    [callerApp, settings.APP_SLUG],
    [settings.EXPECTED_APP_SLUG, callerApp],
    ["unknown", settings.APP_SLUG],
    [callerApp, callerApp.toUpperCase()],
    ["", settings.APP_SLUG],
    [undefined, settings.APP_SLUG],
    [callerApp, ""],
    [callerApp, undefined],
    ["", ""],
    [" ", " "],
    [undefined, undefined],
  ]) {
    const env = { ...settings, EXPECTED_APP_SLUG: expected, APP_SLUG: actual };
    for (const phase of ["disarm", "arm"]) {
      const f = fixture();
      f.pr.auto_merge = {};
      assert.throws(() => decide(phase, env, () => [], f.merge), /App/);
      assert.throws(() => decide(phase, env, f.get, f.merge), /App/);
      assert.deepEqual(f.writes, []);
    }
  }
});

test("only the configured Bot on the caller's own upgrade PR can change auto-merge", () => {
  for (const change of [
    (pr) => (pr.user.login = settings.APP_SLUG + "[bot]"),
    (pr) => (pr.user.login = callerApp + "-copy[bot]"),
    (pr) => (pr.user.login = callerApp.toUpperCase() + "[bot]"),
    (pr) => (pr.user.type = "User"),
    (pr) => (pr.base.repo.full_name = "fork/tools"),
    (pr) => (pr.head.repo.full_name = "fork/tools"),
  ]) {
    const f = fixture();
    f.pr.user.login = callerApp + "[bot]";
    f.pr.auto_merge = {};
    change(f.pr);
    for (const phase of ["disarm", "arm"]) {
      assert.throws(() => decide(phase, caller, f.get, f.merge), /origin/);
      assert.deepEqual(f.writes, []);
    }
  }
});

test("a caller that wants auto-merge can choose the merge method", () => {
  for (const method of ["squash", "merge", "rebase"]) {
    const f = fixture();
    decide("arm", { ...settings, MERGE_METHOD: method }, f.get, f.merge);
    assert.deepEqual(f.writes, [[42, "--auto", "--" + method, "--match-head-commit", next]]);
  }
});

test("a missing or wrong merge choice stops both phases before any read or write", () => {
  const f = fixture();
  f.pr.auto_merge = {};
  const get = () => assert.fail("Read before the inputs were checked");
  const wrong = [undefined, "", " ", "True", "no", "0"];
  for (const phase of ["disarm", "arm"]) {
    for (const value of wrong) {
      const auto = { ...settings, AUTO_MERGE: value };
      assert.throws(() => decide(phase, auto, get, f.merge), /auto_merge must be true or false/);
      for (const choice of ["true", "false"]) {
        const method = { ...settings, AUTO_MERGE: choice, MERGE_METHOD: value };
        assert.throws(() => decide(phase, method, get, f.merge), /merge_method must be squash/);
      }
    }
    for (const value of ["Squash", "--admin", "squash --admin", "admin"]) {
      const method = { ...settings, MERGE_METHOD: value };
      assert.throws(() => decide(phase, method, get, f.merge), /merge_method must be squash/);
    }
  }
  assert.deepEqual(f.writes, []);
});

const manual = { ...settings, AUTO_MERGE: "false" };

test("a person merges: disarm before publication, check the new head and request nothing", (t) => {
  const log = t.mock.method(console, "log", () => {});
  const f = fixture();
  f.pr.head.sha = old;
  f.pr.auto_merge = {};
  decide("disarm", manual, f.get, f.merge);
  assert.equal(f.pr.auto_merge, null);
  assert.equal(log.mock.callCount(), 0);
  f.pr.head.sha = next;
  decide("arm", manual, f.get, f.merge);
  assert.deepEqual(f.writes, [[42, "--disable-auto"]]);
  assert.equal(log.mock.callCount(), 1);
  assert.match(log.mock.calls[0].arguments[0], new RegExp(`#42 at ${next}.*no merge requested`));
});

test("a person merges: a request that appears during publication is still removed", () => {
  const f = fixture();
  f.pr.auto_merge = {};
  assert.throws(() => decide("arm", manual, f.get, f.merge), /unexpectedly armed/);
  assert.deepEqual(f.writes, [[42, "--disable-auto"]]);
});

test("a person merges: recovery has nothing to arm and names the listener setting", () => {
  const f = fixture();
  const env = { ...manual, RECOVER_SHA: next, RETRY_UNASSIGNED: "true" };
  assert.throws(() => decide("arm", env, f.get, f.merge), /upgrade_groups/);
  assert.deepEqual(f.writes, []);
});

for (const [name, change] of Object.entries({
  "other author": (f) => (f.pr.user.login = "another[bot]"),
  fork: (f) => (f.pr.head.repo.full_name = "fork/tools"),
  "other base": (f) => (f.pr.base.ref = "other"),
  "other group": (f) => (f.pr.head.ref = "mise/upgrade-vcpkg-baseline"),
  draft: (f) => (f.pr.draft = true),
  "extra commit": (f) => f.pr.commits++,
  "extra file": (f) => {
    f.pr.changed_files++;
    f.tip.files.push({ filename: "CMakeLists.txt", status: "modified" });
  },
  "truncated files": (f) => f.pr.changed_files++,
  "renamed file": (f) => (f.tip.files[0].status = "renamed"),
  "moved tip": (f) => (f.tip.sha = old),
  "amended tree": (f) => (f.tip.commit.tree.sha = old),
  "wrong mise group": (f) =>
    (f.tip.commit.message = f.tip.commit.message.replace("vcpkg-ut", "other")),
  "truncated checks": (f) => f.checks.pop(),
  "overlapping pages": (f) => (f.checks[1].id = f.checks[0].id),
  "missing check rule": (f) => f.required.pop(),
  "wrong check source": (f) => (f.required[0].integration_id = 99),
  "red check": (f) => (f.checks[1].conclusion = "failure"),
  "skipped check": (f) => (f.checks[0].conclusion = "skipped"),
})) {
  test("do not arm: " + name, () => {
    const f = fixture();
    change(f);
    const refusal = (env) => {
      try {
        decide("arm", env, f.get, f.merge);
      } catch (error) {
        return error.message;
      }
    };
    assert(refusal(settings));
    // A caller whose PRs a person merges gets the same refusal.
    assert.equal(refusal(manual), refusal(settings));
    assert.deepEqual(f.writes, []);
  });
}

test("a failed or ineffective disarm stops publication", () => {
  const f = fixture();
  f.pr.auto_merge = {};
  assert.throws(() => decide("disarm", settings, f.get, () => {}), /armed/);
  assert.throws(
    () =>
      decide("disarm", settings, f.get, () => {
        throw Error("denied");
      }),
    /denied/,
  );
});

test("no pull request requires no write, lookup errors are fatal", () => {
  const f = fixture();
  decide("arm", settings, () => [], f.merge);
  assert.throws(
    () =>
      decide(
        "disarm",
        settings,
        () => {
          throw Error("lookup");
        },
        f.merge,
      ),
    /lookup/,
  );
  assert.deepEqual(f.writes, []);
});

test("an invalid replacement stays disarmed even if the old head was armed", () => {
  const f = fixture();
  f.pr.head.sha = old;
  f.pr.auto_merge = {};
  f.run("disarm");
  f.pr.head.sha = next;
  f.tip.files[0].filename = "CMakeLists.txt";
  assert.throws(() => f.run("arm"), /Unexpected change/);
  assert.equal(f.pr.auto_merge, null);
  assert.deepEqual(f.writes, [[42, "--disable-auto"]]);
});

test("disarm again if publication leaves an unexpected auto-merge request", () => {
  const f = fixture();
  f.pr.auto_merge = {};
  assert.throws(() => f.run("arm"), /unexpectedly armed/);
  assert.equal(f.pr.auto_merge, null);
  assert.deepEqual(f.writes, [[42, "--disable-auto"]]);
});

test("GitHub waits for pending checks only under the verified main rules", () => {
  const f = fixture();
  f.checks[0].status = "in_progress";
  f.checks[0].conclusion = null;
  f.run("arm");
  assert.deepEqual(f.writes, [[42, "--auto", "--squash", "--match-head-commit", next]]);
});

// Replay the check, job and annotations of shipkit #66 on an otherwise
// eligible upgrade PR. The real PR was an agent PR and must never be armed.
function cancellation(enabled = "true") {
  const { check, attempt, annotations } = structuredClone(recorded);
  const job = attempt.jobs.find((j) => j.id === check.id);
  const f = fixture(check.head_sha);
  f.required[1].context = check.name;
  f.checks[1] = check;
  const env = {
    ...settings,
    CHECKS: JSON.stringify(["build", check.name]),
    RETRY_UNASSIGNED: enabled,
  };
  const get = (route, ...flags) => {
    if (route === `actions/jobs/${recorded.check.id}`) return job;
    if (route === `check-runs/${recorded.check.id}/annotations`) return annotations;
    return f.get(route, ...flags);
  };
  return { ...f, check, job, annotations, arm: () => decide("arm", env, get, f.merge) };
}

test("GitHub can wait for unassigned job 163358268923 on run 52777683116", () => {
  const f = cancellation();
  f.arm();
  assert.deepEqual(f.writes, [
    [42, "--auto", "--squash", "--match-head-commit", recorded.run.head_sha],
  ]);
});

test("an upgrade caller without a retry listener must still reject a cancellation", () => {
  const f = cancellation("false");
  assert.throws(f.arm, /Check did not pass/);
  assert.deepEqual(f.writes, []);
});

test("recovery respects a maintainer disabling auto-merge after dispatch", () => {
  const f = fixture();
  f.timeline.nodes.push({ __typename: "AutoMergeDisabledEvent", actor: {} });
  decide("arm", { ...settings, RECOVER_SHA: next, RETRY_UNASSIGNED: "true" }, f.get, f.merge);
  assert.deepEqual(f.writes, []);
});

test("recovery rechecks the App and the tip, leaving newer or already armed PRs alone", () => {
  const f = fixture();
  const recover = (sha) =>
    decide("arm", { ...settings, RECOVER_SHA: sha, RETRY_UNASSIGNED: "true" }, f.get, f.merge);
  recover(old);
  assert.deepEqual(f.writes, []);
  f.pr.user.login = "other[bot]";
  assert.throws(() => recover(next), /origin/);
  f.pr.user.login = settings.APP_SLUG + "[bot]";
  f.checks[0].conclusion = "failure";
  assert.throws(() => recover(next), /Check did not pass/);
  f.checks[0].conclusion = "success";
  recover(next);
  recover(next);
  assert.deepEqual(f.writes, [[42, "--auto", "--squash", "--match-head-commit", next]]);
});

for (const [name, change] of Object.entries({
  "step ran": (f) => f.job.steps.push({ name: "Set up job" }),
  "runner assigned": (f) => (f.job.runner_id = 1),
  "job failed": (f) => (f.job.conclusion = "failure"),
  "capacity notice alone": (f) => f.annotations.shift(),
  "unrelated job": (f) => f.job.id++,
  "another head": (f) => (f.job.head_sha = old),
  "another check": (f) => (f.job.name = "other"),
  "failed sibling": (f) => (f.checks[0].conclusion = "failure"),
  "missing rule": (f) => f.required.pop(),
})) {
  test("cancelled check still blocks auto-merge: " + name, () => {
    const f = cancellation();
    change(f);
    assert.throws(f.arm);
    assert.deepEqual(f.writes, []);
  });
}

test("read beyond 100 checks and refuse a red required check on page two", () => {
  const f = fixture();
  const first = Array.from({ length: 100 }, (_, i) => ({ ...f.checks[0], id: i + 3 }));
  function get(route, ...flags) {
    if (!route.includes("/check-runs")) return f.get(route);
    assert.deepEqual(flags, ["--paginate", "--slurp"]);
    return [
      { total_count: 101, check_runs: first },
      { total_count: 101, check_runs: [f.checks[1]] },
    ];
  }
  f.checks[1].conclusion = "failure";
  assert.throws(() => decide("arm", settings, get, f.merge), /Check did not pass/);
  assert.deepEqual(f.writes, []);
  f.checks[1].conclusion = "success";
  decide("arm", settings, get, f.merge);
  assert.deepEqual(f.writes, [[42, "--auto", "--squash", "--match-head-commit", next]]);
});
