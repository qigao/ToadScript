#!/usr/bin/env python3
"""Unit tests for slates/scripts/sync_deps.py and slates/ExternalDeps.json."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import sync_deps


REPO_ROOT = Path(__file__).resolve().parents[2]
MANIFEST_PATH = REPO_ROOT / "slates" / "ExternalDeps.json"


def sample_chttp_manifest():
    return {
        "schema": 1,
        "version": "0.2.3",
        "repository": "qigao/chttp",
        "build_system": "slate",
        "slate_package": "chttp_sdk",
        "commit": "d5827947519e026ed788426abeb0f06bdfcec04c",
        "producer_run": 47129070435,
        "dependencies": {
            "SaltsBase": "0.1.17",
            "CMeta": "0.1.15",
            "SaltsCNet": "0.1.29",
            "SaltsUtils": "0.1.16",
            "vcpkg-cache": "0.1.9",
        },
        "sdks": [
            {
                "profile": "windows-llvm-mingw-x64",
                "asset": "chttp-0.2.3-windows-llvm-mingw-x64.tar",
                "sizeBytes": 2792960,
                "sha256": "83459ad0bf363226eac224ef90a25720be03a2c0cb0b5862ea6cb82cec34fd75",
                "sdk_manifest": {
                    "profile": "windows-llvm-mingw-x64",
                    "source": "d5827947519e026ed788426abeb0f06bdfcec04c",
                },
            }
        ],
    }


def sample_versions():
    return {
        "vcpkg-cache": "0.1.9",
        "salts-base": "0.1.17",
        "cmeta": "0.1.15",
        "salts-utils": "0.1.16",
        "salts-cnet": "0.1.29",
        "chttp": "0.2.3",
    }


class SyncDepsTests(unittest.TestCase):
    def test_manifest_loads_and_profiles_resolve(self):
        manifest = sync_deps.load_manifest(MANIFEST_PATH)
        profile, triplet, host_rid = sync_deps.resolve_profile(
            manifest, "windows-x64", "windows-llvm-mingw-x64", "windows-x64"
        )
        self.assertEqual(profile, "windows-llvm-mingw-x64")
        self.assertEqual(triplet, "qigao-x64-windows-llvm-mingw")
        self.assertEqual(host_rid, "windows-x64")

        profile, triplet, host_rid = sync_deps.resolve_profile(
            manifest, "android-arm64-v8a", "android-arm64", "linux-x64"
        )
        self.assertEqual(profile, "android-arm64")
        self.assertEqual(triplet, "arm64-android")
        self.assertEqual(host_rid, "linux-x64")

        with self.assertRaises(ValueError):
            sync_deps.resolve_profile(manifest, "android-arm64-v8a", "android-arm64", None)

    def test_chttp_manifest_accepts_valid_without_actions_run_api(self):
        manifest = sample_chttp_manifest()
        item = {
            "size": 2792960,
            "digest": "sha256:83459ad0bf363226eac224ef90a25720be03a2c0cb0b5862ea6cb82cec34fd75",
        }
        sync_deps.verify_chttp_manifest(
            manifest,
            "0.2.3",
            sample_versions(),
            "windows-llvm-mingw-x64",
            "chttp-0.2.3-windows-llvm-mingw-x64.tar",
            item,
        )

    def test_chttp_manifest_rejects_digest_mismatch(self):
        manifest = sample_chttp_manifest()
        item = {"size": 2792960, "digest": "sha256:" + "0" * 64}
        with self.assertRaises(ValueError):
            sync_deps.verify_chttp_manifest(
                manifest,
                "0.2.3",
                sample_versions(),
                "windows-llvm-mingw-x64",
                "chttp-0.2.3-windows-llvm-mingw-x64.tar",
                item,
            )

    def test_chttp_manifest_rejects_commit_source_mismatch(self):
        manifest = sample_chttp_manifest()
        manifest["sdks"][0]["sdk_manifest"]["source"] = "deadbeef"
        item = {
            "size": 2792960,
            "digest": "sha256:83459ad0bf363226eac224ef90a25720be03a2c0cb0b5862ea6cb82cec34fd75",
        }
        with self.assertRaises(ValueError):
            sync_deps.verify_chttp_manifest(
                manifest,
                "0.2.3",
                sample_versions(),
                "windows-llvm-mingw-x64",
                "chttp-0.2.3-windows-llvm-mingw-x64.tar",
                item,
            )

    def test_chttp_manifest_rejects_incompatible_cmeta_version(self):
        manifest = sample_chttp_manifest()
        item = {
            "size": 2792960,
            "digest": "sha256:83459ad0bf363226eac224ef90a25720be03a2c0cb0b5862ea6cb82cec34fd75",
        }
        versions = sample_versions()
        versions["cmeta"] = "0.1.16"
        with self.assertRaises(ValueError):
            sync_deps.verify_chttp_manifest(
                manifest,
                "0.2.3",
                versions,
                "windows-llvm-mingw-x64",
                "chttp-0.2.3-windows-llvm-mingw-x64.tar",
                item,
            )
        versions["cmeta"] = "0.2.0"
        with self.assertRaises(ValueError):
            sync_deps.verify_chttp_manifest(
                manifest,
                "0.2.3",
                versions,
                "windows-llvm-mingw-x64",
                "chttp-0.2.3-windows-llvm-mingw-x64.tar",
                item,
            )

    def test_local_env_loader_allowlist_and_precedence(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / ".env").write_text(
                'SALTS_BASE_VERSION="0.1.8"\n'
                "CHTTP_VERSION=0.1.0\n"
                "GITHUB_TOKEN=secret-should-not-load\n",
                encoding="utf-8",
            )
            env = {"CHTTP_VERSION": "0.1.9"}
            sync_deps.load_local_env(root, env)
            self.assertEqual(env["SALTS_BASE_VERSION"], "0.1.8")
            self.assertEqual(env["CHTTP_VERSION"], "0.1.9")
            self.assertNotIn("GITHUB_TOKEN", env)

    def test_write_github_env_and_path(self):
        with tempfile.TemporaryDirectory() as tmp:
            gh_env = Path(tmp) / "env.txt"
            gh_path = Path(tmp) / "path.txt"
            sync_deps.write_github_env(
                {"RE2C_ROOT": "/tools/re2c", "TURBOSCRIPT_RE2C_ROOT": "/tools/re2c"},
                ["/tools/re2c/bin"],
                {"GITHUB_ENV": str(gh_env), "GITHUB_PATH": str(gh_path)},
            )
            self.assertEqual(
                gh_env.read_text(encoding="utf-8").splitlines(),
                ["RE2C_ROOT=/tools/re2c", "TURBOSCRIPT_RE2C_ROOT=/tools/re2c"],
            )
            self.assertEqual(gh_path.read_text(encoding="utf-8").splitlines(), ["/tools/re2c/bin"])

    def test_sync_git_repo_clone_verify_and_dirty_rejection(self):
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            origin = base / "origin"
            origin.mkdir()
            git_env = dict(os.environ)
            git_env.update(
                GIT_AUTHOR_NAME="Test",
                GIT_AUTHOR_EMAIL="test@example.com",
                GIT_COMMITTER_NAME="Test",
                GIT_COMMITTER_EMAIL="test@example.com",
            )
            subprocess.run(["git", "-C", str(origin), "init"], check=True, env=git_env)
            (origin / "README.txt").write_text("v1\n", encoding="utf-8")
            subprocess.run(["git", "-C", str(origin), "add", "README.txt"], check=True, env=git_env)
            subprocess.run(
                ["git", "-C", str(origin), "commit", "-m", "init"], check=True, env=git_env
            )
            subprocess.run(["git", "-C", str(origin), "tag", "v0.1.3"], check=True, env=git_env)

            dest = base / "work" / "infra"
            repo_entry = {
                "name": "vcpkg-cache",
                "url": origin.as_uri(),
                "versionEnv": "VCPKG_CACHE_VERSION",
                "tagPrefix": "v",
                "rootEnv": "VCPKG_CACHE_REPOSITORY_ROOT",
                "defaultPath": "infra",
            }
            env = {
                "VCPKG_CACHE_VERSION": "0.1.3",
                "VCPKG_CACHE_REPOSITORY_ROOT": str(dest),
            }
            with self.assertRaises(ValueError):
                sync_deps.sync_git_repo(repo_entry, base / "work", env, allow_clone=False)

            cloned = sync_deps.sync_git_repo(repo_entry, base / "work", env, allow_clone=True)
            self.assertEqual(cloned, dest.resolve())
            self.assertEqual(sync_deps.sync_git_repo(repo_entry, base / "work", env, allow_clone=False), dest.resolve())

            (dest / "README.txt").write_text("dirty\n", encoding="utf-8")
            with self.assertRaises(ValueError):
                sync_deps.sync_git_repo(repo_entry, base / "work", env, allow_clone=False)


if __name__ == "__main__":
    unittest.main()
