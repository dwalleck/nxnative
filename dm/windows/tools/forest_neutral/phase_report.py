"""Split stock host timers into preparation, guest compute and presentation scopes."""

import re

from cache_ledger import require

PREP_SCOPES = (
    "geometry", "gmem_collect", "bindings_other", "sample_trim_other", "sample_destroy_trim",
    "sample_destroy_replace", "sample_create_bundle", "sample_watch", "sample_compare",
    "backing_plan", "pipeline", "prepare_targets", "reserve_staging", "descriptors", "gmem_upload_other",
    "gmem_staged_copy", "buffer_vertex_copy", "sample_upload_other", "sample_upload_mips",
    "sample_upload_planes", "sample_snapshot", "sample_upload_commands", "attachment_upload", "rendering_setup",
)
PHASES = ("prep", "record", "submit", "wait", "readback", "diff", "writeback")
ROLLUPS = {
    "geometry": (0,), "gmem_collect": (1,), "bindings": (*range(2, 9), 26),
    "sets_targets_pipeline": tuple(range(9, 14)), "gmem_upload": (14, 15), "buffer_vertex": (16,),
    "upload_samples": tuple(range(17, 22)), "attachment_upload": (22,), "rendering_setup": (23,),
}


def read_phase_log(path):
    stock, diagnostic = {}, {}
    with path.open(encoding="utf-8", errors="replace") as source:
        for line in source:
            if line.startswith("[neutral-split] "):
                dest = diagnostic
            elif line.startswith("[m4 phase] "):
                dest = stock
            else:
                continue
            fields = dict(re.findall(r"\b(\w+)=(\d+(?:\.\d+)?)", line))
            present = int(fields["present"])
            require(present not in dest, f"{path}: duplicate phase boundary {present}")
            dest[present] = fields
    return stock, diagnostic


def measure_prep(intervals, stock, diagnostic, *, check_capture):
    rows = []
    for frame in intervals:
        present = frame["frame"]
        require(present in diagnostic and present - 1 in diagnostic, f"missing capture boundary at {present}")
        tag, prev = diagnostic[present], diagnostic[present - 1]
        stock_id, hz = int(tag["stock_next"]), int(tag["frequency"])
        require(stock_id == int(prev["stock_next"]) + 1 and stock_id in stock
                and hz > 0 and hz == int(prev["frequency"]) and int(tag["qpc"]) > int(prev["qpc"]),
                f"{present}: capture/stock clock boundary mismatch")
        phase = stock[stock_id]

        def ms(ticks):
            return 1000 * int(ticks) / hz

        wall = ms(int(tag["qpc"]) - int(prev["qpc"]))
        slot = [ms(tag[f"s{i}"]) for i in range(27)]
        capture = {}
        if check_capture:
            ppm = ms(tag["s28"])
            overlay = ms(int(tag["s29"]) + int(tag["s30"]))
            require(overlay == 0 and int(tag["s31"]) == 1 and 0 <= ppm <= slot[25],
                    f"{present}: capture instrumentation failed")
            capture = dict(capture_of=present - 1, capture_ppm_ms=ppm, capture_overlay_ms=overlay,
                           noncapture_present_ms=slot[25] - ppm - overlay)
        totals = {phase_name: float(phase[phase_name]) for phase_name in PHASES}
        draws, submits = int(phase["draws"]), int(tag["submissions"])
        require(int(tag["s27"]) == draws and submits > 0, f"{present}: completed draw or guest-submit mismatch")
        unscoped = totals["prep"] - (sum(slot[:24]) + slot[26])
        require(-.3 <= unscoped < max(20, totals["prep"] * .02),
                f"{present}: preparation timers do not reconcile (unscoped {unscoped} ms)")
        compute_nested = sum(ms(tag[f"c{i}"]) for i in range(1, len(PHASES) + 1))
        present_nested = sum(ms(tag[f"p{i}"]) for i in range(1, len(PHASES) + 1))
        compute = slot[24] - compute_nested
        presentation = slot[25] - present_nested
        outside = wall - sum(totals.values())
        rest = outside - compute - presentation
        require(min(compute, presentation, rest) >= -.2,
                f"{present}: wall timers do not reconcile (compute {compute}, present {presentation}, rest {rest} ms)")
        rows.append(dict(
            present=present, stock_present=stock_id, neutral_ok=frame["neutral_qualified"], wall_ms=wall,
            capture_interval_ms=frame["interval_s"] * 1000, present_ms=slot[25], **capture,
            stock_physical_creates=int(phase["sample_image_allocated"]) + int(phase["sample_image_replaced"]),
            draws=draws, guest_submits=submits, **{f"{p}_ms": value for p, value in totals.items()},
            gpu_ms=float(phase["gpu"]), outside_ms=outside, compute_inclusive_ms=slot[24],
            compute_already_charged_ms=compute_nested, compute_outside_ms=compute, presentation_ms=presentation,
            presentation_inclusive_ms=slot[25], presentation_already_charged_ms=present_nested, rest_ms=rest,
            prep_unscoped_ms=unscoped, sample_materialize_ms=slot[26],
            **{f"{scope}_ms": v for scope, v in zip(PREP_SCOPES, slot[:24], strict=True)},
            **{f"rollup_{group}_ms": sum(slot[i] for i in indices) for group, indices in ROLLUPS.items()},
        ))
    return rows
