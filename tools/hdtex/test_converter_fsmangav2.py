#!/usr/bin/env python3
"""Tests for converter_fsmangav2 with synthetic weights: no torch, no GPU, no game data.

Run from tools/hdtex:  python -B -m unittest test_converter_fsmangav2
"""

from __future__ import annotations

import collections
import hashlib
import io
import pickle
import re
import struct
import sys
import tempfile
import types
import unittest
import zipfile
from pathlib import Path
from unittest import mock

import converter_fsmangav2 as cv  # noqa: E402

N_LAYERS = 351  # convolutions of realesrgan-x4plus: 1 + 23 blocks x 3 RDB x 5 + 5 final layers
HERE = Path(__file__).resolve().parent
MODELS = HERE.parents[1] / "thirdparty" / "fsmangav2" / "models"
TOPOLOGIA = MODELS / "4x-FSMangaV2.param"
MODELO_BIN = MODELS / "4x-FSMangaV2.bin"
README = HERE.parents[1] / "thirdparty" / "fsmangav2" / "README.md"


# Fake torch modules. The pickler below names them the way torch.save does, so the
# restricted unpickler sees the same globals as in a real .pth file.
class _FloatStorage:
    pass


_FloatStorage.__module__ = "torch"
_FloatStorage.__qualname__ = "FloatStorage"


class _HalfStorage:
    pass


_HalfStorage.__module__ = "torch"
_HalfStorage.__qualname__ = "HalfStorage"


def _rebuild_tensor_v2(*args):  # only pickled by reference, never called
    raise RuntimeError("test helper")


_rebuild_tensor_v2.__module__ = "torch._utils"
_rebuild_tensor_v2.__qualname__ = "_rebuild_tensor_v2"

_TORCH = types.ModuleType("torch")
_TORCH_UTILS = types.ModuleType("torch._utils")
_TORCH.FloatStorage = _FloatStorage
_TORCH.HalfStorage = _HalfStorage
_TORCH.__dict__["_utils"] = _TORCH_UTILS
_TORCH_UTILS._rebuild_tensor_v2 = _rebuild_tensor_v2


class _Storage:
    """One tensor's storage: the pickler turns it into a persistent id."""

    def __init__(self, key: str, values: list[float], kind: str = "float"):
        self.key = key
        self.kind = kind
        self.numel = len(values)
        self.data = struct.pack(f"<{len(values)}f", *values)


class _Tensor:
    """Pickles like torch: _rebuild_tensor_v2(storage, offset, size, stride, False, OrderedDict())."""

    def __init__(self, storage: _Storage, size: tuple[int, ...], offset: int = 0, stride: tuple[int, ...] | None = None):
        self.storage, self.size, self.offset, self.stride = storage, size, offset, stride

    def __reduce__(self):
        stride = self.stride
        if stride is None:
            stride, step = [], 1
            for s in reversed(self.size):
                stride.append(step)
                step *= s
            stride = tuple(reversed(stride))
        args = (self.storage, self.offset, self.size, tuple(stride), False, collections.OrderedDict())
        return (_rebuild_tensor_v2, args)


class _TorchPickler(pickle.Pickler):
    def persistent_id(self, obj):
        if isinstance(obj, _Storage):
            cls = _TORCH.HalfStorage if obj.kind == "half" else _TORCH.FloatStorage
            return ("storage", cls, obj.key, "cpu", obj.numel)
        return None


def _storages(state) -> dict:
    """Every storage in the state, also inside nested dicts such as {"params_ema": state}."""
    found: dict = {}

    def walk(obj):
        if isinstance(obj, _Tensor):
            found[obj.storage.key] = obj.storage
        elif isinstance(obj, dict):
            for value in obj.values():
                walk(value)

    walk(state)
    return found


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _spec_blocks(template: str) -> list[str]:
    """The 23 blocks x 3 RDB x 5 convs in network order: block i, then RDB j, then conv k."""
    return [template.format(i=i, j=j, k=k) for i in range(23) for j in (1, 2, 3) for k in range(1, 6)]


