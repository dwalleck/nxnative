"""Reduce archived neutral Forest counters to JSON on stdout without writing to the run."""

import argparse
import hashlib
import json
import math
from pathlib import Path
from statistics import mean
import sys

from cache_ledger import measure_cache, require
from format_report import measure_formats
from phase_report import measure_prep, read_phase_log

METHOD = "seven-fixed-hud-plus-thirty-phase-matched-neutral-v2"
HUD_COUNT, NEUTRAL_COUNT = 7, 30


def load_json(path):
    return json.loads(path.read_bytes())


def verify_image(run, frame):
    path = (run / frame["image"]).resolve()
    identity = frame["identity"]
    require(path.is_relative_to(run) and path.stat().st_size == identity["size_bytes"],
            f"{path}: archived image path or size changed")
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(1 << 20), b""):
            digest.update(chunk)
    require(digest.hexdigest() == identity["sha256"], f"{path}: archived image hash changed")


def select_frames(run, result, build, partial):
    require(result["schema_version"] == 1 and result["method"] == METHOD
            and result["mode"] == "diagnostic" and result["env"] == {"DM_M4_PHASES": "1"},
            "unexpected acquisition method or environment")
    require(result["host_identity"]["sha256"] == build["exe"] and result["pdb_identity"]["sha256"] == build["pdb"],
            "acquisition host/PDB do not match build identity")
    require(result["hud_qualified"] and result["scoped_player_exited"] and not result["first_red"],
            "expected a qualified HUD and scoped player exit without a host RED")
    frames = result["frames"]
    hud, neutral = frames[:HUD_COUNT], frames[HUD_COUNT:]
    if partial:
        require(result["evidence_qualified"] is False and result["stop_reason"] == "route_deadline"
                and not result["acquisition_complete"] and not result["system_clock_observations"]
                and len(hud) == HUD_COUNT and 0 < len(neutral) < NEUTRAL_COUNT,
                "--partial-formats requires a rejected deadline run with a nonempty post-HUD prefix")
        status = load_json(run / "status.json")
        session, performance = status["session"], status["performance"]
        require(session["timeline"] and not session["dropped_transitions"]
                and all(item["lock_state"] == "unlocked" for item in session["timeline"])
                and performance["hud_first"] == hud[0]["frame"] and performance["hud_seventh"] == hud[-1]["frame"],
                "rejected run's session or HUD boundaries do not match archived frames")
    else:
        require(result["evidence_qualified"] is True and not result["qualification_issues"]
                and result["acquisition_complete"] and result["worker_exit_code"] == 0
                and result["stop_reason"] == "performance_window_captured"
                and result["session"]["qualified"] and result["input_evidence"]["qualified"]
                and result["require_d16_hits"] and result["profile"]["d16_heavy_hit_count"] > 0,
                f"unqualified acquisition: {result['stop_reason']}, issues: {result['qualification_issues']}")
        require(len(neutral) == NEUTRAL_COUNT and neutral == result["intervals"]
                and result["raw_intervals_s"] == [frame["interval_s"] for frame in neutral],
                "expected seven HUD frames followed by thirty neutral intervals")

    for offset, frame in enumerate(frames):
        present = frame["frame"]
        require(present == frames[0]["frame"] + offset and frame["foreground"]
                and frame["lock_state"] == "unlocked" and not frame["black"],
                f"{present}: frame sequence or session check failed")
        if offset < HUD_COUNT:
            require(frame["matched"], f"{present}: archived HUD check failed")
        else:
            require(math.isfinite(frame["interval_s"]) and frame["interval_s"] > 0,
                    f"{present}: invalid capture interval")
            require(partial or frame["neutral_qualified"], f"{present}: archived neutral check failed")
        verify_image(run, frame)
    return hud, neutral


def find_ledger(run, name, required):
    sites = list(run.rglob(name))
    if not sites and not required:
        return None
    require(len(sites) == 1 and sites[0].resolve().is_relative_to(run), f"{run}: expected one {name} inside the run")
    return sites[0]


def read_counters(run, build, image_budget_mib, partial):
    run = run.resolve()
    result = load_json(run / "result.json")
    hud, neutral = select_frames(run, result, build, partial)
    artifacts, overlay = result["artifacts"], build.get("overlay", {})
    cache_name, format_name = "neutral-cache.tsv", "neutral-cache-formats.tsv"
    cache = find_ledger(run, cache_name, partial or cache_name in artifacts or "m4_cache_ledger.inc" in overlay)
    formats = find_ledger(run, format_name, partial or format_name in artifacts or "m4_cache_formats.inc" in overlay)
    require(not formats or cache, "format census requires the original cache ledger")
    stock, diagnostic = read_phase_log(run / "host.log")
    prep = measure_prep(neutral, stock, diagnostic, check_capture=cache is not None)
    report = dict(
        run=result["label"], source_commit=build["commit"], diagnostic_only=True,
        coverage="partial" if partial else "complete", evidence_qualified=result["evidence_qualified"],
        stop_reason=result["stop_reason"], qualification_issues=result["qualification_issues"],
        hud=[frame["frame"] for frame in hud], neutral=[row["present"] for row in prep],
        neutral_pixel_failures=[row["present"] for row in prep if not row["neutral_ok"]],
        prep=dict(frames=prep, mean={key: mean(row[key] for row in prep) for key in prep[0]
                                    if key not in ("present", "stock_present", "neutral_ok", "capture_of")}),
    )
    if cache:
        budget = build.get("image_budget_bytes")
        if image_budget_mib is not None:
            supplied = image_budget_mib << 20
            require(budget is None or budget == supplied, "--image-budget-mib disagrees with build identity")
            budget = supplied
        require(type(budget) is int and budget > 0,
                "cache ledger requires a positive budget in the build identity or --image-budget-mib")
        report["cache"], cache_refs = measure_cache(cache, prep, stock, diagnostic, budget)
        if formats:
            report["formats"] = measure_formats(formats, cache_refs)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run_dir", type=Path, help="run leaf containing result.json and host.log")
    parser.add_argument("--identity", type=Path, required=True, help="build identity JSON with exe and pdb SHA-256 pins")
    parser.add_argument("--image-budget-mib", type=int, help="per-context sampled image budget for older build identities")
    parser.add_argument("--partial-formats", action="store_true",
                        help="read a rejected deadline run's available post-HUD prefix; require formats and keep rejection")
    args = parser.parse_args()
    try:
        report = read_counters(args.run_dir, load_json(args.identity), args.image_budget_mib, args.partial_formats)
    except (OSError, ValueError, KeyError, TypeError) as exc:
        parser.exit(1, f"{parser.prog}: {exc}\n")
    json.dump(report, sys.stdout, indent=2, allow_nan=False)
    print()


if __name__ == "__main__":
    main()
