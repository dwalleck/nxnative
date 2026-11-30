"""Read v1 cache TSV groups and reconcile cause tallies against independent stock counters."""

from collections import Counter, defaultdict

PATH = {1: "graphics", 2: "compute"}
HOT = {0: "native_exact", 1: "logical_registration_storage_view", 2: "compatible_backing_view", 4: "texture"}
CAUSE = (
    "trim_image_bytes", "trim_inactive_slots", "rekey_image_cap", "rekey_snapshot_cap", "rekey_slot_cap",
    "rekey_snapshot_refused_cap", "other_loss", "different_registration_cached_storage", "exact_byte_mismatch",
    "alias_byte_mismatch", "eager_policy", "unkeyed", "cold_native", "exact_storage_live", "unknown_native",
    "same_registration_other_generation_cached_storage", "observer_identity_unresolved",
    "same_registration_previously_seen_other_generation",
)
STOCK = {
    "stock_allocated": "sample_image_allocated",
    "stock_replaced": "sample_image_replaced",
    "stock_replacement_avoided": "sample_image_replacement_avoided",
}
REASON_BITS = {
    "image_cap": (1 << 0) | (1 << 2),
    "other_cap": (1 << 1) | (1 << 3) | (1 << 4) | (1 << 5),
    "dup": 1 << 7,
    "dirty": (1 << 8) | (1 << 9),
}
JOINT_LABELS = tuple(
    "joint_reasons_" + ("_and_".join(reason for i, reason in enumerate(REASON_BITS) if bits & (1 << i)) or "none")
    for bits in range(1 << len(REASON_BITS))
)
LEGACY_CATEGORIES = ("image_cap_only", "other_cap_only", "distinct_registration_only", "mismatch_only",
                     "multiple", "generation_live", "eager_other", "cold_or_other")
POOL_PEAK_FIELDS = ("image_begin", "image_peak", "image_end", "snapshot_begin", "snapshot_peak", "snapshot_end",
                    "slots_peak", "slots_end", "active_peak")


def require(test, message):
    if not test:
        raise ValueError(message)


def read_sidecar(path):
    with path.open(encoding="ascii") as source:
        require(source.readline().strip() == "neutral-cache\t1", "wrong cache ledger header")
        schemas = {}
        for kind in ("path", "pool"):
            label, *fields = source.readline().strip().split("\t")
            require(label == kind + "-fields" and fields and len(fields) == len(set(fields)), f"bad {kind} schema")
            schemas[kind] = fields
        group = None
        last_present = 0
        tail = False
        for line_no, line in enumerate(source, 4):
            row, *text = line.rstrip("\n").split("\t")
            where = f"{path.name}:{line_no}"
            require(row != "invalid", f"{where}: diagnostic invalid: {' '.join(text)}")
            require(line.endswith("\n"), f"{where}: truncated record")
            present, *numbers = map(int, text)
            require(present >= 0 and all(n >= 0 for n in numbers), f"{where}: negative field")
            if row == "present":
                require(group is None and not tail and len(numbers) == 1, f"{where}: bad interval start")
                require(present in (0, last_present + 1), f"{where}: missing/duplicate present interval")
                tail = present == 0
                group = {"present": present, "qpc": numbers[0], "path": {}, "pool": {}, "hot": {}, "cause": {}}
                if not tail:
                    last_present = present
                continue
            require(group is not None and group["present"] == present, f"{where}: unmatched interval")
            if row == "end":
                require(numbers == [len(group["pool"])], f"{where}: context count mismatch")
                reconcile(group, where)
                yield group
                group = None
                continue
            ident, subtype, *values = numbers
            if row in schemas:
                require(len(values) == len(schemas[row]), f"{where}: wrong width for {row}")
                key, value = (ident, subtype), dict(zip(schemas[row], values))
                if row == "pool":
                    require(subtype in (0, 1), f"{where}: bad context lifetime flag")
                    key, value = ident, dict(value, detached=subtype)
            elif row in ("hot", "cause"):
                detail, *value = values
                key = (ident, subtype, detail)
                if row == "hot":
                    require(subtype in HOT and detail in (1, 2, 4) and len(value) == 2, f"{where}: bad footprint")
                else:
                    require(subtype in PATH and 0 < detail < 1 << len(CAUSE) and len(value) == 3,
                            f"{where}: unknown or empty creation cause")
            else:
                raise ValueError(f"{where}: unknown record {row}")
            require(key not in group[row], f"{where}: duplicate {row} key {key}")
            group[row][key] = value
        require(group is None, f"{path}: missing end record")