def _write_zip(path: Path, state) -> None:
    buf = io.BytesIO()
    _TorchPickler(buf, protocol=2).dump(state)
    with zipfile.ZipFile(path, "w") as z:
        z.writestr("model/data.pkl", buf.getvalue())
        for key, storage in _storages(state).items():
            z.writestr(f"model/data/{key}", storage.data)


def _write_legacy(path: Path, state) -> None:
    storages = _storages(state)
    with open(path, "wb") as f:
        pickle.dump(0x1950A86A20F9, f, protocol=2)  # magic number
        pickle.dump(1001, f, protocol=2)  # protocol version
        pickle.dump({"protocol_version": 1001}, f, protocol=2)  # system info
        _TorchPickler(f, protocol=2).dump(state)
        keys = sorted(storages)
        pickle.dump(keys, f, protocol=2)
        for key in keys:
            f.write(struct.pack("<q", storages[key].numel))
            f.write(storages[key].data)


def _state_for(names: list[str]):
    """Layer i has weights [0.25*(i+1), -0.5*(i+1)] and bias [i+0.5, -(i+0.25)]. All exact in fp16 and fp32."""
    state = collections.OrderedDict()
    for i, name in enumerate(names):
        state[name + ".weight"] = _Tensor(_Storage(f"w{i}", [0.25 * (i + 1), -0.5 * (i + 1)]), (2, 1, 1, 1))
        state[name + ".bias"] = _Tensor(_Storage(f"b{i}", [i + 0.5, -(i + 0.25)]), (2,))
    return state


def _param_text(n: int, weights: int = 2, out: int = 2) -> str:
    lines = ["7767517", f"{n + 2} {n + 2}", "Input                    input.1                  0 1 data"]
    for i in range(n):
        lines.append(
            f"Convolution              Conv_{i}                 1 1 b{i} b{i + 1} 0={out} 1=1 4=0 5=1 6={weights}"
        )
    return "\n".join(lines) + "\n"


class BlockTests(unittest.TestCase):
    def test_fp16_values_and_marker(self):
        block = cv.weights_block(struct.pack("<4f", 1.0, -2.0, 0.5, 65504.0))
        self.assertEqual(block[:4], bytes.fromhex("476b3001"))
        self.assertEqual(block[4:], struct.pack("<4e", 1.0, -2.0, 0.5, 65504.0))

    def test_block_is_padded_to_4_bytes(self):
        block = cv.weights_block(struct.pack("<3f", 1.0, 2.0, 3.0))
        self.assertEqual(len(block), 4 + 6 + 2)
        self.assertEqual(block[-2:], b"\x00\x00")
        self.assertEqual(len(block) % 4, 0)

    def test_fp16_overflow_is_refused(self):
        with self.assertRaises(OverflowError):
            cv.to_fp16(struct.pack("<f", 1e6))


class UnpicklerTests(unittest.TestCase):
    def test_refuses_other_globals(self):
        with self.assertRaises(pickle.UnpicklingError):
            cv.RestrictedUnpickler(io.BytesIO(pickle.dumps(print)), {}).load()

    def test_find_class_refuses_system_and_eval(self):
        for module, name in [("os", "system"), ("nt", "system"), ("posix", "system"), ("builtins", "eval")]:
            with self.subTest(glob=f"{module}.{name}"):
                unpickler = cv.RestrictedUnpickler(io.BytesIO(b""), {})
                with self.assertRaises(pickle.UnpicklingError):
                    unpickler.find_class(module, name)

    def test_pickle_global_os_system_is_refused(self):
        # Protocol 0 GLOBAL opcode for os.system, with no call after it: nothing runs even if it is allowed.
        with self.assertRaises(pickle.UnpicklingError):
            cv.RestrictedUnpickler(io.BytesIO(b"cos\nsystem\n."), {}).load()

    def test_find_class_accepts_the_state_dict_globals(self):
        unpickler = cv.RestrictedUnpickler(io.BytesIO(b""), {})
        self.assertIs(unpickler.find_class("collections", "OrderedDict"), collections.OrderedDict)
        self.assertIs(unpickler.find_class("torch._utils", "_rebuild_tensor_v2"), cv.Tensor)
        self.assertEqual(unpickler.find_class("torch", "FloatStorage"), "float")

    def test_half_storage_is_refused_by_persistent_load(self):
        unpickler = cv.RestrictedUnpickler(io.BytesIO(b""), {})
        with self.assertRaises(pickle.UnpicklingError):
            unpickler.persistent_load(("storage", "half", "k", "cpu", 2))
        with self.assertRaises(pickle.UnpicklingError):
            unpickler.persistent_load(("storage", _HalfStorage, "k", "cpu", 2))
        self.assertIsInstance(unpickler.persistent_load(("storage", "float", "k", "cpu", 2)), cv.Storage)


