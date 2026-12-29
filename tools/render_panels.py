#!/usr/bin/env python3
"""Render the MetaModule PNG faceplates of the VCV 2.9.0 modules.

The layout is not transcribed by hand. The ModuleWidget constructor of each VCV source file is
compiled against small stub types (clang++), which print every widget in addChild order with its
position, size, text, font size and colour. This script then draws that list.

Not drawn (the platform or the module widget draws them): knobs, jacks, buttons, switches, lights,
the content of the pattern / waveform / curve displays (only their static frame is drawn) and the
UniversalRhythm / UniRhythm style names (their text follows a parameter).

Usage:
    python tools/render_panels.py [--vcv PATH_TO_MADZINE-VCV] [--font DejaVuSans.ttf]
                                  [--check DIR] [NAME ...]
    --check DIR  also writes NAME_check.png (6x, controls drawn on top), NAME_layout.txt and
                 prints overlap / edge findings.
Needs Pillow and clang++.
"""
import argparse
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parent.parent
MODULES = ["theKICK", "UniversalRhythm", "UniRhythm", "MADREPEATER", "F"]

# Labels of controls the MetaModule version does not have (16-channel poly output).
OMIT_LABELS = {"UniRhythm": {"POLY"}}

PANEL_H = 240
# The Rack adaptor maps VCV px (75 dpi) to mm, and 128.5 mm to 240 px. Same factor for x and y,
# so the printed text lines up with the controls the platform draws.
SCALE = 25.4 / 75.0 * PANEL_H / 128.5
SS = 16  # supersampling per output pixel

FONT_CANDIDATES = [  # Rack uiFont = res/fonts/DejaVuSans.ttf
    "/Applications/VCV Rack 2 Pro.app/Contents/Resources/res/fonts/DejaVuSans.ttf",
    "/Applications/VCV Rack 2 Free.app/Contents/Resources/res/fonts/DejaVuSans.ttf",
]

CONTROL_SIZE = {  # VCV px (diameter, or w x h)
    "PJ301MPort": (23.7, 23.7), "theKICKDimmablePort": (23.7, 23.7),
    "VCVButton": (18, 18), "CKSS": (14, 20.7), "Light": (6.4, 6.4),
    "WhiteKnob": (30, 30), "StandardBlackKnob": (30, 30), "MediumGrayKnob": (26, 26),
    "LargeWhiteKnob": (37, 37), "theKICKFMKnob": (37, 37),
}

