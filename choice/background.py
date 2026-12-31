"""Qwen3-0.6B on the CPU, reading a short context into one hidden state.

A fixed forward pass over an 8-bit, group-64 quantized checkpoint, without a model
framework, a GPU, remote code or downloads. The matrix products need the ARM SME
kernel in kernels.cc. The weights are not part of this repository.
"""

import ctypes
import json
import platform
import struct
from functools import lru_cache
from pathlib import Path

import numpy as np

VOCABULARY = 151936
WIDTH = 1024
LAYERS = 28
GROUP = 64
CONTEXT_CHARACTERS = 64
CONTEXT_TOKENS = 32
TOKEN_PENALTY = 2.
_CONFIG = dict(
    model_type="qwen3", hidden_size=WIDTH, num_hidden_layers=LAYERS,
    num_attention_heads=16, num_key_value_heads=8, head_dim=128, hidden_act="silu",
    rope_theta=1000000., rms_norm_eps=1.e-6, intermediate_size=3072,
    vocab_size=VOCABULARY, tie_word_embeddings=True)


def _check_config(path):
    config = json.loads(path.read_text())
    if (any(config[name] != value for name, value in _CONFIG.items())
            or config.get("rope_scaling") or config.get("attention_bias")
            or config.get("use_sliding_window")
            or config["quantization"]["bits"] != 8
            or config["quantization"]["group_size"] != GROUP):
        raise ValueError("Unsupported background model")