class NamesTests(unittest.TestCase):
    def test_new_style_order(self):
        names = cv.conv_names({"model.0.weight": None})
        self.assertEqual(len(names), N_LAYERS)
        self.assertEqual(names[0], "model.0")
        self.assertEqual(names[1], "model.1.sub.0.RDB1.conv1.0")
        self.assertEqual(names[-5:], ["model.1.sub.23", "model.3", "model.6", "model.8", "model.10"])

    def test_old_style_order(self):
        names = cv.conv_names(
            {"conv_first.weight": None, "RRDB_trunk.0.RDB1.conv1.weight": None, "trunk_conv.weight": None}
        )
        self.assertEqual(len(names), N_LAYERS)
        self.assertEqual(names[1], "RRDB_trunk.0.RDB1.conv1")
        self.assertEqual(names[-5:], ["trunk_conv", "upconv1", "upconv2", "HRconv", "conv_last"])

    def test_body_style_order(self):
        names = cv.conv_names({"conv_first.weight": None, "body.0.rdb1.conv1.weight": None})
        self.assertEqual(len(names), N_LAYERS)
        self.assertEqual(names[1], "body.0.rdb1.conv1")
        self.assertEqual(names[-5:], ["conv_body", "conv_up1", "conv_up2", "conv_hr", "conv_last"])

    def test_new_style_full_list(self):
        expected = [
            "model.0",
            *_spec_blocks("model.1.sub.{i}.RDB{j}.conv{k}.0"),
            "model.1.sub.23", "model.3", "model.6", "model.8", "model.10",
        ]
        self.assertEqual(cv.conv_names({"model.0.weight": None}), expected)

    def test_new_style_anchors(self):
        names = cv.conv_names({"model.0.weight": None})
        self.assertEqual(names[2], "model.1.sub.0.RDB1.conv2.0")
        self.assertEqual(names[6], "model.1.sub.0.RDB2.conv1.0")
        self.assertEqual(names[16], "model.1.sub.1.RDB1.conv1.0")
        self.assertEqual(names[345], "model.1.sub.22.RDB3.conv5.0")

    def test_old_style_full_list(self):
        state = {"conv_first.weight": None, "RRDB_trunk.0.RDB1.conv1.weight": None, "trunk_conv.weight": None}
        expected = [
            "conv_first",
            *_spec_blocks("RRDB_trunk.{i}.RDB{j}.conv{k}"),
            "trunk_conv", "upconv1", "upconv2", "HRconv", "conv_last",
        ]
        self.assertEqual(cv.conv_names(state), expected)

    def test_body_style_full_list(self):
        state = {"conv_first.weight": None, "body.0.rdb1.conv1.weight": None}
        expected = [
            "conv_first",
            *_spec_blocks("body.{i}.rdb{j}.conv{k}"),
            "conv_body", "conv_up1", "conv_up2", "conv_hr", "conv_last",
        ]
        self.assertEqual(cv.conv_names(state), expected)


