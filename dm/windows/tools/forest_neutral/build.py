#!/usr/bin/env python3
"""Build and smoke-test the pinned Forest diagnostic host, never the shipping host."""

import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import tarfile


KIT = Path(__file__).resolve().parent
REPO = KIT.parents[3]
TOOLS = Path("dm/windows/tools")
PIN = {
    "commit": "11fbad8fdaf992580c200ac10480fb0746997ed9",
    "source_pin": "15ed1fb9df3cb7cc4bbcab4213564bf79310596560aacf5b202fc0f38ef1b1fd",
    "exe": "baa709ee8a40c10f57407748b1f59f1f6868a30208af9d72227b0da500489e78",
    "codec": "4336bde484a7b4cf2f80c145e6d4b2154aaefa89b2ccb8e8e10a5e74eca91f80",
}
STOCK_OBJECTS = {
    "m2_host": "c3876362ceef9cd935a12b3e549a11a1fd1c998733df5fecc82f166de3dc09ea",
    "m2_loader": "48eeb193d91569c7d23b47509659e811ccfddbdb8bb22e44ee1e9fad60dc2fd9",
    "m3_ipc": "e5b61f419c69d1e44c453d69065fff032e117f4dc1571dda3d69e98b2de897d7",
    "m3_audio": "8ae12d8ce20477c39ad01c4b9066fe00ee03a204e7f492caf39080b33042babc",
    "m3_opus": "de08c11be631fb8e3544c65464f38c9ca1ceac3f54ad5476e3f4edb2ae23dc2d",
    "m3_save": "cac1c6482206f0374cf5ca94b4030e5051acf96722dc6813d40006cbdd8cf566",
    "m3_save_store": "74acaeff76933b4c96999bfdbe2853f4190a3dbaa36398ab891d612c956beeef",
    "m3_socket": "e551393f02ebaef3077d55545988be70227f5458880b6c1dbd0b267db5382221",
    "m3_video": "be31d3d13f1191bae4d280540945e7628297c96bd21adf07a5e1cae8692bd617",
    "m3_av1": "a216317c1b50126f5f6117a57276d17b7903d1f3e59705c6b03c130bb5491337",
    "m4_replay_device": "e1b5e0f7cd99709a00e288e656b52767aacc833a5245fc7dc3b2fc16868354ec",
    "m4_overlay": "eca421d29ce777d817336544718e2a19a760aa7f513532876052347f62cf4816",
    "m4_shader": "20602fe842cd8ec22d9884e518a2b879e8e2f3e3aeab1ddb03e4a11f6834d1d7",
    "m4_pipeline": "b1dc9c383350ad157f39482e1ec91d62dbd0349c195b73a82fd8d77ef6e1f3fa",
    "m4_guest_draw": "4ee75268f67220005910a63454819d1a414840ae4a97f5fbf16baef9b50ddd5e",
    "nvn_tex": "ff7e1ee8381f27ea2ff4bdb85747b60a47739b71b715eaa89403ca753ede9848",
    "nvn_deswizzle": "ad7c749a1009c3f8cf652d2f4437c8ba32b80f67c06dfc2cf59bb4a907da3e5d",
    "m2_gate": "89207d3e3c03092e4aa2765702615327771c9c622f346891b5de465c32e631b4",
}
HOST_MODULES = (
    "m2_host m2_loader m3_services m3_ipc m3_audio m3_opus m3_save m3_save_store m3_socket m3_video m3_av1 "
    "m4_display m4_window m4_replay_device m4_draw m4_overlay m4_shader m4_pipeline m4_guest_resources "
    "m4_guest_draw phase_wrap nvn_tex nvn_deswizzle m2_gate"
).split()
SMOKE_MODULES = "m4_draw phase_wrap m4_window m4_shader m4_pipeline m4_overlay nvn_tex nvn_deswizzle".split()
PATCHED = (
    "m3_services.c m3_gmem_pools.inc m4_display.c m4_window.c m4_draw.c m4_guest_resources.c "
    "m4_present.inc m4_compute_gmem.inc m4_draw_resources.inc m4_draw_submit.inc"
).split()
ADDED = "phase_wrap.c smoke.c neutral.h ledger_lifetimes.inc m4_cache_ledger.inc m4_cache_formats.inc".split()
# These shared headers were outside the historical source manifest. Use the same commit for them.
SHARED_HEADERS = [f"dm/host/{name}.h" for name in ("account_users", "romfs_image", "dm_input_keys", "dm_input")]
SMOKE_SHADERS = {
    "0115b57097ac7ecd.spv": "397263a977bd76706848bbe918a3318c3ccf6abfe45d99f322bd867d545b4463",
    "0115b57097ac7ecd.vkr": "e7c4c36c2f2d1d1dbb09244d04b4e5b071e87ac62aad64a5fdc32fc4e9527cf1",
    "43ae88e54414d546.spv": "0ec945765b9318f925f7685b33ae465f6b394ba4fd0d7ea5c963e9e0386547ea",
    "43ae88e54414d546.vkr": "20f29765beae6d566d1b353c91975bab165c631dc67e3b315ee88e8899fdcd96",
}