class _Checkpoint:
    def __init__(self, path):
        with path.open("rb") as stream:
            size, = struct.unpack("<Q", stream.read(8))
            if not 2 < size < 1_000_000:
                raise ValueError("Invalid checkpoint header")
            self._index = json.loads(stream.read(size))
        self._index.pop("__metadata__", None)
        self._data = np.memmap(path, mode="r", dtype=np.uint8, offset=size + 8)
        self._used = set()

    def array(self, key):
        self._used.add(key)
        entry = self._index[key]
        start, end = entry["data_offsets"]
        if not 0 <= start < end <= self._data.size:
            raise ValueError("Invalid checkpoint offsets")
        raw = self._data[start:end]
        if entry["dtype"] == "BF16":
            return (raw.view("<u2").astype(np.uint32) << 16).view(np.float32).reshape(
                entry["shape"])
        if entry["dtype"] != "U32":
            raise ValueError("Unsupported checkpoint type")
        rows, words = entry["shape"]
        return raw.reshape(rows, words * 4)

    def quantized(self, key):
        """Unsigned bytes in groups, with one scale and bias per group."""
        data = self.array(key + ".weight")
        scales, biases = self.array(key + ".scales"), self.array(key + ".biases")
        rows, columns = data.shape
        if scales.shape != (rows, columns // GROUP) or biases.shape != scales.shape:
            raise ValueError("Invalid quantization")
        return data.reshape(rows, columns // GROUP, GROUP), scales, biases

    def packed(self, kernel, *keys):
        """Concatenate directly into the final row panels of the layer."""
        return kernel.pack_groups([self.quantized(key) for key in keys])

    def finish(self):
        if self._used != self._index.keys():
            raise ValueError("Unexpected checkpoint tensors")


class Kernel:
    """float32 activations times a packed bfloat16 matrix."""

    def __init__(self, path):
        if platform.machine() != "arm64":
            raise RuntimeError("The background model needs ARM SME")
        library = ctypes.CDLL(str(path))
        self._call = library.project
        self._call.restype = ctypes.c_int
        pointer = np.ctypeslib.ndpointer
        flags = ("C_CONTIGUOUS", "ALIGNED")
        self._call.argtypes = [
            pointer(dtype=np.float32, ndim=2, flags=flags),
            pointer(dtype=np.uint16, ndim=4, flags=flags),
            pointer(dtype=np.float32, ndim=2, flags=flags + ("WRITEABLE",)),
            ctypes.c_int, ctypes.c_int, ctypes.c_int]

        self._pack = getattr(library, "pack_groups", None)
        if self._pack is not None:
            self._pack.restype = ctypes.c_int
            self._pack.argtypes = [
                pointer(dtype=np.uint8, ndim=3, flags=flags),
                pointer(dtype=np.float32, ndim=2, flags=flags),
                pointer(dtype=np.float32, ndim=2, flags=flags),
                pointer(dtype=np.uint16, ndim=4, flags=flags + ("WRITEABLE",)),
                ctypes.c_int, ctypes.c_int]

    def pack_groups(self, tensors):
        """Dequantize contiguous groups of 64 directly into packed bfloat16."""
        if not tensors or any(data.ndim != 3 for data, _, _ in tensors):
            raise ValueError("Invalid matrix dimensions")
        rows = sum(len(data) for data, _, _ in tensors)
        groups = tensors[0][0].shape[1]
        depth = groups * GROUP
        if not 64 <= rows <= 6144 or not 64 <= depth <= 3072:
            raise ValueError("Unsupported matrix")
        for data, scales, biases in tensors:
            if (not len(data) or len(data) % 64 or data.shape != (len(data), groups, GROUP)
                    or data.dtype != np.uint8 or scales.shape != (len(data), groups)
                    or biases.shape != scales.shape or scales.dtype != np.float32
                    or biases.dtype != np.float32):
                raise ValueError("Unsupported groups")
        packed = np.empty((rows // 32, depth // 2, 32, 2), np.uint16)
        start = 0
        for data, scales, biases in tensors:
            end = start + len(data) // 32
            target = packed[start:end]
            if self._pack is None:
                # Existing kernels only export project().
                values = data * scales[..., None] + biases[..., None]
                target[:] = self.pack(values.reshape(len(data), depth))
            elif self._pack(data, scales, biases, target, len(data), depth):
                raise ValueError("Invalid packed matrix")
            start = end
        return packed

    @staticmethod
    def pack(matrix):
        rows, depth = matrix.shape
        if (rows % 64 or depth % 64 or not 64 <= depth <= 3072 or not 64 <= rows <= 6144
                or matrix.dtype != np.float32 or not np.isfinite(matrix).all()):
            raise ValueError("Unsupported matrix")
        bits = matrix.view(np.uint32)
        half = ((bits + 0x7fff + ((bits >> 16) & 1)) >> 16).astype(np.uint16)
        return half.reshape(rows // 32, 32, depth // 2, 2).transpose(0, 2, 1, 3).copy(
            order="C")

    def __call__(self, x, packed):
        count, depth = x.shape
        width = packed.shape[0] * 32
        if (not 0 < count <= 32 or packed.shape != (width // 32, depth // 2, 32, 2)
                or packed.dtype != np.uint16):
            raise ValueError("Mismatched matrices")
        if x.dtype != np.float32 or not np.isfinite(x).all():
            raise FloatingPointError("Invalid activations")
        x = np.ascontiguousarray(x)
        out = np.empty((count, width), dtype=np.float32)
        if self._call(x, packed, out, count, depth, width) or not np.isfinite(out).all():
            raise ArithmeticError("Matrix product failed")
        return out


class _Layer:
    def __init__(self, checkpoint, index, kernel):
        name = "model.layers.%d." % index
        attention, mlp = name + "self_attn.", name + "mlp."
        self.input_norm = checkpoint.array(name + "input_layernorm.weight")
        self.output_norm = checkpoint.array(name + "post_attention_layernorm.weight")
        self.query_norm = checkpoint.array(attention + "q_norm.weight")
        self.key_norm = checkpoint.array(attention + "k_norm.weight")
        self.qkv = checkpoint.packed(
            kernel, attention + "q_proj", attention + "k_proj", attention + "v_proj")
        self.output = checkpoint.packed(kernel, attention + "o_proj")
        self.gate = checkpoint.packed(kernel, mlp + "gate_proj", mlp + "up_proj")
        self.down = checkpoint.packed(kernel, mlp + "down_proj")


def _product(x, y):
    # Accelerate can raise floating-point flags on finite products. Check the
    # result itself instead.
    with np.errstate(divide="ignore", over="ignore", invalid="ignore"):
        out = np.matmul(x, y)
    if not np.isfinite(out).all():
        raise FloatingPointError("Nonfinite product")
    return out


def _norm(x, weight):
    scale = np.mean(x * x, axis=-1, keepdims=True)
    scale += 1.e-6
    np.sqrt(scale, out=scale)
    return (x / scale) * weight


@lru_cache(maxsize=CONTEXT_TOKENS)
def _rotary(size):
    phase = np.outer(np.arange(size), 1000000. ** (-np.arange(64) / 64.))
    return np.cos(phase).astype(np.float32), np.sin(phase).astype(np.float32)


def _rotate(x, cos, sin):
    a, b = x[..., :64], x[..., 64:]
    return np.concatenate((a * cos - b * sin, b * cos + a * sin), axis=-1)


class BackgroundModel:
    def __init__(self, directory, kernel):
        from tokenizers import Tokenizer

        directory = Path(directory)
        _check_config(directory / "config.json")
        self._multiply = Kernel(kernel)
        self._tokenizer = Tokenizer.from_file(str(directory / "tokenizer.json"))
        checkpoint = _Checkpoint(directory / "model.safetensors")
        self._embedding = checkpoint.quantized("model.embed_tokens")
        if self._embedding[0].shape != (VOCABULARY, WIDTH // GROUP, GROUP):
            raise ValueError("Invalid embedding")
        self._final_norm = checkpoint.array("model.norm.weight")
        self._layers = [_Layer(checkpoint, i, self._multiply) for i in range(LAYERS)]
        checkpoint.finish()

    def _encode(self, text):
        ids = self._tokenizer.encode(text, add_special_tokens=False).ids
        if not ids or min(ids) < 0 or max(ids) >= VOCABULARY:
            raise ValueError("Unsupported text")
        return ids

    def _embed(self, ids):
        data, scales, biases = (part[ids] for part in self._embedding)
        return (data * scales[..., None] + biases[..., None]).reshape(len(ids), WIDTH)

    def read(self, context, *, cancelled=None):
        """The final context state, or None when its job has been retired."""
        ids = self._encode("\n" + context[-CONTEXT_CHARACTERS:])[-CONTEXT_TOKENS:]
        n = len(ids)
        hidden = self._embed(ids)
        cos, sin = _rotary(n)
        mask = np.triu(np.full((n, n), -1.e30, np.float32), k=1)

        def heads(x, count):
            return x.reshape(n, count, 128).transpose(1, 0, 2)

        for layer in self._layers:
            # Drop superseded work between layers. A partial state is never
            # scored, even if a later attempt happens to repeat this text.
            if cancelled is not None and cancelled():
                return None
            qkv = self._multiply(_norm(hidden, layer.input_norm), layer.qkv)
            q = _rotate(_norm(heads(qkv[:, :2048], 16), layer.query_norm), cos, sin)
            k = _rotate(_norm(heads(qkv[:, 2048:3072], 8), layer.key_norm), cos, sin)
            v = heads(qkv[:, 3072:], 8)
            # Two query heads share each key and value head.
            weights = _product(q.reshape(8, 2 * n, 128), k.swapaxes(-1, -2))
            weights *= 128 ** -.5
            if n > 1:
                weights.reshape(16, n, n)[:] += mask
            weights -= np.max(weights, axis=-1, keepdims=True)
            np.exp(weights, out=weights)
            weights /= np.sum(weights, axis=-1, keepdims=True)
            mixed = _product(weights, v).reshape(16, n, 128).transpose(1, 0, 2)
            hidden += self._multiply(mixed.reshape(n, -1), layer.output)
            pair = self._multiply(_norm(hidden, layer.output_norm), layer.gate)
            gate, up = pair[:, :3072], pair[:, 3072:]
            gate /= 1. + np.exp(-np.clip(gate, -80., 80.))
            gate *= up
            hidden += self._multiply(gate, layer.down)
        state = _norm(hidden, self._final_norm)[-1]
        if state.dtype != np.float32 or not np.isfinite(state).all():
            raise FloatingPointError("Invalid hidden state")
        return state.copy()

    def scores(self, state, words):
        """First-token logits relative to the first word, less a length penalty."""
        pieces = [self._encode(word) for word in words]
        logits = (self._embed([ids[0] for ids in pieces]) * state).sum(-1)
        return tuple(
            float(value) - TOKEN_PENALTY * (len(ids) - len(pieces[0]))
            for value, ids in zip(logits - logits[0], pieces, strict=True))
