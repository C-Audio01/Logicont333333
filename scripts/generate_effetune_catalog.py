#!/usr/bin/env python3
import json
import os
import re
import sys
from pathlib import Path

CATEGORY_MAP = {
    "analyzer": "Analyzer",
    "basics": "Basics",
    "control": "Control",
    "delay": "Delay",
    "dynamics": "Dynamics",
    "eq": "EQ",
    "lofi": "Lo-Fi",
    "modulation": "Modulation",
    "others": "Others",
    "resonator": "Resonator",
    "restoration": "Restoration",
    "reverb": "Reverb",
    "saturation": "Saturation",
    "spatial": "Spatial",
}

def kotlin_str(s: str) -> str:
    return (
        '"'
        + s.replace("\\", "\\\\")
        .replace('"', '\\"')
        .replace("\n", "\\n")
        .replace("$", "\\$")
        + '"'
    )

def to_float_list(val, count: int, enum_values: list[str] | None, kind: str) -> list[float]:
    def conv(v) -> float:
        if kind == "bool":
            return 1.0 if bool(v) else 0.0
        if kind == "enum" and enum_values:
            if isinstance(v, str) and v in enum_values:
                return float(enum_values.index(v))
            try:
                return float(v)
            except Exception:
                return 0.0
        try:
            return float(v)
        except Exception:
            return 0.0

    if isinstance(val, list):
        out = [conv(x) for x in val]
        while len(out) < count:
            out.append(out[-1] if out else 0.0)
        return out[:count]
    single = conv(val if val is not None else 0.0)
    return [single] * count

def parse_generated_header(gen_dir: Path, plugin_type: str):
    if not gen_dir.exists():
        return None, None
    for header in gen_dir.glob("*Params.h"):
        text = header.read_text(encoding="utf-8", errors="ignore")
        if re.search(rf"\bstruct\s+{re.escape(plugin_type)}Params\b", text) or \
           re.search(rf"\bstruct\s+{re.escape(plugin_type)}\b", text):
            hash_m = re.search(r"kHash\s*=\s*(0x[0-9a-fA-F]+)u?", text)
            cnt_m = re.search(r"kFloatCount\s*=\s*(\d+)u?", text)
            if hash_m and cnt_m:
                return int(hash_m.group(1), 16), int(cnt_m.group(1))
    return None, None

def main():
    if len(sys.argv) < 3:
        print("Usage: generate_effetune_catalog.py <effetune_root> <out_kt>", file=sys.stderr)
        sys.exit(1)

    root = Path(sys.argv[1])
    out_kt = Path(sys.argv[2])
    dsp_dir = root / "dsp"
    reg_file = dsp_dir / "registry.inc"
    gen_dir = dsp_dir / "generated" / "cpp"

    if not reg_file.exists():
        raise FileNotFoundError(f"Missing {reg_file}")

    reg_text = reg_file.read_text(encoding="utf-8")
    entries = re.findall(r"EFFETUNE_PLUGIN\(\s*([A-Za-z0-9_]+)\s*,\s*([^)]+?)\s*\)", reg_text)

    plugins = []
    for type_name, rel_dir in entries:
        rel_dir = rel_dir.strip()
        cat_key = rel_dir.split("/")[0]
        cat_label = CATEGORY_MAP.get(cat_key, cat_key.capitalize())
        params_path = dsp_dir / "plugins" / rel_dir / "params.json"
        if not params_path.exists():
            continue

        data = json.loads(params_path.read_text(encoding="utf-8"))
        fields = data.get("fields", [])

        parsed_fields = []
        total_floats = 0
        for f in fields:
            name = f.get("name", "")
            public_name = f.get("publicName", name)
            kind = f.get("kind", "float")
            count = int(f.get("count", 1))
            total_floats += count

            enum_values = f.get("values") if kind == "enum" else None
            if kind == "enum" and enum_values:
                fmin = 0.0
                fmax = float(max(0, len(enum_values) - 1))
                fstep = 1.0
            elif kind == "bool":
                fmin = 0.0
                fmax = 1.0
                fstep = 1.0
            else:
                fmin = float(f.get("min", 0.0))
                fmax = float(f.get("max", 1.0))
                fstep = float(f.get("step", 0.01))

            defaults = to_float_list(f.get("default"), count, enum_values, kind)
            unit = f.get("unit", "")
            parsed_fields.append({
                "name": name,
                "publicName": public_name,
                "kind": kind,
                "count": count,
                "min": fmin,
                "max": fmax,
                "step": fstep,
                "defaults": defaults,
                "enumValues": enum_values or [],
                "unit": unit,
            })

        hdr_hash, hdr_floats = parse_generated_header(gen_dir, type_name)
        plugins.append({
            "typeName": data.get("type", type_name),
            "category": cat_label,
            "relDir": rel_dir,
            "paramsHash": hdr_hash if hdr_hash is not None else 0,
            "floatCount": hdr_floats if hdr_floats is not None else total_floats,
            "fields": parsed_fields,
        })

    out_kt.parent.mkdir(parents=True, exist_ok=True)
    lines = [
        "// Auto-generated from Frieve-A/effetune dsp/registry.inc & params.json. Do not edit.",
        "package com.acousticdsp.app.dsp",
        "",
        "data class EffeTuneFieldSpec(",
        "    val name: String,",
        "    val publicName: String,",
        "    val kind: String,",
        "    val count: Int,",
        "    val min: Float,",
        "    val max: Float,",
        "    val step: Float,",
        "    val defaults: List<Float>,",
        "    val enumValues: List<String>,",
        "    val unit: String,",
        ")",
        "",
        "data class EffeTunePluginSpec(",
        "    val typeName: String,",
        "    val category: String,",
        "    val relDir: String,",
        "    val paramsHash: Long,",
        "    val floatCount: Int,",
        "    val fields: List<EffeTuneFieldSpec>,",
        ")",
        "",
        "object GeneratedEffeTuneCatalog {",
        "    val plugins: List<EffeTunePluginSpec> = listOf(",
    ]

    for p in plugins:
        lines.append("        EffeTunePluginSpec(")
        lines.append(f"            typeName = {kotlin_str(p['typeName'])},")
        lines.append(f"            category = {kotlin_str(p['category'])},")
        lines.append(f"            relDir = {kotlin_str(p['relDir'])},")
        lines.append(f"            paramsHash = 0x{p['paramsHash']:08x}L,")
        lines.append(f"            floatCount = {p['floatCount']},")
        lines.append("            fields = listOf(")
        for fld in p["fields"]:
            defs = ", ".join(f"{x}f" for x in fld["defaults"])
            enums = ", ".join(kotlin_str(e) for e in fld["enumValues"])
            lines.append("                EffeTuneFieldSpec(")
            lines.append(f"                    name = {kotlin_str(fld['name'])},")
            lines.append(f"                    publicName = {kotlin_str(fld['publicName'])},")
            lines.append(f"                    kind = {kotlin_str(fld['kind'])},")
            lines.append(f"                    count = {fld['count']},")
            lines.append(f"                    min = {fld['min']}f,")
            lines.append(f"                    max = {fld['max']}f,")
            lines.append(f"                    step = {fld['step']}f,")
            lines.append(f"                    defaults = listOf({defs}),")
            lines.append(f"                    enumValues = listOf({enums}),")
            lines.append(f"                    unit = {kotlin_str(fld['unit'])},")
            lines.append("                ),")
        lines.append("            ),")
        lines.append("        ),")

    lines.append("    )")
    lines.append("}")
    out_kt.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"Generated {len(plugins)} EffeTune plugins -> {out_kt}")

if __name__ == "__main__":
    main()
