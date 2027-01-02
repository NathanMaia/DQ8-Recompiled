"""Draws the three controllers of the help screens as SVG: the PS2 pad, the Xbox Series pad and the
Switch 2 Pro pad. Each one has a controls screen, with the whole pad and its badges, and the face-button
icons of an action screen and of a flight screen: nine SVG files in all, in the flat, engraved style of
the PS2 help screen.

Units: the Xbox and Switch pads are drawn with x from the centre and y from the seam between the face and
the bumpers, about 600 wide. The PS2 pad and every screen are drawn on a 2056 x 1800 canvas, the size of
the 4x texture of the screen, so each SVG lines up with the HD picture it is pasted over (see
receitas_controles.py, which uses the PNG layers next to this script).

Usage:

    python controles.py <folder>

writes the nine files {ps2,xbox,nintendo}-{controls,action,flight}.svg into <folder>. The SVG files are
source only: they are not in the repository. The PNG layers next to this script are their rasterisation.

How to rasterise one SVG (Windows, Microsoft Edge in headless mode, transparent background):

    "C:/Program Files (x86)/Microsoft/Edge/Application/msedge.exe" --headless=new --disable-gpu
        --no-first-run --user-data-dir=<a new temporary folder> --default-background-color=00000000
        --hide-scrollbars --window-size=2056,1800 --screenshot=<name>.png file:///<folder>/<name>.svg

Run one Edge per SVG, each with its own --user-data-dir, and give the file:/// URL with a %20 for every
space of the path. The --default-background-color=00000000 option keeps the background transparent. Then
delete the profile folders. The PNG layers were made this way and then saved again without loss
(optimize=True), and their pixels were checked against the first rasterisation.
"""

from __future__ import annotations

import argparse
import re
from pathlib import Path
from typing import NamedTuple

# Body, rim, grey parts and the engraved line.
B, K, G, L = '#2a2829', '#151415', '#5c5c5f', '#727276'
CAP = '#6b6b6e'  # the grey of the PS2 shoulder keys and caps
B2 = '#343335'  # the centre bridge of the Xbox pad
C = '#4f4f52'  # the small raised buttons of the Xbox pad
M = '#77777c'  # the engraved line on the light parts of the Switch pad

# Stroke paths of the letters and digits, centred on the origin and about 13 x 18 units.
ST = {
    'A': 'M-7,9 L0,-9 L7,9 M-4.4,3 H4.4',
    'B': 'M-6,-9 V9 H1.5 A4.7,4.7 0 0 0 1.5,-.4 H-6 M1,-.4 A4.3,4.3 0 0 0 1,-9 H-6',
    'X': 'M-6.5,-9 L6.5,9 M6.5,-9 L-6.5,9',
    'L': 'M-4,-9 V9 H5',
    'T': 'M-6.5,-9 H6.5 M0,-9 V9',
    'Z': 'M-6,-9 H6 L-6,9 H6',
    'R': 'M-5.5,9 V-9 H1 A4.6,4.6 0 0 1 1,.4 H-5.5 M1,.4 L6.5,9',
    'Y': 'M-7,-9 L0,0 L7,-9 M0,0 V9',
    'S': 'M5.5,-6 C4,-10 -5.5,-10.5 -5.5,-4.8 C-5.5,.5 5.8,-1 5.8,4.5 C5.8,10.5 -5,10.2 -6,5.5',
    'E': 'M5.5,-9 H-5 V9 H5.5 M-5,0 H4',
    'C': 'M6,-5.5 C3,-11 -6.5,-10 -6.5,0 C-6.5,10 3,11 6,5.5',
    'N': 'M-6,9 V-9 L6,9 V-9',
    'O': 'M0,-9 C-9,-9 -9,9 0,9 C9,9 9,-9 0,-9 Z',
    'G': 'M6,-5.5 C3,-11 -6.5,-10 -6.5,0 C-6.5,10 6,11 6,1 H1',
    '1': 'M-4,-5 L1,-9 V9',
    '2': 'M-5.5,-4.5 C-5,-10.5 5.5,-10.5 5.5,-4.5 C5.5,0 -4,4 -6,9 H6',
}


def gradiente(nome: str, paradas, x2=0, y2=1) -> str:
    """A linear gradient called nome through the stops paradas, given as (offset, colour) pairs. It runs
    down the shape, or across it when x2=1 and y2=0."""
    return (f'<linearGradient id="{nome}" x1="0" y1="0" x2="{x2}" y2="{y2}">'
            + ''.join(f'<stop offset="{o}" stop-color="{c}"/>' for o, c in paradas) + '</linearGradient>')


# The gradients and the shadow filter, each under its id. svg() writes only the ones a picture uses.
DEFS = {
    'cup': gradiente('cup', ((0, '#525255'), (1, '#68686b'))),
    'gr': gradiente('gr', ((0, '#6a6a6d'), (1, '#505053'))),
    'bd': gradiente('bd', ((0, '#302e2f'), (.55, '#2a2829'), (1, '#232122'))),
    'cp': gradiente('cp', ((0, '#69696c'), (1, '#47474a'))),
    'ci': gradiente('ci', ((0, '#4c4c4f'), (1, '#626265'))),
    'lb': gradiente('lb', ((0, '#5e5e61'), (1, '#434346'))),
    'lt': gradiente('lt', ((0, '#717174'), (1, '#4a4a4d'))),
    'za': gradiente('za', ((0, '#d9d9dc'), (1, '#b2b2b6'))),
    'zb': gradiente('zb', ((0, '#cfcfd2'), (1, '#a4a4a8'))),
    'zc': gradiente('zc', ((0, '#bdbdc1'), (1, '#98989d'))),
    'gs': gradiente('gs', ((0, '#444346'), (1, '#2b2a2c'))),
    'hs': gradiente('hs', ((0, '#77777b'), (.45, '#b4b4b8'), (1, '#6d6d71')), 1, 0),
    'sb': gradiente('sb', ((0, '#434346'), (1, '#5f5f62'))),
    'sc': gradiente('sc', ((0, '#6e6e71'), (1, '#3d3d40'))),
    'sk': gradiente('sk', ((0, '#606063'), (1, '#47474a'))),
    'so': ('<filter id="so" x="-20%" y="-20%" width="140%" height="140%"><feDropShadow dx="0" dy="2" '
           'stdDeviation="9" flood-color="#4a3820" flood-opacity=".55"/></filter>'),
}


