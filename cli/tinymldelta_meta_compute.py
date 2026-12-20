#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""TinyMLDelta — TFLite metadata extractor."""

from __future__ import annotations
import struct
import zlib
from typing import Dict, Tuple, Optional, List

_TFLITE_OK = False
try:
    import tflite

    _TFLITE_OK = True
except Exception:
    try:
        from tflite_support import flatbuffers  # noqa: F401
        import tflite

        _TFLITE_OK = True
    except Exception:
        _TFLITE_OK = False


def _mix32(x: int, y: int) -> int:
    h = (x ^ (y + 0x9E3779B9 + ((x << 6) & 0xFFFFFFFF) + ((x >> 2) & 0xFFFFFFFF))) & 0xFFFFFFFF
    return h


def _hash_list_u32(items: List[int]) -> int:
    if not items:
        return 0
    h = 0
    for v in sorted(items):
        h = _mix32(h, v & 0xFFFFFFFF)
    return h & 0xFFFFFFFF


def _builtin_code(op_code) -> int:
    """An operator code's builtin code as TFLite reads it (GetBuiltinCode() in
    tensorflow/lite/schema/schema_utils.cc): the larger of builtin_code and
    deprecated_builtin_code. Converters before TF 2.4 set only the deprecated
    int8 field; later ones set both, the deprecated one capped at 127. The
    tflite package's BuiltinCode() returns the deprecated field whenever
    builtin_code is below 127, so it reads 0 for a code set only in
    builtin_code: this reads the field itself."""
    import flatbuffers

    tab = op_code._tab  # the generated accessors' table; builtin_code is field 10
    o = tab.Offset(10)
    code = tab.Get(flatbuffers.number_types.Int32Flags, o + tab.Pos) if o else 0
    return max(int(code), int(op_code.DeprecatedBuiltinCode()))


def _dtype_size(tensor_type: int) -> int:
    table = {
        0: 4,
        1: 2,
        2: 4,
        3: 1,
        4: 8,
        6: 1,
        7: 2,
        8: 8,
        9: 1,
        10: 8,
        11: 16,
        12: 8,
        15: 4,
        16: 2,
    }
    return table.get(tensor_type, 1)


def _tensor_bytes(tensor) -> int:
    """Size of one tensor; a dynamic (-1) or zero dimension counts as 1."""
    numel = 1
    for i in range(tensor.ShapeLength()):
        dim = int(tensor.Shape(i))
        numel *= dim if dim > 0 else 1
    return numel * _dtype_size(int(tensor.Type()))


def _is_constant_tensor(model, tensor) -> bool:
    """True when the tensor's data is stored in the model (weights, biases)."""
    buf_idx = tensor.Buffer()
    if buf_idx < 0 or buf_idx >= model.BuffersLength():
        return False
    return model.Buffers(buf_idx).DataLength() > 0


def tflite_available() -> bool:
    """True when the TFLite schema package this module needs is importable."""
    return _TFLITE_OK


def _get_root_as_model(model_buf: bytes):
    # tflite 2.x exposes the Model class as tflite.Model; 1.x as the module
    # tflite.Model, which holds the class.
    model_cls = tflite.Model
    if not hasattr(model_cls, "GetRootAsModel"):
        model_cls = model_cls.Model
    return model_cls.GetRootAsModel(model_buf, 0)


def _collect_model_info(
    model_buf: bytes, arena_factor: Optional[float]
) -> Tuple[int, int, int, int]:
    if not _TFLITE_OK:
        raise RuntimeError("TFLite schema not available. Install: pip install tflite")

    model = _get_root_as_model(model_buf)

    abi = int(model.Version())

    builtin_codes = []
    for i in range(model.OperatorCodesLength()):
        builtin_codes.append(_builtin_code(model.OperatorCodes(i)) & 0xFFFF)
    opset_hash = _hash_list_u32(builtin_codes)

    sg = model.Subgraphs(0)

    def _tensor_sig(t_idx: int):
        t = sg.Tensors(t_idx)
        sig = [int(t.Type())]
        shape = t.ShapeAsNumpy()
        if shape is not None:
            sig.extend([int(v) for v in shape.tolist()])
        return sig

    io_sig = []
    for i in range(sg.InputsLength()):
        io_sig.extend(_tensor_sig(sg.Inputs(i)))
    io_sig.append(0xDEADBEEF)
    for i in range(sg.OutputsLength()):
        io_sig.extend(_tensor_sig(sg.Outputs(i)))
    # Packed as u32: the separator 0xDEADBEEF does not fit a signed int, and a
    # dynamic dimension (-1) packs to the same bytes either way.
    io_words = [v & 0xFFFFFFFF for v in io_sig]
    io_hash = zlib.crc32(struct.pack("<%dI" % len(io_words), *io_words)) & 0xFFFFFFFF

    req_arena = 0
    if arena_factor and arena_factor > 0:
        total = 0
        for t_idx in range(sg.TensorsLength()):
            tensor = sg.Tensors(t_idx)
            if not _is_constant_tensor(model, tensor):
                total += _tensor_bytes(tensor)
        req_arena = int(total * float(arena_factor))

    return abi & 0xFFFF, opset_hash & 0xFFFFFFFF, io_hash & 0xFFFFFFFF, req_arena


def opset_list_from_tflite(path: str) -> List[Tuple[int, int]]:
    """(builtin code, version) of each operator a .tflite file uses.

    One entry per code, at the newest version the model lists it with, in
    increasing code order. Codes are read as TFLite reads them
    (_builtin_code()). Raises RuntimeError when the tflite package is
    missing.
    """
    if not _TFLITE_OK:
        raise RuntimeError("TFLite schema not available. Install: pip install tflite")
    with open(path, "rb") as f:
        model = _get_root_as_model(f.read())
    newest: Dict[int, int] = {}
    for i in range(model.OperatorCodesLength()):
        op_code = model.OperatorCodes(i)
        code = _builtin_code(op_code)
        newest[code] = max(int(op_code.Version()), newest.get(code, 0))
    return sorted(newest.items())


def compute_from_tflite(
    path: str, arena_factor: Optional[float] = 1.4
) -> Tuple[int, int, int, int]:
    """Return (schema version, op-set hash, I/O hash, arena estimate) for a .tflite file.

    The arena estimate is the size of every non-constant tensor times
    `arena_factor`; it is 0 when the factor is None or 0. Raises RuntimeError
    when the tflite package is missing.
    """
    with open(path, "rb") as f:
        buf = f.read()
    return _collect_model_info(buf, arena_factor)
