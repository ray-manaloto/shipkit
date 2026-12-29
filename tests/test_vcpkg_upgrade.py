"""Unit and mise-integration tests for cmake/vcpkg-upgrade.cmake.

Uses stdlib-only local bare git repos (file:// for vcpkg and dumb HTTP via
`git update-server-info` for ut) plus a loopback ThreadingHTTPServer mock.
Never accesses the live internet.
"""

from __future__ import annotations

import hashlib
import http.server
import io
import json
import os
import pathlib
import shutil
import subprocess
import tarfile
import tempfile
import threading
import unittest
import urllib.parse

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
PROVIDER_SCRIPT = REPO_ROOT / "cmake" / "vcpkg-upgrade.cmake"

OLD_BASELINE = "ba33ef1a2fb3c6519e819cd767bb8fd1677f1323"
NEW_BASELINE = "2d936b0c73f29bed136514e801335c74c2779203"
ALT_BASELINE = "1111111111111111111111111111111111111111"
BASELINE_STAMP = "2026-12-29T06:04:39Z"

OLD_UT_REF = "dc65567be78febd265ca36c324e1c504512d4d74"
NEW_UT_REF = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
OLD_UT_VER = "1.2.1"
NEW_UT_VER = "1.3.0"
MAJOR_UT_VER = "2.0.0"
UT_STAMP = "2026-12-20T12:00:00Z"


def make_tar_gz(content: bytes = b"ut-header-payload\n") -> tuple[bytes, str]:
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w:gz") as tf:
        info = tarfile.TarInfo(name="ut-src/include/ut/ut.hpp")
        info.size = len(content)
        tf.addfile(info, io.BytesIO(content))
    data = buf.getvalue()
    return data, hashlib.sha512(data).hexdigest()


def run_git(cwd: pathlib.Path, *args: str) -> str:
    env = os.environ.copy()
    env.update(
        {
            "GIT_AUTHOR_NAME": "Test",
            "GIT_AUTHOR_EMAIL": "test@example.com",
            "GIT_COMMITTER_NAME": "Test",
            "GIT_COMMITTER_EMAIL": "test@example.com",
            "GIT_CONFIG_NOSYSTEM": "1",
            "GIT_CONFIG_GLOBAL": os.devnull,
        }
    )
    proc = subprocess.run(
        ["git", *args],
        cwd=cwd,
        env=env,
        capture_output=True,
        text=True,
        check=True,
    )
    return proc.stdout.strip()


def init_bare_vcpkg_repo(root: pathlib.Path) -> tuple[pathlib.Path, str]:
    work = root / "vcpkg-work"
    bare = root / "vcpkg.git"
    work.mkdir()
    run_git(work, "init", "-b", "master")
    (work / "README.md").write_text("mock vcpkg\n", encoding="utf-8")
    run_git(work, "add", "README.md")
    run_git(work, "commit", "-m", "init")
    head = run_git(work, "rev-parse", "HEAD")
    run_git(root, "clone", "--bare", str(work), str(bare))
    return bare, head


def init_bare_ut_repo(
    root: pathlib.Path, tags: dict[str, str], annotated: set[str] | None = None
) -> tuple[pathlib.Path, dict[str, str]]:
    """Create a bare git repo under root/stephenberry/ut.git for dumb HTTP."""
    work = root / "ut-work"
    bare = root / "stephenberry" / "ut.git"
    bare.parent.mkdir(parents=True, exist_ok=True)
    work.mkdir()
    run_git(work, "init", "-b", "main")
    shas: dict[str, str] = {}
    annotated = annotated or set()
    for tag, msg in tags.items():
        (work / "ver.txt").write_text(f"{tag}\n", encoding="utf-8")
        run_git(work, "add", "ver.txt")
        run_git(work, "commit", "-m", msg)
        sha = run_git(work, "rev-parse", "HEAD")
        shas[tag] = sha
        if tag in annotated:
            run_git(work, "tag", "-a", tag, "-m", f"release {tag}")
        else:
            run_git(work, "tag", tag)
    run_git(root, "clone", "--bare", str(work), str(bare))
    run_git(bare, "update-server-info")
    return bare, shas


