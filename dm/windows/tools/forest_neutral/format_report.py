"""Reduce per-format backing bytes without double-counting views."""

from collections import Counter, defaultdict
from pathlib import Path
import re

from cache_ledger import require

DM_ROOT = Path(__file__).resolve().parents[3]
FIELDS = (
    "backing_count", "hot_vk_bytes", "actual_vk_bytes", "guest_span_bytes", "guest_min_bytes", "host_payload_bytes",
    "reinterpreted_count", "frame_allocation_conflict_count", "historical_charge_excess_count",
)


def enum_names(path, prefix, enum=None):
    text = path.read_text(encoding="utf-8")
    if enum:
        body = re.search(rf"typedef enum {enum}\s*\{{([^}}]+)\}}", text)
        require(body is not None, f"{path}: missing {enum} declaration")
        text = body.group(1)
    return {int(value, 0): name for name, value in re.findall(
        rf"^\s*{prefix}([A-Za-z0-9_]+)\s*=\s*(0x[\da-fA-F]+|\d+)\s*,", text, re.M)}


def measure_formats(path, cache_refs):
    guest = enum_names(DM_ROOT / "gfx/nvn/include/nvn.h", "NVN_FORMAT_")
    host = enum_names(DM_ROOT / "third_party/vulkan-headers/include/vulkan/vulkan_core.h", "VK_FORMAT_", "VkFormat")
    frames, context_totals = [], []
    finished = set()
    pairs = defaultdict(Counter)
    present = None
    last = 0
    tail = False
    with path.open(encoding="ascii") as source:
        require(source.readline().split() == ["neutral-cache-formats", "1"]
                and source.readline().split() == ["format-fields", *FIELDS], f"{path}: unexpected format schema")
        for line_no, line in enumerate(source, 3):
            where = f"{path.name}:{line_no}"
            fields = line.split()
            require(line.endswith("\n") and fields and fields[0] != "invalid", f"{where}: invalid format record")
            tag, *numbers = fields
            n, *values = map(int, numbers)
            require(n >= 0 and all(v >= 0 for v in values), f"{where}: negative format field")
            if tag == "present":
                require(present is None and not tail and n in (0, last + 1) and len(values) == 1,
                        f"{where}: invalid format boundary")
                present = n
                tail = n == 0
                last = n
                totals = {}
                active = n in cache_refs
                if active:
                    qpc, hot = cache_refs[n]
                    require(values[0] == qpc, f"{where}: cache/format QPC mismatch at {n}")
                    seen = set()
                    summed = defaultdict(Counter)
                continue
            require(n == present, f"{where}: wrong present group")
            if tag == "end":
                require(values == [len(totals)], f"{where}: wrong format context count")
                if active:
                    require(totals.keys() == hot.keys(), f"{where}: incomplete format context census")
                    for ident, data in totals.items():
                        require((data["backing_count"], data["hot_vk_bytes"]) == hot[ident],
                                f"{where}: format census disagrees with original count/charge for context {ident}")
                        require(all(data[field] == summed[ident][field] for field in FIELDS),
                                f"{where}: format pairs disagree with context {ident} total")
                        context_totals.append(dict(present=n, context=ident, **data))
                    finished.add(n)
                present = None
                continue
            require(tag in ("total", "format"), f"{where}: unknown format record {tag}")
            width = 1 if tag == "total" else 3
            require(len(values) == width + len(FIELDS), f"{where}: wrong format row width")
            ident = values[0]
            data = dict(zip(FIELDS, values[width:], strict=True))
            if tag == "total":
                require(ident not in totals, f"{where}: duplicate format total")
                totals[ident] = data
            elif active:
                g, h = values[1:3]
                key = (ident, g, h)
                require(ident in hot and g in guest and h in host and key not in seen,
                        f"{where}: unknown context, or unknown/duplicate format pair {key}")
                seen.add(key)
                pairs[g, h].update(data)
                summed[ident].update(data)
                frames.append(dict(present=n, context=ident, guest=guest[g], host=host[h],
                                   guest_enum=g, host_enum=h, **data))
    require(present is None and finished == cache_refs.keys(), f"{path}: incomplete selected format census")
    count = len(finished)
    all_formats = Counter()
    for data in pairs.values():
        all_formats.update(data)

    def describe(g, h, data):
        d = dict(guest=g, host=h, mean_backings=data["backing_count"] / count)
        d.update({f"{k[:-6]}_MiB": data[k] / count / (1 << 20) for k in FIELDS if k.endswith("_bytes")})
        return dict(d, format_delta_MiB=d["host_payload_MiB"] - d["guest_min_MiB"],
                    placement_delta_MiB=d["actual_vk_MiB"] - d["host_payload_MiB"],
                    payload_ratio=data["host_payload_bytes"] / data["guest_min_bytes"] if data["guest_min_bytes"] else None,
                    mean_reinterpreted=data["reinterpreted_count"] / count)

    def by_charge(item):
        return -item[1]["hot_vk_bytes"]

    marginals = {}
    for axis, table, name in ((0, guest, "guest"), (1, host, "host")):
        rollup = defaultdict(Counter)
        for key, data in pairs.items():
            rollup[key[axis]].update(data)
        marginals[name] = [describe(table[n] if axis == 0 else "ALL", table[n] if axis == 1 else "ALL", data)
                           for n, data in sorted(rollup.items(), key=by_charge)]
    return dict(
        frames=frames, context_totals=context_totals, selected=count, totals=describe("ALL", "ALL", all_formats),
        allocation_conflicts=all_formats["frame_allocation_conflict_count"],
        historical_excess=all_formats["historical_charge_excess_count"],
        pairs=[describe(guest[g], host[h], data) for (g, h), data in sorted(pairs.items(), key=by_charge)],
        **marginals,
    )
