#!/usr/bin/env python3
"""Compile the shaders a set of features needs, without the game, and say which ones fail.

Needs no Windows, no game and no mod manager: Microsoft's own compiler DLL runs under Wine. The shader list is the
one build-shader-cache.py ships caches for (permutations captured from real game logs plus the features' own programs),
narrowed to the features that are switched on.

    python tools/precheck-shaders/precheck.py                                      # the default feature set
    python tools/precheck-shaders/precheck.py --disable UnifiedWater,TreeWind      # with these under "Disable at Boot"
    python tools/precheck-shaders/precheck.py --source-root ../other-checkout --only Lighting,Water --json out.json

Setup on Ubuntu: apt install wine64 gcc-mingw-w64-x86-64, pip install pyyaml. The compiler DLL is taken from
Microsoft's NuGet package on first use (--dll uses another copy).

Not covered: permutations no captured log contains, shaders other mods bring, options changed from their default,
and everything that happens after compiling (bindings, driver, look, speed).
Exit code: 0 all compiled, 1 at least one failed, 2 the check itself could not run.
"""

import argparse
import hashlib
import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import types
import urllib.request
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
NUGET = "https://api.nuget.org/v3-flatcontainer/microsoft.windowsdesktop.app.runtime.win-x64"
NUGET_VERSION = "8.0.11"
DLL_NAME = "D3DCompiler_47_cor3.dll"
STRICT, SKIP_OPTIMIZATION, OPTIMIZE_3 = 1 << 11, 1 << 2, 1 << 15
SUFFIX_PROFILE = {".pso": "ps_5_0", ".vso": "vs_5_0", ".cso": "cs_5_0"}
END_OF_DIAGNOSTICS = "\x1e"


def parse_shader_configs(path):
    """(source, stage, entry, defines) per permutation of a validation config, as hlslkit reads it."""
    import yaml

    cfg = yaml.load(Path(path).read_text(encoding="utf-8"), Loader=getattr(yaml, "CSafeLoader", yaml.SafeLoader))
    stage_common = {"PSHADER": "common_pshader_defines", "VSHADER": "common_vshader_defines", "CSHADER": "common_cshader_defines"}
    result = []
    for shader in cfg["shaders"]:
        for stage, block in shader["configs"].items():
            common = [*cfg.get("common_defines", []), *cfg.get(stage_common.get(stage), []), *block.get("common_defines", [])]
            for entry in block["entries"]:
                result.append((shader["file"], stage, entry["entry"], list(dict.fromkeys(common + entry.get("defines", [])))))
    return result


def load_cache_tool(source_root):
    """build-shader-cache.py of the checked sources. It takes two helpers from hlslkit; only names are hashed here."""
    package, configs, digest = (types.ModuleType(n) for n in ("hlslkit", "hlslkit.compile_shaders", "hlslkit.shader_digest"))
    configs.parse_shader_configs = parse_shader_configs
    digest.hash_string = lambda text: hashlib.md5(text.encode()).hexdigest()
    digest.to_hex = lambda value: value
    if importlib.util.find_spec("hlslkit") is None:
        sys.modules.update({"hlslkit": package, "hlslkit.compile_shaders": configs, "hlslkit.shader_digest": digest})
    spec = importlib.util.spec_from_file_location("build_shader_cache", source_root / "tools/build-shader-cache.py")
    tool = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(tool)
    return tool


def limit_features(tool, source_root, disabled):
    """Make the cache tool plan for the given boot switches instead of a default install."""
    default_plan = tool.profile_strip_defines
    known = {ini.stem for ini in (source_root / "features").glob("*/Shaders/Features/*.ini")}
    unknown = disabled - known
    if unknown:
        raise ValueError(f"No such feature: {', '.join(sorted(unknown))}")
    defines = tool.feature_define_map(source_root)

    def plan(root, profile, runtime="SE"):
        strip, include, off = default_plan(root, profile, runtime)
        return strip | {defines[name] for name in disabled if defines.get(name)}, include, off | disabled

    tool.profile_strip_defines = plan


def plan_jobs(tool, source_root, runtime, work):
    """{cache path: (source, entry point, profile, flags, defines)} for everything the feature set may compile."""
    strip, _, _ = tool.profile_strip_defines(source_root, "aio", runtime)
    config = tool.filter_profile_defines(tool.CONFIGS[runtime], work / "config.yaml", strip, source_root)
    jobs = {}
    drop = tool._RELEASE_STRIPPED_DEFINES
    for source, stage, entry, defines in parse_shader_configs(config):
        stage = tool._HLSLKIT_STAGES.get(stage, stage)
        suffix = tool._SHADER_STAGES[stage][1]
        relative = f"{Path(source).stem}/{entry.rsplit(':', 1)[1]}{suffix}"
        kept = [d for d in defines if d.partition("=")[0] not in drop]
        if stage not in kept:
            kept.append(stage)
        jobs[relative] = (source, "main", SUFFIX_PROFILE[suffix], flags_for(tool, relative), kept)
    for relative, request in tool.extra_shader_requests(source_root, runtime).items():
        defines = [name if value is None else f"{name}={value}" for name, value in request["defines"]]
        jobs[relative] = (request["source"], request["entryPoint"], request["profile"], flags_for(tool, relative), defines)
    return jobs


def flags_for(tool, relative):
    return STRICT | (SKIP_OPTIMIZATION if tool.skips_optimization(relative) else OPTIMIZE_3)


