"""Compile Relay's packaged SVG icon layers and rotation timing for JMN."""

import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

NS = "http://www.w3.org/2000/svg"
ET.register_namespace("", NS)


def spin_period(animation):
    attrs = dict(animation.attrib)
    duration = re.fullmatch(r"(\d+(?:\.\d+)?)(ms|s)", attrs.pop("dur", ""))
    if attrs != {
        "attributeName": "transform", "type": "rotate",
        "from": "0 12 12", "to": "360 12 12", "repeatCount": "indefinite",
    } or not duration or float(duration[1]) <= 0:
        raise ValueError("expected an indefinite centered rotation as in loading.svg")
    return float(duration[1]) / (1000 if duration[2] == "ms" else 1)


def layers(svg):
    if svg.tag != f"{{{NS}}}svg" or svg.get("viewBox") != "0 0 24 24":
        raise ValueError("icons must use an SVG viewBox of 0 0 24 24")
    movable = svg.findall(f"{{{NS}}}g[@id='moving']")
    if len(movable) > 1 or (movable and movable[0] is not svg[-1]):
        raise ValueError("the moving group must be the last and only g with id='moving'")
    period = 0.0
    if movable:
        spin = movable[0].find(f"{{{NS}}}animateTransform")
        if spin is not None:
            period = spin_period(spin)
            movable[0].remove(spin)
    for element in svg.iter():
        if element.tag.split("}")[-1] in {"animate", "animateTransform", "animateMotion",
                                        "animateColor", "set", "script"}:
            raise ValueError("unsupported animation or script, see resources/icons/README.md")

    # Unlayered icons move as a single piece. Preserve shared styling and gradients.
    if not movable:
        return None, svg, period
    svg.remove(movable[0])
    front = ET.Element(svg.tag, svg.attrib)
    shared = {f"{{{NS}}}defs", f"{{{NS}}}style"}
    front.extend(child for child in svg if child.tag in shared)
    front.append(movable[0])
    fixed = svg if any(child.tag not in shared for child in svg) else None
    return fixed, front, period


def source(element):
    if element is None:
        return "{}"
    xml = ET.tostring(element, encoding="unicode")
    if ')relay"' in xml:
        raise ValueError("reserved C++ raw string delimiter in SVG")
    return 'from_svg(R"relay(' + xml + ')relay")'


def emit(path):
    if not re.fullmatch(r"[a-z][a-z0-9_]*", path.stem):
        raise ValueError("use lowercase snake_case for icon names")
    fixed, moving, period = layers(ET.parse(path).getroot())
    return f"""inline const SvgIcon& {path.stem}() {{
    static const SvgIcon icon{{{source(fixed)}, {source(moving)}, {period}f}};
    return icon;
}}
"""


if __name__ == "__main__":
    output = ['#pragma once', '#include "svg_icon.h"', 'namespace station::icons {']
    for filename in Path(sys.argv[2]).read_text(encoding="utf-8").splitlines():
        if not filename:
            continue
        try:
            output.append(emit(Path(filename)))
        except (ET.ParseError, ValueError) as error:
            sys.exit(f"{filename}: {error}")
    output.append("}\n")
    Path(sys.argv[1]).write_text("\n".join(output), encoding="utf-8")