def svg(corpo: str) -> str:
    """The SVG document of one picture: the drawing corpo on the 2056 x 1800 canvas, preceded by the
    gradients and the filter that it uses, each written once."""
    defs = ''.join(DEFS[i] for i in dict.fromkeys(re.findall(r'url\(#(\w+)\)', corpo)))
    return (f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 2056 1800" width="2056" height="1800">'
            f'<defs>{defs}</defs>{corpo}</svg>')


def mir(s: str) -> str:
    """The shape s and its mirror image across the vertical axis."""
    return f'<g>{s}</g><g transform="scale(-1,1)">{s}</g>'


def ln(d, w=2, c=L, o=1) -> str:
    """An open engraved line: path d, stroke width w, colour c and opacity o."""
    return (f'<path d="{d}" fill="none" stroke="{c}" stroke-width="{w}" stroke-linecap="round" '
            f'stroke-linejoin="round" opacity="{o}"/>')


def sh(d, f, s=K, w=4) -> str:
    """A filled shape: path d with fill f and an outline s of width w."""
    return f'<path d="{d}" fill="{f}" stroke="{s}" stroke-width="{w}" stroke-linejoin="round"/>'


def ci(x, y, r, f, s='none', w=0) -> str:
    """A circle of radius r at (x, y) with fill f and an outline s of width w."""
    return f'<circle cx="{x}" cy="{y}" r="{r}" fill="{f}" stroke="{s}" stroke-width="{w}"/>'


def letra(x, y, t, c, w, z=1) -> str:
    """The letter or digit t (a key of ST) centred at (x, y), scale z, stroke colour c and width w."""
    return (f'<path transform="translate({x},{y}) scale({z})" d="{ST[t]}" fill="none" stroke="{c}" '
            f'stroke-width="{w}" stroke-linecap="round" stroke-linejoin="round"/>')


def palavra(x, y, t, z, w, passo, cor='#eeeef2') -> str:
    """The word t, its letters centred at (x, y) and spaced passo apart, scale z, stroke width w."""
    return ''.join(letra(x + (i - (len(t) - 1) / 2) * passo, y, k, cor, w, z) for i, k in enumerate(t))


def simb(k, cor, w=5) -> str:
    """The PS2 symbol k (t, o, x or q: triangle, circle, cross or square) in colour cor, stroke width w."""
    d = {'t': 'M0,-15 L15,11 H-15 Z', 'o': 'M0,-14.5 A14.5,14.5 0 1 1 -.01,-14.5 Z',
         'x': 'M-12,-12 L12,12 M12,-12 L-12,12', 'q': 'M-12.5,-12.5 H12.5 V12.5 H-12.5 Z'}[k]
    return f'<path d="{d}" fill="none" stroke="{cor}" stroke-width="{w}" stroke-linecap="round" stroke-linejoin="round"/>'


def chave(x, y, r, d) -> str:
    """A round switch button of radius r at (x, y), with its shadow and the engraved mark d."""
    return (f'<ellipse cx="{x}" cy="{y+2.5}" rx="{r}" ry="{r*.92}" fill="{K}"/>'
            f'<ellipse cx="{x}" cy="{y}" rx="{r}" ry="{r*.92}" fill="#4a4a4d" stroke="{K}" stroke-width="2"/>'
            + ln(d, 2.3, '#dcdce0'))


def analogico_xbox(x, y) -> str:
    """An Xbox stick: the recessed well with its grip ring, the neck and the cap that leans towards the viewer."""
    s = f'<ellipse cx="{x}" cy="{y}" rx="46" ry="43" fill="{K}" stroke="{L}" stroke-width="1.7"/>'
    s += f'<ellipse cx="{x}" cy="{y}" rx="41" ry="38" fill="#1f1e1f" stroke="#454548" stroke-width="1.2"/>'
    s += sh(f'M{x-14},{y+4} V{y-17} Q{x-13},{y-28} {x},{y-28} Q{x+13},{y-28} {x+14},{y-17} V{y+4} Z', '#39393c', '#101011', 2)
    s += ln(f'M{x-9},{y-18} Q{x},{y-25} {x+9},{y-18}', 1.3, L, .8)
    s += f'<ellipse cx="{x}" cy="{y+12}" rx="37" ry="34.5" fill="#101011"/>'
    s += f'<ellipse cx="{x}" cy="{y+9}" rx="36" ry="33.5" fill="url(#cp)" stroke="#111112" stroke-width="2"/>'
    s += f'<ellipse cx="{x}" cy="{y+9.5}" rx="31" ry="28.8" fill="none" stroke="#2c2c2e" stroke-width="7" stroke-dasharray="1.5 2.1"/>'
    s += f'<ellipse cx="{x}" cy="{y+11}" rx="25" ry="23" fill="url(#ci)" stroke="#3a3a3d" stroke-width="1.6"/>'
    return s + ln(f'M{x-25},{y-11} Q{x},{y-31} {x+25},{y-11}', 1.6, '#98989d', .8)