STUB = r"""
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>
struct Vec { float x = 0, y = 0; Vec() {} Vec(float a, float b) : x(a), y(b) {} };
struct Rect { Vec pos, size; };
struct NVGcolor { int r = 0, g = 0, b = 0; };
static NVGcolor nvgRGB(int r, int g, int b) { NVGcolor c; c.r = r; c.g = g; c.b = b; return c; }
constexpr float RACK_GRID_WIDTH = 15, RACK_GRID_HEIGHT = 380;
struct W {
    Rect box; std::string kind = "?", text; float fs = 0; NVGcolor color; bool bold = false; int id = -1;
    virtual ~W() {}
};
static std::vector<W*> all;
struct Text : W {
    Text(Vec p, Vec s, std::string t, float f = 8.f, NVGcolor c = nvgRGB(255, 255, 255), bool b = true) {
        kind = "text"; box.pos = p; box.size = s; text = t; fs = f; color = c; bold = b; }
};
struct RoleTitle : W {
    void* module = nullptr;
    RoleTitle(Vec p, Vec s, std::string t, int, float f = 9.f, bool b = true) {
        kind = "roletitle"; box.pos = p; box.size = s; text = t; fs = f; color = nvgRGB(255, 255, 255); bold = b; }
};
struct StyleName : W {
    void* module = nullptr;
    StyleName(Vec p, Vec s, int, float f = 7.f) { kind = "stylename"; box.pos = p; box.size = s; fs = f; }
};
struct WhiteBox : W { WhiteBox(Vec p, Vec s) { kind = "whitebox"; box.pos = p; box.size = s; } };
struct VLine : W { VLine(Vec p, Vec s) { kind = "vline"; box.pos = p; box.size = s; } };
struct HLine : W { HLine(Vec p, Vec s) { kind = "hline"; box.pos = p; box.size = s; } };
struct ZeroDot : W { ZeroDot(Vec c, float r) { kind = "dot"; box.pos = Vec(c.x - r, c.y - r); box.size = Vec(2 * r, 2 * r); } };
struct PatternDisplay : W { void* module = nullptr; PatternDisplay() { kind = "pattern"; } };
struct Waveform : W { Waveform(Vec p, Vec s, void*) { kind = "waveform"; box.pos = p; box.size = s; } };
struct StageCurveDisplay : W {
    void* data = nullptr; StageCurveDisplay(Vec p, Vec s) { kind = "curve"; box.pos = p; box.size = s; } };

typedef Text theKICKTextLabel; typedef Text URTextLabel; typedef Text EnhancedTextLabel;
typedef WhiteBox theKICKWhiteBox; typedef WhiteBox URWhiteBackgroundBox; typedef WhiteBox WhiteBackgroundBox;
typedef RoleTitle URDynamicRoleTitle; typedef RoleTitle UniRhythmDynamicRoleTitle;
typedef StyleName URStyleNameDisplay; typedef StyleName UniRhythmStyleNameDisplay;
typedef VLine URVerticalLine; typedef HLine URHorizontalLine; typedef PatternDisplay URPatternDisplay;
typedef ZeroDot theKICKZeroDot; typedef Waveform theKICKWaveformDisplay;

struct Control : W {};
#define CTL(N) struct N : virtual Control { static const char* name() { return #N; } };
CTL(PJ301MPort) CTL(VCVButton) CTL(CKSS)
struct theKICKDimmablePort : Control { void* kickModule = nullptr; static const char* name() { return "theKICKDimmablePort"; } };
struct theKICKFMKnob : Control { void* kickModule = nullptr; static const char* name() { return "theKICKFMKnob"; } };
struct YellowLight {};
template <class T> struct SmallLight : Control { static const char* name() { return "Light"; } };
namespace madzine { namespace stage {} namespace widgets {
struct BaseCustomKnob : Control {};
#define KNB(N) struct N : BaseCustomKnob { static const char* name() { return #N; } };
KNB(WhiteKnob) KNB(LargeWhiteKnob) KNB(MediumGrayKnob) KNB(StandardBlackKnob)
} }
using namespace madzine::stage;
template <class T> T* mk(const char* k, Vec p, int id) {
    T* w = new T; w->kind = k; w->text = T::name(); w->box.pos = p; w->id = id; return w; }
template <class T> T* createParamCentered(Vec p, void*, int id) { return mk<T>("param", p, id); }
template <class T> T* createInputCentered(Vec p, void*, int id) { return mk<T>("input", p, id); }
template <class T> T* createOutputCentered(Vec p, void*, int id) { return mk<T>("output", p, id); }
template <class T> T* createLightCentered(Vec p, void*, int id) { return mk<T>("light", p, id); }
struct ModuleWidget {
    Rect box;
    void setModule(void*) {}
    void addChild(W* w) { all.push_back(w); } void addParam(W* w) { all.push_back(w); }
    void addInput(W* w) { all.push_back(w); } void addOutput(W* w) { all.push_back(w); }
};
static std::string g_panel;
struct PanelThemeHelper { void init(ModuleWidget*, const char* n, float*) { g_panel = n; } };
struct MODULE_NAME { float panelContrast; int stageDisp; };
"""

