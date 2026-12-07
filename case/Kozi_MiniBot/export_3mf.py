"""
Generate a SINGLE multi-plate, per-part named, color-coded 3MF project file:
    C:/robi/robi-firmware/enclosure/ROBI_MINI_BOT.3mf

Exact 3x3 BambuStudio / OrcaSlicer grid (9 named build plates, stride = 307.2 mm on 256x256 bed):
    Plate 1 : Head Front              (White,  brim)
    Plate 2 : Head Back               (White)
    Plate 3 : Head Clamp              (White / internal)
    Plate 4 : Body Torso              (White)
    Plate 5 : Arms (Left + Right)     (White,  4 walls / 100% infill / brim)
    Plate 6 : Boots                   (Charcoal)
    Plate 7 : Trim Rings (Chest+Neck) (Charcoal)
    Plate 8 : Headphones (USB-C+SD)   (Orange, 4 walls / 100% infill)
    Plate 9 : Buttons + Antenna       (Orange, 4 walls / 100% infill / brim)

Every plate has its exact part name in `plater_name`, every mesh is centered on its plate
at Z = 0, 100% watertight, Supports = OFF globally, and per-part strength settings baked in!
"""

import json
import math
import os
import shutil
import sys
import zipfile
import xml.etree.ElementTree as ET
import numpy as np
import trimesh
import cadquery as cq

sys.path.insert(0, r"C:\robi\robi-firmware\enclosure")
import build_robi_minibot as mb

OUT_3MF = r"C:\robi\robi-firmware\enclosure\ROBI_MINI_BOT.3mf"
SCRATCH = r"C:\Users\ilayk\.gemini\antigravity\brain\b8d6dafe-a1d4-4116-872f-a828158f23ff\scratch"
RENDERS = r"C:\robi\robi-firmware\enclosure\renders"
ART_DIR = r"C:\Users\ilayk\.gemini\antigravity\brain\b8d6dafe-a1d4-4116-872f-a828158f23ff"

BED_W, BED_H = 256.0, 256.0
STRIDE_X = BED_W * 1.2  # 307.2 mm (exact BambuStudio LOGICAL_PART_PLATE_GAP = 1/5)
STRIDE_Y = BED_H * 1.2  # 307.2 mm

FILAMENTS = [
    {"name": "Pearl White",  "colour": "#F5F2EB", "type": "PLA", "diameter": "1.75", "settings_id": "Generic PLA"},
    {"name": "Charcoal",     "colour": "#38404D", "type": "PLA", "diameter": "1.75", "settings_id": "Generic PLA"},
    {"name": "Coral Orange", "colour": "#F76B33", "type": "PLA", "diameter": "1.75", "settings_id": "Generic PLA"},
]


def plate_origin(plate_id, total_plates):
    """Exact BambuStudio PartPlateList grid origin (col * 307.2, -row * 307.2)."""
    v = math.sqrt(total_plates)
    r = round(v)
    cols = int(r + 1) if v > r else int(r)
    idx = plate_id - 1
    col = idx % cols
    row = idx // cols
    return col * STRIDE_X, -row * STRIDE_Y


def solid_to_trimesh(solid, tag, tol=0.025, ang_tol=0.10):
    tmp = os.path.join(SCRATCH, f"_3mf_tmp_{tag}.stl")
    cq.exporters.export(solid, tmp, tolerance=tol, angularTolerance=ang_tol)
    m = trimesh.load(tmp, force="mesh")
    bb = m.bounds
    cx = 0.5 * (bb[0][0] + bb[1][0])
    cy = 0.5 * (bb[0][1] + bb[1][1])
    m.apply_translation([-cx, -cy, -bb[0][2]])
    assert m.is_watertight, f"Part {tag} is NOT watertight!"
    return m


def split_solid_bodies(solid, tag, expected_count):
    tmp = os.path.join(SCRATCH, f"_3mf_tmp_{tag}.stl")
    cq.exporters.export(solid, tmp, tolerance=0.025, angularTolerance=ang_tol_global)
    m = trimesh.load(tmp, force="mesh")
    parts = m.split(only_watertight=False)
    assert len(parts) == expected_count, f"{tag}: expected {expected_count} bodies, got {len(parts)}"
    out = []
    for p in parts:
        assert p.is_watertight, f"Sub-body of {tag} is NOT watertight!"
        orig_ctr = 0.5 * (p.bounds[0] + p.bounds[1])
        bb = p.bounds
        p_norm = p.copy()
        p_norm.apply_translation([-orig_ctr[0], -orig_ctr[1], -bb[0][2]])
        out.append((orig_ctr, p_norm))
    return out