def analogico_switch(x, y) -> str:
    """A Switch stick: the wide dished well, the light neck and the dark cap."""
    s = f'<ellipse cx="{x}" cy="{y}" rx="50" ry="46" fill="#1c1b1c" stroke="{L}" stroke-width="1.7"/>'
    s += f'<ellipse cx="{x}" cy="{y+1}" rx="42" ry="38.5" fill="#0f0f10" stroke="#454548" stroke-width="1.2"/>'
    s += sh(f'M{x-29},{y+14} C{x-32},{y-10} {x-24},{y-31} {x},{y-31} C{x+24},{y-31} {x+32},{y-10} {x+29},{y+14} Z', 'url(#hs)', '#101011', 2.5)
    s += f'<ellipse cx="{x}" cy="{y+21}" rx="35" ry="28.5" fill="#0d0d0e"/><ellipse cx="{x}" cy="{y+17}" rx="34.5" ry="28" fill="url(#cp)" stroke="#111112" stroke-width="2"/>'
    s += f'<ellipse cx="{x}" cy="{y+18}" rx="26" ry="20.5" fill="url(#ci)" stroke="#39393c" stroke-width="1.6"/>'
    return s + ln(f'M{x-23},{y-1} Q{x},{y-15} {x+23},{y-1}', 1.5, '#98989d', .8)


def selo_stick(x, y, z=1) -> str:
    """The badge of a stick, centred at (x, y) and scaled by z: its dark base, the cap on it and the highlight."""
    return (f'<g transform="translate({x},{y}) scale({z})">'
            + sh('M-53,24 C-50,4 -28,-3 0,-3 C28,-3 50,3 53,20 C55,38 30,49 2,50 C-28,51 -53,42 -53,24 Z', 'url(#sb)', '#0d0d0e', 5)
            + sh('M-34,12 C-25,2 -24,-8 -30,-16 H32 C25,-8 25,2 34,10 C18,19 -18,20 -34,12 Z', '#3b3b3e', '#151516', 3)
            + '<g transform="rotate(-4)">'
            + sh('M-50,-22 C-50,-40 -28,-49 1,-49 C30,-49 50,-40 50,-23 C50,-5 28,4 0,4 C-28,4 -50,-4 -50,-22 Z', 'url(#sc)', '#0d0d0e', 5)
            + '<ellipse cx="0" cy="-28" rx="39" ry="14.5" fill="#68686b"/>'
            + ln('M-36,-32 C-28,-44 26,-45 36,-33', 2.2, '#98989d', .8) + '</g></g>')


def selo_dpad(x, y, z=1) -> str:
    """The badge of a D-pad, centred at (x, y) and scaled by z: the four arms of a cross."""
    k = sh('M-13,-48 H13 Q17,-48 17,-44 V-23 L3,-9 Q0,-6.5 -3,-9 L-17,-23 V-44 Q-17,-48 -13,-48 Z', 'url(#sk)', '#0d0d0e', 5)
    return (f'<g transform="translate({x},{y}) scale({z})">'
            + ''.join(f'<g transform="rotate({a})">{k}</g>' for a in (0, 90, 180, 270)) + '</g>')


# The arc engraved over a face button, as (height, radius): the PS2 buttons, then the Xbox and Switch ones.
ARCO_PS2 = (22, 32)
ARCO_LETRAS = (21, 31)


def botao(x, y, z, arco, glifo) -> str:
    """A face button centred at (x, y) and scaled by z: the dish, the arc (arco is its height and radius)
    and the glyph glifo. The parts are drawn about the origin of the button, then moved into place."""
    altura, raio = arco
    return (f'<g transform="translate({x},{y}) scale({z:.4f})">' + ci(0, 0, 38, '#2e2e33', '#0a0a0c', 7)
            + ln(f'M-23,{-altura} A{raio},{raio} 0 0 1 23,{-altura}', 2.5, '#5c5c62') + glifo + '</g>')


# The PS2 face buttons, in the order top, right, bottom and left: the symbol and its colour.
PS2_SIMBOLOS = (('t', '#2fb43c'), ('o', '#e0322c'), ('x', '#3f9be0'), ('q', '#e23cc0'))


def glifos_ps2() -> list[str]:
    """The four PS2 symbols of the face buttons, in the order top, right, bottom and left."""
    return [f'<g transform="translate(0,{2 if k == "t" else 0}) scale(1.3)">{simb(k, cor, 4.6)}</g>'
            for k, cor in PS2_SIMBOLOS]


def glifos_letras(letras, cores) -> list[str]:
    """The four letters of the Xbox or Switch face buttons, in the order top, right, bottom and left."""
    return [letra(0, 1, t, c, 3.9, 2.15) for t, c in zip(letras, cores)]


class Pad(NamedTuple):
    """Where the parts of a pad sit, in the pad's own units (see xbox() and switch())."""
    st_l: tuple  # centre of the left stick
    st_r: tuple  # centre of the right stick
    dp: tuple  # centre of the D-pad
    fb: tuple  # centre of the top face button
    off: tuple  # distance from the top face button to the other three
    ombro_alto: tuple  # end of the upper shoulder lines, which lead to the badges
    ombro_baixo: tuple  # end of the lower shoulder lines


XBOX_PAD = Pad(st_l=(-160, 92), st_r=(82, 181), dp=(-80, 183), fb=(161, 90), off=(42, 38),
               ombro_alto=(170, -68), ombro_baixo=(203, -30))
SWITCH_PAD = Pad(st_l=(-163, 100), st_r=(74, 180), dp=(-88, 182), fb=(156, 104), off=(48, 40),
                 ombro_alto=(190, -72), ombro_baixo=(208, -22))
XBOX_CORES = ('#f4cc4c', '#e85c50', '#6ecc68', '#5494f4')
SWITCH_CORES = ('#f0f0f4',) * 4

# The circles of the badges of the controls screens: centre and radius.
PAINEIS = ((820, 392, 66), (1236, 392, 66), (696, 543, 66), (1363, 543, 66), (1408, 695, 66),
           (1424, 847, 66), (1416, 1000, 66), (1363, 1150, 66), (624, 848, 66), (792, 1316, 80), (1266, 1316, 80))
