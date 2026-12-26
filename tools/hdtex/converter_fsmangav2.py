#!/usr/bin/env python3
"""Convert the 4x-FSMangaV2 PyTorch weights (.pth) to ncnn (.param + .bin, fp16).

Usage:
    python -B converter_fsmangav2.py --pth <fsm.pth> --topologia <realesrgan-x4plus.param> --saida <dir>

Writes <dir>/4x-FSMangaV2.param and <dir>/4x-FSMangaV2.bin. The network is the
Real-ESRGAN x4plus topology (ESRGAN, 64 features, 23 RRDB blocks). The .param is
the file given in --topologia, copied byte for byte. The weights follow the
convolution order of that .param, and each layer is stored the way ncnn reads it:

- weights: a 4-byte marker 0x01306B47, then the weights as float16, padded to a
  multiple of 4 bytes;
- bias: float32, with no marker.

No torch is needed. The unpickler is restricted: it accepts only the classes a
state dict of float tensors uses, and refuses everything else.

The input may be a zip archive (torch >= 1.6) or the legacy torch format. The
fsm.pth of the FSMangaV2 release is in the legacy format.
"""

from __future__ import annotations

import argparse
import collections
import io
import pickle
import struct
import sys
import zipfile
from pathlib import Path

NCNN_FP16_MARK = 0x01306B47  # bytes 47 6B 30 01 in the file: ncnn's float16 weight marker
OUTPUT_NAME = "4x-FSMangaV2"
CHUNK = 1 << 16  # floats converted per call, to keep memory low


class Tensor:
    """What the restricted unpickler builds for each tensor: it keeps where the bytes are."""

    def __init__(self, storage, offset, size, stride, *rest):
        self.storage, self.offset, self.size, self.stride = storage, offset, size, stride

    def f32_bytes(self) -> bytes:
        numel = 1
        for s in self.size:
            numel *= s
        # Contiguous strides for this size. The storage is read linearly, so any other layout is refused.
        expected, step = [], 1
        for s in reversed(self.size):
            expected.append(step)
            step *= s
        if list(self.stride) != expected[::-1]:
            raise ValueError("non-contiguous tensor; only contiguous tensors can be read")
        return self.storage.data[self.offset * 4:(self.offset + numel) * 4]


class Storage:
    def __init__(self):
        self.data = b""


class RestrictedUnpickler(pickle.Unpickler):
    """Unpickler that refuses every global outside a float state dict."""

    def __init__(self, file, storages):
        super().__init__(file)
        self.storages = storages

    def find_class(self, module, name):
        if (module, name) == ("collections", "OrderedDict"):
            return collections.OrderedDict
        if (module, name) in (("torch._utils", "_rebuild_tensor_v2"), ("torch._utils", "_rebuild_tensor")):
            return Tensor
        if (module, name) == ("torch", "FloatStorage"):
            return "float"
        raise pickle.UnpicklingError(f"refused global: {module}.{name}")

    def persistent_load(self, pid):
        if not (isinstance(pid, tuple) and len(pid) >= 3 and pid[0] == "storage" and pid[1] == "float"):
            raise pickle.UnpicklingError("refused storage type")
        return self.storages.setdefault(pid[2], Storage())


def load_state(path: Path) -> dict:
    storages: dict[str, Storage] = {}
    if zipfile.is_zipfile(path):
        with zipfile.ZipFile(path) as z:
            pkl = next(n for n in z.namelist() if n == "data.pkl" or n.endswith("/data.pkl"))
            prefix = pkl[: -len("data.pkl")]
            state = RestrictedUnpickler(io.BytesIO(z.read(pkl)), storages).load()
            for key, storage in storages.items():
                storage.data = z.read(prefix + "data/" + key)
        return state
    with open(path, "rb") as f:
        for _ in range(3):  # magic number, protocol version, system info
            RestrictedUnpickler(f, {}).load()
        state = RestrictedUnpickler(f, storages).load()
        for key in RestrictedUnpickler(f, {}).load():
            numel = struct.unpack("<q", f.read(8))[0]
            storages.setdefault(key, Storage()).data = f.read(numel * 4)
    return state