ang_tol_global = 0.10


def build_all_individual_parts():
    print("Building all 14 individual watertight parts...")
    head_front = mb.orient_for_bed(mb.build_head_front(), flip_z=True)
    head_clamp = mb.orient_for_bed(mb.build_head_clamp(), flip_z=False)
    head_back  = mb.orient_for_bed(mb.build_head_back(),  flip_z=False)
    body_torso = mb.orient_for_bed(mb.build_body_torso(), flip_z=False)
    boots, chest_ring, _, neck_ring, _ = mb.build_boots_and_trim()
    boots_bed = mb.orient_for_bed(boots, flip_z=False)
    accents_plate, _, _, _, _, _ = mb.build_accents_kit()
    arms_plate, _, _ = mb.build_arms_pair()

    arms_raw = sorted(split_solid_bodies(arms_plate, "arms", 2), key=lambda t: t[0][0])
    acc_raw = split_solid_bodies(accents_plate, "accents", 5)
    upper = sorted([t for t in acc_raw if t[0][1] > 0.0], key=lambda t: t[0][0])
    lower = sorted([t for t in acc_raw if t[0][1] <= 0.0], key=lambda t: t[0][0])

    return {
        "Head Front":                solid_to_trimesh(head_front, "head_front"),
        "Head Back":                 solid_to_trimesh(head_back,  "head_back"),
        "Head Clamp":                solid_to_trimesh(head_clamp, "head_clamp"),
        "Body Torso":                solid_to_trimesh(body_torso, "body_torso"),
        "Arm Left":                  arms_raw[0][1],
        "Arm Right":                 arms_raw[1][1],
        "Boots":                     solid_to_trimesh(boots_bed,  "boots"),
        "Chest Ring":                solid_to_trimesh(chest_ring, "chest_ring"),
        "Neck Ring":                 solid_to_trimesh(neck_ring,  "neck_ring"),
        "Headphone Left (USB-C)":    upper[0][1],
        "Headphone Right (MicroSD)": upper[1][1],
        "Button PWR":                lower[0][1],
        "Button BOOT":               lower[1][1],
        "Antenna":                   lower[2][1],
    }