ESCALA_TELA = (.98, 1.145)  # the pad's scale, squeezed for the 4:3 screen as the PS2 art is
ORIGEM_TELA = (1028, 704)  # where the pad's origin lands on the screen

# Face buttons of the action and flight screens: (centre x, centre y, radius, place), where the place is
# 0 for the top, 1 for the right, 2 for the bottom and 3 for the left face button.
ACAO = ((512, 601, 79, 2), (408, 964, 43, 2), (707, 1228, 43, 2))
VOO = ((1412, 295, 43, 0), (1523, 407, 43, 1), (1411, 519, 43, 2), (1300, 408, 43, 3))


def ps2() -> str:
    """The PS2 controls screen: the pad with its cable, shoulders, sticks, D-pad and buttons, the printed
    marks, and the badges with their cables. Drawn on the canvas."""
    def espelho(s):
        """s and its mirror image across the vertical line x = 1029, the centre of the PS2 pad."""
        return f'<g>{s}</g><g transform="translate(2058,0) scale(-1,1)">{s}</g>'

    corpo = ('M1030,675 H938 C934,664 926,658 919,654 C917,612 904,591 872,591 H846 C822,591 818,622 806,645 C795,668 776,692 770,718 '
             'C760,760 752,790 750,822 C747,872 734,950 732,990 C732,1032 757,1060 796,1060 C830,1060 844,1042 856,1023 L895,955 L930,939 H1030 Z')
    casa = '<ellipse cx="949" cy="944" rx="57" ry="67"/>'
    forma = espelho(f'<path d="{corpo}"/>{casa}')
    cabo = 'M1018,584 Q1018,578 1024,578 H1034 Q1040,578 1040,584 V702 Q1040,714 1029,714 Q1018,714 1018,702 Z'
    o = f'<g filter="url(#so)"><g fill="{K}" stroke="{K}" stroke-width="5" stroke-linejoin="round">{forma}</g>{sh(cabo, CAP, K, 5)}</g>'
    o += f'<g fill="{B}">{forma}</g>'
    # cable and its collar
    o += ln('M1009,690 C1005,712 1016,722 1029,722 C1042,722 1053,712 1049,690', 2) + sh(cabo, 'url(#gr)', K, 4) + ln('M1023,586 V700', 1.6, '#98989d', .6)
    o += ln('M922,702 H1006 M1052,702 H1136', 1.5, L, .5) + ln('M908,740 H1150', 2)
    # the two shoulder keys, with their lines and the collar lines behind them
    l = sh('M825,603 C828,597 836,595 860,595 C888,595 898,598 901,607 C902,615 901,624 898,634 C874,624 850,624 823,630 Z', 'url(#gr)', K, 3)
    l += ln('M832,601 C850,597.5 876,597.5 893,603', 1.5, '#98989d', .8)
    l += sh('M819,652 C824,642 838,638 858,638 C880,638 892,642 895,651 C896,660 894,668 891,676 C868,667 842,667 816,671 Z', 'url(#gr)', K, 3)
    l += ln('M827,646 C844,641.5 872,641.5 888,648', 1.5, '#98989d', .8)
    l += ln('M793,735 C796,705 802,690 818,684 C838,675 870,675 884,686 C896,697 896,715 906,738', 1.8)
    l += ln('M801,700 L772,732 M900,661 C908,680 912,712 921,738 M919,655 C917,680 911,694 910,706 M938,679 L917,700', 1.6, L, .8)
    l += ln('M945,815 C940,765 905,718 850,718 C795,718 757,770 757,822 C757,864 772,898 791,914 M945,842 C943,856 940,868 936,880 '
            'C955,877 978,884 991,901 C1000,913 1005,927 1006,938 M811,927 C834,941 868,941 894,927 C893,938 891,946 888,953 L842,1027', 1.8)
    o += espelho(l)

    def cruz(x):
        """The outline of one of the two plates around the face."""
        return ln(f'M{x-28},742 Q{x-28},738 {x-24},738 H{x+24} Q{x+28},738 {x+28},742 V796 H{x+76} V859 H{x+28} V914 Q{x+28},918 {x+24},918 H{x-24} Q{x-28},918 {x-28},914 V859 H{x-77} V796 H{x-28} Z', 1.8, L, .8)

    o += cruz(850) + cruz(1208)
    # D-pad
    tecla = 'M-13,-55 H13 Q16,-55 16,-51 V-34 C14,-27 6,-19 0,-16 C-6,-19 -14,-27 -16,-34 V-51 Q-16,-55 -13,-55 Z'
    lado = 'M-46,-17 H-27 C-20,-14 -15,-6 -12,0 C-15,6 -20,14 -27,17 H-46 Q-49,17 -49,13 V-13 Q-49,-17 -46,-17 Z'
    o += ('<g transform="translate(851,828)">' + sh(tecla, 'url(#gr)', K, 3) + f'<g transform="scale(1,-1)">{sh(tecla, G, K, 3)}</g>'
          + sh(lado, 'url(#gr)', K, 3) + f'<g transform="scale(-1,1)">{sh(lado, "url(#gr)", K, 3)}</g>')
    o += ln('M-10,-69 L0,-79 L10,-69 Z M-10,69 L0,79 L10,69 Z M-58,-10 L-69,0 L-58,10 Z M58,-10 L69,0 L58,10 Z', 1.8, '#8b8b8f') + '</g>'
    # sticks
    for x in (949, 1109):
        o += (f'<g transform="translate({x},944) scale(.87,1)">' + ci(0, 1, 51, '#1a191a') + ci(0, 0, 48, '#4c4c4f')
              + ci(0, 0, 41, 'url(#cup)', '#3a3a3c', 1.6) + ln('M-26,-34 A43,43 0 0 1 26,-34', 1.8, '#98989d', .8) + '</g>')
    # the small face buttons of the pad body
    for x, y, k, cor in ((1208, 768, 't', '#35b8e8'), (1259, 828, 'o', '#f0608c'), (1208, 888, 'x', '#86a8f0'), (1157, 828, 'q', '#ee86c4')):
        o += (f'<g transform="translate({x},{y}) scale(.87,1)">' + ci(0, 0, 24.5, K, L, 1.5) + ci(0, 0, 21, '#505053')
              + f'<g transform="scale(.82)">{simb(k, cor, 4.6)}</g></g>')
    # printed marks
    o += palavra(974, 850, 'SELECT', .46, 2.1, 8.1) + palavra(1086, 850, 'START', .46, 2.1, 8.3) + palavra(1029, 870, 'ANALOG', .46, 2.1, 8.6)
    o += (f'<rect x="963" y="822" width="22" height="12" rx="1.5" fill="{CAP}" stroke="{K}" stroke-width="2"/>'
          + sh('M1074,821 L1098,829 L1074,836 Z', CAP, K, 2))
    o += (f'<rect x="1017" y="885" width="23" height="14" rx="2" fill="{CAP}" stroke="{K}" stroke-width="2"/>'
          f'<rect x="1017" y="908" width="23" height="12" rx="2" fill="#e8251c" stroke="{K}" stroke-width="2"/>')
    for x, t in ((864, '2'), (1194, '2')): o += palavra(x, 609, t, .5, 2.3, 8)
    for x, t in ((857, '1'), (1201, '1')): o += palavra(x, 653, t, .5, 2.3, 8)
    o += palavra(850, 694, 'L', .58, 2.4, 8) + palavra(1208, 694, 'R', .58, 2.4, 8)
    # leader lines from the badges to the pad
    cam = ['M820,392 L850,611', 'M696,543 L836,651', 'M1236,392 L1208,611', 'M1363,543 L1223,651', 'M624,848 L851,828', 'M792,1316 L950,945', 'M1266,1316 L1108,945',
           'M1408,695 L1229,761', 'M1424,847 L1281,831', 'M1416,1000 L1227,899', 'M1363,1150 L1196,974 L1160,853']
    o += f'<path d="{" ".join(cam)}" fill="none" stroke="#b2987e" stroke-width="8" stroke-linejoin="round"/>'
    for x, y, r in PAINEIS: o += ci(x, y, r, '#bca088')
    for (x, y), t in zip(((820, 392), (696, 543), (1363, 543), (1236, 392)), ('L2', 'L1', 'R1', 'R2')):
        o += (f'<rect x="{x-44}" y="{y-34}" width="88" height="68" rx="9" fill="#2e2e33" stroke="#0a0a0c" stroke-width="7"/>'
              + ln(f'M{x-34},{y-25} H{x+34}', 2.5, '#5c5c62') + palavra(x, y + 2, t, 2.05, 3.6, 35, '#f2f2f6'))
    # the face buttons of the badges
    for (x, y), glifo in zip(((1408, 695), (1424, 847), (1416, 1000), (1363, 1150)), glifos_ps2()):
        o += botao(x, y, 1, ARCO_PS2, glifo)
    return svg(o + selo_dpad(624, 848) + selo_stick(792, 1316) + selo_stick(1262, 1316))


