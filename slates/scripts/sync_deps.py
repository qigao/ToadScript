#!/usr/bin/env python3
"""Sync and verify external repositories, published native SDKs, vcpkg cache, and host tools
declared in slates/ExternalDeps.json."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tarfile
import tempfile


VERSION_RE = re.compile(r"^\d+\.\d+\.\d+(?:-[0-9A-Za-z.]+)?$")
SHA256_DIGEST_RE = re.compile(r"^sha256:[0-9a-f]{64}$")
ALLOWED_MANIFEST_POLICIES = frozenset({"none", "salts-base", "cmeta", "chttp"})

LOCAL_ENV_ALLOWLIST = frozenset({
    "VCPKG_CACHE_VERSION",
    "SALTS_BASE_VERSION",
    "CMETA_VERSION",
    "SALTS_UTILS_VERSION",
    "SALTS_CORE_VERSION",
    "CHTTP_VERSION",
    "VCPKG_ROOT",
    "VCPKG_CACHE_REPOSITORY_ROOT",
    "VCPKG_BINARY_SOURCES",
    "VCPKG_INSTALLED_DIR",
    "SALTS_BASE_ROOT",
    "CMETA_ROOT",
    "SALTS_UTILS_ROOT",
    "SALTSCORE_ROOT",
    "CHTTP_ROOT",
    "RE2C_ROOT",
    "TURBOSCRIPT_RE2C_ROOT",
    "LEMON_ROOT",
    "VSDEVCMD_BAT",
    "CMAKE_BUILD_PARALLEL_LEVEL",
    "MSVC_TARGET_TRIPLET",
    "LLVM_NATIVE_TARGET_TRIPLET",
    "GCC_TARGET_TRIPLET",
    "GCC_C_COMPILER",
    "GCC_CXX_COMPILER",
    "LLVM_MINGW_ROOT",
    "LLVM_MINGW_TARGET",
    "LLVM_MINGW_TOOLCHAIN_FILE",
    "ANDROID_NDK_HOME",
})


def run_output(*args, cwd=None):
    return subprocess.check_output(list(map(str, args)), cwd=cwd, text=True).strip()


def run_checked(*args, cwd=None):
    subprocess.run(list(map(str, args)), cwd=cwd, check=True)


def parse_semver_tuple(version_text):
    core = version_text.split("-", 1)[0]
    return tuple(int(part) for part in core.split("."))


def require_version(env, key):
    value = env.get(key, "")
    if not VERSION_RE.fullmatch(value):
        raise ValueError(f"{key} must be an exact release version without v (got {value!r})")
    return value


def load_local_env(repo_root, env):
    """Load non-secret build fields from <repo_root>/.env into env if not already set."""
    dot_env = repo_root / ".env"
    if not dot_env.is_file():
        raise FileNotFoundError(f"Expected local .env at {dot_env}")
    for raw_line in dot_env.read_text(encoding="utf-8-sig").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        key = key.strip()
        value = value.strip()
        if len(value) >= 2 and value[0] == value[-1] and value[0] in ("'", '"'):
            value = value[1:-1]
        if key in LOCAL_ENV_ALLOWLIST and not env.get(key):
            env[key] = value


def load_manifest(manifest_path):
    data = json.loads(Path(manifest_path).read_text(encoding="utf-8-sig"))
    if data.get("schema") != 1:
        raise ValueError(f"Unsupported ExternalDeps manifest schema: {data.get('schema')!r}")
    required_keys = (
        "destination",
        "environmentOutput",
        "hostRids",
        "defaultProfileByRid",
        "profiles",
        "repos",
        "sdks",
        "vcpkgCache",
        "hostTools",
    )
    for key in required_keys:
        if key not in data:
            raise ValueError(f"ExternalDeps manifest missing required key: {key}")
    profiles = data["profiles"]
    if not isinstance(profiles, dict) or not profiles:
        raise ValueError("ExternalDeps manifest requires nonempty profiles map")
    for rid, profile_name in data["defaultProfileByRid"].items():
        if profile_name not in profiles:
            raise ValueError(f"defaultProfileByRid[{rid!r}] references unknown profile {profile_name!r}")
        if profiles[profile_name]["rid"] != rid:
            raise ValueError(f"Profile {profile_name!r} rid mismatch for defaultProfileByRid[{rid!r}]")
    for sdk in data["sdks"]:
        policy = sdk.get("manifestPolicy", "none")
        if policy not in ALLOWED_MANIFEST_POLICIES:
            raise ValueError(f"Unsupported manifestPolicy {policy!r} for SDK {sdk.get('name')!r}")
    return data


def resolve_profile(manifest, rid, profile, host_rid):
    default_profiles = manifest["defaultProfileByRid"]
    profiles = manifest["profiles"]
    host_rids = set(manifest["hostRids"])
    if rid not in default_profiles:
        raise ValueError(f"Unsupported target RID: {rid}")
    selected_profile = profile or default_profiles[rid]
    if selected_profile not in profiles:
        raise ValueError(f"Unsupported SDK profile: {selected_profile}")
    profile_info = profiles[selected_profile]
    if profile_info["rid"] != rid:
        raise ValueError(f"SDK profile {selected_profile} does not match target RID {rid}")
    selected_host_rid = host_rid or rid
    if selected_host_rid not in host_rids:
        raise ValueError(f"Cross builds require --host-rid in {sorted(host_rids)}")
    return selected_profile, profile_info["triplet"], selected_host_rid


def sync_git_repo(repo_entry, repo_root, env, allow_clone=False):
    name = repo_entry["name"]
    version_value = require_version(env, repo_entry["versionEnv"])
    tag = repo_entry.get("tagPrefix", "v") + version_value
    root_env = repo_entry["rootEnv"]
    configured = env.get(root_env, "").strip()
    if configured:
        checkout = Path(configured)
        if not checkout.is_absolute():
            checkout = (repo_root / checkout).resolve()
        else:
            checkout = checkout.resolve()
    else:
        checkout = (repo_root / repo_entry["defaultPath"]).resolve()

    if not checkout.exists():
        if not allow_clone:
            raise ValueError(
                f"External repo '{name}' checkout not found at {checkout}; "
                f"set {root_env} or pass --clone"
            )
        checkout.parent.mkdir(parents=True, exist_ok=True)
        run_checked("git", "init", str(checkout))
        run_checked("git", "-C", str(checkout), "remote", "add", "origin", repo_entry["url"])
        run_checked(
            "git",
            "-C",
            str(checkout),
            "fetch",
            "--no-tags",
            "--depth",
            "1",
            "origin",
            f"refs/tags/{tag}:refs/tags/{tag}",
        )
        run_checked("git", "-C", str(checkout), "checkout", "--detach", "FETCH_HEAD")

    if not (checkout / ".git").exists():
        raise ValueError(f"External repo '{name}' path is not a Git checkout: {checkout}")
    head_commit = run_output("git", "-C", str(checkout), "rev-parse", "HEAD")
    tag_commit = run_output("git", "-C", str(checkout), "rev-parse", f"{tag}^{{commit}}")
    if head_commit != tag_commit:
        raise ValueError(
            f"External repo '{name}' at {checkout} is at {head_commit}, "
            f"expected {tag} ({tag_commit})"
        )
    if run_output("git", "-C", str(checkout), "status", "--porcelain"):
        raise ValueError(f"External repo '{name}' at {checkout} has uncommitted local changes")
    return checkout


def verify_salts_base_manifest(
    manifest, version_value, release_tag, vcpkg_cache_version, selected_profile, triplet, asset_name, item
):
    matches = [s for s in manifest["sdks"] if s["platform"] == selected_profile]
    if len(matches) != 1:
        raise ValueError(f"SaltsBase manifest missing unique profile {selected_profile}")
    producer = matches[0]
    if (
        manifest["schemaVersion"] != 1
        or manifest["name"] != "SaltsBase"
        or manifest["repository"] != "https://github.com/qigao/salts-base"
        or manifest["version"] != version_value
        or manifest["tag"] != release_tag
        or manifest["dependencies"]["release"] != "v" + vcpkg_cache_version
        or manifest["ci"]["conclusion"] != "success"
        or not manifest["ci"]["runId"]
        or producer["file"] != asset_name
        or producer["triplet"] != triplet
        or producer["sizeBytes"] != item["size"]
        or "sha256:" + producer["sha256"] != item["digest"]
    ):
        raise ValueError("SaltsBase manifest does not qualify the selected SDK")


def verify_cmeta_manifest(
    manifest, version_value, vcpkg_cache_version, salts_base_version, selected_profile, asset_name, item
):
    matches = [s for s in manifest["sdks"] if s["platform"] == selected_profile]
    if len(matches) != 1:
        raise ValueError(f"CMeta manifest missing unique profile {selected_profile}")
    producer = matches[0]
    if (
        manifest["schemaVersion"] != 1
        or manifest["name"] != "cmeta"
        or manifest["version"] != version_value
        or manifest["repository"] != "https://github.com/qigao/cmeta"
        or manifest["ci"]["conclusion"] != "success"
        or producer["file"] != asset_name
        or producer["sizeBytes"] != item["size"]
        or "sha256:" + producer["sha256"] != item["digest"]
        or manifest["dependencies"]["vcpkg-cache"] != vcpkg_cache_version
    ):
        raise ValueError("CMeta manifest does not qualify the selected SDK")
    required_base = manifest["dependencies"]["SaltsBase"]
    if required_base != salts_base_version:
        raise ValueError(
            f"CMeta {version_value} release requires SaltsBase {required_base}; "
            f"selected {salts_base_version}. A matching published CMeta SDK is required."
        )


def verify_chttp_manifest(manifest, version_value, versions, selected_profile, asset_name, item):
    matches = [s for s in manifest["sdks"] if s["profile"] == selected_profile]
    if len(matches) != 1:
        raise ValueError(f"CHttp manifest missing unique profile {selected_profile}")
    producer = matches[0]
    dependencies = manifest["dependencies"]
    # CMeta publishes SameMinorVersion compatibility. A selected patch upgrade
    # must still match SaltsBase exactly via CMeta's own release manifest.
    cmeta_version = parse_semver_tuple(versions["cmeta"])
    cmeta_minimum = parse_semver_tuple(dependencies["CMeta"])
    if (
        manifest["schema"] != 1
        or manifest["repository"] != "qigao/chttp"
        or manifest["cmake_package"] != "Chttp"
        or manifest["version"] != version_value
        or not manifest.get("producer_run")
        or not manifest.get("commit")
        or producer["asset"] != asset_name
        or producer["sizeBytes"] != item["size"]
        or "sha256:" + producer["sha256"] != item["digest"]
        or producer["sdk_manifest"]["profile"] != selected_profile
        or producer["sdk_manifest"].get("source") != manifest["commit"]
        or cmeta_version[:2] != cmeta_minimum[:2]
        or cmeta_version < cmeta_minimum
        or any(
            dependencies[key] != versions[dep_name]
            for key, dep_name in (
                ("SaltsBase", "salts-base"),
                ("SaltsCNet", "salts-cnet"),
                ("SaltsUtils", "salts-utils"),
                ("vcpkg-cache", "vcpkg-cache"),
            )
        )
    ):
        raise ValueError("CHttp manifest does not qualify the selected SDK/dependency set")


def write_github_env(environment, runtime_bins, process_env=None):
    target_env = os.environ if process_env is None else process_env
    github_env = target_env.get("GITHUB_ENV", "")
    github_path = target_env.get("GITHUB_PATH", "")
    if not github_env or not github_path:
        raise ValueError("GITHUB_ENV and GITHUB_PATH are required when --github-env is set")
    with Path(github_env).open("a", encoding="utf-8") as stream:
        for key, value in environment.items():
            stream.write(f"{key}={value}\n")
    with Path(github_path).open("a", encoding="utf-8") as stream:
        for bin_dir in runtime_bins:
            stream.write(f"{bin_dir}\n")


def collect_versions(manifest, env):
    versions = {}
    for repo in manifest["repos"]:
        versions[repo["name"]] = require_version(env, repo["versionEnv"])
    for sdk in manifest["sdks"]:
        versions[sdk["name"]] = require_version(env, sdk["versionEnv"])
    return versions


def cmd_repos(args, manifest, repo_root, env):
    selected = manifest["repos"]
    if args.repo:
        selected = [r for r in selected if r["name"] in args.repo]
        found = {r["name"] for r in selected}
        missing = sorted(set(args.repo) - found)
        if missing:
            raise ValueError(f"Unknown external repo(s): {', '.join(missing)}")
    result = {}
    for repo_entry in selected:
        checkout = sync_git_repo(repo_entry, repo_root, env, allow_clone=args.clone)
        result[repo_entry["rootEnv"]] = checkout.as_posix()
        print(
            f"Verified external repo {repo_entry['name']} ({repo_entry['tagPrefix']}{env[repo_entry['versionEnv']]}) at {checkout.as_posix()}",
            file=sys.stderr,
        )
    if args.github_env:
        write_github_env(result, [])
    if args.json:
        print(json.dumps(result))
    return 0


def cmd_sync(args, manifest, repo_root, env):
    selected_profile, triplet, host_rid = resolve_profile(
        manifest, args.rid, args.profile, args.host_rid
    )
    versions = collect_versions(manifest, env)

    repo_checkouts = {}
    for repo_entry in manifest["repos"]:
        repo_checkouts[repo_entry["name"]] = sync_git_repo(
            repo_entry, repo_root, env, allow_clone=args.clone
        )

    vcpkg_cfg = manifest["vcpkgCache"]
    infra = repo_checkouts[vcpkg_cfg["repo"]]
    spec = importlib.util.spec_from_file_location(
        "archive_transport", infra / "scripts/setup-compiler-toolchain.py"
    )
    if spec is None or spec.loader is None:
        raise ValueError(f"Missing archive transport script in {infra}")
    transport = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(transport)

    destination = (
        Path(args.destination).resolve()
        if args.destination
        else (repo_root / manifest["destination"]).resolve()
    )
    archives = destination / "archives"
    archives.mkdir(parents=True, exist_ok=True)

    environment = {}
    for repo_entry in manifest["repos"]:
        environment[repo_entry["versionEnv"]] = versions[repo_entry["name"]]
        environment[repo_entry["rootEnv"]] = repo_checkouts[repo_entry["name"]].as_posix()
    for sdk_entry in manifest["sdks"]:
        environment[sdk_entry["versionEnv"]] = versions[sdk_entry["name"]]

    environment["VCPKG_TARGET_TRIPLET"] = triplet
    environment["VCPKG_BINARY_SOURCES"] = env.get(
        "VCPKG_BINARY_SOURCES",
        "clear;default,readwrite;nugettimeout,1800;nugetconfig,"
        + (repo_root / "slates/vcpkg-cache.nuget.config").as_posix()
        + ",read",
    )
    if args.rid == "android-arm64-v8a":
        environment["ANDROID_ABI"] = "arm64-v8a"

    releases = {}

    def get_release(github_repo, version_value):
        cache_key = (github_repo, version_value)
        if cache_key not in releases:
            selected = json.loads(
                run_output("gh", "api", f"repos/{github_repo}/releases/tags/v{version_value}")
            )
            if selected["draft"] or selected["tag_name"] != "v" + version_value:
                raise ValueError(f"Expected an exact published release: {github_repo} v{version_value}")
            releases[cache_key] = selected
        return releases[cache_key]

    def get_asset(github_repo, version_value, asset_name):
        items = [a for a in get_release(github_repo, version_value)["assets"] if a["name"] == asset_name]
        if len(items) != 1 or not SHA256_DIGEST_RE.fullmatch(items[0].get("digest", "")):
            raise ValueError(f"Missing unique SHA-256-qualified asset: {github_repo}/{asset_name}")
        return items[0]

    def download_asset(github_repo, version_value, asset_name):
        item = get_asset(github_repo, version_value, asset_name)
        archive = archives / asset_name
        if not archive.exists():
            transport.verified_download(
                item["browser_download_url"], archive, item["digest"][7:], transport.MAX_ARCHIVE
            )
        with archive.open("rb") as stream:
            digest = hashlib.file_digest(stream, "sha256").hexdigest()
        if digest != item["digest"][7:] or archive.stat().st_size != item["size"]:
            raise ValueError(f"Release archive size/digest mismatch: {asset_name}")
        return archive, item

    runtime_bins = []

    for sdk_entry in manifest["sdks"]:
        sdk_name = sdk_entry["name"]
        github_repo = sdk_entry["github"]
        sdk_version = versions[sdk_name]
        sdk_profile = sdk_entry.get("profileMap", {}).get(selected_profile, selected_profile)
        asset_name = f"{sdk_name}-{sdk_version}-{sdk_profile}.tar"
        policy = sdk_entry.get("manifestPolicy", "none")

        if policy != "none":
            metadata_path, _ = download_asset(
                github_repo, sdk_version, f"{sdk_name}-{sdk_version}-manifest.json"
            )
            sdk_manifest = json.loads(metadata_path.read_text(encoding="utf-8-sig"))
            item = get_asset(github_repo, sdk_version, asset_name)
            if policy == "salts-base":
                verify_salts_base_manifest(
                    sdk_manifest,
                    sdk_version,
                    get_release(github_repo, sdk_version)["tag_name"],
                    versions["vcpkg-cache"],
                    sdk_profile,
                    triplet,
                    asset_name,
                    item,
                )
            elif policy == "cmeta":
                verify_cmeta_manifest(
                    sdk_manifest,
                    sdk_version,
                    versions["vcpkg-cache"],
                    versions["salts-base"],
                    sdk_profile,
                    asset_name,
                    item,
                )
            elif policy == "chttp":
                verify_chttp_manifest(
                    sdk_manifest, sdk_version, versions, sdk_profile, asset_name, item
                )

        archive, item = download_asset(github_repo, sdk_version, asset_name)
        target = destination / f"{sdk_name}-{sdk_version}-{sdk_profile}"
        receipt = {
            "repository": sdk_name,
            "version": sdk_version,
            "profile": sdk_profile,
            "sha256": item["digest"][7:],
        }
        if target.exists():
            receipt_file = target / "receipt.json"
            if not receipt_file.is_file() or json.loads(receipt_file.read_text(encoding="utf-8")) != receipt:
                raise ValueError(f"SDK receipt mismatch; choose a fresh destination: {target}")
        else:
            with tempfile.TemporaryDirectory(dir=destination) as temporary:
                staging = Path(temporary) / "sdk"
                staging.mkdir()
                with tarfile.open(archive) as package:
                    package.extractall(staging, filter="data")
                (staging / "receipt.json").write_text(json.dumps(receipt) + "\n", encoding="utf-8")
                staging.rename(target)

        required_path = target / sdk_entry["requiredFile"]
        if not required_path.is_file():
            raise ValueError(f"Incomplete SDK: {required_path}")
        environment[sdk_entry["rootEnv"]] = target.as_posix()
        if sdk_entry.get("pathBin"):
            runtime_bins.append((target / "bin").as_posix())
        print(f"Restored {sdk_name} {sdk_version} ({sdk_profile})", file=sys.stderr)

    helper = infra / "scripts/restore-native-dependency.py"
    child_env = dict(os.environ)
    child_env.update(environment)
    child_env["VCPKG_TARGET_TRIPLET"] = triplet
    lock = destination / f"vcpkg-cache-{triplet}.lock.json"
    subprocess.run(
        [
            sys.executable,
            str(helper),
            "resolve-release",
            str(repo_root / vcpkg_cfg["descriptor"]),
            "--output-lock",
            str(lock),
        ],
        env=child_env,
        check=True,
    )
    vcpkg_receipt = json.loads(
        subprocess.check_output(
            [
                sys.executable,
                str(helper),
                "locked",
                str(lock),
                "--destination",
                str(destination / f"vcpkg-cache-{versions['vcpkg-cache']}-{triplet}"),
                "--payload",
                vcpkg_cfg["payload"],
                "--require",
                vcpkg_cfg["requiredFileTemplate"].format(triplet=triplet),
                "--reuse",
            ],
            env=child_env,
            text=True,
        ).strip()
    )
    environment[vcpkg_cfg["rootEnv"]] = vcpkg_receipt["root"]

    for tool_entry in manifest["hostTools"]:
        tool_version = require_version(env, tool_entry["versionEnv"])
        package_id = tool_entry["packageId"]
        package_version = tool_entry["packageVersion"]
        nupkg_name = f"{package_id}.{package_version}.nupkg"
        archive, item = download_asset(tool_entry["github"], tool_version, nupkg_name)
        tool_lock = destination / (nupkg_name + ".lock.json")
        tool_lock.write_text(
            json.dumps(
                {
                    "schema": 1,
                    "sha256": item["digest"][7:],
                    "source": {
                        "kind": "package",
                        "feed": "https://nuget.pkg.github.com/qigao/index.json",
                        "id": package_id,
                        "version": package_version,
                    },
                }
            )
            + "\n",
            encoding="utf-8",
        )
        payload = tool_entry["payloadTemplate"].format(host_rid=host_rid)
        required_bin = tool_entry["requiredBinary"] + (".exe" if host_rid.startswith("windows") else "")
        tool_receipt = json.loads(
            subprocess.check_output(
                [
                    sys.executable,
                    str(helper),
                    "locked",
                    str(tool_lock),
                    "--archive",
                    str(archive),
                    "--destination",
                    str(destination / f"{package_id}-{package_version}-{payload.replace('/', '-')}"),
                    "--payload",
                    payload,
                    "--require",
                    required_bin,
                    "--reuse",
                    "--executable",
                    required_bin,
                ],
                env=child_env,
                text=True,
            ).strip()
        )
        tool_root = tool_receipt["root"]
        for root_env in tool_entry["rootEnvs"]:
            environment[root_env] = tool_root
        if tool_entry.get("pathBin"):
            runtime_bins.insert(0, (Path(tool_root) / "bin").as_posix())
        print(f"Restored host tool {tool_entry['name']} {package_version} ({host_rid})", file=sys.stderr)

    output_path = (
        Path(args.output_env).resolve()
        if args.output_env
        else (repo_root / manifest["environmentOutput"]).resolve()
    )
    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_text(json.dumps(environment, indent=2) + "\n", encoding="utf-8")

    if args.github_env:
        write_github_env(environment, runtime_bins)

    if args.json:
        print(json.dumps(environment))
    else:
        print(
            f"Synced external dependencies for {args.rid} ({selected_profile}, {triplet}) -> {output_path.as_posix()}",
            file=sys.stderr,
        )
    return 0


def cmd_verify(args, manifest, repo_root, env):
    if args.check_installed:
        if args.rid:
            _, triplet, host_rid = resolve_profile(manifest, args.rid, args.profile, args.host_rid)
        else:
            triplet = env.get("VCPKG_TARGET_TRIPLET", "")
            host_rid = args.host_rid or ("windows-x64" if os.name == "nt" else "")
        for repo_entry in manifest["repos"]:
            sync_git_repo(repo_entry, repo_root, env, allow_clone=False)
        for sdk_entry in manifest["sdks"]:
            root_value = env.get(sdk_entry["rootEnv"], "")
            if not root_value:
                raise ValueError(f"Missing installed SDK env var: {sdk_entry['rootEnv']}")
            required = Path(root_value) / sdk_entry["requiredFile"]
            if not required.is_file():
                raise ValueError(f"Missing required SDK file: {required}")
        vcpkg_cfg = manifest["vcpkgCache"]
        vcpkg_root = env.get(vcpkg_cfg["rootEnv"], "")
        if not vcpkg_root:
            raise ValueError(f"Missing installed vcpkg env var: {vcpkg_cfg['rootEnv']}")
        if triplet:
            req = Path(vcpkg_root) / vcpkg_cfg["requiredFileTemplate"].format(triplet=triplet)
            if not req.is_file():
                raise ValueError(f"Missing required vcpkg header: {req}")
        for tool_entry in manifest["hostTools"]:
            root_env = tool_entry["rootEnvs"][0]
            root_value = env.get(root_env, "")
            if not root_value:
                raise ValueError(f"Missing installed host tool env var: {root_env}")
            suffix = ".exe" if host_rid.startswith("windows") else ""
            req = Path(root_value) / (tool_entry["requiredBinary"] + suffix)
            if not req.is_file():
                raise ValueError(f"Missing required host tool binary: {req}")
        print("Verified installed external dependencies and repos.", file=sys.stderr)
    else:
        print(
            f"Verified ExternalDeps manifest ({len(manifest['repos'])} repo(s), "
            f"{len(manifest['sdks'])} SDK(s), {len(manifest['hostTools'])} host tool(s)).",
            file=sys.stderr,
        )
    return 0


def build_parser():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--manifest",
        type=Path,
        default=Path(__file__).resolve().parents[1] / "ExternalDeps.json",
        help="Path to slates/ExternalDeps.json",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    p_sync = sub.add_parser("sync", help="Sync external repos, published SDKs, vcpkg cache, and host tools")
    p_sync.add_argument("--rid", required=True)
    p_sync.add_argument("--host-rid")
    p_sync.add_argument("--profile")
    p_sync.add_argument("--destination")
    p_sync.add_argument("--output-env")
    p_sync.add_argument("--local", action="store_true", help="Load non-secret build fields from repo .env")
    p_sync.add_argument("--clone", action="store_true", help="Clone missing external Git repos at exact pinned tags")
    p_sync.add_argument("--github-env", action="store_true", help="Export paths to GITHUB_ENV and GITHUB_PATH")
    p_sync.add_argument("--json", action="store_true", help="Print restored environment JSON to stdout")

    p_repos = sub.add_parser("repos", help="Sync or verify declared external Git repositories")
    p_repos.add_argument("--repo", action="append", help="Limit to named repo(s)")
    p_repos.add_argument("--local", action="store_true", help="Load non-secret build fields from repo .env")
    p_repos.add_argument("--clone", action="store_true", help="Clone missing external Git repos at exact pinned tags")
    p_repos.add_argument("--github-env", action="store_true", help="Export repo roots to GITHUB_ENV")
    p_repos.add_argument("--json", action="store_true", help="Print repo roots JSON to stdout")

    p_verify = sub.add_parser("verify", help="Verify ExternalDeps manifest and optionally installed SDKs")
    p_verify.add_argument("--local", action="store_true", help="Load non-secret build fields from repo .env")
    p_verify.add_argument("--check-installed", action="store_true", help="Verify installed SDK/tool paths on disk")
    p_verify.add_argument("--rid")
    p_verify.add_argument("--host-rid")
    p_verify.add_argument("--profile")
    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    manifest_path = args.manifest.resolve()
    repo_root = Path(__file__).resolve().parents[2]
    manifest = load_manifest(manifest_path)

    env = dict(os.environ)
    if getattr(args, "local", False):
        load_local_env(repo_root, env)

    if args.command == "sync":
        return cmd_sync(args, manifest, repo_root, env)
    if args.command == "repos":
        return cmd_repos(args, manifest, repo_root, env)
    if args.command == "verify":
        return cmd_verify(args, manifest, repo_root, env)
    raise ValueError(f"Unsupported command: {args.command}")


if __name__ == "__main__":
    raise SystemExit(main())