class ParamTests(unittest.TestCase):
    def test_parses_synthetic_param(self):
        layers = cv.conv_layers(_param_text(N_LAYERS))
        self.assertEqual(len(layers), N_LAYERS)
        self.assertEqual(layers[0], {"name": "Conv_0", "out": 2, "weights": 2, "bias": True})

    def test_project_topology_is_consistent(self):
        layers = cv.conv_layers(TOPOLOGIA.read_text(encoding="utf-8"))
        self.assertEqual(len(layers), N_LAYERS)
        self.assertTrue(all(layer["bias"] for layer in layers))
        expected = sum(4 + 2 * layer["weights"] + 4 * layer["out"] for layer in layers)
        self.assertEqual(expected, 33424520)  # size of thirdparty/fsmangav2/models/4x-FSMangaV2.bin


class TensorTests(unittest.TestCase):
    def test_offset_selects_the_values(self):
        storage = cv.Storage()
        storage.data = struct.pack("<4f", 9.0, 1.0, 2.0, 9.0)
        self.assertEqual(cv.Tensor(storage, 1, (2,), (1,)).f32_bytes(), struct.pack("<2f", 1.0, 2.0))

    def test_non_contiguous_stride_is_refused(self):
        storage = cv.Storage()
        storage.data = struct.pack("<4f", 1.0, 2.0, 3.0, 4.0)
        with self.assertRaises(ValueError):
            cv.Tensor(storage, 0, (2, 2), (1, 2)).f32_bytes()  # column-major layout
        self.assertEqual(cv.Tensor(storage, 0, (2, 2), (2, 1)).f32_bytes(), storage.data)  # row-major is read


class ConvertTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)
        patch = mock.patch.dict(sys.modules, {"torch": _TORCH, "torch._utils": _TORCH_UTILS})
        patch.start()
        self.addCleanup(patch.stop)
        self.names = cv.conv_names({"model.0.weight": None})
        self.template = self.dir / "template.param"
        self.template.write_text(_param_text(N_LAYERS), encoding="utf-8")
        self.state = _state_for(self.names)

    def _convert(self, pth: Path, template: Path | None = None) -> Path:
        out = self.dir / ("out-" + pth.stem)
        cv.convert(pth, template or self.template, out)
        return out

    def test_zip_and_legacy_give_the_same_bin(self):
        zip_pth, legacy_pth = self.dir / "zip.pth", self.dir / "legacy.pth"
        _write_zip(zip_pth, self.state)
        _write_legacy(legacy_pth, self.state)
        out_zip = self._convert(zip_pth)
        out_legacy = self._convert(legacy_pth)
        self.assertEqual(
            (out_zip / "4x-FSMangaV2.bin").read_bytes(),
            (out_legacy / "4x-FSMangaV2.bin").read_bytes(),
        )

    def test_layout_per_layer(self):
        pth = self.dir / "zip.pth"
        _write_zip(pth, self.state)
        out = self._convert(pth)
        data = (out / "4x-FSMangaV2.bin").read_bytes()
        # Per layer: 4-byte marker + 2 fp16 weights (4 bytes) + 2 fp32 bias (8 bytes) = 16 bytes.
        self.assertEqual(len(data), N_LAYERS * 16)
        for i in range(N_LAYERS):
            at = i * 16
            self.assertEqual(data[at:at + 4], bytes.fromhex("476b3001"))
            self.assertEqual(struct.unpack("<2e", data[at + 4:at + 8]), (0.25 * (i + 1), -0.5 * (i + 1)))
            self.assertEqual(struct.unpack("<2f", data[at + 8:at + 16]), (i + 0.5, -(i + 0.25)))
        self.assertEqual((out / "4x-FSMangaV2.param").read_bytes(), self.template.read_bytes())

    def test_weight_count_mismatch_is_refused(self):
        pth = self.dir / "zip.pth"
        _write_zip(pth, self.state)
        bad = self.dir / "bad.param"
        bad.write_text(_param_text(N_LAYERS, weights=3), encoding="utf-8")
        with self.assertRaises(ValueError):
            cv.convert(pth, bad, self.dir / "out-bad")

    def test_layer_count_mismatch_is_refused(self):
        pth = self.dir / "zip.pth"
        _write_zip(pth, self.state)
        short = self.dir / "short.param"
        short.write_text(_param_text(N_LAYERS - 1), encoding="utf-8")
        with self.assertRaises(ValueError):
            cv.convert(pth, short, self.dir / "out-short")

    def test_offset_is_applied_in_a_pth(self):
        state = _state_for(self.names)
        # The storage holds [9, 1, 2, 9]; the weight starts at offset 1 and has 2 values: [1, 2].
        state[self.names[0] + ".weight"] = _Tensor(_Storage("off0", [9.0, 1.0, 2.0, 9.0]), (2,), offset=1)
        pth = self.dir / "offset.pth"
        _write_zip(pth, state)
        out = self._convert(pth)
        data = (out / "4x-FSMangaV2.bin").read_bytes()
        self.assertEqual(data[:4], bytes.fromhex("476b3001"))
        self.assertEqual(data[4:8], struct.pack("<2e", 1.0, 2.0))

    def test_bias_size_mismatch_is_refused(self):
        state = _state_for(self.names)
        state[self.names[3] + ".bias"] = _Tensor(_Storage("badbias", [1.0, 2.0, 3.0]), (3,))
        pth = self.dir / "badbias.pth"
        _write_zip(pth, state)
        with self.assertRaises(ValueError):
            cv.convert(pth, self.template, self.dir / "out-badbias")

    def test_half_storage_pth_is_refused(self):
        state = _state_for(self.names)
        state[self.names[0] + ".weight"] = _Tensor(_Storage("half0", [0.25, -0.5], kind="half"), (2, 1, 1, 1))
        pth = self.dir / "half.pth"
        _write_zip(pth, state)
        with self.assertRaises(pickle.UnpicklingError):
            cv.convert(pth, self.template, self.dir / "out-half")

    def test_wrapped_state_gives_the_same_bin(self):
        plain = self.dir / "plain.pth"
        _write_zip(plain, self.state)
        expected = (self._convert(plain) / "4x-FSMangaV2.bin").read_bytes()
        for wrap in ("params_ema", "params", "state_dict"):
            with self.subTest(wrap=wrap):
                pth = self.dir / f"{wrap}.pth"
                _write_zip(pth, {wrap: self.state})
                out = self._convert(pth)
                self.assertEqual((out / "4x-FSMangaV2.bin").read_bytes(), expected)

    def test_topology_already_in_output_is_kept(self):
        pth = self.dir / "zip.pth"
        _write_zip(pth, self.state)
        out = self.dir / "out-same"
        out.mkdir()
        topo = out / "4x-FSMangaV2.param"
        topo.write_bytes(self.template.read_bytes())
        before = topo.read_bytes()
        cv.convert(pth, topo, out)
        self.assertEqual(topo.read_bytes(), before)
        self.assertEqual((out / "4x-FSMangaV2.bin").stat().st_size, N_LAYERS * 16)

    def test_shipped_bin_has_the_expected_size(self):
        layers = cv.conv_layers(TOPOLOGIA.read_text(encoding="utf-8"))
        expected = sum(4 + 2 * layer["weights"] + 4 * layer["out"] for layer in layers)
        self.assertEqual(MODELO_BIN.stat().st_size, expected)


class ModelFilesTests(unittest.TestCase):
    def test_readme_checksums_match_the_shipped_files(self):
        rows = re.findall(r"`models/([^`]+)`[^|\n]*\|\s*`([0-9a-f]{64})`", README.read_text(encoding="utf-8"))
        self.assertEqual(sorted(name for name, _ in rows), ["4x-FSMangaV2.bin", "4x-FSMangaV2.param"])
        for name, digest in rows:
            with self.subTest(file=name):
                self.assertEqual(_sha256(MODELS / name), digest)


if __name__ == "__main__":
    unittest.main()