def xbox() -> str:
    """The Xbox Series pad seen from above its front, drawn from scratch: a wide, low face whose sides open
    downwards, thin bumpers, small triggers and the rear shell behind them. Its parts are at XBOX_PAD."""
    p = XBOX_PAD
    # rear shell, seen behind the bridge
    o = sh('M-172,-20 L-160,-56 C-146,-68 -112,-70 -98,-62 C-91,-57 -89,-53 -82,-53 H82 C89,-53 91,-57 98,-62 C112,-70 146,-68 160,-56 L172,-20 Z', '#1b1a1b', K, 5)
    o += ln('M-152,-56 C-138,-63 -113,-64 -101,-57 C-94,-52 -91,-47 -83,-47 H83 C91,-47 94,-52 101,-57 C113,-64 138,-63 152,-56', 1.5, L, .55)
    # triggers
    gat = 'M143,-30 C143,-56 147,-79 155,-90 Q162,-97 176,-96 Q189,-95 195,-86 C207,-67 219,-44 228,-14 Z'
    frente = 'M147,-32 C147,-57 150,-78 157,-87 Q163,-92.5 175,-92 Q181,-91.5 184,-85 C190,-69 193,-52 194,-30 Z'
    o += mir(sh(gat, '#39393c', K, 5) + f'<path d="{frente}" fill="url(#lt)"/>'
             + ln('M184,-85 C190,-69 193,-52 194,-38', 1.5, '#8b8b90', .75) + ln('M158,-86 Q164,-91 175,-90.5 Q187,-90 192,-83', 1.6, '#a8a8ad', .85)
             + ln(' '.join(f'M{x},{-80+abs(x-170)*.3:.1f} L{x+(x-166)*.12:.1f},-46' for x in range(157, 186, 5)), 1.5, '#39393c', .9))
    # bumpers and the bridge: one thin band that bends over the corners
    o += sh('M-90,4 V-30 H90 V4 Z', B2) + ln('M-86,-24 H86', 1.3, L, .6)
    o += f'<rect x="-54" y="-21" width="19" height="9" rx="4.5" fill="{K}" stroke="{L}" stroke-width="1.3"/>' + ''.join(ci(x, -16.5, 1.3, L) for x in (-29, -24, -19))
    o += mir(sh('M88,6 V-30 C100,-30 106,-35 113,-42 C119,-48 126,-50 137,-50 C166,-50 194,-45 210,-38 C222,-26 231,-10 236,12 C204,3 150,2 88,6 Z', 'url(#lb)', K, 4)
             + '<path d="M90,4 V-13 C104,-13 112,-18 120,-24 C127,-29 134,-30 143,-30 C174,-30 202,-25 221,-16 C227,-8 231,0 233,9 C202,2 150,1 90,4 Z" fill="#363639"/>'
             + ln('M90,-13 C104,-13 112,-18 120,-24 C127,-29 134,-30 143,-30 C174,-30 202,-25 221,-16', 1.6, '#85858a', .8)
             + ln('M94,-25 C104,-26 110,-31 116,-37 C122,-43 128,-45 138,-45 C166,-45 190,-41 206,-34', 1.7, '#a8a8ad', .8))
    # underside of the grips, then the face over them
    half = ('C90,-9 184,-6 230,5 C239,9 243,17 247,27 L282,126 C293,157 300,188 300,217 C300,256 280,291 247,294 '
            'C214,296 200,266 168,254 C150,249 130,249 112,249 H0')
    m = ('H-112 C-130,249 -150,249 -168,254 C-200,266 -214,296 -247,294 C-280,291 -300,256 -300,217 '
         'C-300,188 -293,157 -282,126 L-247,27 C-243,17 -239,9 -230,5 C-184,-6 -90,-9 0,-9 Z')
    o += f'<g transform="translate(0,11)">{sh("M0,-9 " + half + " " + m, K, K, 4)}</g>'
    o += sh('M0,-9 ' + half + ' ' + m, 'url(#bd)', K, 4)
    o += mir(ln('M0,-3 C90,-3 180,0 226,11 C233,15 237,22 241,31 L276,129 C286,159 293,189 293,216 C293,250 276,283 246,287', 1.7, L, .85)
             + ln('M0,243 H112 C130,243 152,243 170,248 C196,257 212,278 232,285', 1.5, L, .5))
    # guide, view, menu and share
    o += ci(0, 33, 25, K, L, 1.6) + ci(0, 33, 21, '#d4d4d8') + ci(0, 33, 15.5, 'none', '#a4a4a9', 1.8)
    for x in (-46, 46): o += ci(x, 93, 15.5, K, L, 1.5) + ci(x, 94, 12.5, C)
    o += ln('M-53,86.5 H-45 V94 H-53 Z M-47,97.5 V101 H-39 V91.5 H-42', 1.7, '#dcdce0') + ln('M40,88.5 H52 M40,94 H52 M40,99.5 H52', 1.9, '#dcdce0')
    o += f'<rect x="-19" y="115" width="38" height="21" rx="10.5" fill="{K}" stroke="{L}" stroke-width="1.5"/><rect x="-16" y="118" width="32" height="16" rx="8" fill="{C}"/>'
    o += ln('M-6,126 V130 H6 V126 M0,127 V121 M-2.7,123.4 L0,120.8 L2.7,123.4', 1.6, '#dcdce0')
    # D-pad: the dish and the raised cross
    x, y = p.dp
    o += f'<ellipse cx="{x}" cy="{y}" rx="50" ry="45" fill="{K}" stroke="{L}" stroke-width="1.7"/><g transform="translate({x},{y}) scale(.93,.84)">' + ci(0, 0, 49, '#353538')
    o += ''.join(f'<path transform="rotate({a})" d="M15,15 L15,46 A48.5,48.5 0 0 0 46,15 Z" fill="{f}"/>' for a, f in ((0, '#48484b'), (90, '#3f3f42'), (180, '#2d2d30'), (270, '#333336')))
    cruz = 'M-15,-47 Q0,-51 15,-47 L14,-14 L47,-15 Q51,0 47,15 L14,14 L15,47 Q0,51 -15,47 L-14,14 L-47,15 Q-51,0 -47,-15 L-14,-14 Z'
    o += f'<g transform="translate(0,4)">{sh(cruz, "#1a1a1b", "#151516", 2.5)}</g>' + sh(cruz, '#656568', '#1a1a1b', 2.4)
    o += ln('M-14,-14 H14 V14 H-14 Z', 1.4, '#48484b') + ln('M-11,-43 Q0,-46.5 11,-43', 1.6, '#a0a0a5', .9) + '</g>'
    o += analogico_xbox(*p.st_l) + analogico_xbox(*p.st_r)
    # the four face buttons of the body, under their letters
    fb, off = p.fb, p.off
    for dx, dy, t, k in ((0, -off[1], 'Y', '#f4cc4c'), (off[0], 0, 'B', '#e85c50'), (0, off[1], 'A', '#6ecc68'), (-off[0], 0, 'X', '#5494f4')):
        a, b = fb[0] + dx, fb[1] + dy
        o += f'<ellipse cx="{a}" cy="{b}" rx="22" ry="20.5" fill="{K}" stroke="{L}" stroke-width="1.6"/><ellipse cx="{a}" cy="{b+1}" rx="18.5" ry="17" fill="#333336"/>'
        o += ln(f'M{a-11},{b-10.5} Q{a},{b-17.5} {a+11},{b-10.5}', 1.3, '#85858a', .8) + f'<g transform="translate({a},{b+1}) scale(1,.94)">{letra(0, 0, t, k, 4.6, 1.02)}</g>'
    return o