def reconcile(group, where):
    cause_by_path = defaultdict(Counter)
    for (ident, path, mask), (creates, allocations, size) in group["cause"].items():
        require(creates > 0 and (0 < size) == (0 < allocations) and allocations <= creates,
                f"{where}: bad allocation tally for {ident}/{path}/{mask}")
        cause_by_path[ident, path].update(vk_create=creates, vk_alloc=allocations, vk_bytes=size)
    for ident, path in set(group["path"]) | set(cause_by_path):
        require(ident in group["pool"] and path in PATH, f"{where}: unattributed or unknown path {ident}/{path}")
        require((ident, path) in group["path"], f"{where}: creation has no independent Vulkan counters")
        v = group["path"][ident, path]
        key = f"{where}: context={ident} path={PATH[path]}"
        require(v["api_success"] == v["requests"] == v["checked"] + v["eager"], key + " request census")
        require(v["requests"] == sum(v[name] for name in (
            "active", "active_alias", "retained_verified", "upload_only", "created_request")), key + " request outcomes")
        require(v["unkeyed"] <= v["identity_unresolved"] <= v["requests"], key + " request identity census")
        require(v["active_alias"] == v["active_alias_pending"] + v["active_alias_verified"], key + " alias proof")
        require(v["upload_only_exact_dirty"] <= min(v["exact_dirty"], v["upload_only"]), key + " exact refresh census")
        require(v["upload_only_alias_dirty"] <= min(v["alias_dirty"], v["upload_only"]), key + " alias refresh census")
        require(v["vk_create"] == v["created_request"] + v["create_failed_request"], key + " create outcomes")
        require(v["vk_view"] == v["created_request"] <= v["vk_alloc"] <= v["vk_create"], key + " Vulkan census")
        require(v["stock_allocated"] + v["stock_replaced"] == v["vk_view"], key + " stock/Vulkan create census")
        got = cause_by_path[ident, path]
        require(all(v[k] == got[k] for k in ("vk_create", "vk_alloc", "vk_bytes")), key + " cause/Vulkan census")
    for (ident, mode, window), (count, size) in group["hot"].items():
        require(ident in group["pool"] and (mode != 4 or size == 0), f"{where}: bad footprint context/texture bytes")
        previous = group["hot"].get((ident, mode, window // 2), (0, 0))
        require(count >= previous[0] and size >= previous[1], f"{where}: inconsistent rolling footprint")
    for ident in group["pool"]:
        for mode in HOT:
            for window in (1, 2, 4):
                require((ident, mode, window) in group["hot"], f"{where}: missing context footprint")


def classify(mask):
    """The legacy partition treats both caps jointly as loss; the four-reason joint does not."""
    image, other, dup, dirty = (bool(mask & flag) for flag in REASON_BITS.values())
    loss = image or other
    if loss + dup + dirty > 1:
        return "multiple"
    if loss:
        return "image_cap_only" if image else "other_cap_only"
    if dup:
        return "distinct_registration_only"
    if dirty:
        return "mismatch_only"
    if mask & (1 << 15):
        return "generation_live"
    if mask & (1 << 10):
        return "eager_other"
    return "cold_or_other"


def frame_cache(group, contexts, context):
    present = group["present"]
    row = {"present": present, "context": context}
    for mode, key in ((4, "textures"), (1, "reg_views"), (2, "backing_views"), (0, "native_keys")):
        for window in (1, 2, 4):
            values = [group["hot"][ident, mode, window] for ident in contexts]
            row[f"{key}_{window}"] = sum(count for count, _ in values)
            if mode != 4:
                row[f"{key}_MiB_{window}"] = sum(size for _, size in values) / (1 << 20)
    paths = [v for (ident, _), v in group["path"].items() if ident in contexts]
    for key, field in (("unresolved_requests", "identity_unresolved"), ("all_requests", "requests"),
                       ("reupload_exact_dirty", "upload_only_exact_dirty"),
                       ("reupload_alias_dirty", "upload_only_alias_dirty")):
        row[key] = sum(v[field] for v in paths)
    pools = [group["pool"][ident] for ident in contexts]
    row["peak_context_image_bytes"] = max(v["image_peak"] for v in pools)
    row["end_image_bytes"] = sum(v["image_end"] for v in pools)
    row["peak_context_snapshot_MiB"] = max(v["snapshot_peak"] for v in pools) / (1 << 20)
    row.update(dict.fromkeys((*LEGACY_CATEGORIES, *JOINT_LABELS, *("any_" + name for name in REASON_BITS),
                              "any_generation_live", "any_generation_historical", "graphics_creates",
                              "compute_creates", "four_reason_overlap", "graphics_cold_key_same_reg_other_gen_only"), 0))
    for (ident, path_id, mask), (creates, allocations, _) in group["cause"].items():
        if ident not in contexts:
            continue
        require(creates == allocations, f"{present}: physical creation without successful allocation")
        row[classify(mask)] += creates
        row[f"{PATH[path_id]}_creates"] += creates
        joint = 0
        for i, (reason, flag) in enumerate(REASON_BITS.items()):
            if mask & flag:
                row["any_" + reason] += creates
                joint |= 1 << i
        row[JOINT_LABELS[joint]] += creates
        if joint & (joint - 1):
            row["four_reason_overlap"] += creates
        if mask & (1 << 15):
            row["any_generation_live"] += creates
        if mask & (1 << 17):
            row["any_generation_historical"] += creates
        if path_id == 1 and mask == ((1 << 12) | (1 << 17)):
            row["graphics_cold_key_same_reg_other_gen_only"] += creates
    row["creates"] = sum(row[key] for key in LEGACY_CATEGORIES)
    row["four_reason_remainder"] = row[JOINT_LABELS[0]]
    row["four_reason_union"] = row["creates"] - row["four_reason_remainder"]
    require(row["creates"] == sum(v["vk_create"] for v in paths) == sum(row[k] for k in JOINT_LABELS),
            f"{present}: cache cause partition does not reconcile")
    return row


def measure_cache(path, prep, stock, diagnostic, image_budget_bytes):
    """Check all complete ledger boundaries from launch, but reduce only the selected presents."""
    selected = {row["present"]: row for row in prep}
    stock_cursor = 1
    checked = 0
    tail = False
    paths, pools, hot, global_hot, masks, marginal = (defaultdict(Counter) for _ in range(6))
    frames, contexts, causes = [], [], []
    format_refs = {}
    for group in read_sidecar(path):
        present = group["present"]
        if not present:  # Clean-exit tail has no corresponding accepted present in the host log.
            tail = True
            continue
        require(present in diagnostic, f"missing neutral boundary in log for present {present}")
        boundary = diagnostic[present]
        stock_end = int(boundary["stock_next"])
        require(int(boundary["qpc"]) == group["qpc"] and stock_end >= stock_cursor,
                f"stock boundary mismatch at {present}")
        for field, stock_field in STOCK.items():
            got = sum(row[field] for row in group["path"].values())
            expected = sum(int(stock[n][stock_field]) for n in range(stock_cursor, stock_end + 1))
            require(got == expected, f"{present}: stock reconciliation for {field}: {got} vs {expected}")
        stock_cursor = stock_end + 1
        checked += 1
        if present not in selected:
            continue
        require(group["pool"], f"{present}: missing draw-context pool")
        frame = frame_cache(group, group["pool"], "sum")
        require(frame["creates"] == selected[present]["stock_physical_creates"],
                f"{present}: stock physical creation mismatch")
        frames.append(frame)
        contexts.extend(frame_cache(group, (ident,), ident) for ident in group["pool"])
        format_refs[present] = (group["qpc"], {ident: tuple(group["hot"][ident, 2, 1]) for ident in group["pool"]})
        for (_, path_id), row in group["path"].items():
            paths[PATH[path_id]].update(row)
        for (ident, path_id, mask), (creates, allocations, size) in group["cause"].items():
            counts = dict(creates=creates, allocations=allocations, bytes=size)
            names = [name for bit, name in enumerate(CAUSE) if mask >> bit & 1]
            route = PATH[path_id]
            causes.append(dict(present=present, context=ident, path=route, mask=mask, **counts))
            masks[f"{route}: {' + '.join(names)}"].update(counts)
            for name in names:
                marginal[f"{route}: {name}"].update(counts)
        for ident, row in group["pool"].items():
            for field in POOL_PEAK_FIELDS:
                key = "observed_max_" + field
                pools[ident][key] = max(pools[ident][key], row[field])
            pools[ident].update({k: v for k, v in row.items() if k not in POOL_PEAK_FIELDS and k != "detached"})
        window_totals = defaultdict(Counter)
        for (ident, mode, window), (count, size) in group["hot"].items():
            key = f"{HOT[mode]}_{window}present"
            entry = hot[f"{ident}: {key}"]
            entry["max_count"] = max(entry["max_count"], count)
            entry["max_bytes"] = max(entry["max_bytes"], size)
            entry["over_budget_intervals"] += size > image_budget_bytes
            entry["intervals"] += 1
            window_totals[key].update(count=count, bytes=size)
        for key, row in window_totals.items():
            entry = global_hot[key]
            entry["max_context_sum_count"] = max(entry["max_context_sum_count"], row["count"])
            entry["max_context_sum_bytes"] = max(entry["max_context_sum_bytes"], row["bytes"])
    require([row["present"] for row in frames] == list(selected), f"{path}: wrong cache present selection")
    return dict(
        stock_intervals_checked=checked, tail_seen=tail, budget_bytes_per_context=image_budget_bytes,
        frames=frames, context_frames=contexts, paths=paths, context_pools=pools, context_hot=hot,
        global_hot_no_cross_context_dedup=global_hot, cause_mask_bits=CAUSE, causes=causes,
        creation_cause_partition=masks, creation_cause_overlapping_marginals=marginal,
        interpretation={
            "cold_native": "First successful use/creation observed for the stock generation-specific key; not physical coldness.",
            "cached_storage": "Compatible allocation existed immediately before acquire. No byte validity implied.",
            "byte_mismatch": "An actual stock comparison disagreed. The writer and write timing are unknown.",
            "hot_footprint": "Union of observed keyed requests over trailing windows; unresolved requests excluded, not zero cost.",
            "unknown": "Native key observed previously without witness of a retained image or its last loss.",
            "tail": "An abrupt process exit can leave work after the last completed present interval unobserved.",
        },
    ), format_refs
