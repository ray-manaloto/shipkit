"""Exercise self-land in a private Herdr session with a harmless shell as its agent."""

import fcntl
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile
import time


def no_report(text):
    """An expected failure must not be one of a sanitizer."""
    assert not re.search("Sanitizer|runtime error:", text), text
    return text


def private_env(root, hc):
    return {
        **{name: value for name, value in os.environ.items() if name.endswith("SAN_OPTIONS")},
        "PATH": os.pathsep.join((str(root / "bin"), str(hc.parent), os.environ["PATH"])),
        "HOME": str(root),
        "XDG_STATE_HOME": str(root / "state"),
        "XDG_CONFIG_HOME": str(root / "config"),
        "XDG_RUNTIME_DIR": str(root / "runtime"),
        "HC_SESSION": f"shipkit-test-{os.getpid()}",
        "PLAN_ID": "fixture",
        "GIT_CONFIG_NOSYSTEM": "1",
    }


def check(root, shipkit, hc, compiler, env):
    topic = root / "topic"
    main = root / "main"
    tools = root / "bin"
    tools.mkdir()
    (root / "runtime").mkdir(mode=0o700)

    def run(*args, cwd=root):
        return subprocess.check_output(
            args, cwd=cwd, env=env, text=True, timeout=30
        ).strip()

    run("git", "init", "-q", "-b", "main", "origin")
    run(
        "git",
        "-C",
        "origin",
        "-c",
        "user.name=Fixture",
        "-c",
        "user.email=fixture@example.com",
        "commit",
        "--allow-empty",
        "-qm",
        "fixture",
    )
    run("git", "clone", "-q", "origin", "main")
    run("git", "worktree", "add", "-q", "-b", "wt/fixture", topic, cwd=main)
    invalid = subprocess.run(
        [shipkit, "pr", "land", "--json"], cwd=topic, env={**env, "GH_HOST": "invalid/host"},
        capture_output=True, text=True, timeout=10,
    )
    assert invalid.returncode == 3
    no_report(invalid.stderr)
    refusal = json.loads(invalid.stdout)
    assert refusal["ok"] is False and refusal["exit_code"] == 3 and "GH_HOST" in refusal["error"]
    sha = run("git", "rev-parse", "HEAD", cwd=topic)
    if sys.platform.startswith("linux"):
        versioned = root / "claude/versions/2.1.335"
        versioned.parent.mkdir(parents=True)
        sleeper = root / "sleeper.cpp"
        # With an argument the main thread ends and another one goes on in the worktree.
        sleeper.write_text(
            "#include <pthread.h>\n#include <unistd.h>\n"
            "void *rest(void *) { sleep(60); _exit(0); }\n"
            "int main(int argc, char **) {\n"
            "  pthread_t other;\n"
            "  if (argc > 1 && pthread_create(&other, nullptr, rest, nullptr) == 0) pthread_exit(nullptr);\n"
            "  return sleep(60);\n}\n"
        )
        run(compiler, "-pthread", str(sleeper), "-o", str(versioned))
        for ended in ([], ["main-thread-ends"]):
            occupant = subprocess.Popen([versioned, *ended], cwd=topic)
            try:
                deadline = time.monotonic() + 10
                stat = Path(f"/proc/{occupant.pid}/stat")
                while ended and ") Z " not in stat.read_text() and time.monotonic() < deadline:
                    time.sleep(0.02)
                blocked = subprocess.run(
                    [shipkit, "pr", "land", "--print-self-tab"],
                    cwd=topic, env=env, capture_output=True, text=True, timeout=30,
                )
                assert blocked.returncode == 3 and f"(PID {occupant.pid})" in no_report(blocked.stderr), blocked
            finally:
                occupant.kill()
                occupant.wait(timeout=5)
    assert run(shipkit, "pr", "land", "--print-self-tab", cwd=main) == ""
    names = run(shipkit, "pr", "land", "--print-helper-env").splitlines()
    assert {"PATH", "MISE_DATA_DIR", "MISE_CONFIG_DIR"} <= set(names), names
    assert not any("=" in name or "TOKEN" in name for name in names), names
    listed = json.loads(run(shipkit, "pr", "land", "--print-helper-env", "--json"))
    assert listed["ok"] is True and listed["data"] == names, listed
    ledger = root / "state/agy-learn/reviews.jsonl"
    ledger.parent.mkdir(parents=True)
    ledger.write_text(
        json.dumps(
            {
                "plan_id": "fixture",
                "outcome": "no_new_proposals",
                "timestamp_unix_ns": 1,
            }
        )
        + "\n"
    )
    pr = {
        "state": "MERGED",
        "headRefName": "wt/fixture",
        "headRefOid": sha,
        "baseRefName": "main",
        "mergeCommit": {"oid": sha},
        "commits": [{"committedDate": "1970-01-01T00:00:00Z"}],
    }
    proxy = tools / "shipkit-land-gh"
    proxy.write_text(
        '#!/bin/sh\n'
        'test -z "${GH_TOKEN:-}" || exit 10\n'
        f'test -f "{root}/usable" || exit 4\n'
        'export GH_TOKEN=fixture-placeholder\nexec gh "$@"\n'
    )
    proxy.chmod(0o755)
    gh = tools / "gh"
    gh.write_text(
        '#!/bin/sh\ntest "$GH_TOKEN" = fixture-placeholder || exit 11\ncase "$1 $2" in\n'
        """'repo view') echo '{"nameWithOwner":"fixture/demo","defaultBranchRef":{"name":"main"}}';;\n"""
        """'api repos/fixture/demo') echo '{"allow_auto_merge":false}';;\n"""
        f"""'pr view') echo '{json.dumps(pr)}';;\n"""
        "*) exit 2;; esac\n"
    )
    gh.chmod(0o755)
    # Herdr recognizes argv[0]. The shell has no hooks or agent runtime.
    agent = tools / "codex"
    agent.symlink_to("/bin/sh")
    # The disposable caller supplies a synthetic credential. Check both the
    # Herdr client environment and the command it sends to its daemon.
    hc_check = tools / "hc"
    hc_check.write_text(
        '#!/bin/sh\n'
        'if [ "$1" = run ]; then\n'
        '  test -z "${GH_TOKEN:-}${HTTPS_PROXY:-}" || exit 12\n'
        '  case "$*" in *fixture-secret*|*fixture-proxy*) exit 13;; esac\n'
        'fi\n'
        f'exec "{hc}" "$@"\n'
    )
    hc_check.chmod(0o755)
    original = gh.read_text()
    gh.write_text(
        original.replace(
            'case "$1 $2" in',
            """
if [ -n "$SHIPKIT_LAND_PARENT" ]; then
  test "$GH_HOST" = "example.invalid" || { echo "lost caller GH_HOST" >&2; exit 8; }
  hc get "$HC_TERMINAL_ID" --json > "$XDG_STATE_HOME/worker.json"
fi
case "$1 $2" in""",
        )
    )
    usable = root / "usable"
    usable.touch()
    with (main / ".git/shipkit-land.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        # A signal during the wait ends the landing at once and changes nothing.
        with subprocess.Popen(
            [shipkit, "pr", "land", "--pr", "1"],
            cwd=topic,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        ) as waiting:
            try:
                said = ""
                for line in waiting.stdout:
                    said += line
                    if "waiting up to 30 seconds for" in line:
                        break
                assert "shipkit-land.lock" in said, said
                waiting.send_signal(signal.SIGTERM)
                assert waiting.wait(timeout=10) == 128 + signal.SIGTERM, waiting
                no_report(said + waiting.stdout.read())
            finally:
                # Leaving the block waits without a limit for a landing that still runs.
                waiting.kill()
        assert topic.is_dir()
    usable.unlink()
    # The same caller must survive denied authentication and use the refreshed
    # lease on its next land, before its cwd disappears.
    command = """
export PATH="$2/bin:$PATH" XDG_STATE_HOME="$2/state" PLAN_ID=fixture GH_HOST=example.invalid
export GH_TOKEN=fixture-secret HTTPS_PROXY=http://fixture-proxy.invalid
fixture_origin=https://
SSH_AUTH_SOCK="${fixture_origin}fixture:fixture-proxy@example.invalid" "$1" pr land --pr 1 > "$2/invalid-env.log" 2>&1 && exit 17
GH_HOST="${fixture_origin}fixture-user:fixture-pass@example.invalid" "$1" pr land --pr 1 > "$2/invalid-host.log" 2>&1 && exit 18
"$1" pr land --pr 1 > "$2/denied.log" 2>&1 && exit 19
test -d "$2/topic" || exit 20
touch "$2/usable"
git worktree lock "$2/topic" || exit 21
"$1" pr land --pr 1 > "$2/locked.log" 2>&1 && exit 22
git worktree unlock "$2/topic" || exit 23
admin=$(git rev-parse --absolute-git-dir)
touch "$admin/index.lock"
"$1" pr land --pr 1 > "$2/index-lock.log" 2>&1 && exit 24
unlink "$admin/index.lock"
mkdir "$2/topic/readonly"
chmod 500 "$2/topic/readonly"
"$1" pr land --pr 1 > "$2/permissions.log" 2>&1 && exit 25
chmod 700 "$2/topic/readonly"
rmdir "$2/topic/readonly"
"$1" pr land --pr 1 --no-audit-warn > "$2/land.log" 2>&1
touch "$2/resumed"
"""
    try:
        subprocess.run(
            [
                hc,
                "run",
                "--no-parent",
                "--no-notify",
                "--name",
                "caller",
                "--cwd",
                topic,
                "--timeout",
                "60",
                "--",
                agent,
                "-c",
                command,
                "fixture",
                shipkit,
                root,
            ],
            env=env,
            timeout=65,
            check=False,
        )
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline and not (root / "resumed").exists():
            if not topic.exists() and not run(
                "git", "branch", "--list", "wt/fixture", cwd=main
            ):
                break
            time.sleep(0.1)
        for log in root.glob("*.log"):
            no_report(log.read_text())
        rejected_env = (root / "invalid-env.log").read_text()
        assert "refused unverified Herdr handoff" in rejected_env and "fixture-proxy" not in rejected_env
        rejected = (root / "invalid-host.log").read_text()
        assert "GH_HOST must contain only a hostname" in rejected and "fixture-pass" not in rejected
        assert "scoped credential helper exited with status 4" in (root / "denied.log").read_text()
        assert "unlocked linked worktree" in (root / "locked.log").read_text()
        assert "Git lock" in (root / "index-lock.log").read_text()
        assert "cannot inspect or remove directory" in (root / "permissions.log").read_text()
        trace = (root / "land.log").read_text()
        assert not (root / "resumed").exists(), trace
        assert not topic.exists(), trace
        worker = json.loads((root / "state/worker.json").read_text())
        assert Path(worker["cwd"]).resolve() == main.resolve()
        assert worker["die_with_parent"] is False
        assert not run("git", "branch", "--list", "wt/fixture", cwd=main), trace
        tabs = json.loads(run(hc, "ls", "--all", "--json"))["terminals"]
        assert not any(
            t.get("name") == "caller"
            or t.get("where") == "caller"
            or t.get("agent") == "codex"
            for t in tabs
        ), tabs
    except Exception:
        for log in sorted(root.glob("*.log")):
            print(f"--- {log.name}\n{log.read_text()}", file=sys.stderr)
        raise
    finally:
        run(hc, "server", "stop")


if __name__ == "__main__":
    # CTest sends SIGTERM at its time limit. As an exception a signal reaches the `finally`.
    for number in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(number, lambda n, _: sys.exit(f"ended by {signal.Signals(n).name}"))
    with tempfile.TemporaryDirectory(prefix="sk-land-", dir="/tmp") as scratch:
        private, herdr = Path(scratch), Path(sys.argv[2]).absolute()
        herdr_env = private_env(private, herdr)
        try:
            check(private, Path(sys.argv[1]).resolve(), herdr, sys.argv[3], herdr_env)
        finally:
            # Any call of hc may have started the private server. Without one this does nothing.
            for number in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT):
                signal.signal(number, signal.SIG_IGN)
            subprocess.run([herdr, "server", "stop"], env=herdr_env, timeout=30, check=True)