def switch() -> str:
    """The Switch 2 Pro pad, from the same angle and in the same units as the Xbox pad: a light grey top
    side with ZL, L, ZR and R, and a dark rounded face with the C button. Its parts are at SWITCH_PAD."""
    p = SWITCH_PAD
    # top side: the light shell with the port, the sync button and the player lights
    o = sh('M-226,8 C-214,-30 -160,-76 -112,-79 Q0,-86 112,-79 C160,-76 214,-30 226,8 Z', 'url(#zc)', K, 5)
    o += ln('M-110,-72 Q0,-79 110,-72', 1.8, '#dedee1', .9)
    o += f'<rect x="-20" y="-60" width="40" height="13" rx="6.5" fill="#151516" stroke="{M}" stroke-width="1.5"/><rect x="-12" y="-55" width="24" height="3.4" rx="1.7" fill="#4f4f52"/>'
    o += f'<ellipse cx="-47" cy="-52" rx="8.5" ry="7.5" fill="#cfcfd2" stroke="{M}" stroke-width="1.8"/>' + ci(47, -52, 2.4, M)
    for x in (-27, -9, 9, 27): o += f'<rect x="{x-3.6}" y="-32" width="7.2" height="6" rx="1" fill="#5a5a5e"/>'
    # ZL and ZR, then L and R in front of them
    zl = 'M227,-8 C225,-40 218,-72 205,-86 Q198,-93 184,-91 L133,-78 Q117,-72 119,-61 Q121,-52 134,-44 L150,-30 Z'
    l = 'M88,10 L104,-20 Q112,-42 130,-45 L192,-45 Q206,-44 215,-34 C225,-23 232,-8 235,16 C200,5 150,3 88,10 Z'
    o += mir(sh(zl, 'url(#za)', K, 4.5) + ln('M128,-69 Q132,-73 140,-75 L185,-86 Q195,-88 201,-81 C209,-70 214,-54 217,-38', 1.8, '#f4f4f6', .9)
             + sh(l, 'url(#zb)', K, 4.5) + ln('M108,-17 Q116,-37 132,-39.5 L191,-39.5 Q203,-38 211,-29 C219,-20 225,-9 229,4', 1.8, '#f0f0f2', .9))
    for s, t in ((-1, 'L'), (1, 'R')):
        o += letra(s * 166 - 5, -63, 'Z', M, 1.7, .55) + letra(s * 166 + 5, -63, t, M, 1.7, .55) + letra(s * 166, -22, t, M, 1.7, .58)
    # the body: its thickness, the matte grips and the smooth face
    half = ('C90,1 180,4 234,15 C246,32 256,52 264,76 L288,148 C296,176 300,200 300,224 C300,264 278,295 244,296 '
            'C212,296 190,270 160,259 C146,254 130,253 112,253 H0')
    m = ('H-112 C-130,253 -146,254 -160,259 C-190,270 -212,296 -244,296 C-278,295 -300,264 -300,224 '
         'C-300,200 -296,176 -288,148 L-264,76 C-256,52 -246,32 -234,15 C-180,4 -90,1 0,1 Z')
    o += f'<g transform="translate(0,10)">{sh("M0,1 " + half + " " + m, K, K, 4)}</g>'
    o += sh('M0,1 ' + half + ' ' + m, 'url(#gs)', K, 4)
    o += mir(ln('M240,27 C249,42 256,60 262,80 L282,150 C290,177 293,201 293,223 C293,257 274,288 245,289 C226,289 212,280 198,271', 1.6, L, .75))
    o += sh('M0,1 C90,1 176,4 226,13 C242,50 248,92 240,134 C231,182 206,226 166,253 H-166 C-206,226 -231,182 -240,134 C-248,92 -242,50 -226,13 C-176,4 -90,1 0,1 Z', 'url(#bd)', '#121112', 2.4)
    o += mir(ln('M0,7 C88,7 172,9 220,18 C235,52 241,93 233,133 C224,178 201,220 163,246 H0', 1.6, L, .75))
    o += chave(-73, 62, 14, 'M-79.5,62 H-66.5') + chave(73, 62, 14, 'M66.5,62 H79.5 M73,56 V68')
    o += f'<rect x="-50" y="95" width="25" height="22" rx="4" fill="{K}"/><rect x="-49" y="94" width="23" height="19" rx="3.5" fill="#4a4a4d" stroke="{K}" stroke-width="2"/><rect x="-43.5" y="98.5" width="12" height="10" rx="2" fill="none" stroke="#dcdce0" stroke-width="1.6"/>'
    o += chave(37, 104, 15, 'M30,104 L37,98 L44,104 M32.5,103 V109.5 H41.5 V103')
    o += f'<rect x="-13" y="217" width="26" height="21" rx="4" fill="{K}"/><rect x="-12" y="216" width="24" height="18.5" rx="3.5" fill="#4a4a4d" stroke="{K}" stroke-width="2"/>' + letra(0, 225, 'C', '#dcdce0', 2, .62)
    # D-pad: a plain cross in a round recess
    x, y = p.dp
    cruz = 'M-15,-46 Q-15,-49 -12,-49 H12 Q15,-49 15,-46 V-15 H46 Q49,-15 49,-12 V12 Q49,15 46,15 H15 V46 Q15,49 12,49 H-12 Q-15,49 -15,46 V15 H-46 Q-49,15 -49,12 V-12 Q-49,-15 -46,-15 H-15 Z'
    o += (f'<g transform="translate({x},{y}) scale(.95,.84)">{sh(cruz, K, L, 9)}{sh(cruz, K, K, 6)}'
          f'<g transform="translate(0,6)">{sh(cruz, "#161617", "#101011", 2)}</g>' + sh(cruz, '#58585b', '#151516', 2.5))
    o += (''.join(f'<path transform="rotate({a})" d="M-4.8,-32 L0,-39.5 L4.8,-32 Z" fill="#c4c4c8"/>' for a in (0, 90, 180, 270))
          + ln('M-11,-45.5 H11 M-45,-11.5 H-18 M18,-11.5 H45', 1.5, '#98989d', .8) + '</g>')
    o += analogico_switch(*p.st_l) + analogico_switch(*p.st_r)
    # the four face buttons of the body
    fb, off = p.fb, p.off
    for dx, dy, t in ((0, -off[1], 'X'), (off[0], 0, 'A'), (0, off[1], 'B'), (-off[0], 0, 'Y')):
        a, b = fb[0] + dx, fb[1] + dy
        o += f'<ellipse cx="{a}" cy="{b+2}" rx="25" ry="23.5" fill="{K}" stroke="{L}" stroke-width="1.5"/><ellipse cx="{a}" cy="{b+4}" rx="21.5" ry="19.5" fill="#29292b"/><ellipse cx="{a}" cy="{b}" rx="21.5" ry="19.5" fill="#535356"/>'
        o += ln(f'M{a-13},{b-12} Q{a},{b-20.5} {a+13},{b-12}', 1.4, '#a0a0a5', .75) + f'<g transform="translate({a},{b}) scale(1,.94)">{letra(0, 0, t, "#f0f0f4", 3.3, .96)}</g>'
    return o


