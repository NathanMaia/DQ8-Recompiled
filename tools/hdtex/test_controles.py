"""Tests for controles/controles.py: the nine SVG files it writes. Fast, and without Edge: each file is read as
XML, checked by its viewBox, and checked by its ids and its url(#id) references. The names written must be the
names of the PNG layers next to controles.py, which are the layers receitas_controles paints.
"""

from __future__ import annotations

import collections
import importlib.util
import re
import tempfile
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path

HERE = Path(__file__).resolve().parent / "controles"
NOMES = tuple(f"{p}-{t}" for p in ("ps2", "xbox", "nintendo") for t in ("controls", "action", "flight"))
SVG = "{http://www.w3.org/2000/svg}"
REFERENCIA = re.compile(r"url\(#([^)]+)\)")
TIPOS_COM_ID_USADO = {"linearGradient", "radialGradient", "pattern", "filter"}

# controles/ is a folder of the package, not a package: load controles.py from its path.
_SPEC = importlib.util.spec_from_file_location("controles_svg", HERE / "controles.py")
controles = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(controles)


class ControlesTest(unittest.TestCase):
    """The nine SVG files that controles.escrever writes into a temporary folder."""

    @classmethod
    def setUpClass(cls):
        cls.temporario = tempfile.TemporaryDirectory()
        cls.pasta = Path(cls.temporario.name)
        cls.caminhos = controles.escrever(cls.pasta)
        cls.textos = {c.name: c.read_text(encoding="utf-8") for c in cls.caminhos}

    @classmethod
    def tearDownClass(cls):
        cls.temporario.cleanup()

    def test_nove_arquivos_com_os_nomes_dos_pngs(self):
        self.assertEqual(sorted(c.stem for c in self.caminhos), sorted(NOMES))
        self.assertEqual(sorted(p.stem for p in HERE.glob("*.png")), sorted(NOMES))
        self.assertEqual(sorted(p.name for p in self.pasta.iterdir()), sorted(f"{n}.svg" for n in NOMES))

    def test_cada_svg_e_xml_valido_com_viewbox_do_canvas(self):
        for nome, texto in self.textos.items():
            with self.subTest(nome=nome):
                raiz = ET.fromstring(texto)
                self.assertEqual(raiz.tag, SVG + "svg")
                self.assertEqual(raiz.get("viewBox"), "0 0 2056 1800")

    def test_cada_id_e_unico_cada_url_aponta_para_um_id_e_cada_gradiente_e_usado(self):
        for nome, texto in self.textos.items():
            with self.subTest(nome=nome):
                raiz = ET.fromstring(texto)
                ids = collections.Counter(e.get("id") for e in raiz.iter() if e.get("id") is not None)
                self.assertEqual(sorted(i for i, n in ids.items() if n > 1), [])
                referencias = set(REFERENCIA.findall(texto))
                self.assertEqual(sorted(r for r in referencias if ids[r] != 1), [])
                definidos = {e.get("id") for e in raiz.iter() if e.tag.replace(SVG, "") in TIPOS_COM_ID_USADO}
                self.assertEqual(sorted(definidos - referencias), [])


if __name__ == "__main__":
    unittest.main()
