#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Convert a LiveKit Standard Conformer streaming .onnx model to a compact .lkww binary.

Drops the redundant 1.05 MB brute-force DFT matrix after verifying it matches the exact
right-aligned 400-sample Hann window used by the C11 512-pt FFT frontend, transposes head
Conv1d weights to [cout, 3, cin] for zero-im2col NEON GEMM, and stores 2D/3D/4D weight
matrices in IEEE-754 FP16 (default) or FP32 while keeping biases and LayerNorm parameters
in FP32.
"""

from __future__ import annotations

import argparse
import math
import os
import struct
import sys
import tempfile
from pathlib import Path

import numpy as np
import onnx
from onnx import numpy_helper

LKWW_MAGIC = 0x57574B4C  # "LKWW" in little-endian
LKWW_VERSION = 1
LKWW_FLAG_FP16 = 1 << 0
LKWW_FLAG_INT8 = 1 << 1

# Fixed LiveKit v2 Standard Conformer dimensions
N_MELS = 40
N_FFT = 512
WIN_LEN = 400
HOP_LEN = 160
SUB_C = 64
D_MODEL = 144
N_LAYERS = 4
N_HEADS = 4
FF_MULT = 2
CONV_K = 15
LEFT_CTX = 32
ENC_DIM = 96
N_CTX = 16
HEAD_DIM = 128
HEAD_BLOCKS = 2
HEAD_HEADS = 4


def fnv1a_64(data: bytes) -> int:
    h = 0xCBF29CE484222325
    mask = 0xFFFFFFFFFFFFFFFF
    for b in data:
        h ^= b
        h = (h * 0x100000001B3) & mask
    return h


def extract_weights_from_onnx(path: Path) -> dict[str, np.ndarray]:
    model = onnx.load(str(path))
    g = model.graph
    inits = {t.name: numpy_helper.to_array(t) for t in g.initializer}

    # Map every MatMul output tensor to its initializer weight matrix [in, out].
    matmul_weight_by_out: dict[str, np.ndarray] = {}
    for node in g.node:
        if node.op_type == "MatMul" and len(node.input) == 2:
            if node.input[1] in inits:
                matmul_weight_by_out[node.output[0]] = inits[node.input[1]]

    # Match each Linear weight [in, out] -> [out, in] via the Add node that adds its named bias.
    weights: dict[str, np.ndarray] = dict(inits)
    for node in g.node:
        if node.op_type == "Add" and len(node.input) == 2:
            a, b = node.input
            if a in matmul_weight_by_out and b in inits:
                mm_out, bias_name = a, b
            elif b in matmul_weight_by_out and a in inits:
                mm_out, bias_name = b, a
            else:
                continue
            if bias_name.endswith(".bias"):
                w_name = bias_name[: -len(".bias")] + ".weight"
                weights[w_name] = np.ascontiguousarray(matmul_weight_by_out[mm_out].T)
            elif bias_name == "head.attention.in_proj_bias":
                weights["head.attention.in_proj_weight"] = np.ascontiguousarray(
                    matmul_weight_by_out[mm_out].T
                )

    # PyTorch nn.MultiheadAttention ONNX export may insert Reshape/Transpose between MatMul and Add.
    if "head.attention.in_proj_weight" not in weights:
        cands = [
            inits[n.input[1]]
            for n in g.node
            if n.op_type == "MatMul"
            and len(n.input) == 2
            and n.input[1] in inits
            and list(inits[n.input[1]].shape) == [HEAD_DIM, 3 * HEAD_DIM]
        ]
        if len(cands) != 1:
            raise ValueError(
                f"expected exactly 1 [128, 384] head.attention.in_proj MatMul, found {len(cands)}"
            )
        weights["head.attention.in_proj_weight"] = np.ascontiguousarray(cands[0].T)

    # Verify the exported ONNX graph uses LayerNormalization (not BatchNorm) for conv_norm & head.
    for node in g.node:
        if node.op_type == "BatchNormalization":
            raise ValueError(f"unsupported BatchNormalization node in graph: {node.name}")

    return weights


def check_shape(w: dict[str, np.ndarray], name: str, expected: tuple[int, ...]) -> np.ndarray:
    if name not in w:
        raise KeyError(f"missing required tensor: {name}")
    arr = np.asarray(w[name], dtype=np.float32)
    if arr.shape != expected:
        raise ValueError(f"tensor {name}: got shape {arr.shape}, expected {expected}")
    if not np.all(np.isfinite(arr)):
        raise ValueError(f"tensor {name}: contains NaN or Inf")
    return np.ascontiguousarray(arr)


def verify_dft_basis(w: dict[str, np.ndarray]) -> None:
    """Ensure the ONNX DFT Conv1d matrix matches the C11 512-pt FFT + right-aligned Hann window."""
    n_bins = N_FFT // 2 + 1
    basis = check_shape(w, "enc.frontend.basis", (2 * n_bins, 1, N_FFT))
    win = np.zeros(N_FFT, dtype=np.float32)
    win[N_FFT - WIN_LEN :] = np.hanning(WIN_LEN + 2)[1:-1].astype(np.float32)
    k = np.arange(n_bins, dtype=np.float64)[:, None]
    t = np.arange(N_FFT, dtype=np.float64)[None, :]
    re = (np.cos(2.0 * np.pi * k * t / N_FFT) * win).astype(np.float32)
    im = (-np.sin(2.0 * np.pi * k * t / N_FFT) * win).astype(np.float32)
    expected = np.concatenate([re, im], axis=0)[:, None, :]
    max_err = float(np.max(np.abs(basis - expected)))
    if max_err > 1e-4:
        raise ValueError(
            f"enc.frontend.basis diverges from expected right-aligned Hann DFT (max_err={max_err:.3e})"
        )


def pack_lkww(onnx_path: Path, out_path: Path, dtype_mode: str, default_threshold: float) -> None:
    if dtype_mode not in ("fp32", "fp16", "int8"):
        raise ValueError(f"unsupported dtype_mode: {dtype_mode}")
    if not (0.01 <= default_threshold <= 0.99):
        raise ValueError(f"default_threshold must be in [0.01, 0.99], got {default_threshold}")

    w = extract_weights_from_onnx(onnx_path)
    verify_dft_basis(w)
    n_bins = N_FFT // 2 + 1

    mel_floor = float(np.asarray(w["enc.frontend.mel_floor"]).reshape(()))
    mel_offset = float(np.asarray(w["enc.frontend.mel_offset"]).reshape(()))
    mel_scale = float(np.asarray(w["enc.frontend.mel_scale"]).reshape(()))
    if not (mel_floor > 0.0 and mel_scale > 0.0 and math.isfinite(mel_offset)):
        raise ValueError(f"invalid mel params: floor={mel_floor} offset={mel_offset} scale={mel_scale}")

    buf = bytearray()

    def push_f32(arr: np.ndarray) -> None:
        buf.extend(np.ascontiguousarray(arr, dtype="<f4").tobytes())

    def push_mat(arr: np.ndarray) -> None:
        if dtype_mode == "int8":
            if arr.ndim != 2:
                raise ValueError(f"int8 matrix must be 2D [out, in], got {arr.shape}")
            if arr.size % 4 != 0:
                raise ValueError(f"int8 matrix element count must be 4-byte aligned, got {arr.shape}")
            a64 = np.asarray(arr, dtype=np.float64)
            if not np.all(np.isfinite(a64)):
                raise ValueError("int8 matrix contains NaN or Inf")
            amax = np.max(np.abs(a64), axis=1)
            active = amax > 1e-12
            scales = np.where(active, amax / 127.0, 0.0).astype(np.float32)
            inv = np.where(active, 127.0 / np.where(active, amax, 1.0), 0.0)[:, None]
            q = np.rint(a64 * inv).clip(-127, 127).astype(np.int8)
            buf.extend(np.ascontiguousarray(q, dtype="<i1").tobytes())
            push_f32(scales)
        elif dtype_mode == "fp16":
            arr16 = np.ascontiguousarray(arr, dtype="<f2")
            if not np.all(np.isfinite(arr16)):
                raise ValueError("FP16 conversion overflowed to Inf/NaN")
            buf.extend(arr16.tobytes())
        else:
            push_f32(arr)

    # 1. Frontend mel filterbank: [257, 40] -> [40, 257] FP32 (must be non-negative)
    fb = check_shape(w, "enc.frontend.fb", (n_bins, N_MELS))
    if float(np.min(fb)) < 0.0:
        raise ValueError(f"enc.frontend.fb contains negative entry: {float(np.min(fb))}")
    push_f32(fb.T)

    # 2. Subsampling Conv2d + linear projection
    push_mat(check_shape(w, "enc.sub.0.weight", (SUB_C, 1, 3, 3)).reshape(SUB_C, 9))
    push_f32(check_shape(w, "enc.sub.0.bias", (SUB_C,)))

    push_mat(check_shape(w, "enc.sub.2.weight", (SUB_C, 1, 3, 3)).reshape(SUB_C, 9))
    push_f32(check_shape(w, "enc.sub.2.bias", (SUB_C,)))

    push_mat(check_shape(w, "enc.sub.3.weight", (SUB_C, SUB_C, 1, 1)).reshape(SUB_C, SUB_C))
    push_f32(check_shape(w, "enc.sub.3.bias", (SUB_C,)))

    push_mat(check_shape(w, "enc.sub.5.weight", (SUB_C, 1, 3, 3)).reshape(SUB_C, 9))
    push_f32(check_shape(w, "enc.sub.5.bias", (SUB_C,)))

    push_mat(check_shape(w, "enc.sub.6.weight", (SUB_C, SUB_C, 1, 1)).reshape(SUB_C, SUB_C))
    push_f32(check_shape(w, "enc.sub.6.bias", (SUB_C,)))

    fq = N_MELS
    for _ in range(3):
        fq = (fq - 1) // 2 + 1
    push_mat(check_shape(w, "enc.lin.weight", (D_MODEL, SUB_C * fq)))
    push_f32(check_shape(w, "enc.lin.bias", (D_MODEL,)))

    # 3. Conformer blocks
    ff_dim = D_MODEL * FF_MULT
    for l in range(N_LAYERS):
        p = f"enc.blocks.{l}"
        push_f32(check_shape(w, f"{p}.ff1.0.weight", (D_MODEL,)))
        push_f32(check_shape(w, f"{p}.ff1.0.bias", (D_MODEL,)))
        push_mat(check_shape(w, f"{p}.ff1.1.weight", (ff_dim, D_MODEL)))
        push_f32(check_shape(w, f"{p}.ff1.1.bias", (ff_dim,)))
        push_mat(check_shape(w, f"{p}.ff1.4.weight", (D_MODEL, ff_dim)))
        push_f32(check_shape(w, f"{p}.ff1.4.bias", (D_MODEL,)))

        push_f32(check_shape(w, f"{p}.ln_att.weight", (D_MODEL,)))
        push_f32(check_shape(w, f"{p}.ln_att.bias", (D_MODEL,)))
        push_mat(check_shape(w, f"{p}.qkv.weight", (3 * D_MODEL, D_MODEL)))
        push_f32(check_shape(w, f"{p}.qkv.bias", (3 * D_MODEL,)))
        push_mat(check_shape(w, f"{p}.o.weight", (D_MODEL, D_MODEL)))
        push_f32(check_shape(w, f"{p}.o.bias", (D_MODEL,)))

        push_f32(check_shape(w, f"{p}.ln_conv.weight", (D_MODEL,)))
        push_f32(check_shape(w, f"{p}.ln_conv.bias", (D_MODEL,)))
        push_mat(check_shape(w, f"{p}.pw1.weight", (2 * D_MODEL, D_MODEL)))
        push_f32(check_shape(w, f"{p}.pw1.bias", (2 * D_MODEL,)))
        push_f32(check_shape(w, f"{p}.dw.weight", (D_MODEL, 1, CONV_K)).reshape(D_MODEL, CONV_K))
        push_f32(check_shape(w, f"{p}.dw.bias", (D_MODEL,)))
        push_f32(check_shape(w, f"{p}.conv_norm.weight", (D_MODEL,)))
        push_f32(check_shape(w, f"{p}.conv_norm.bias", (D_MODEL,)))
        push_mat(check_shape(w, f"{p}.pw2.weight", (D_MODEL, D_MODEL)))
        push_f32(check_shape(w, f"{p}.pw2.bias", (D_MODEL,)))

        push_f32(check_shape(w, f"{p}.ff2.0.weight", (D_MODEL,)))
        push_f32(check_shape(w, f"{p}.ff2.0.bias", (D_MODEL,)))
        push_mat(check_shape(w, f"{p}.ff2.1.weight", (ff_dim, D_MODEL)))
        push_f32(check_shape(w, f"{p}.ff2.1.bias", (ff_dim,)))
        push_mat(check_shape(w, f"{p}.ff2.4.weight", (D_MODEL, ff_dim)))
        push_f32(check_shape(w, f"{p}.ff2.4.bias", (D_MODEL,)))

        push_f32(check_shape(w, f"{p}.ln_out.weight", (D_MODEL,)))
        push_f32(check_shape(w, f"{p}.ln_out.bias", (D_MODEL,)))

    # 4. Encoder output projection + norm
    push_mat(check_shape(w, "enc.out.weight", (ENC_DIM, D_MODEL)))
    push_f32(check_shape(w, "enc.out.bias", (ENC_DIM,)))
    push_f32(check_shape(w, "norm.weight", (ENC_DIM,)))
    push_f32(check_shape(w, "norm.bias", (ENC_DIM,)))

    # 5. Head: 3 Conv1d+LN+ReLU blocks (weights transposed to [cout, 3, cin], LN to [N_CTX, cout])
    for idx in range(1 + HEAD_BLOCKS):
        cin = ENC_DIM if idx == 0 else HEAD_DIM
        c_idx = idx * 3
        ln_idx = idx * 3 + 1
        cw = check_shape(w, f"head.conv.{c_idx}.weight", (HEAD_DIM, cin, 3))
        push_mat(np.transpose(cw, (0, 2, 1)).reshape(HEAD_DIM, 3 * cin))
        push_f32(check_shape(w, f"head.conv.{c_idx}.bias", (HEAD_DIM,)))
        lnw = check_shape(w, f"head.conv.{ln_idx}.weight", (HEAD_DIM, N_CTX))
        lnb = check_shape(w, f"head.conv.{ln_idx}.bias", (HEAD_DIM, N_CTX))
        push_f32(lnw.T)
        push_f32(lnb.T)

    # Head multihead self-attention + attn_norm + output linear
    push_mat(check_shape(w, "head.attention.in_proj_weight", (3 * HEAD_DIM, HEAD_DIM)))
    push_f32(check_shape(w, "head.attention.in_proj_bias", (3 * HEAD_DIM,)))
    push_mat(check_shape(w, "head.attention.out_proj.weight", (HEAD_DIM, HEAD_DIM)))
    push_f32(check_shape(w, "head.attention.out_proj.bias", (HEAD_DIM,)))
    push_f32(check_shape(w, "head.attn_norm.weight", (HEAD_DIM,)))
    push_f32(check_shape(w, "head.attn_norm.bias", (HEAD_DIM,)))
    push_f32(check_shape(w, "head.out.weight", (1, HEAD_DIM)).reshape(HEAD_DIM))
    push_f32(check_shape(w, "head.out.bias", (1,)))

    payload = bytes(buf)
    digest = fnv1a_64(payload)
    if dtype_mode == "int8":
        flags = LKWW_FLAG_INT8
    elif dtype_mode == "fp16":
        flags = LKWW_FLAG_FP16
    else:
        flags = 0

    header = struct.pack(
        "<IIIIQ16H4f2I",
        LKWW_MAGIC,
        LKWW_VERSION,
        flags,
        len(payload),
        digest,
        N_MELS,
        N_FFT,
        WIN_LEN,
        HOP_LEN,
        SUB_C,
        D_MODEL,
        N_LAYERS,
        N_HEADS,
        FF_MULT,
        CONV_K,
        LEFT_CTX,
        ENC_DIM,
        N_CTX,
        HEAD_DIM,
        HEAD_BLOCKS,
        HEAD_HEADS,
        mel_floor,
        mel_offset,
        mel_scale,
        default_threshold,
        0,
        0,
    )
    assert len(header) == 80, f"header size mismatch: {len(header)}"

    out_path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=f".{out_path.name}.", dir=str(out_path.parent))
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(header)
            f.write(payload)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp_name, out_path)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise

    print(
        f"wrote {out_path} ({len(header) + len(payload):,} bytes, "
        f"dtype={dtype_mode}, default_th={default_threshold:.3f}, fnv1a=0x{digest:016x})"
    )


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("onnx", type=Path, help="Input LiveKit Standard Conformer .onnx")
    ap.add_argument("output", type=Path, help="Output .lkww binary")
    g = ap.add_mutually_exclusive_group()
    g.add_argument("--fp32", action="store_true", help="Store weight matrices in FP32")
    g.add_argument("--int8", action="store_true", help="Store weight matrices in per-row INT8 (SDOT)")
    ap.add_argument(
        "--default-threshold",
        type=float,
        default=0.30,
        help="Default wake threshold stored in header (default: 0.30)",
    )
    args = ap.parse_args()
    dtype_mode = "int8" if args.int8 else ("fp32" if args.fp32 else "fp16")
    pack_lkww(args.onnx, args.output, dtype_mode=dtype_mode, default_threshold=args.default_threshold)
    return 0


if __name__ == "__main__":
    sys.exit(main())