def tela(corpo, pad, glifos, ombros, escala, origem, selos) -> str:
    """The controls screen of a pad: the pad body corpo on the panel, the badges with their cables, the four
    shoulder labels ombros (left top, left bottom, right bottom, right top), the four face buttons with
    glifos (top, right, bottom, left) and the stick and D-pad badges selos, drawn last. The pad is scaled by
    escala and its origin placed at origem; pad gives the points where the cables reach it."""
    sx, sy = escala
    ox, oy = origem

    def P(x, y):
        return ox + sx * x, oy + sy * y

    dx, dy = pad.off
    fbx, fby = pad.fb
    # the right stick's cable ends on its cap, 9 units below its centre
    st_r = (pad.st_r[0], pad.st_r[1] + 9)
    alto, baixo = pad.ombro_alto, pad.ombro_baixo
    # the badges: centres on the screen, and the pad points they hang from
    l = [((820, 392), P(-alto[0], alto[1])), ((696, 543), P(-baixo[0], baixo[1])),
         ((1236, 392), P(alto[0], alto[1])), ((1363, 543), P(baixo[0], baixo[1])),
         ((624, 848), P(*pad.st_l)), ((792, 1316), P(*pad.dp)), ((1266, 1316), P(*st_r)),
         ((1408, 695), P(fbx + 17, fby - dy - 6)), ((1424, 847), P(fbx + dx + 20, fby + 4)),
         ((1416, 1000), P(fbx + 14, fby + dy + 14))]
    o = f'<g filter="url(#so)"><g transform="translate({ox},{oy}) scale({sx},{sy})">{corpo}</g></g>'
    cam = [f'M{a[0]},{a[1]} L{b[0]:.1f},{b[1]:.1f}' for a, b in l]
    q = P(fbx - dx + 8, fby + 20)
    cam.append(f'M1363,1150 L{q[0]+48:.1f},{q[1]+190:.1f} L{q[0]:.1f},{q[1]:.1f}')
    o += f'<path d="{" ".join(cam)}" fill="none" stroke="#b2987e" stroke-width="9" stroke-linejoin="round"/>'
    for x, y, r in PAINEIS: o += ci(x, y, r, '#bca088')
    # shoulder labels, in their dark tabs
    for (x, y), t in zip(((820, 392), (696, 543), (1363, 543), (1236, 392)), ombros):
        o += (f'<rect x="{x-46}" y="{y-35}" width="92" height="70" rx="13" fill="#2e2e33" stroke="#0a0a0c" '
              f'stroke-width="7"/><path d="M{x-35},{y-25} H{x+35}" stroke="#5c5c62" stroke-width="2.5" '
              'stroke-linecap="round"/>' + palavra(x, y + 2, t, 2.05, 3.6, 37, '#f2f2f6'))
    # face buttons
    for (x, y), glifo in zip(((1408, 695), (1424, 847), (1416, 1000), (1363, 1150)), glifos):
        o += botao(x, y, 1, ARCO_LETRAS, glifo)
    return svg(o + selos)


