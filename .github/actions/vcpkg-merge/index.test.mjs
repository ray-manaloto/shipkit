import assert from "node:assert/strict";
import { test } from "node:test";
import { decide } from "./policy.mjs";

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
  APP_SLUG: "ray-manaloto-mise-upgrade",
};

function fixture() {
  const pr = {
    number: 42,
    state: "open",
    draft: false,
    auto_merge: null,
    commits: 1,
    changed_files: 2,
    user: { type: "Bot", login: settings.APP_SLUG + "[bot]" },
    head: { repo: { full_name: repo }, ref: branch, sha: next },
    base: { repo: { full_name: repo }, ref: "main" },
  };
  const tip = {
    sha: next,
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
  function get(route) {
    if (route.startsWith("pulls?")) return [pr];
    if (route === "pulls/42") return structuredClone(pr);
    if (route.startsWith("rules/branches/main")) return rules;
    if (route === `commits/${next}`) return tip;
    if (route.startsWith(`commits/${next}/check-runs`))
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
    get,
    merge,
    run: (phase) => decide(phase, settings, get, merge),
  };
}

test("disarm the previous PR before publication and decide again on the new head", () => {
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
    assert.throws(() => f.run("arm"));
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
