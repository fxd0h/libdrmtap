#!/usr/bin/env python3
"""Draws the libdrmtap diagrams in the style of fxd0h/binkr: tools/diagrams.py docs (from the repo root)"""
import sys
from xml.sax.saxutils import escape

FONT = "ui-sans-serif, -apple-system, BlinkMacSystemFont, 'Segoe UI', Roboto, Helvetica, Arial, sans-serif"
MONO = "ui-monospace, SFMono-Regular, Menlo, Consolas, monospace"
WHITE, DIM, MUTED = "#f8fafc", "#a9b6c9", "#7486a0"
COL = {  # stroke, fill
    "gray": ("#7486a0", "#172036"), "blue": ("#338ced", "#13233d"), "purple": ("#9887ef", "#211f3f"),
    "orange": ("#e76624", "#2f1c17"), "green": ("#00a888", "#0d2a2b"), "yellow": ("#e2b340", "#29241a"),
}
MARK = {k: f"a{i}" for i, k in enumerate(COL)}
HEAD = "<!-- SPDX-License-Identifier: MIT\n     Copyright (c) 2026 Mariano Abad <weimaraner@gmail.com> -->\n"


class Svg:
    def __init__(self, w, h, title, desc, heading, sub):
        self.w, self.h, self.o = w, h, []
        self.o.append(f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {w} {h}" width="{w}" height="{h}" '
                      f'role="img" aria-labelledby="t d" font-family="{FONT}">')
        self.o.append(f'  <title id="t">{escape(title)}</title>\n  <desc id="d">{escape(desc)}</desc>\n  <defs>')
        self.o.append('    <linearGradient id="bg" x1="0" y1="0" x2="0" y2="1"><stop offset="0%" stop-color="#0b101b"/>'
                      '<stop offset="100%" stop-color="#111827"/></linearGradient>')
        for k, (s, _) in COL.items():
            self.o.append(f'    <marker id="{MARK[k]}" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="7" '
                          f'markerHeight="7" orient="auto-start-reverse"><path d="M 0 1 L 10 5 L 0 9 z" fill="{s}"/></marker>')
        self.o.append("  </defs>")
        self.o.append(f'  <rect width="{w}" height="{h}" rx="16" fill="url(#bg)"/>')
        self.o.append(f'  <rect x="1" y="1" width="{w-2}" height="{h-2}" rx="15" fill="none" stroke="#1e293b" stroke-width="2"/>')
        self.text(44, 54, heading, WHITE, 26, bold=True)
        self.text(44, 84, sub, DIM, 17)

    def text(self, x, y, s, fill=DIM, size=16, bold=False, anchor=None, mono=False):
        a = f' font-weight="700"' if bold else ""
        a += f' text-anchor="{anchor}"' if anchor else ""
        a += f' font-family="{MONO}"' if mono else ""
        self.o.append(f'  <text x="{x}" y="{y}" fill="{fill}" font-size="{size}"{a}>{escape(s)}</text>')

    def box(self, x, y, w, h, col, title, lines=(), center=False, mono=()):
        s, f = COL[col]
        self.o.append(f'  <rect x="{x}" y="{y}" width="{w}" height="{h}" rx="10" fill="{f}" stroke="{s}" stroke-width="2"/>')
        n = 1 + len(lines)
        ty = y + h / 2 - (n - 1) * 12 + 5.5
        tx, anc = (x + w / 2, "middle") if center else (x + 18, None)
        self.text(tx, ty, title, WHITE, 19, bold=True, anchor=anc)
        for i, l in enumerate(lines):
            self.text(tx, ty + 24 * (i + 1), l, DIM, 16, anchor=anc, mono=i in mono)

    def group(self, x, y, w, h, label):
        self.o.append(f'  <rect x="{x}" y="{y}" width="{w}" height="{h}" rx="14" fill="#0d1424" stroke="#3b4d6b" '
                      f'stroke-width="2" stroke-dasharray="7 6"/>')
        self.text(x + 20, y + 30, label, DIM, 16, bold=True)

    def arrow(self, d, col="gray", label=None, lx=0, ly=0, anchor="middle"):
        self.o.append(f'  <path d="{d}" fill="none" stroke="{COL[col][0]}" stroke-width="2.4" '
                      f'stroke-linejoin="round" marker-end="url(#{MARK[col]})"/>')
        if label:
            self.text(lx, ly, label, DIM, 16, anchor=anchor)

    def line(self, x1, y1, x2, y2, col="#1e293b", dash=None):
        d = f' stroke-dasharray="{dash}"' if dash else ""
        self.o.append(f'  <line x1="{x1}" y1="{y1}" x2="{x2}" y2="{y2}" stroke="{col}" stroke-width="1.5"{d}/>')

    def rect(self, x, y, w, h, fill, rx=4):
        self.o.append(f'  <rect x="{x}" y="{y}" width="{w}" height="{h}" rx="{rx}" fill="{fill}"/>')

    def save(self, path):
        open(path, "w").write(HEAD + "\n".join(self.o) + "\n</svg>\n")