def botoes(pontos, glifos, arco) -> str:
    """An action or flight screen of face-button icons: each point (x, y, r, i) is a button of radius r
    showing glifos[i], with the arc arco."""
    return svg(''.join(botao(x, y, r / 41.5, arco, glifos[i]) for x, y, r, i in pontos))


def escrever(pasta: Path) -> list[Path]:
    """Writes the nine SVG files into pasta and returns their paths."""
    pasta.mkdir(parents=True, exist_ok=True)
    selos = selo_stick(624, 848, .9) + selo_dpad(792, 1316, 1.12) + selo_stick(1262, 1316)
    feitos = []
    desenhos = {
        'ps2-controls.svg': ps2(),
        'xbox-controls.svg': tela(xbox(), XBOX_PAD, glifos_letras('YBAX', XBOX_CORES), ('LT', 'LB', 'RB', 'RT'),
                                  ESCALA_TELA, ORIGEM_TELA, selos),
        'nintendo-controls.svg': tela(switch(), SWITCH_PAD, glifos_letras('XABY', SWITCH_CORES), ('ZL', 'L', 'R', 'ZR'),
                                      ESCALA_TELA, ORIGEM_TELA, selos),
        'ps2-action.svg': botoes(ACAO, glifos_ps2(), ARCO_PS2),
        'ps2-flight.svg': botoes(VOO, glifos_ps2(), ARCO_PS2),
        'xbox-action.svg': botoes(ACAO, glifos_letras('YBAX', XBOX_CORES), ARCO_LETRAS),
        'xbox-flight.svg': botoes(VOO, glifos_letras('YBAX', XBOX_CORES), ARCO_LETRAS),
        'nintendo-action.svg': botoes(ACAO, glifos_letras('XABY', SWITCH_CORES), ARCO_LETRAS),
        'nintendo-flight.svg': botoes(VOO, glifos_letras('XABY', SWITCH_CORES), ARCO_LETRAS),
    }
    for nome, texto in desenhos.items():
        caminho = pasta / nome
        caminho.write_text(texto, encoding='utf-8')
        feitos.append(caminho)
    return feitos


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Draw the pad SVG files (see the module docstring).")
    parser.add_argument("pasta", type=Path, help="folder that receives the nine SVG files")
    args = parser.parse_args(argv)
    for caminho in escrever(args.pasta):
        print(caminho)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
