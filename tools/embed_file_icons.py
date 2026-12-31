"""Compile file icons' SMIL gestures to static LunaSVG layers and JMN poses."""

import math
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

if __package__:
    from .embed_icons import NS, source
else:
    from embed_icons import NS, source

SVG = f"{{{NS}}}"
ROOT = Path(__file__).resolve().parents[1]
DRAG = ROOT / "resources/icons/drag/download.svg"
STATIC = {SVG+t for t in ("svg", "defs", "linearGradient", "stop", "g", "path", "rect", "circle")}
# FileTypeIcon uses a single clock. Reject timings it can't reproduce.
CLOCK = {
    "attributeName": "transform", "begin": "hit.mouseover", "restart": "whenNotActive",
    "dur": "480ms", "calcMode": "spline", "keyTimes": "0;0.166667;0.5;0.75;1",
    "keySplines": "0.333333 0 0.666667 1;0.333333 1 0.666667 1;"
                  "0.333333 0.8 0.666667 1;0.333333 0 0.666667 1",
}


def numbers(text, count):
    values = tuple(map(float, text.split()))
    if len(values) != count or not all(map(math.isfinite, values)):
        raise ValueError(f"expected {count} coordinates in {text!r}")
    return values


def poses(group, animation):
    attrs = dict(animation.attrib)
    kind = attrs.pop("type", "")
    keys = attrs.pop("values", "").split(";")
    pivot = (12, 12)
    if kind == "scale":
        # SMIL inserts the scale between opposite translations around the pivot.
        base = re.fullmatch(r"translate\(([^)]+)\)", group.get("transform", ""))
        if not base or attrs.pop("additive", "") != "sum":
            raise ValueError("scale needs a translated group and additive=sum")
        pivot = numbers(base[1], 2)
    elif "transform" in group.attrib or kind not in ("translate", "rotate"):
        raise ValueError("expected translate, rotate or a pivoted scale")
    if attrs != CLOCK or len(keys) != 5:
        raise ValueError("expected the shared five-key 480ms hover gesture")
    result = []
    for key in keys:
        x = y = angle = 0
        sx = sy = 1
        if kind == "scale":
            sx, sy = numbers(key, 2)
        elif kind == "translate":
            x, y = numbers(key, 2)
        else:
            angle, px, py = numbers(key, 3)
            if result and pivot != (px, py):
                raise ValueError("rotation pivot must stay fixed")
            pivot = (px, py)
        result.append((x, y, angle, sx, sy))
    if result[0] != (0, 0, 0, 1, 1) or result[-1] != result[0]:
        raise ValueError("start and finish at rest")
    return pivot, result


def floats(values):
    return ", ".join(f"{float(v)}f" for v in values)


def cursor_svg(svg):
    """Use the same idle artwork, leaving the tip of the pointer uncovered."""
    body = ET.Element(SVG + "g")
    body.extend(svg[1:-1])
    outer = ET.parse(DRAG).getroot()
    outer.insert(0, svg[0])
    slot = outer.find(f"{SVG}g[@id='file']")
    sheet = body.find(f"{SVG}g[@id='sheet']/{SVG}path")
    ET.SubElement(slot, SVG+"path", {"d": sheet.get("d"), "fill": "white", "stroke": "white", "stroke-width": "1.25"})
    slot.append(body)
    return ET.tostring(outer, encoding="unicode")


def folder_cursor_svg():
    """Flatten FolderLayers at rest into the same 24-unit cursor slot as a file."""
    header = (ROOT / "tools/home_lab/folder_art.h").read_text(encoding="utf-8")
    layers = dict(re.findall(r'inline const auto& (\w+)\(\)\s*\{[^{}]*?R"svg\((.*?)\)svg"', header, re.S))
    outer = ET.parse(DRAG).getroot()
    slot = outer.find(f"{SVG}g[@id='file']")
    folder = ET.SubElement(slot, SVG+"g", transform="scale(.15)")
    for name in ("back", "photo", "paper", "cover"):
        layer = ET.fromstring(layers[name])
        if layer.get("viewBox") != "0 0 160 160":
            raise ValueError(f"unexpected folder artboard for {name}")
        folder.extend(layer)
    # The two white strokes of RelayMark are drawn by JMN on top of the cover.
    for center in ("79.8 107", "91.4 101"):
        ET.SubElement(folder, SVG+"rect", transform=f"translate({center}) rotate(35)",
                      x="-3.65", y="-10.95", width="7.3", height="21.9", rx="3.34",
                      fill="white", opacity=".88")
    return ET.tostring(outer, encoding="unicode")


def emit(path, cursors=None):
    svg = ET.parse(path).getroot()
    if (not re.fullmatch("[a-z]+", path.stem) or svg.tag != SVG+"svg" or
            svg.get("viewBox") != "0 0 24 24" or len(svg) < 3 or svg[0].tag != SVG+"defs" or
            svg[-1].tag != SVG+"rect" or svg[-1].get("id") != "hit"):
        raise ValueError("expected a 24-unit file icon with defs, animated groups and a hit rect")
    parts = []
    for i, group in enumerate(svg[1:-1]):
        animation = group.find(SVG+"animateTransform")
        if group.tag != SVG+"g" or animation is None:
            raise ValueError("each layer needs one animateTransform")
        pivot, keys = poses(group, animation)
        group.remove(animation)
        layer = ET.Element(svg.tag, svg.attrib)
        layer.extend((svg[0], group))
        if any(e.tag not in STATIC for e in layer.iter()):
            raise ValueError("unsupported static SVG element")
        frames = ", ".join("Pose{" + floats(k) + "}" for k in keys)
        parts.append(f"Part{{{i}, icons::{source(layer)}, {floats(pivot)}, {{{frames}}}}}")
    if cursors is not None:
        cursors.append(f'case FileKind::{path.stem.capitalize()}: return R"relay({cursor_svg(svg)})relay";')
    return ("case FileKind::" + path.stem.capitalize() + ": {\n"
            "    static const std::vector<Part> parts{\n" + ",\n".join(parts) +
            "\n    };\n    return parts;\n}")


if __name__ == "__main__":
    output = ['#pragma once', '#include "file_icon.h"', 'namespace station::file_icons {',
              'template<bool Detail> inline const std::vector<Part>& layers(FileKind kind) {',
              'switch (kind) {']
    cursors = ['#pragma once', '#include "file_type.h"', 'namespace station::file_icons {',
               'inline const char* cursor_svg(FileKind kind) {', 'switch (kind) {']
    for filename in sys.argv[3:]:
        try:
            output.append(emit(Path(filename), cursors))
        except (ET.ParseError, ValueError) as error:
            sys.exit(f"{filename}: {error}")
    output.append("""}
    static const std::vector<Part> empty;
    return empty;
}
// Independent ImageSources keep a large preview raster out of the small list icon.
inline const std::vector<Part>& artwork(FileKind kind, bool detail) {
    return detail ? layers<true>(kind) : layers<false>(kind);
}
}
""")
    Path(sys.argv[1]).write_text("\n".join(output), encoding="utf-8")
    cursors.extend(['}', 'return nullptr;', '}',
                    f'inline constexpr char folder_cursor[] = R"relay({folder_cursor_svg()})relay";', '}'])
    Path(sys.argv[2]).write_text("\n".join(cursors), encoding="utf-8")