def architecture(out):
    g = Svg(1200, 800, "How libdrmtap is built",
            "The kernel scanout is read either by your process or, without privileges, by drmtap-helper, which "
            "passes dma-buf fds back. The grab finds the framebuffer, its planes and HDR metadata. A packet goes "
            "to your program as fds without loading the GPU stack; pixels go through a linear map, EGL or the CPU "
            "detile to linear XRGB8888.",
            "How libdrmtap is built",
            "It reads what the kernel scans out. No compositor, no portal, no prompt.")
    g.box(40, 300, 170, 150, "gray", "Screen", ["kernel DRM/KMS", "scanout planes", "and cursor"], center=True)
    # access
    g.group(250, 116, 300, 520, "ACCESS: ONE OF TWO")
    g.box(270, 166, 260, 150, "blue", "Direct", ["your process is root", "or has cap_sys_admin", "and reads it itself"])
    g.box(270, 340, 260, 274, "yellow", "drmtap-helper", ["a small binary with", "cap_sys_admin that the", "library starts for you",
                                                         "", "sends dma-buf fds over", "SCM_RIGHTS, or pixels", "seccomp, caps dropped"])
    g.arrow("M 210 340 H 236 V 241 H 266", "gray")
    g.arrow("M 210 410 H 236 V 477 H 266", "gray")
    # grab
    g.box(590, 300, 200, 150, "blue", "Grab", ["GetFB2, PRIME export", "planes, HDR metadata", "cursor plane"])
    g.arrow("M 530 241 H 560 V 345 H 586", "blue")
    g.arrow("M 530 477 H 560 V 405 H 586", "yellow")
    # to pixels
    g.group(830, 116, 330, 410, "TO LINEAR PIXELS")
    g.box(850, 166, 290, 84, "green", "Linear map", ["a LINEAR plane is read as is"])
    g.box(850, 270, 290, 108, "purple", "GPU (EGL)", ["tiled or compressed,", "several planes, scaled"])
    g.box(850, 398, 290, 108, "orange", "CPU detile", ["when EGL is not there", "or not allowed"])
    g.arrow("M 790 340 H 812 V 208 H 846", "green")
    g.arrow("M 790 360 H 846", "purple")
    g.arrow("M 790 380 H 812 V 452 H 846", "orange")
    # outputs
    g.box(560, 556, 260, 84, "yellow", "Packet", ["dma-buf fds + metadata"])
    g.arrow("M 690 450 V 552", "yellow", "no GPU stack", 702, 508, None)
    g.box(500, 676, 380, 100, "gray", "Your program", ["C: drmtap.h, Rust: libdrmtap", "gets XRGB8888 or the fds"])
    g.arrow("M 690 640 V 672", "yellow")
    g.arrow("M 995 526 V 726 H 884", "gray", "linear XRGB8888", 1009, 620, None)
    g.text(1009, 644, "HDR10 and HLG", MUTED, 15); g.text(1009, 666, "tone-mapped to SDR", MUTED, 15)
    g.text(44, 700, "drm_enumerate.c lists displays,", MUTED, 15)
    g.text(44, 722, "CRTCs, planes, connectors and", MUTED, 15)
    g.text(44, 744, "render nodes before a grab.", MUTED, 15)
    g.save(f"{out}/architecture.svg")


