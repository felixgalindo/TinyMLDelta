"""Tests for the TFLite metadata extractor (cli/tinymldelta_meta_compute.py).

Uses the POSIX demo's committed models in examples/posix/, a weight update of
one model: same operators, same inputs and outputs. (The larger models in
examples/modelgen/ are generated with TensorFlow and not committed.) Skipped if
`tflite` is not installed.
"""

import importlib
import os

import pytest

pytest.importorskip("tflite")
mc = importlib.import_module("tinymldelta_meta_compute")

MODELS = os.path.join(os.path.dirname(__file__), "..", "..", "examples", "posix")
BASE = os.path.join(MODELS, "base.tflite")
TARGET = os.path.join(MODELS, "target.tflite")


def test_extracts_metadata_from_a_tflite_model():
    abi, opset, io_hash, arena = mc.compute_from_tflite(TARGET)
    assert abi == 3  # the TFLite schema version every current converter writes
    assert 0 < opset <= 0xFFFFFFFF
    assert 0 < io_hash <= 0xFFFFFFFF
    assert 0 < arena <= 0xFFFFFFFF


def test_extraction_is_deterministic():
    assert mc.compute_from_tflite(TARGET) == mc.compute_from_tflite(TARGET)


def test_weight_update_keeps_operators_and_io():
    """A weight update changes neither the operator set nor the I/O signature."""
    abi_b, opset_b, io_b, arena_b = mc.compute_from_tflite(BASE)
    abi_t, opset_t, io_t, arena_t = mc.compute_from_tflite(TARGET)
    assert (abi_b, opset_b, io_b, arena_b) == (abi_t, opset_t, io_t, arena_t)


@pytest.mark.parametrize("factor", [None, 0, 0.0])
def test_arena_estimate_off(factor):
    assert mc.compute_from_tflite(TARGET, factor)[3] == 0


def test_arena_estimate_scales_with_factor():
    one = mc.compute_from_tflite(TARGET, 1.0)[3]
    two = mc.compute_from_tflite(TARGET, 2.0)[3]
    assert one > 0 and two == 2 * one