def conv_names(state: dict) -> list[str]:
    """Names of the convolutions in network order, for both ESRGAN key styles."""
    if "model.0.weight" in state:
        blocks = [f"model.1.sub.{i}.RDB{j}.conv{k}.0" for i in range(23) for j in (1, 2, 3) for k in range(1, 6)]
        return ["model.0", *blocks, "model.1.sub.23", "model.3", "model.6", "model.8", "model.10"]
    trunk = "RRDB_trunk" if any(k.startswith("RRDB_trunk") for k in state) else "body"
    low = f"{trunk}.0.rdb1.conv1.weight" in state
    rdb = "rdb" if low else "RDB"
    blocks = [f"{trunk}.{i}.{rdb}{j}.conv{k}" for i in range(23) for j in (1, 2, 3) for k in range(1, 6)]
    if "trunk_conv.weight" in state:
        return ["conv_first", *blocks, "trunk_conv", "upconv1", "upconv2", "HRconv", "conv_last"]
    return ["conv_first", *blocks, "conv_body", "conv_up1", "conv_up2", "conv_hr", "conv_last"]


def conv_layers(param_text: str) -> list[dict]:
    """The Convolution lines of an ncnn .param: output channels (0=), weight count (6=), bias flag (5=)."""
    layers = []
    for line in param_text.splitlines():
        fields = line.split()
        if not fields or fields[0] != "Convolution":
            continue
        n_in, n_out = int(fields[2]), int(fields[3])  # the blob names come before the key=value options
        opts = {}
        for field in fields[4 + n_in + n_out:]:
            key, eq, value = field.partition("=")
            if eq:
                opts[key] = value
        layers.append({
            "name": fields[1],
            "out": int(opts["0"]),
            "weights": int(opts["6"]),
            "bias": opts.get("5", "0") == "1",
        })
    return layers


def to_fp16(f32: bytes) -> bytes:
    """Little-endian float32 to little-endian float16, rounded to nearest. Overflow raises."""
    count = len(f32) // 4
    out = bytearray()
    for start in range(0, count, CHUNK):
        end = min(count, start + CHUNK)
        values = struct.unpack(f"<{end - start}f", f32[start * 4:end * 4])
        out += struct.pack(f"<{end - start}e", *values)
    return bytes(out)


def weights_block(f32: bytes) -> bytes:
    """Weight marker, float16 weights, then zero padding to a multiple of 4 bytes."""
    data = to_fp16(f32)
    pad = (-len(data)) % 4
    return struct.pack("<I", NCNN_FP16_MARK) + data + b"\x00" * pad


def convert(pth: Path, topologia: Path, saida: Path) -> tuple[int, int]:
    """Write <saida>/4x-FSMangaV2.param and .bin. Returns (layer count, .bin size in bytes)."""
    state = load_state(pth)
    for wrap in ("params_ema", "params", "state_dict"):
        if isinstance(state, dict) and isinstance(state.get(wrap), dict):
            state = state[wrap]
    layers = conv_layers(topologia.read_text(encoding="utf-8"))
    names = conv_names(state)
    if len(layers) != len(names):
        raise ValueError(f"{topologia.name} has {len(layers)} Convolution layers, the model has {len(names)}")
    data = bytearray()
    for layer, name in zip(layers, names):
        weight = state[name + ".weight"].f32_bytes()
        if len(weight) != layer["weights"] * 4:
            raise ValueError(f"{name}: {len(weight) // 4} weights, the .param expects {layer['weights']}")
        data += weights_block(weight)
        if layer["bias"]:
            bias = state[name + ".bias"].f32_bytes()
            if len(bias) != layer["out"] * 4:
                raise ValueError(f"{name}: {len(bias) // 4} bias values, the .param expects {layer['out']}")
            data += bias
    saida.mkdir(parents=True, exist_ok=True)
    (saida / f"{OUTPUT_NAME}.bin").write_bytes(data)
    (saida / f"{OUTPUT_NAME}.param").write_bytes(topologia.read_bytes())
    return len(layers), len(data)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Convert 4x-FSMangaV2 (.pth) to ncnn fp16 (.param + .bin).")
    parser.add_argument("--pth", required=True, type=Path, help="PyTorch weights, e.g. fsm.pth")
    parser.add_argument("--topologia", required=True, type=Path, help="realesrgan-x4plus.param, copied as the topology")
    parser.add_argument("--saida", required=True, type=Path, help="output folder")
    args = parser.parse_args(argv)
    layers, size = convert(args.pth, args.topologia, args.saida)
    print(f"{layers} layers, {size} bytes written to {args.saida / (OUTPUT_NAME + '.bin')}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