def split(out):
    g = Svg(1200, 700, "Split capture",
            "A privileged process calls drmtap_grab_packet and never loads libEGL or libGLESv2. It sends the "
            "packet of dma-buf fds and metadata to an unprivileged process, which opens a render node and "
            "converts it with EGL to linear XRGB8888.",
            "Split capture: no GPU stack where the privileges are",
            "The process that can read the scanout only exports it. Another one, without privileges, draws the pixels.")
    g.text(44, 172, "Privileged", WHITE, 19, bold=True); g.text(44, 196, "can read the scanout", DIM, 16)
    g.text(44, 312, "Unprivileged", WHITE, 19, bold=True); g.text(44, 336, "your encoder", DIM, 16)
    g.line(44, 238, 1156, 238)
    g.box(270, 134, 300, 84, "yellow", "drmtap_grab_packet()", ["every lit plane, as fds"])
    g.box(640, 134, 260, 84, "gray", "send the packet", ["your socket, SCM_RIGHTS"])
    g.arrow("M 570 176 H 636", "yellow")
    g.box(270, 274, 300, 84, "purple", "drmtap_open_render()", ["EGL on a render node"])
    g.box(640, 274, 260, 84, "purple", "drmtap_convert_packet()", ["detile, compose, tone-map"])
    g.box(960, 274, 196, 84, "green", "XRGB8888", ["linear, 8-bit"], center=True)
    g.arrow("M 770 218 V 270", "gray", "dma-buf fds + metadata", 784, 250, None)
    g.arrow("M 570 316 H 636", "purple")
    g.arrow("M 900 316 H 956", "green")
    g.line(44, 400, 1156, 400, "#334155")
    g.text(44, 440, "CALLS", DIM, 15, bold=True); g.text(470, 440, "LOAD LIBEGL / LIBGLESV2", DIM, 15, bold=True)
    rows = [("yellow", "drmtap_grab_desc(), drmtap_grab_packet()", "never"),
            ("blue", "drmtap_grab()", "only to compose a screen of several planes"),
            ("purple", "drmtap_grab_mapped()", "for a tiled or compressed scanout, several planes, or a plane"),
            (None, "", "that is not the whole screen; not for one LINEAR plane"),
            ("purple", "drmtap_convert_dmabuf(), _packet()", "always"),
            ("gray", "any call with setuid, setgid or file caps", "never: the library refuses to load them")]
    y = 478
    for col, a, b in rows:
        if col:
            g.rect(44, y - 15, 10, 20, COL[col][0], 3)
            g.text(66, y, a, WHITE, 16, mono=a.startswith("drmtap"))
        g.text(470, y, b, DIM, 16)
        y += 32 if col or not a else 32
    g.text(44, 676, "drmtap_grab_desc() and drmtap_convert_dmabuf() split the same way for one plane. DRMTAP_NO_EGL=1 keeps every call from loading EGL.", MUTED, 15)
    g.save(f"{out}/split-capture.svg")


def perf(out):
    g = Svg(1200, 560, "Capture cost",
            "CPU used by the capture loop as a share of one core: Intel Meteor Lake dual 3840x2160 at 60 Hz about 16 "
            "percent plus 0.4 in the helper, Jetson Orin Nano 1920x1080 about 11 plus 0.4, a plain virtio-gpu VM "
            "about 1.2 plus 0.7.",
            "Capture cost, % of one core",
            "The grab and detile loop in your process, and the drmtap-helper process. Ubuntu 24.04, approximate.")
    x0, sc, y = 420, 33.0, 150   # 33 px per percent
    for i in range(0, 21, 5):
        x = x0 + i * sc
        g.line(x, 130, x, 470, "#1e293b" if i else MUTED, None if i == 0 else "4 6")
        g.text(x, 500, str(i), DIM, 16, anchor="middle")
    g.text(x0 + 20 * sc + 20, 500, "%", DIM, 16)
    data = [("Intel Meteor Lake (i915)", "dual 3840x2160 @ 60, EGL CCS detile", 16, 0.4, "~16"),
            ("Jetson Orin Nano", "1920x1080, EGL detile", 11, 0.4, "~11"),
            ("virtio-gpu VM", "desktop, direct linear map", 1.2, 0.7, "~1.2")]
    for name, sub, lib, hel, lab in data:
        g.text(44, y + 36, name, WHITE, 19, bold=True); g.text(44, y + 60, sub, DIM, 16)
        g.text(x0 - 12, y + 26, "library", DIM, 16, anchor="end")
        g.rect(x0, y + 8, lib * sc, 30, COL["blue"][0], 5); g.text(x0 + lib * sc + 12, y + 30, lab, WHITE, 16, bold=True)
        g.text(x0 - 12, y + 70, "helper", DIM, 16, anchor="end")
        g.rect(x0, y + 52, max(hel * sc, 4), 30, COL["yellow"][0], 5); g.text(x0 + hel * sc + 12, y + 74, f"~{hel}", WHITE, 16, bold=True)
        y += 106
    g.text(44, 536, "virtio went from ~14% on the old copy path (V2) to ~1.2% when V3 stopped copying frames over the socket.", MUTED, 15)
    g.save(f"{out}/performance.svg")


if __name__ == "__main__":
    o = sys.argv[1] if len(sys.argv) > 1 else "."
    architecture(o); split(o); perf(o)