def make_3mf_package(parts_dict, out_path):
    # Perfect 3x3 Grid (9 Named Build Plates — each distinct component on its own clearly named plate!)
    plates_spec = [
        {
            "plate_id": 1,
            "name": "Head Front",
            "extruder": 1,
            "items": [
                ("Head Front", 128.0, 128.0, {"brim_type": "outer_only", "brim_width": "4"}),
            ],
        },
        {
            "plate_id": 2,
            "name": "Head Back",
            "extruder": 1,
            "items": [
                ("Head Back", 128.0, 128.0, {}),
            ],
        },
        {
            "plate_id": 3,
            "name": "Head Clamp",
            "extruder": 1,
            "items": [
                ("Head Clamp", 128.0, 128.0, {}),
            ],
        },
        {
            "plate_id": 4,
            "name": "Body Torso",
            "extruder": 1,
            "items": [
                ("Body Torso", 128.0, 128.0, {}),
            ],
        },
        {
            "plate_id": 5,
            "name": "Arms (Left + Right)",
            "extruder": 1,
            "items": [
                ("Arm Left",  112.0, 128.0, {"wall_loops": "4", "sparse_infill_density": "100%", "brim_type": "outer_only", "brim_width": "4"}),
                ("Arm Right", 144.0, 128.0, {"wall_loops": "4", "sparse_infill_density": "100%", "brim_type": "outer_only", "brim_width": "4"}),
            ],
        },
        {
            "plate_id": 6,
            "name": "Boots",
            "extruder": 2,
            "items": [
                ("Boots", 128.0, 128.0, {}),
            ],
        },
        {
            "plate_id": 7,
            "name": "Trim Rings (Chest + Neck)",
            "extruder": 2,
            "items": [
                ("Chest Ring", 104.0, 128.0, {}),
                ("Neck Ring",  152.0, 128.0, {}),
            ],
        },
        {
            "plate_id": 8,
            "name": "Headphones (USB-C + MicroSD)",
            "extruder": 3,
            "items": [
                ("Headphone Left (USB-C)",    106.0, 128.0, {"wall_loops": "4", "sparse_infill_density": "100%"}),
                ("Headphone Right (MicroSD)", 150.0, 128.0, {"wall_loops": "4", "sparse_infill_density": "100%"}),
            ],
        },
        {
            "plate_id": 9,
            "name": "Buttons + Antenna",
            "extruder": 3,
            "items": [
                ("Button PWR",  92.0,  128.0, {"wall_loops": "4", "sparse_infill_density": "100%", "brim_type": "outer_only", "brim_width": "4"}),
                ("Button BOOT", 128.0, 128.0, {"wall_loops": "4", "sparse_infill_density": "100%", "brim_type": "outer_only", "brim_width": "4"}),
                ("Antenna",     164.0, 128.0, {"wall_loops": "4", "sparse_infill_density": "100%", "brim_type": "outer_only", "brim_width": "4"}),
            ],
        },
    ]

    total_plates = len(plates_spec)
    print(f"\nVerifying {total_plates} plates (3x3 BambuStudio/OrcaSlicer grid):")
    for pl in plates_spec:
        boxes = []
        for name, lx, ly, _ in pl["items"]:
            m = parts_dict[name]
            dx = m.bounds[1][0] - m.bounds[0][0]
            dy = m.bounds[1][1] - m.bounds[0][1]
            x0, x1 = lx - dx / 2.0, lx + dx / 2.0
            y0, y1 = ly - dy / 2.0, ly + dy / 2.0
            for oname, ox0, oy0, ox1, oy1 in boxes:
                gap = max(x0 - ox1, ox0 - x1, y0 - oy1, oy0 - y1)
                assert gap >= 12.0, f"{name} & {oname} gap={gap:.1f}mm"
            boxes.append((name, x0, y0, x1, y1))
        ox, oy = plate_origin(pl["plate_id"], total_plates)
        print(f"  Plate {pl['plate_id']}: {pl['name']:30s} | origin=({ox:5.1f},{oy:6.1f}) | {len(pl['items'])} part(s) | OK")

    # Build 3D/3dmodel.model
    lines = [
        '<?xml version="1.0" encoding="UTF-8"?>',
        '<model unit="millimeter" xml:lang="en-US"'
        ' xmlns="http://schemas.microsoft.com/3dmanufacturing/core/2015/02"'
        ' xmlns:BambuStudio="http://schemas.bambulab.com/package/2021">',
        '  <metadata name="BambuStudio:3mfVersion">1</metadata>',
        '  <metadata name="Application">BambuStudio-01.09.07.52</metadata>',
        '  <metadata name="Title">ROBI MINI-BOT — 9 Named Per-Part Plates</metadata>',
        '  <metadata name="Description">ROBI MINI-BOT for Waveshare ESP32-S3-Touch-AMOLED-1.75 + 2030 Speaker + PL802540 Battery (9 named support-free plates)</metadata>',
        '  <resources>',
        '    <basematerials id="1">',
    ]
    for f in FILAMENTS:
        lines.append(f'      <base name="{f["name"]}" displaycolor="{f["colour"]}"/>')
    lines.append('    </basematerials>')

    obj_id = 2
    build_items_xml = []
    config_objects = []
    config_plates = []

    for pl in plates_spec:
        ox, oy = plate_origin(pl["plate_id"], total_plates)
        ext = pl["extruder"]
        pindex = ext - 1
        plate_objs = []
        for name, lx, ly, overrides in pl["items"]:
            m = parts_dict[name]
            lines.append(f'    <object id="{obj_id}" type="model" name="{name}" pid="1" pindex="{pindex}">')
            lines.append('      <mesh>')
            lines.append('        <vertices>')
            for vx, vy, vz in m.vertices:
                lines.append(f'          <vertex x="{vx:.4f}" y="{vy:.4f}" z="{vz:.4f}"/>')
            lines.append('        </vertices>')
            lines.append('        <triangles>')
            for f0, f1, f2 in m.faces:
                lines.append(f'          <triangle v1="{int(f0)}" v2="{int(f1)}" v3="{int(f2)}"/>')
            lines.append('        </triangles>')
            lines.append('      </mesh>')
            lines.append('    </object>')

            gx, gy = ox + lx, oy + ly
            build_items_xml.append(
                f'    <item objectid="{obj_id}" transform="1 0 0 0 1 0 0 0 1 {gx:.4f} {gy:.4f} 0.0000" printable="1"/>'
            )
            rec = {"object_id": obj_id, "instance_id": 0, "name": name, "extruder": ext, "overrides": overrides}
            config_objects.append(rec)
            plate_objs.append(rec)
            obj_id += 1

        config_plates.append({"plate_id": pl["plate_id"], "name": pl["name"], "objects": plate_objs})

    lines.append('  </resources>')
    lines.append('  <build>')
    lines.extend(build_items_xml)
    lines.append('  </build>')
    lines.append('</model>')
    model_xml = "\n".join(lines).encode("utf-8")

    # Build Metadata/model_settings.config (<object> MUST come before <plate>!)
    cfg_root = ET.Element("config")

    def add_meta(parent, k, v):
        el = ET.SubElement(parent, "metadata")
        el.set("key", str(k))
        el.set("value", str(v))

    for o in config_objects:
        oel = ET.SubElement(cfg_root, "object")
        oel.set("id", str(o["object_id"]))
        add_meta(oel, "name", o["name"])
        add_meta(oel, "extruder", o["extruder"])
        for ok, ov in o["overrides"].items():
            add_meta(oel, ok, ov)

    for p in config_plates:
        pel = ET.SubElement(cfg_root, "plate")
        add_meta(pel, "plater_id", p["plate_id"])
        add_meta(pel, "plater_name", p["name"])
        for o in p["objects"]:
            inst = ET.SubElement(pel, "model_instance")
            add_meta(inst, "object_id", o["object_id"])
            add_meta(inst, "instance_id", o["instance_id"])
            add_meta(inst, "identify_id", o["object_id"])

    ET.indent(cfg_root, space="  ")
    model_settings_xml = ('<?xml version="1.0" encoding="UTF-8"?>\n' + ET.tostring(cfg_root, encoding="unicode")).encode("utf-8")

    proj_settings = {
        "name": "project_settings",
        "from": "project",
        "printable_area": ["0x0", f"{int(BED_W)}x0", f"{int(BED_W)}x{int(BED_H)}", f"0x{int(BED_H)}"],
        "filament_colour": [f["colour"] for f in FILAMENTS],
        "filament_type": [f["type"] for f in FILAMENTS],
        "filament_diameter": [f["diameter"] for f in FILAMENTS],
        "filament_settings_id": [f["settings_id"] for f in FILAMENTS],
        "enable_support": "0",
        "layer_height": "0.2",
        "wall_loops": "3",
        "sparse_infill_density": "20%",
        "sparse_infill_pattern": "gyroid",
    }
    proj_settings_json = json.dumps(proj_settings, indent=4).encode("utf-8")

    content_types = (
        '<?xml version="1.0" encoding="UTF-8"?>\n'
        '<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">\n'
        '  <Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>\n'
        '  <Default Extension="model" ContentType="application/vnd.ms-package.3dmanufacturing-3dmodel+xml"/>\n'
        '  <Default Extension="config" ContentType="text/xml"/>\n'
        '</Types>\n'
    ).encode("utf-8")

    rels = (
        '<?xml version="1.0" encoding="UTF-8"?>\n'
        '<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">\n'
        '  <Relationship Target="/3D/3dmodel.model" Id="rel-1"'
        ' Type="http://schemas.microsoft.com/3dmanufacturing/2013/01/3dmodel"/>\n'
        '</Relationships>\n'
    ).encode("utf-8")

    with zipfile.ZipFile(out_path, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        zf.writestr("[Content_Types].xml", content_types)
        zf.writestr("_rels/.rels", rels)
        zf.writestr("3D/3dmodel.model", model_xml)
        zf.writestr("Metadata/model_settings.config", model_settings_xml)
        zf.writestr("Metadata/project_settings.config", proj_settings_json)

    print(f"\nExported 9-plate 3MF: {out_path} ({os.path.getsize(out_path)//1024} KB)")
    return plates_spec


def verify_and_plot_3mf(out_path, plates_spec):
    print("\nReloading 3MF with trimesh + XML/JSON parsers for independent verification...")
    with zipfile.ZipFile(out_path, "r") as zf:
        ET.fromstring(zf.read("3D/3dmodel.model"))
        cfg = ET.fromstring(zf.read("Metadata/model_settings.config"))
        proj = json.loads(zf.read("Metadata/project_settings.config"))
        plate_els = cfg.findall("plate")
        assert len(plate_els) == len(plates_spec), f"Expected {len(plates_spec)} plates in config"
        assert len(proj["filament_colour"]) == len(FILAMENTS)
    scene = trimesh.load(out_path)
    assert len(scene.geometry) == 14, f"Expected 14 geometries, got {len(scene.geometry)}"
    for gname, gmesh in scene.geometry.items():
        assert gmesh.is_watertight, f"Reloaded 3MF mesh {gname} NOT watertight!"
    print("  ALL 14 reloaded 3MF geometries verified WATERTIGHT across all 9 named plates!")

    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    import matplotlib.patches as patches
    from scipy.spatial import ConvexHull

    node_meshes = {}
    for node_name in scene.graph.nodes_geometry:
        tf, geom_name = scene.graph[node_name]
        m = scene.geometry[geom_name].copy()
        m.apply_transform(tf)
        node_meshes[geom_name] = m

    ext_fill = {1: "#e2e8f0", 2: "#475569", 3: "#fb923c"}
    ext_edge = {1: "#334155", 2: "#0f172a", 3: "#9a3412"}
    total_plates = len(plates_spec)

    fig, axes = plt.subplots(3, 3, figsize=(13.5, 13.5), dpi=125)
    for ax, pl in zip(axes.ravel(), plates_spec):
        ox, oy = plate_origin(pl["plate_id"], total_plates)
        ax.set_xlim(ox + 48, ox + 208)
        ax.set_ylim(oy + 48, oy + 208)
        ax.set_aspect("equal")
        ax.set_facecolor("#f8fafc")
        for g in range(64, 208, 32):
            ax.axvline(ox + g, color="#e2e8f0", lw=0.7, zorder=0)
            ax.axhline(oy + g, color="#e2e8f0", lw=0.7, zorder=0)

        for name, lx, ly, overrides in pl["items"]:
            m = node_meshes.get(name)
            if m is None:
                for k, v in node_meshes.items():
                    if name in k:
                        m = v
                        break
            assert abs(m.bounds[0][2]) < 0.01, f"{name} Z_min != 0"
            hull = ConvexHull(m.vertices[:, :2])
            poly = m.vertices[:, :2][hull.vertices]
            ax.add_patch(patches.Polygon(
                poly, closed=True,
                facecolor=ext_fill[pl["extruder"]],
                edgecolor=ext_edge[pl["extruder"]],
                lw=1.6, alpha=0.90, zorder=3
            ))
            lbl = (
                name.replace("Headphone ", "Ear ")
                .replace(" (MicroSD)", "\n(SD)")
                .replace(" (USB-C)", "\n(USB-C)")
                .replace("Button ", "Button\n")
            )
            ax.text(ox + lx, oy + ly - (m.bounds[1][1] - m.bounds[0][1]) / 2.0 - 8.5,
                    lbl, ha="center", va="top", fontsize=8.5, fontweight="bold", color="#0f172a", zorder=4)

        badge = ["White", "Charcoal", "Coral Orange"][pl["extruder"] - 1]
        ax.set_title(f"Plate {pl['plate_id']}: {pl['name']}  [{badge}]", fontsize=10.5, fontweight="bold", color="#0f172a", pad=7)
        ax.set_xticks([])
        ax.set_yticks([])

    plt.tight_layout(pad=1.4)
    out_png = os.path.join(RENDERS, "minibot_05_3mf_plates.png")
    plt.savefig(out_png, bbox_inches="tight", facecolor="white")
    plt.close(fig)
    shutil.copy2(out_png, os.path.join(ART_DIR, "minibot_05_3mf_plates.png"))
    print("Saved 9-plate 3MF verification map:", out_png)


if __name__ == "__main__":
    parts = build_all_individual_parts()
    spec = make_3mf_package(parts, OUT_3MF)
    verify_and_plot_3mf(OUT_3MF, spec)