def get_dll(cache):
    dll = cache / DLL_NAME
    if not dll.is_file():
        cache.mkdir(parents=True, exist_ok=True)
        archive = cache / "package.zip"
        name = f"microsoft.windowsdesktop.app.runtime.win-x64.{NUGET_VERSION}.nupkg"
        with urllib.request.urlopen(f"{NUGET}/{NUGET_VERSION}/{name}", timeout=120) as reply, open(archive, "wb") as out:
            shutil.copyfileobj(reply, out)
        with zipfile.ZipFile(archive) as package:
            member = next(m for m in package.namelist() if m.endswith("/" + DLL_NAME))
            dll.write_bytes(package.read(member))
        archive.unlink()
    return dll


def compile_all(jobs, shaders, dll, work, threads):
    """Yield (index, result, diagnostics) as the compiler finishes each job."""
    exe = work / "compile_batch.exe"
    subprocess.run(["x86_64-w64-mingw32-gcc", "-O2", "-o", str(exe), str(HERE / "compile_batch.c")], check=True)
    job_file = work / "jobs.txt"
    lines = ("\t".join([source, entry, profile, str(flags), *defines]) for source, entry, profile, flags, defines in jobs)
    job_file.write_text("".join(line + "\n" for line in lines), encoding="utf-8", newline="\n")
    # Proxy variables and the caller's Wine settings have no place in here.
    env = {"PATH": os.environ["PATH"], "HOME": str(work), "WINEPREFIX": str(work / "wine"), "WINEDEBUG": "-all", "WINEDLLOVERRIDES": "mscoree,mshtml="}
    command = [shutil.which("wine64") or "wine", str(exe), f"Z:{dll}", f"Z:{shaders}", f"Z:{job_file}", str(threads)]
    process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env, text=True, errors="replace")
    current = None
    for line in process.stdout:
        line = line.rstrip("\r\n")
        if current is not None:
            if line == END_OF_DIAGNOSTICS:
                yield current[0], "FAIL", "\n".join(current[1]).strip()
                current = None
            else:
                current[1].append(line)
            continue
        match = re.fullmatch(r"(\d+) (ok|same|FAIL)", line)
        if match and match[2] == "FAIL":
            current = (int(match[1]), [])
        elif match:
            yield int(match[1]), match[2], ""
    errors = process.stderr.read()
    if process.wait() != 0:
        raise RuntimeError(f"the compiler program ended with code {process.returncode}: {errors.strip()[-500:]}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--source-root", type=Path, default=HERE.parent.parent, help="Open Shaders checkout to check (default: this one)")
    parser.add_argument("--disable", default="", help='comma list of feature short names, as under "Disable at Boot"')
    parser.add_argument("--runtime", choices=["SE", "VR"], default="SE")
    parser.add_argument("--only", default="", help="comma list of shader names or folders, e.g. Lighting,PhysicalSky")
    parser.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2)), help="threads (idle priority)")
    parser.add_argument("--dll", type=Path, help="d3dcompiler_47.dll to use")
    parser.add_argument("--list", action="store_true", help="only say what would be compiled")
    parser.add_argument("--json", type=Path, help="write the result there too")
    args = parser.parse_args()

    source_root = args.source_root.resolve()
    disabled = {name.strip() for name in args.disable.split(",") if name.strip()}
    only = {name.strip() for name in args.only.split(",") if name.strip()}
    started = time.time()
    with tempfile.TemporaryDirectory(prefix="precheck-") as folder:
        work = Path(folder)
        tool = load_cache_tool(source_root)
        limit_features(tool, source_root, disabled)
        jobs = plan_jobs(tool, source_root, args.runtime, work)
        if only:
            jobs = {path: job for path, job in jobs.items() if path.split("/", 1)[0] in only}
        if not jobs:
            raise ValueError("nothing to compile")
        print(f"{len(jobs)} shaders for {args.runtime}; off at boot: {', '.join(sorted(disabled)) or 'only the defaults'}")
        if args.list:
            return 0
        shaders = work / "Shaders"
        tool.stage_merged_shaders(shaders, "aio")
        dll = args.dll.resolve() if args.dll else get_dll(Path.home() / ".cache/open-shaders-precheck")
        names = list(jobs)
        counts = {"ok": 0, "same": 0, "FAIL": 0}
        failures = []
        for index, result, why in compile_all(list(jobs.values()), shaders, dll, work, args.jobs):
            counts[result] += 1
            if result == "FAIL":
                failures.append({"shader": names[index], "source": jobs[names[index]][0], "defines": jobs[names[index]][4], "error": why})
            if sum(counts.values()) % 250 == 0:
                print(f"  {sum(counts.values())}/{len(jobs)}, {counts['FAIL']} failed, {time.time() - started:.0f} s", flush=True)
    finished = sum(counts.values())
    result = {"runtime": args.runtime, "sourceRoot": str(source_root), "disabled": sorted(disabled), "shaders": len(jobs),
              "finished": finished, "compiled": counts["ok"], "sameCode": counts["same"], "failed": counts["FAIL"],
              "seconds": round(time.time() - started), "failures": failures}
    if args.json:
        args.json.write_text(json.dumps(result, indent=1) + "\n", encoding="utf-8")
    for failure in failures[:20]:
        first = next((line for line in failure["error"].splitlines() if "error" in line), failure["error"][:300])
        print(f"FAILED {failure['shader']} ({failure['source']}): {first}")
    print(f"{counts['ok']} compiled, {counts['same']} with the same code as another one, {counts['FAIL']} failed, {result['seconds']} s")
    if finished != len(jobs):
        print(f"The compiler stopped early: {len(jobs) - finished} shaders were not checked")
        return 2
    return 1 if failures else 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (ValueError, RuntimeError, OSError, subprocess.CalledProcessError) as error:
        print(f"The check could not run: {error}", file=sys.stderr)
        sys.exit(2)