MAIN = r"""
int main() {
    WIDGET_NAME w((MODULE_NAME*)nullptr);
    printf("{\"panel\":\"%s\",\"w\":%.4f,\"h\":%.4f,\"items\":[", g_panel.c_str(), w.box.size.x, w.box.size.y);
    for (size_t i = 0; i < all.size(); i++) {
        W* a = all[i];
        printf("%s{\"kind\":\"%s\",\"x\":%.4f,\"y\":%.4f,\"w\":%.4f,\"h\":%.4f,\"text\":\"%s\",\"fs\":%.3f,"
               "\"color\":[%d,%d,%d],\"bold\":%s,\"id\":%d}\n",
               i ? "," : "", a->kind.c_str(), a->box.pos.x, a->box.pos.y, a->box.size.x, a->box.size.y,
               a->text.c_str(), a->fs, a->color.r, a->color.g, a->color.b, a->bold ? "true" : "false", a->id);
    }
    printf("]}\n");
}
"""


def extract(vcv, name):
    """Compile the VCV widget constructor against the stubs and return its widget list."""
    src = (vcv / "src" / f"{name}.cpp").read_text()
    start = src.index(f"struct {name}Widget : ModuleWidget {{")
    end = src.index("    void step() override", start)
    body = src[start:end] + "};\n"
    ids = []

    def repl(m):
        if m.group(1) not in ids:
            ids.append(m.group(1))
        return str(ids.index(m.group(1)) * 1000)

    body = re.sub(rf"\b{name}::([A-Z][A-Z0-9_]+)\b", repl, body)
    code = STUB.replace("MODULE_NAME", name) + body
    code += MAIN.replace("WIDGET_NAME", f"{name}Widget").replace("MODULE_NAME", name)
    with tempfile.TemporaryDirectory() as td:
        cpp = Path(td) / "layout.cpp"
        exe = Path(td) / "layout"
        cpp.write_text(code)
        subprocess.run(["clang++", "-std=c++17", "-w", "-o", str(exe), str(cpp)], check=True)
        out = json.loads(subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout)
    for it in out["items"]:
        if it["id"] >= 0:
            off = it["id"] % 1000
            it["id"] = ids[it["id"] // 1000] + (f"+{off}" if off else "")
    return out


class Canvas:
    """Final-resolution canvas; shapes are drawn as SS-times masks, reduced, then blended."""

    def __init__(self, w, h, bg, zoom=1):
        self.k = SCALE * zoom
        self.ss = max(1, SS // zoom)
        self.img = Image.new("RGB", (w, h), bg)
        self.fonts = {}

    def _mask(self, draw_fn):
        s = self.ss
        m = Image.new("L", (self.img.width * s, self.img.height * s), 0)
        draw_fn(ImageDraw.Draw(m), self.k * s)
        return m.resize(self.img.size, Image.BOX)

    def _blend(self, mask, color, alpha=1.0, twice=False):
        # nvgText drawn twice (VCV "bold"): coverage a becomes 1 - (1 - a)^2.
        def f(v):
            a = v / 255.0 * alpha
            return round(255 * (1 - (1 - a) ** 2 if twice else a))
        self.img.paste(tuple(color), (0, 0), mask.point([f(v) for v in range(256)]))

    def rect(self, x, y, w, h, color, alpha=1.0, radius=0.0):
        def d(dr, k):
            box = [x * k, y * k, (x + w) * k - 1, (y + h) * k - 1]
            if radius:
                dr.rounded_rectangle(box, radius * k, fill=255)
            else:
                dr.rectangle(box, fill=255)
        self._blend(self._mask(d), color, alpha)

    def frame(self, x, y, w, h, color, sw=1.0):
        r = sw / 2.0
        self.rect(x - r, y - r, w + sw, sw, color)
        self.rect(x - r, y + h - r, w + sw, sw, color)
        self.rect(x - r, y + r, sw, h - sw, color)
        self.rect(x + w - r, y + r, sw, h - sw, color)

    def circle(self, cx, cy, r, color, width=None):
        def d(dr, k):
            box = [(cx - r) * k, (cy - r) * k, (cx + r) * k, (cy + r) * k]
            if width:
                dr.ellipse(box, outline=255, width=max(1, round(width * k)))
            else:
                dr.ellipse(box, fill=255)
        self._blend(self._mask(d), color)

    def font(self, fs, k):
        # fontstash: size = ascender - descender = 2384 units, em = 2048 units.
        key = round(fs * k * 2048 / 2384, 2)
        if key not in self.fonts:
            self.fonts[key] = ImageFont.truetype(FONT, key, layout_engine=ImageFont.Layout.BASIC)
        return self.fonts[key]

    def text(self, cx, cy, s, fs, color, twice=False):
        # NVG_ALIGN_MIDDLE: baseline = y + (1901 - 483) / 2384 / 2 * size.
        # Labels up to 10 pt are 3 to 4 output pixels high: put their baseline on a pixel row
        # (moves the text by at most half an output pixel) so the strokes stay sharp.
        def d(dr, k):
            f = self.font(fs, k)
            by = (cy + fs * 0.29740) * k
            if fs <= 10:
                by = round(by / self.ss) * self.ss
            dr.text((cx * k, by), s, font=f, fill=255, anchor="ms")
        self._blend(self._mask(d), color, 1.0, twice)


def ink(s, fs, cx, cy):
    """Ink box of a centred label in VCV px."""
    q = 20.0
    f = ImageFont.truetype(FONT, fs * q * 2048 / 2384, layout_engine=ImageFont.Layout.BASIC)
    x0, y0, x1, y1 = f.getbbox(s, anchor="ms")
    by = cy + fs * 0.29740
    return (cx + x0 / q, by + y0 / q, cx + x1 / q, by + y1 / q)


def centre(it):
    return it["x"] + it["w"] / 2, it["y"] + it["h"] / 2


def paint(c, layout):
    for it in layout["items"]:
        k, x, y, w, h = it["kind"], it["x"], it["y"], it["w"], it["h"]
        if k == "whitebox":
            c.rect(x, y, w, h, (255, 255, 255))
            c.frame(x, y, w, h, (200, 200, 200))
        elif k == "vline":
            c.rect(x + w / 2 - 0.25, y, 0.5, h, (255, 255, 255), 150 / 255)
        elif k == "hline":
            c.rect(x, y + h / 2 - 0.25, w, 0.5, (255, 255, 255), 150 / 255)
        elif k == "pattern":
            c.rect(x, y, w, h, (25, 25, 25), radius=2.0)
        elif k == "waveform":
            c.rect(x, y, w, h, (20, 20, 20))
            c.frame(x, y, w, h, (100, 100, 100))
        elif k == "curve":
            c.rect(x, y, w, h, (20, 20, 20))
            for i in (1, 2, 3):
                c.rect(x, y + h * i / 4 - 0.25, w, 0.5, (255, 255, 255), 20 / 255)
            c.frame(x, y, w, h, (100, 100, 100))
        elif k == "dot":
            c.circle(*centre(it), w / 2, (255, 133, 133))
        elif k == "text":
            c.text(*centre(it), it["text"], it["fs"], it["color"], it["bold"])
        elif k == "roletitle":
            cx, cy = centre(it)
            for dx in (-1, 0, 1):
                for dy in (-1, 0, 1):
                    if dx or dy:
                        c.text(cx + dx, cy + dy, it["text"], it["fs"], (255, 255, 255))
            c.text(cx, cy, it["text"], it["fs"], it["color"], it["bold"])


def panel_size(layout):
    return int(layout["w"] / 15 * 9.5 + 0.5), PANEL_H


def background(vcv, layout):
    svg = (vcv / "res" / f"{layout['panel']}_Sashimi.svg").read_text()
    return re.search(r'<rect fill="(#[0-9A-Fa-f]{6})"', svg).group(1)


def check(name, layout, bg, out_dir):
    zoom = 6 if layout["w"] < 300 else 4
    w, h = panel_size(layout)
    c = Canvas(w * zoom, h * zoom, bg, zoom)
    paint(c, layout)
    controls, labels = [], []
    for it in layout["items"]:
        if it["kind"] in ("param", "input", "output", "light"):
            cw, ch = CONTROL_SIZE[it["text"]]
            controls.append((it, (it["x"] - cw / 2, it["y"] - ch / 2, it["x"] + cw / 2, it["y"] + ch / 2)))
            col = {"param": (30, 30, 200), "input": (0, 110, 0), "output": (160, 80, 0), "light": (180, 180, 0)}[it["kind"]]
            if it["text"] == "CKSS":
                c.frame(it["x"] - cw / 2, it["y"] - ch / 2, cw, ch, col)
            else:
                c.circle(it["x"], it["y"], cw / 2, col, 1.2)
        elif it["kind"] in ("text", "roletitle"):
            labels.append((it, ink(it["text"], it["fs"], *centre(it))))
        elif it["kind"] == "stylename":
            c.frame(it["x"], it["y"], it["w"], it["h"], (0, 0, 0), 0.4)
    c.img.save(out_dir / f"{name}_check.png")

    msgs = []
    pw = layout["w"]
    for i, (a, r) in enumerate(labels):
        if r[0] < 0 or r[2] > pw or r[1] < 0 or r[3] > 380:
            msgs.append(f"EDGE {a['text']} {r[0]:.1f}..{r[2]:.1f}")
        for b, s in labels[i + 1:]:
            ox, oy = min(r[2], s[2]) - max(r[0], s[0]), min(r[3], s[3]) - max(r[1], s[1])
            if ox > 0 and oy > 0:
                msgs.append(f"TEXT/TEXT {a['text']} | {b['text']} overlap {ox:.1f} x {oy:.1f}")
        for ctl, s in controls:
            if ctl["text"] == "CKSS":
                dx, dy = min(r[2], s[2]) - max(r[0], s[0]), min(r[3], s[3]) - max(r[1], s[1])
                depth = min(dx, dy)
            else:  # circle against ink box
                rad = (s[2] - s[0]) / 2
                nx, ny = min(max(ctl["x"], r[0]), r[2]), min(max(ctl["y"], r[1]), r[3])
                depth = rad - ((nx - ctl["x"]) ** 2 + (ny - ctl["y"]) ** 2) ** 0.5
            if depth > 0:
                msgs.append(f"TEXT/CONTROL {a['text']} @({centre(a)[0]:.1f},{centre(a)[1]:.1f}) | {ctl['id']} depth {depth:.1f}")
    lines = [f"{name} {layout['panel']} box {layout['w']} x {layout['h']}"]
    for it in layout["items"]:
        ctr = centre(it)
        lines.append(f"{it['kind']:10} ({ctr[0]:7.2f},{ctr[1]:7.2f}) {it['w']:.1f}x{it['h']:.1f} "
                     f"{it['text']} fs={it['fs']} {it['color']} bold={it['bold']} {it['id'] if it['id'] != -1 else ''}")
    (out_dir / f"{name}_layout.txt").write_text("\n".join(lines) + "\n\n" + "\n".join(msgs) + "\n")
    print(f"  {len(labels)} labels, {len(controls)} controls")
    for m in msgs:
        print("  " + m)


def main():
    global FONT
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("names", nargs="*", default=MODULES)
    ap.add_argument("--vcv", type=Path, default=ROOT.parent / "MADZINE-VCV")
    ap.add_argument("--font", default=next((f for f in FONT_CANDIDATES if Path(f).exists()), None))
    ap.add_argument("--check", type=Path)
    a = ap.parse_args()
    if not a.font:
        sys.exit("DejaVuSans.ttf of VCV Rack not found, use --font")
    FONT = a.font
    for name in a.names or MODULES:
        layout = extract(a.vcv, name)
        layout["items"] = [it for it in layout["items"]
                           if not (it["kind"] == "text" and it["text"] in OMIT_LABELS.get(name, ()))]
        bg = background(a.vcv, layout)
        c = Canvas(*panel_size(layout), bg)
        paint(c, layout)
        out = ROOT / "assets" / f"{name}.png"
        c.img.save(out)
        print(f"{out.name} {c.img.width}x{c.img.height}")
        if a.check:
            a.check.mkdir(parents=True, exist_ok=True)
            check(name, layout, bg, a.check)
            c.img.resize((c.img.width * 4, c.img.height * 4), Image.NEAREST).save(a.check / f"{name}_4x.png")


if __name__ == "__main__":
    main()