class MockServer:
    def __init__(self, git_root: pathlib.Path) -> None:
        self.git_root = git_root
        self.routes: dict[str, tuple[int, bytes, str]] = {}
        self.requests: list[str] = []
        self.auth_headers: list[str | None] = []
        parent = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self) -> None:  # noqa: N802
                parent.requests.append(self.path)
                parent.auth_headers.append(self.headers.get("Authorization"))
                if self.path in parent.routes:
                    code, body, ctype = parent.routes[self.path]
                    self.send_response(code)
                    self.send_header("Content-Type", ctype)
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                    return
                # Serve bare git repo files for dumb HTTP git ls-remote
                req_path = urllib.parse.urlsplit(self.path).path
                rel = req_path.lstrip("/")
                if rel.startswith("stephenberry/ut.git/"):
                    candidate = (parent.git_root / rel).resolve()
                    try:
                        candidate.relative_to(parent.git_root.resolve())
                    except ValueError:
                        self.send_response(403)
                        self.end_headers()
                        return
                    if candidate.is_file():
                        data = candidate.read_bytes()
                        self.send_response(200)
                        self.send_header("Content-Type", "application/octet-stream")
                        self.send_header("Content-Length", str(len(data)))
                        self.end_headers()
                        self.wfile.write(data)
                        return
                self.send_response(404)
                self.end_headers()

            def log_message(self, format: str, *args: object) -> None:  # noqa: A002
                return

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.port = self.server.server_address[1]
        self.base_url = f"http://127.0.0.1:{self.port}"
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def set_json(self, path: str, payload: object, status: int = 200) -> None:
        self.routes[path] = (
            status,
            json.dumps(payload).encode("utf-8"),
            "application/json",
        )

    def set_bytes(
        self,
        path: str,
        data: bytes,
        status: int = 200,
        ctype: str = "application/octet-stream",
    ) -> None:
        self.routes[path] = (status, data, ctype)

    def close(self) -> None:
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=5)


def make_shipkit_tree(
    dest: pathlib.Path,
    *,
    baseline: str = OLD_BASELINE,
    config_baseline: str | None = None,
    ut_ver: str = OLD_UT_VER,
    ut_ref: str = OLD_UT_REF,
    ut_sha512: str = "e02212527bc75da3b356aa21307859b7367c3807dc5ca692d8ebe3ee4296c912ad0cbe202e9ea99ed2035240be98946fc4b8bfa23ec0be5e874432a9ce40b289",
    ut_port_version: int | None = None,
) -> None:
    manifest: dict[str, object] = {
        "$schema": "https://raw.githubusercontent.com/microsoft/vcpkg-tool/main/docs/vcpkg.schema.json",
        "name": "shipkit",
        "version": "0.1.10",
        "dependencies": ["cli11", "glaze", "ut"],
    }
    if baseline is not None:
        manifest["builtin-baseline"] = baseline
    (dest / "vcpkg.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    cfg: dict[str, object] = {
        "$schema": "https://raw.githubusercontent.com/microsoft/vcpkg-tool/main/docs/vcpkg-configuration.schema.json",
        "overlay-ports": ["./ports"],
        "overlay-triplets": ["./triplets"],
    }
    if config_baseline is not None:
        cfg["default-registry"] = {
            "kind": "builtin",
            "baseline": config_baseline,
        }
    (dest / "vcpkg-configuration.json").write_text(
        json.dumps(cfg, indent=2) + "\n", encoding="utf-8"
    )

    ut_dir = dest / "ports" / "ut"
    ut_dir.mkdir(parents=True, exist_ok=True)
    ut_meta: dict[str, object] = {
        "name": "ut",
        "version": ut_ver,
        "description": "ut test port",
        "homepage": "https://github.com/stephenberry/ut",
        "license": "MIT",
    }
    if ut_port_version is not None:
        ut_meta["port-version"] = ut_port_version
    (ut_dir / "vcpkg.json").write_text(json.dumps(ut_meta, indent=2) + "\n", encoding="utf-8")
    (ut_dir / "portfile.cmake").write_text(
        f"""# Header-only. Installs the headers and provides ut::ut.
vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO stephenberry/ut
    REF {ut_ref}
    SHA512 {ut_sha512}
    HEAD_REF main
)
""",
        encoding="utf-8",
    )


class VcpkgUpgradeProviderTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self.tmp.name)
        self.git_root = self.root / "git"
        self.git_root.mkdir()
        self.work = self.root / "work"
        self.work.mkdir()
        self.server = MockServer(self.git_root)
        self.vcpkg_bare, self.vcpkg_head = init_bare_vcpkg_repo(self.git_root)
        self.addCleanup(self.server.close)
        self.addCleanup(self.tmp.cleanup)

    def _base_env(self, **extra: str) -> dict[str, str]:
        env = os.environ.copy()
        env.pop("DEPS_UPGRADE_READ_TOKEN", None)
        env.update(
            {
                "GIT_ALLOW_PROTOCOL": "file:http",
                "GIT_CONFIG_NOSYSTEM": "1",
                "GIT_CONFIG_GLOBAL": os.devnull,
                "MISE_DEPS_ROOT": str(REPO_ROOT),
                "MISE_AUTO_INSTALL": "0",
                "MISE_NOT_FOUND_AUTO_INSTALL": "0",
                "VCPKG_UPGRADE_VCPKG_URL": f"file://{self.vcpkg_bare}",
                "VCPKG_UPGRADE_API_URL": self.server.base_url,
                "VCPKG_UPGRADE_RAW_URL": self.server.base_url,
                "VCPKG_UPGRADE_ARCHIVE_URL": self.server.base_url,
            }
        )
        env.update(extra)
        return env

    def _run_provider(
        self,
        mode: str,
        provider: str,
        changes: list[dict[str, object]] | None = None,
        env_extra: dict[str, str] | None = None,
        cwd: pathlib.Path | None = None,
    ) -> subprocess.CompletedProcess[str]:
        files = (
            ["vcpkg.json", "vcpkg-configuration.json"]
            if provider == "vcpkg-baseline"
            else ["ports/ut/vcpkg.json", "ports/ut/portfile.cmake"]
        )
        req = {
            "version": 1,
            "provider": provider,
            "files": files,
            "bump": False,
            "packages": [],
            "cutoff": None,
            "changes": changes or [],
        }
        return subprocess.run(
            ["cmake", "-P", str(PROVIDER_SCRIPT), mode],
            input=json.dumps(req),
            cwd=cwd or self.work,
            env=self._base_env(**(env_extra or {})),
            capture_output=True,
            text=True,
            timeout=30,
        )

    def _configure_baseline_routes(
        self,
        old_sha: str,
        new_sha: str,
        *,
        cli11_old: str = "2.7.2",
        cli11_new: str = "2.7.2",
        glaze_old: str = "9.1.0",
        glaze_new: str = "9.1.0",
        compare_status: str = "ahead",
        behind_by: int = 0,
        merge_base: str | None = None,
        stamp: str = BASELINE_STAMP,
    ) -> None:
        self.server.set_json(
            f"/repos/microsoft/vcpkg/compare/{old_sha}...{new_sha}",
            {
                "status": compare_status,
                "behind_by": behind_by,
                "merge_base_commit": {"sha": merge_base or old_sha},
            },
        )
        self.server.set_json(
            f"/repos/microsoft/vcpkg/commits/{new_sha}",
            {"sha": new_sha, "commit": {"committer": {"date": stamp}}},
        )
        self.server.set_json(
            f"/microsoft/vcpkg/{old_sha}/versions/baseline.json",
            {
                "default": {
                    "cli11": {"baseline": cli11_old},
                    "glaze": {"baseline": glaze_old},
                }
            },
        )
        self.server.set_json(
            f"/microsoft/vcpkg/{new_sha}/versions/baseline.json",
            {
                "default": {
                    "cli11": {"baseline": cli11_new},
                    "glaze": {"baseline": glaze_new},
                }
            },
        )

    def test_baseline_happy_path_plan_apply_and_replan(self) -> None:
        make_shipkit_tree(self.work, baseline=OLD_BASELINE)
        self._configure_baseline_routes(OLD_BASELINE, self.vcpkg_head)

        plan_res = self._run_provider("plan", "vcpkg-baseline")
        self.assertEqual(plan_res.returncode, 0, msg=plan_res.stderr)
        plan = json.loads(plan_res.stdout)
        self.assertEqual(
            plan,
            [
                {
                    "name": "microsoft-vcpkg",
                    "path": "vcpkg.json",
                    "from": OLD_BASELINE,
                    "to": self.vcpkg_head,
                    "published_at": BASELINE_STAMP,
                    "breaking": False,
                }
            ],
        )

        apply_res = self._run_provider("apply", "vcpkg-baseline", changes=plan)
        self.assertEqual(apply_res.returncode, 0, msg=apply_res.stderr)
        updated = json.loads((self.work / "vcpkg.json").read_text(encoding="utf-8"))
        self.assertEqual(updated["builtin-baseline"], self.vcpkg_head)

        replan = self._run_provider("plan", "vcpkg-baseline")
        self.assertEqual(replan.returncode, 0, msg=replan.stderr)
        self.assertEqual(json.loads(replan.stdout), [])

    def test_baseline_up_to_date(self) -> None:
        make_shipkit_tree(self.work, baseline=self.vcpkg_head)
        res = self._run_provider("plan", "vcpkg-baseline")
        self.assertEqual(res.returncode, 0, msg=res.stderr)
        self.assertEqual(json.loads(res.stdout), [])

    def test_baseline_major_bump_marks_breaking(self) -> None:
        make_shipkit_tree(self.work, baseline=OLD_BASELINE)
        self._configure_baseline_routes(
            OLD_BASELINE, self.vcpkg_head, cli11_old="2.7.2", cli11_new="3.0.0"
        )
        res = self._run_provider("plan", "vcpkg-baseline")
        self.assertEqual(res.returncode, 0, msg=res.stderr)
        plan = json.loads(res.stdout)
        self.assertEqual(len(plan), 1)
        self.assertTrue(plan[0]["breaking"])

    def test_baseline_config_layout_and_ambiguity_errors(self) -> None:
        make_shipkit_tree(self.work, baseline=None, config_baseline=OLD_BASELINE)  # type: ignore[arg-type]
        self._configure_baseline_routes(OLD_BASELINE, self.vcpkg_head)
        plan_res = self._run_provider("plan", "vcpkg-baseline")
        self.assertEqual(plan_res.returncode, 0, msg=plan_res.stderr)
        plan = json.loads(plan_res.stdout)
        self.assertEqual(plan[0]["path"], "vcpkg-configuration.json")
        apply_res = self._run_provider("apply", "vcpkg-baseline", changes=plan)
        self.assertEqual(apply_res.returncode, 0, msg=apply_res.stderr)
        cfg = json.loads((self.work / "vcpkg-configuration.json").read_text(encoding="utf-8"))
        self.assertEqual(cfg["default-registry"]["baseline"], self.vcpkg_head)

        # Both present -> ambiguous
        make_shipkit_tree(self.work, baseline=OLD_BASELINE, config_baseline=OLD_BASELINE)
        both = self._run_provider("plan", "vcpkg-baseline")
        self.assertNotEqual(both.returncode, 0)
        self.assertIn("ambiguous", both.stderr.lower())

        # Neither present -> missing
        make_shipkit_tree(self.work, baseline=None, config_baseline=None)  # type: ignore[arg-type]
        none = self._run_provider("plan", "vcpkg-baseline")
        self.assertNotEqual(none.returncode, 0)
        self.assertIn("baseline", none.stderr.lower())

        # Unexpected kind
        make_shipkit_tree(self.work, baseline=None, config_baseline=OLD_BASELINE)  # type: ignore[arg-type]
        cfg = json.loads((self.work / "vcpkg-configuration.json").read_text(encoding="utf-8"))
        cfg["default-registry"]["kind"] = "git"
        (self.work / "vcpkg-configuration.json").write_text(json.dumps(cfg), encoding="utf-8")
        kind = self._run_provider("plan", "vcpkg-baseline")
        self.assertNotEqual(kind.returncode, 0)
        self.assertIn("registry", kind.stderr.lower())

    def test_baseline_lookup_failures_never_report_up_to_date(self) -> None:
        make_shipkit_tree(self.work, baseline=OLD_BASELINE)

        # ls-remote unreachable
        res = self._run_provider(
            "plan",
            "vcpkg-baseline",
            env_extra={"VCPKG_UPGRADE_VCPKG_URL": f"file://{self.root / 'missing.git'}"},
        )
        self.assertNotEqual(res.returncode, 0)
        self.assertNotEqual(res.stdout.strip(), "[]")

        # compare HTTP 500
        self.server.set_json(
            f"/repos/microsoft/vcpkg/compare/{OLD_BASELINE}...{self.vcpkg_head}",
            {"message": "boom"},
            status=500,
        )
        res = self._run_provider("plan", "vcpkg-baseline")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("compare", res.stderr.lower())

        # compare HTTP 403
        self.server.set_json(
            f"/repos/microsoft/vcpkg/compare/{OLD_BASELINE}...{self.vcpkg_head}",
            {"message": "rate limited"},
            status=403,
        )
        res = self._run_provider("plan", "vcpkg-baseline")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("compare", res.stderr.lower())

        # commits HTTP 500
        self._configure_baseline_routes(OLD_BASELINE, self.vcpkg_head)
        self.server.set_json(
            f"/repos/microsoft/vcpkg/commits/{self.vcpkg_head}",
            {"message": "boom"},
            status=500,
        )
        res = self._run_provider("plan", "vcpkg-baseline")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("commit", res.stderr.lower())

        # malformed timestamp
        self._configure_baseline_routes(OLD_BASELINE, self.vcpkg_head, stamp="not-a-timestamp")
        res = self._run_provider("plan", "vcpkg-baseline")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("timestamp", res.stderr.lower())

        # baseline.json 404
        self._configure_baseline_routes(OLD_BASELINE, self.vcpkg_head)
        self.server.set_bytes(
            f"/microsoft/vcpkg/{self.vcpkg_head}/versions/baseline.json",
            b"not found",
            status=404,
        )
        res = self._run_provider("plan", "vcpkg-baseline")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("baseline.json", res.stderr.lower())

        # missing required dependency in baseline.json
        self._configure_baseline_routes(OLD_BASELINE, self.vcpkg_head)
        self.server.set_json(
            f"/microsoft/vcpkg/{self.vcpkg_head}/versions/baseline.json",
            {"default": {"cli11": {"baseline": "2.7.2"}}},
        )
        res = self._run_provider("plan", "vcpkg-baseline")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("glaze", res.stderr.lower())

    def test_baseline_non_fast_forward_rejected(self) -> None:
        make_shipkit_tree(self.work, baseline=OLD_BASELINE)
        for kwargs in (
            {"compare_status": "diverged"},
            {"behind_by": 1},
            {"merge_base": ALT_BASELINE},
        ):
            self._configure_baseline_routes(OLD_BASELINE, self.vcpkg_head, **kwargs)
            res = self._run_provider("plan", "vcpkg-baseline")
            self.assertNotEqual(res.returncode, 0, msg=f"expected failure for {kwargs}")
            self.assertIn("history", res.stderr.lower())

    def test_baseline_candidate_moved_between_plan_and_apply(self) -> None:
        make_shipkit_tree(self.work, baseline=OLD_BASELINE)
        self._configure_baseline_routes(OLD_BASELINE, self.vcpkg_head)
        stale_change = [
            {
                "name": "microsoft-vcpkg",
                "path": "vcpkg.json",
                "from": OLD_BASELINE,
                "to": ALT_BASELINE,
                "published_at": BASELINE_STAMP,
                "breaking": False,
            }
        ]
        res = self._run_provider("apply", "vcpkg-baseline", changes=stale_change)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("candidate moved", res.stderr.lower())
        data = json.loads((self.work / "vcpkg.json").read_text(encoding="utf-8"))
        self.assertEqual(data["builtin-baseline"], OLD_BASELINE)

    def _setup_ut_scenario(
        self,
        *,
        tags: dict[str, str] | None = None,
        annotated: set[str] | None = None,
        releases: list[dict[str, object]] | None = None,
    ) -> dict[str, str]:
        tags = tags or {"v1.2.1": "ut 1.2.1", "v1.3.0": "ut 1.3.0"}
        annotated = annotated if annotated is not None else {"v1.2.1", "v1.3.0"}
        _, shas = init_bare_ut_repo(self.git_root, tags, annotated=annotated)
        old_sha = shas.get("v1.2.1", OLD_UT_REF)
        make_shipkit_tree(self.work, ut_ver="1.2.1", ut_ref=old_sha)
        if releases is None:
            releases = [
                {
                    "tag_name": "v2.0.0",
                    "draft": True,
                    "prerelease": False,
                    "published_at": UT_STAMP,
                },
                {
                    "tag_name": "v1.4.0-rc.1",
                    "draft": False,
                    "prerelease": True,
                    "published_at": UT_STAMP,
                },
                {
                    "tag_name": "v1.3.0",
                    "draft": False,
                    "prerelease": False,
                    "published_at": UT_STAMP,
                },
                {
                    "tag_name": "v1.2.1",
                    "draft": False,
                    "prerelease": False,
                    "published_at": "2026-07-31T10:55:39Z",
                },
            ]
        self.server.set_json("/repos/stephenberry/ut/releases?per_page=20", releases)
        if "v1.3.0" in shas:
            self.server.set_json(
                f"/repos/stephenberry/ut/compare/{old_sha}...{shas['v1.3.0']}",
                {
                    "status": "ahead",
                    "behind_by": 0,
                    "merge_base_commit": {"sha": old_sha},
                },
            )
        return shas

    def test_ut_happy_path_ignores_draft_prerelease_peels_tag_and_hashes(self) -> None:
        shas = self._setup_ut_scenario()
        archive_bytes, expected_sha512 = make_tar_gz(b"ut-1.3.0-bytes\n")
        self.server.set_bytes(
            f"/stephenberry/ut/archive/{shas['v1.3.0']}.tar.gz", archive_bytes
        )

        before_files = set(p.relative_to(self.work) for p in self.work.rglob("*"))
        plan_res = self._run_provider("plan", "vcpkg-ut")
        self.assertEqual(plan_res.returncode, 0, msg=plan_res.stderr)
        plan = json.loads(plan_res.stdout)
        self.assertEqual(
            plan,
            [
                {
                    "name": "ut",
                    "path": "ports/ut/vcpkg.json",
                    "from": "1.2.1",
                    "to": "1.3.0",
                    "published_at": UT_STAMP,
                    "breaking": False,
                }
            ],
        )

        apply_res = self._run_provider("apply", "vcpkg-ut", changes=plan)
        self.assertEqual(apply_res.returncode, 0, msg=apply_res.stderr)
        after_files = set(p.relative_to(self.work) for p in self.work.rglob("*"))
        self.assertEqual(before_files, after_files)

        meta = json.loads((self.work / "ports" / "ut" / "vcpkg.json").read_text(encoding="utf-8"))
        self.assertEqual(meta["version"], "1.3.0")
        portfile = (self.work / "ports" / "ut" / "portfile.cmake").read_text(encoding="utf-8")
        self.assertIn(f"REF {shas['v1.3.0']}", portfile)
        self.assertIn(f"SHA512 {expected_sha512}", portfile)

        replan = self._run_provider("plan", "vcpkg-ut")
        self.assertEqual(replan.returncode, 0, msg=replan.stderr)
        self.assertEqual(json.loads(replan.stdout), [])

    def test_ut_up_to_date(self) -> None:
        _, shas = init_bare_ut_repo(self.git_root, {"v1.2.1": "ut 1.2.1"}, annotated={"v1.2.1"})
        make_shipkit_tree(self.work, ut_ver="1.2.1", ut_ref=shas["v1.2.1"])
        self.server.set_json(
            "/repos/stephenberry/ut/releases?per_page=20",
            [
                {
                    "tag_name": "v1.2.1",
                    "draft": False,
                    "prerelease": False,
                    "published_at": "2026-07-31T10:55:39Z",
                }
            ],
        )
        res = self._run_provider("plan", "vcpkg-ut")
        self.assertEqual(res.returncode, 0, msg=res.stderr)
        self.assertEqual(json.loads(res.stdout), [])

    def test_ut_moved_tag_rejected(self) -> None:
        _, shas = init_bare_ut_repo(self.git_root, {"v1.2.1": "ut 1.2.1"}, annotated={"v1.2.1"})
        make_shipkit_tree(self.work, ut_ver="1.2.1", ut_ref=OLD_UT_REF)
        self.assertNotEqual(shas["v1.2.1"], OLD_UT_REF)
        self.server.set_json(
            "/repos/stephenberry/ut/releases?per_page=20",
            [
                {
                    "tag_name": "v1.2.1",
                    "draft": False,
                    "prerelease": False,
                    "published_at": "2026-07-31T10:55:39Z",
                }
            ],
        )
        res = self._run_provider("plan", "vcpkg-ut")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("moved", res.stderr.lower())

    def test_ut_major_bump_marks_breaking(self) -> None:
        shas = self._setup_ut_scenario(
            tags={"v1.2.1": "ut 1.2.1", "v2.0.0": "ut 2.0.0"},
            annotated={"v1.2.1", "v2.0.0"},
            releases=[
                {
                    "tag_name": "v2.0.0",
                    "draft": False,
                    "prerelease": False,
                    "published_at": UT_STAMP,
                }
            ],
        )
        self.server.set_json(
            f"/repos/stephenberry/ut/compare/{shas['v1.2.1']}...{shas['v2.0.0']}",
            {
                "status": "ahead",
                "behind_by": 0,
                "merge_base_commit": {"sha": shas["v1.2.1"]},
            },
        )
        res = self._run_provider("plan", "vcpkg-ut")
        self.assertEqual(res.returncode, 0, msg=res.stderr)
        plan = json.loads(res.stdout)
        self.assertEqual(plan[0]["to"], MAJOR_UT_VER)
        self.assertTrue(plan[0]["breaking"])

    def test_ut_failures_never_report_up_to_date(self) -> None:
        shas = self._setup_ut_scenario()

        # Releases API 500
        self.server.set_json(
            "/repos/stephenberry/ut/releases?per_page=20", {"message": "boom"}, status=500
        )
        res = self._run_provider("plan", "vcpkg-ut")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("release", res.stderr.lower())

        # Tag missing in ls-remote
        self.server.set_json(
            "/repos/stephenberry/ut/releases?per_page=20",
            [
                {
                    "tag_name": "v1.9.9",
                    "draft": False,
                    "prerelease": False,
                    "published_at": UT_STAMP,
                }
            ],
        )
        res = self._run_provider("plan", "vcpkg-ut")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("tag", res.stderr.lower())

        # Older upstream release
        self.server.set_json(
            "/repos/stephenberry/ut/releases?per_page=20",
            [
                {
                    "tag_name": "v1.1.0",
                    "draft": False,
                    "prerelease": False,
                    "published_at": UT_STAMP,
                }
            ],
        )
        res = self._run_provider("plan", "vcpkg-ut")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("older", res.stderr.lower())

        # Diverged history
        self.server.set_json(
            "/repos/stephenberry/ut/releases?per_page=20",
            [
                {
                    "tag_name": "v1.3.0",
                    "draft": False,
                    "prerelease": False,
                    "published_at": UT_STAMP,
                }
            ],
        )
        self.server.set_json(
            f"/repos/stephenberry/ut/compare/{shas['v1.2.1']}...{shas['v1.3.0']}",
            {
                "status": "diverged",
                "behind_by": 2,
                "merge_base_commit": {"sha": ALT_BASELINE},
            },
        )
        res = self._run_provider("plan", "vcpkg-ut")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("history", res.stderr.lower())

        # Archive 404 on apply leaves files untouched
        self.server.set_json(
            f"/repos/stephenberry/ut/compare/{shas['v1.2.1']}...{shas['v1.3.0']}",
            {
                "status": "ahead",
                "behind_by": 0,
                "merge_base_commit": {"sha": shas["v1.2.1"]},
            },
        )
        plan_res = self._run_provider("plan", "vcpkg-ut")
        self.assertEqual(plan_res.returncode, 0, msg=plan_res.stderr)
        plan = json.loads(plan_res.stdout)
        before_portfile = (self.work / "ports" / "ut" / "portfile.cmake").read_text(
            encoding="utf-8"
        )
        before_meta = (self.work / "ports" / "ut" / "vcpkg.json").read_text(encoding="utf-8")
        self.server.set_bytes(
            f"/stephenberry/ut/archive/{shas['v1.3.0']}.tar.gz", b"missing", status=404
        )
        apply_res = self._run_provider("apply", "vcpkg-ut", changes=plan)
        self.assertNotEqual(apply_res.returncode, 0)
        self.assertEqual(
            (self.work / "ports" / "ut" / "portfile.cmake").read_text(encoding="utf-8"),
            before_portfile,
        )
        self.assertEqual(
            (self.work / "ports" / "ut" / "vcpkg.json").read_text(encoding="utf-8"),
            before_meta,
        )

        # Empty archive rejected
        self.server.set_bytes(f"/stephenberry/ut/archive/{shas['v1.3.0']}.tar.gz", b"")
        apply_empty = self._run_provider("apply", "vcpkg-ut", changes=plan)
        self.assertNotEqual(apply_empty.returncode, 0)
        self.assertIn("empty", apply_empty.stderr.lower())

    def test_mise_group_isolation_and_renovate_separation(self) -> None:
        # Check renovate.json disables vcpkg files
        renovate = json.loads((REPO_ROOT / "renovate.json").read_text(encoding="utf-8"))
        disabled_patterns: set[str] = set()
        for rule in renovate.get("packageRules", []):
            if rule.get("enabled") is False:
                disabled_patterns.update(rule.get("matchFileNames", []))
        self.assertTrue(
            {"vcpkg.json", "vcpkg-configuration.json", "ports/**"}.issubset(disabled_patterns),
            msg=f"renovate.json missing vcpkg disable rule; got {disabled_patterns}",
        )

        # Disposable git copy for real mise dry-run verification
        scratch = self.root / "mise-repo"
        scratch.mkdir()
        shas = self._setup_ut_scenario()
        for rel in (
            "mise.toml",
            "cmake/vcpkg-upgrade.cmake",
            "vcpkg.json",
            "vcpkg-configuration.json",
            "ports/ut/vcpkg.json",
            "ports/ut/portfile.cmake",
        ):
            src = REPO_ROOT / rel
            dst = scratch / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dst)
        # Replace ut REF with the local bare repo tag SHA so ut can compare cleanly
        make_shipkit_tree(scratch, baseline=OLD_BASELINE, ut_ver="1.2.1", ut_ref=shas["v1.2.1"])
        (scratch / "triplets").mkdir(exist_ok=True)
        run_git(scratch, "init", "-b", "main")
        run_git(scratch, "add", ".")
        run_git(scratch, "commit", "-m", "fixture")

        self._configure_baseline_routes(OLD_BASELINE, self.vcpkg_head)
        cmake_dir = self.root / "cmake-bin"
        cmake_dir.mkdir(exist_ok=True)
        cmake_real = shutil.which("cmake")
        self.assertIsNotNone(cmake_real)
        assert cmake_real is not None
        (cmake_dir / "cmake").symlink_to(cmake_real)
        env = self._base_env(
            MISE_EXPERIMENTAL="1",
            MISE_NO_HOOKS="1",
            MISE_TRUSTED_CONFIG_PATHS=str(scratch),
            MISE_CONFIG_DIR=str(self.root / "empty-mise-cfg"),
            PATH=f"{cmake_dir}{os.pathsep}{os.environ['PATH']}",
        )
        (self.root / "empty-mise-cfg").mkdir(exist_ok=True)

        # 1. Whole-project mise deps upgrade --dry-run exits 0 (disjoint ownership)
        deps_dry = subprocess.run(
            ["mise", "deps", "upgrade", "--dry-run"],
            cwd=scratch,
            env=env,
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(
            deps_dry.returncode, 0, msg=f"stdout={deps_dry.stdout}\nstderr={deps_dry.stderr}"
        )

        # 2. mise upgrade --pr --dry-run --json lists only vcpkg-baseline and vcpkg-ut
        all_groups = subprocess.run(
            ["mise", "upgrade", "--pr", "--dry-run", "--json"],
            cwd=scratch,
            env=env,
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(
            all_groups.returncode,
            0,
            msg=f"stdout={all_groups.stdout}\nstderr={all_groups.stderr}",
        )
        parsed = json.loads(all_groups.stdout)
        group_names = sorted(entry["group"] for entry in parsed)
        self.assertEqual(group_names, ["vcpkg-baseline", "vcpkg-ut"])

        # 3. ut outage does NOT block vcpkg-baseline
        self.server.set_json(
            "/repos/stephenberry/ut/releases?per_page=20", {"message": "down"}, status=500
        )
        only_baseline = subprocess.run(
            ["mise", "upgrade", "--pr", "--dry-run", "--json", "--group", "vcpkg-baseline"],
            cwd=scratch,
            env=env,
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(
            only_baseline.returncode,
            0,
            msg=f"stdout={only_baseline.stdout}\nstderr={only_baseline.stderr}",
        )
        self.assertEqual(json.loads(only_baseline.stdout)[0]["group"], "vcpkg-baseline")

        # 4. baseline outage does NOT block vcpkg-ut
        self.server.set_json(
            "/repos/stephenberry/ut/releases?per_page=20",
            [
                {
                    "tag_name": "v1.3.0",
                    "draft": False,
                    "prerelease": False,
                    "published_at": UT_STAMP,
                }
            ],
        )
        env_bad_vcpkg = env.copy()
        env_bad_vcpkg["VCPKG_UPGRADE_VCPKG_URL"] = f"file://{self.root / 'missing.git'}"
        only_ut = subprocess.run(
            ["mise", "upgrade", "--pr", "--dry-run", "--json", "--group", "vcpkg-ut"],
            cwd=scratch,
            env=env_bad_vcpkg,
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(
            only_ut.returncode,
            0,
            msg=f"stdout={only_ut.stdout}\nstderr={only_ut.stderr}",
        )
        self.assertEqual(json.loads(only_ut.stdout)[0]["group"], "vcpkg-ut")


if __name__ == "__main__":
    unittest.main()