def digest(path):
    with path.open("rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def verify(path, expected):
    if digest(path) != expected:
        raise ValueError(f"SHA-256 mismatch: {path}")


def build(args):
    if os.name != "nt" or os.environ.get("VSCMD_ARG_TGT_ARCH", "").lower() != "arm64":
        raise ValueError("run from an ARM64 Native Tools developer prompt")
    cl = shutil.which("cl.exe")
    git = shutil.which("git.exe")
    if not cl or not git:
        raise ValueError("cl.exe and Git must be on PATH")
    # Use the MSVC sibling, not a link.exe installed by Unix utilities.
    link = Path(cl).with_name("link.exe")
    if not link.is_file():
        raise ValueError(f"MSVC linker not found: {link}")

    work = args.work.resolve()
    # A candidate is a diff of the patched files as they stand after the counter overlay.
    candidate = args.candidate_patch.resolve(strict=True) if args.candidate_patch else None
    pinned = args.pinned_build.resolve(strict=True)
    shaders = args.smoke_shaders.resolve(strict=True)
    if any(work.is_relative_to(parent) for parent in (REPO, pinned, shaders)):
        raise ValueError("--work must be outside the checkout and both input directories")
    pin = json.loads((pinned / "identity.json").read_bytes())
    if not isinstance(pin, dict) or any(pin.get(key) != value for key, value in PIN.items()):
        raise ValueError(f"not the pinned Merge11fb build: {pinned}")
    manifest = pinned / "source.sha256"
    verify(manifest, PIN["source_pin"])
    manifest_rows = manifest.read_text(encoding="ascii").splitlines()
    source_hashes = {name: sha for sha, name in (line.split("  ", 1) for line in manifest_rows)}
    base = pinned / "new"
    codec = "libdav1d-7.dll"
    verify(base / "m2_host.exe", PIN["exe"])
    verify(base / codec, PIN["codec"])
    for module, sha in STOCK_OBJECTS.items():
        verify(base / f"{module}.obj", sha)
    for name, sha in SMOKE_SHADERS.items():
        verify(shaders / name, sha)

    # Obtain base source from the pinned Git tree, never the live working tree.
    git_env = {key: value for key, value in os.environ.items() if not key.startswith("GIT_")}
    archive = subprocess.check_output(
        [git, "-C", str(REPO), "archive", "--format=tar", PIN["commit"], "--", *source_hashes, *SHARED_HEADERS],
        env=git_env,
    )
    work.mkdir()  # A failed or successful build is never overwritten or reused.
    source = work / "src"
    with tarfile.open(fileobj=io.BytesIO(archive), mode="r:") as tree:
        tree.extractall(source, filter="data")
    for name, sha in source_hashes.items():
        # source.sha256 pins Windows checkout bytes; git archive can supply the
        # same text with the other line ending. Always require the pinned hash.
        data = (source / name).read_bytes()
        if hashlib.sha256(data).hexdigest() != sha:
            lf = data.replace(b"\r\n", b"\n")
            if b"\0" in lf or not any(hashlib.sha256(text).hexdigest() == sha
                                      for text in (lf, lf.replace(b"\n", b"\r\n"))):
                raise ValueError(f"pinned source differs beyond line endings: {name}")
    overlay = source / TOOLS
    for name in ADDED:
        shutil.copyfile(KIT / name, overlay / name)

    patched_tus = [name for name in PATCHED if name.endswith(".c")]
    rebuilt = {Path(name).stem for name in (*patched_tus, "phase_wrap.c")}
    objects = {module: (work if module in rebuilt else base) / f"{module}.obj" for module in HOST_MODULES}
    cc = [cl, "/nologo", "/std:c11", "/O2", "/Z7", "/W4", "/WX"]
    for includes in (TOOLS, "dm/third_party/vulkan-headers/include", "dm/third_party/dav1d/include"):
        cc += ["/I", str(source / includes)]
    if args.image_budget == "4g":
        cc.append("/DDM_FOREST_NEUTRAL_IMAGE_BUDGET_4G")
    # Do not inherit compiler/linker flags or a live game's capture and profiling switches.
    env = {key: value for key, value in os.environ.items()
           if key not in ("CL", "_CL_", "LINK", "_LINK_") and not key.startswith("DM_")}
    env.update(TMP=str(work), TEMP=str(work))
    git_env["GIT_CEILING_DIRECTORIES"] = str(work)
    patch = KIT / "overlay.patch"
    log_path = work / "build.log"
    with log_path.open("xb") as log:
        def run(command, cwd=work, command_env=env):
            log.write((f"> {subprocess.list2cmdline(command)}\n").encode("utf-8"))
            log.flush()
            try:
                subprocess.run(command, cwd=cwd, env=command_env, stdout=log, stderr=subprocess.STDOUT, check=True)
            except subprocess.CalledProcessError as exc:
                raise ValueError(f"{Path(command[0]).name} exited {exc.returncode}; see {log_path}") from exc

        run([git, "apply", "--whitespace=nowarn", str(patch)], source, git_env)
        if candidate:
            run([git, "apply", "--whitespace=nowarn", "-C1", str(candidate)], source, git_env)
        run([*cc, "/c", "/showIncludes", *(str(overlay / name) for name in (*patched_tus, "phase_wrap.c"))])
        run([str(link), "/nologo", "/MACHINE:ARM64", "/DEBUG:FULL", "/INCREMENTAL:NO", "/OPT:REF,ICF",
             "/OUT:m2_host.exe", "/PDB:m2_host.pdb", *map(str, objects.values()),
             "MinCore.lib", "User32.lib", "winsqlite3.lib"])
        shutil.copyfile(base / codec, work / codec)
        run([*cc, "/Fe:smoke.exe", str(overlay / "smoke.c"), *(str(objects[m]) for m in SMOKE_MODULES),
             "/link", "/MACHINE:ARM64", "User32.lib"])
        run([str(work / "smoke.exe"), str(shaders)], command_env=dict(env, DM_M4_PHASES="1"))

    identity = {
        "commit": PIN["commit"], "base_exe": PIN["exe"], "source_pin": PIN["source_pin"],
        "variant": args.image_budget,
        "image_budget_bytes": (4 << 30) if args.image_budget == "4g" else (512 << 20),
        "snapshot_budget_bytes": 512 << 20, "inactive_slots": 4096,
        "exe": digest(work / "m2_host.exe"), "pdb": digest(work / "m2_host.pdb"),
        "codec": digest(work / codec), "smoke_exe": digest(work / "smoke.exe"),
        "smoke_shaders": SMOKE_SHADERS,
        "objects": {path.name: STOCK_OBJECTS[module] if module in STOCK_OBJECTS else digest(path)
                    for module, path in objects.items()},
        "overlay": {name: digest(overlay / name) for name in (*PATCHED, *ADDED)},
        "overlay_patch": digest(patch),
        "candidate_patch": digest(candidate) if candidate else None,
        "msvc": os.environ.get("VCToolsVersion"), "windows_sdk": os.environ.get("WindowsSDKVersion"),
    }
    (work / "identity.json").write_text(json.dumps(identity, indent=2) + "\n", encoding="utf-8")
    print(f"Diagnostic host and passing Vulkan smoke: {work}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pinned-build", required=True, type=Path, help="Merge11fb build root (identity.json, source.sha256, new/)")
    parser.add_argument("--smoke-shaders", required=True, type=Path, help="external vk-shaders-layout2-var67 directory")
    parser.add_argument("--work", required=True, type=Path, help="new directory outside the checkout (parent must exist)")
    parser.add_argument("--image-budget", choices=("stock", "4g"), default="stock", help="4g is diagnostic-only; default is stock 512 MiB")
    parser.add_argument("--candidate-patch", type=Path, help="diff against the pinned commit, limited to the patched files; applied after the counters")
    args = parser.parse_args()
    try:
        build(args)
    except (OSError, ValueError, subprocess.CalledProcessError, tarfile.TarError) as exc:
        parser.exit(1, f"{parser.prog}: {exc}\n")


if __name__ == "__main__":
    main()
