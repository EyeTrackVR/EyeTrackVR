# Copyright (c) 2026 EyeTrackVR <3
# LICENSE: Babble Software Distribution License 1.0

from __future__ import annotations

import base64
import hashlib
import logging
import math
import struct
import threading
import time
import zlib
from contextlib import contextmanager
from dataclasses import dataclass, field
from functools import lru_cache

import numpy as np

logger = logging.getLogger(__name__)

FORMAT = 2
Z_CLIP = 0.999
LINEAR_GAZE_LIMIT = 2.5
MAX_GAZE_DZ = 0.6
HOLD_MARGIN = 0.1
LOGIT_EPS = 1e-3
RIDGE_ALPHAS = tuple(10.0**k for k in np.arange(-3.0, 2.01, 0.5))
TAP_RIDGE_ALPHAS = tuple(10.0**k for k in np.arange(-3.0, 3.01, 0.5))
KEEP_IF_BELOW = 0.95
MIN_TARGETS = 5
MIN_FRAMES_PER_TARGET = 3
GAZE_MIN_LID = 0.3
DOT_MAD_MULT = 2.5
DOT_MAD_FLOOR = 0.04

LID_NEUTRAL = 0.75
BROW_NEUTRAL = 0.5
MAX_BROW_GAIN = 2.0
LID_MIN_SPAN = 0.15  # shared with Smart Calib, whose closed end is zero
LID_SURFACE_EPS = 0.03
CLOSED_MAX = 0.35
CLOSED_MIN_GAP = 0.25
CLOSED_MARGIN = 0.02
BROW_NEUTRAL_MIN = 0.05
BROW_NEUTRAL_MAX = 0.95
NEUTRAL_BLINK_FRACTION = 0.6
NEUTRAL_MIN_FRAMES = 10
PUPIL_BRIGHT_TARGET = 0.25
PUPIL_DIM_TARGET = 0.75
PUPIL_MIN_RANGE = 0.05
PUPIL_MIN_LID = 0.25

GAZE_SLOTS = ("fused", "mono_l", "mono_r")
_SLOT_COLUMNS = {"fused": slice(6, 8), "mono_l": slice(8, 10), "mono_r": slice(10, 12)}

STEP_NEUTRAL = "neutral"
STEP_CLOSED = "closed"
STEP_PUPIL_BRIGHT = "pupil_bright"
STEP_PUPIL_DIM = "pupil_dim"


def pre_tanh(y) -> np.ndarray:
    return np.arctanh(np.clip(np.asarray(y, dtype=np.float64), -Z_CLIP, Z_CLIP))


def logit(p) -> np.ndarray:
    p = np.clip(np.asarray(p, dtype=np.float64), LOGIT_EPS, 1.0 - LOGIT_EPS)
    return np.log(p / (1.0 - p))


def sigmoid(x) -> np.ndarray:
    return 1.0 / (1.0 + np.exp(-np.asarray(x, dtype=np.float64)))


def ridge_solve(X0, F, R, lam: float, w=None):
    R = np.asarray(R, dtype=np.float64)
    n = R.shape[0]
    s = np.ones(n) if w is None else np.sqrt(np.asarray(w, dtype=np.float64))
    Rw = R * s[:, None]
    X0w = None if X0 is None else np.asarray(X0, dtype=np.float64) * s[:, None]
    Fw = None if F is None else np.asarray(F, dtype=np.float64) * s[:, None]
    P = None if X0w is None else np.linalg.pinv(X0w)
    U = None
    if Fw is not None:
        Fr, Rr = (Fw, Rw) if P is None else (Fw - X0w @ (P @ Fw), Rw - X0w @ (P @ Rw))
        d = Fr.shape[1]
        if n < d:
            U = Fr.T @ np.linalg.solve(Fr @ Fr.T + lam * np.eye(n), Rr)
        else:
            U = np.linalg.solve(Fr.T @ Fr + lam * np.eye(d), Fr.T @ Rr)
    B = None if P is None else P @ (Rw - (0.0 if U is None else Fw @ U))
    return B, U


def held_range(values) -> np.ndarray:
    values = np.asarray(values, dtype=np.float64)
    low, high = values.min(0), values.max(0)
    pad = HOLD_MARGIN * (high - low)
    return np.stack((low - pad, high + pad))


def _valid_range(r) -> bool:
    return r is None or (r.shape == (2, 2) and bool(np.all(np.isfinite(r))) and bool(np.all(r[0] <= r[1])))


def _standardize(F):
    mu = F.mean(0)
    sd = F.std(0)
    return mu, np.where(sd > 1e-6, sd, 1.0)


def _b64(a) -> str:
    return base64.b64encode(np.ascontiguousarray(a, dtype=np.float32).tobytes()).decode("ascii")


def _unb64(text: str, shape) -> np.ndarray:
    a = np.frombuffer(base64.b64decode(text), dtype=np.float32).astype(np.float64)
    return a.reshape(shape)


@dataclass
class ResidualAdapter:
    b: np.ndarray
    U: np.ndarray
    mu: np.ndarray
    sd: np.ndarray
    A: np.ndarray | None = None
    max_delta: float = MAX_GAZE_DZ
    alpha: float | None = None
    x_range: np.ndarray | None = None
    f_range: np.ndarray | None = None

    @property
    def feat_dim(self) -> int:
        return int(self.U.shape[0])

    def delta(self, x, f) -> np.ndarray | None:
        if f is None:
            return None
        f = np.asarray(f, dtype=np.float64)
        if f.shape[-1] != self.U.shape[0]:
            return None
        term = ((f - self.mu) / self.sd) @ self.U
        if self.f_range is not None:
            term = np.clip(term, self.f_range[0], self.f_range[1])
        out = np.array(self.b, dtype=np.float64) + term
        if self.A is not None:
            x = np.asarray(x, dtype=np.float64)
            if self.x_range is not None:
                x = np.clip(x, self.x_range[0], self.x_range[1])
            out = out + x @ self.A
        out = np.where(np.isfinite(out), out, 0.0)
        return np.clip(out, -self.max_delta, self.max_delta)

    def to_dict(self) -> dict:
        d = {
            "b": [float(v) for v in self.b],
            "U": _b64(self.U),
            "mu": _b64(self.mu),
            "sd": _b64(self.sd),
            "shape": list(self.U.shape),
            "max_delta": float(self.max_delta),
            "alpha": None if self.alpha is None else float(self.alpha),
        }
        if self.A is not None:
            d["A"] = [[float(v) for v in row] for row in self.A]
        for name in ("x_range", "f_range"):
            if getattr(self, name) is not None:
                d[name] = [[float(v) for v in row] for row in getattr(self, name)]
        return d

    @classmethod
    def from_dict(cls, d: dict) -> "ResidualAdapter":
        shape = tuple(int(v) for v in d["shape"])
        adapter = cls(
            b=np.asarray(d["b"], dtype=np.float64),
            U=_unb64(d["U"], shape),
            mu=_unb64(d["mu"], (shape[0],)),
            sd=_unb64(d["sd"], (shape[0],)),
            A=np.asarray(d["A"], dtype=np.float64) if d.get("A") is not None else None,
            max_delta=float(d.get("max_delta", MAX_GAZE_DZ)),
            alpha=d.get("alpha"),
            x_range=np.asarray(d["x_range"], dtype=np.float64) if d.get("x_range") is not None else None,
            f_range=np.asarray(d["f_range"], dtype=np.float64) if d.get("f_range") is not None else None,
        )
        parts = (adapter.b, adapter.U, adapter.mu, adapter.sd) + (() if adapter.A is None else (adapter.A,))
        if not all(np.all(np.isfinite(v)) for v in parts):
            raise ValueError("non-finite adapter")
        if not (_valid_range(adapter.x_range) and _valid_range(adapter.f_range)):
            raise ValueError("bad adapter range")
        return adapter


@dataclass
class FitReport:
    kind: str
    loto_none: float
    loto_l1: float | None = None
    alpha: float | None = None
    frames: int = 0
    targets: int = 0
    cv_base: float | None = None
    cv_l3: float | None = None


def _loto_errors(groups, fit_predict, R):
    errs = []
    for g in np.unique(groups):
        k = groups == g
        pred = fit_predict(~k, k)
        errs.append(float(np.abs(pred - R[k]).mean()))
    return float(np.mean(errs))


def _fit_l1(z, R, f, rows, alpha, max_delta: float = MAX_GAZE_DZ, groups=None, scale: bool = True) -> ResidualAdapter:
    if scale:
        mu, sd = _standardize(f[rows])
    else:
        mu = f[rows].mean(0)
        sd = np.ones(f.shape[1], dtype=np.float64)
    Ft = (f[rows] - mu) / sd
    lam = alpha * float((Ft**2).sum(1).mean() or 1.0)
    B, U = ridge_solve(np.c_[z[rows], np.ones(int(np.sum(rows)))], Ft, R[rows], lam)
    return ResidualAdapter(
        b=B[2],
        A=B[:2],
        U=U,
        mu=mu,
        sd=sd,
        max_delta=max_delta,
        alpha=alpha,
        x_range=held_range(_per_group_median(z[rows], None if groups is None else np.asarray(groups)[rows])),
        f_range=held_range(Ft @ U),
    )


def _per_group_median(values, groups):
    if groups is None:
        return values
    return np.stack([np.median(values[groups == g], axis=0) for g in np.unique(groups)])


class _L1Kernel:
    def __init__(self, z, R, f, scale: bool = True):
        if scale:
            mu, sd = _standardize(f)
            Fs = (f - mu) / sd
        else:
            Fs = f - f.mean(0)
        self.K = Fs @ Fs.T
        self.X0 = np.c_[z, np.ones(len(z))]
        self.R = R
        self._cache = {}

    def _parts(self, rows):
        key = rows.tobytes()
        if key not in self._cache:
            tr = np.flatnonzero(rows)
            Xt = self.X0[tr]
            P = np.linalg.pinv(Xt)
            H = Xt @ P
            IH = np.eye(len(tr)) - H
            Ktt = self.K[np.ix_(tr, tr)]
            vals, Q = np.linalg.eigh(IH @ Ktt @ IH)
            self._cache = {key: (tr, P, H, IH, Ktt, np.maximum(vals, 0.0), Q, float(np.mean(np.diag(Ktt)) or 1.0))}
        return self._cache[key]

    def loo(self, rows, groups, alpha, max_delta=MAX_GAZE_DZ):
        tr, _, H, _, _, vals, Q, energy = self._parts(rows)
        w = vals / (vals + alpha * energy)
        R = self.R[tr]
        fitted = H @ R + Q @ (w[:, None] * (Q.T @ R))
        out = np.empty_like(R)
        for g in np.unique(groups):
            k = groups == g
            S = H[np.ix_(k, k)] + (Q[k] * w) @ Q[k].T
            out[k] = R[k] - np.linalg.solve(np.eye(int(k.sum())) - S, R[k] - fitted[k])
        return np.clip(out, -max_delta, max_delta)

    def predict(self, rows, alpha, apply, max_delta=MAX_GAZE_DZ):
        tr, P, _, IH, Ktt, vals, Q, energy = self._parts(rows)
        R = self.R[tr]
        v = IH @ (Q @ ((Q.T @ (IH @ R)) / (vals + alpha * energy)[:, None]))
        B = P @ (R - Ktt @ v)
        ap = np.flatnonzero(apply)
        return np.clip(self.X0[ap] @ B + self.K[np.ix_(ap, tr)] @ v, -max_delta, max_delta)


def fit_gaze_adapter(
    z,
    z_target,
    groups,
    f,
    max_delta: float = MAX_GAZE_DZ,
    alphas=RIDGE_ALPHAS,
    scale: bool = True,
    kind: str = "l1",
):
    z = np.asarray(z, dtype=np.float64)
    R = np.asarray(z_target, dtype=np.float64) - z
    f = np.asarray(f, dtype=np.float64)
    groups = np.asarray(groups)
    keep = np.all(np.isfinite(z), 1) & np.all(np.isfinite(R), 1) & np.all(np.isfinite(f), 1)
    z, R, f, groups = z[keep], R[keep], f[keep], groups[keep]
    report = FitReport("none", float(np.abs(R).mean()) if len(R) else math.inf, frames=len(R))
    report.targets = len(np.unique(groups))
    if report.targets < MIN_TARGETS or f.shape[1] == 0:
        return None, report

    report.loto_none = _loto_errors(groups, lambda tr, te: np.zeros_like(R[te]), R)
    kernel = _L1Kernel(z, R, f, scale=scale)
    every = np.ones(len(z), dtype=bool)
    best = (math.inf, None)
    for alpha in alphas:
        held = kernel.loo(every, groups, alpha, max_delta)
        err = float(np.mean([np.abs(held[groups == g] - R[groups == g]).mean() for g in np.unique(groups)]))
        if err < best[0]:
            best = (err, alpha)
    report.loto_l1, report.alpha = best
    if not best[0] <= KEEP_IF_BELOW * report.loto_none:
        return None, report
    report.kind = kind
    return _fit_l1(z, R, f, every, best[1], max_delta, groups, scale=scale), report


def fit_tap_adapter(z, z_target, groups, taps, max_delta: float = MAX_GAZE_DZ):
    taps = np.asarray(taps, dtype=np.float64)
    flat = taps.reshape(len(taps), -1)
    return fit_gaze_adapter(
        z, z_target, groups, flat, max_delta=max_delta, alphas=TAP_RIDGE_ALPHAS, scale=False, kind="tap_l1"
    )


TAP_RANK = 12
L3_WIDTH = 4
L3_GRID = 3
L3_HIDDEN = 16
L3_STEPS = 150
L3_LR = 0.03
L3_DECAY = 1e-3
HUBER_DELTA = 0.05
L3_FOLDS = 4
L3_KEEP_IF_BELOW = 0.9
_L3_PARAMS = ("V", "c", "W2", "b2", "W3", "b3")


def hardswish(a):
    return a * np.clip(a + 3.0, 0.0, 6.0) / 6.0


def _hardswish_both(a):
    c = np.clip(a + 3.0, 0.0, 6.0)
    return a * c / 6.0, (c + a * ((a > -3.0) & (a < 3.0))) / 6.0


@lru_cache(maxsize=8)
def pool_matrix(h: int, w: int, grid: int) -> np.ndarray:
    gh, gw = min(grid, h), min(grid, w)
    P = np.zeros((gh * gw, h * w))
    for i in range(gh):
        y0, y1 = (i * h) // gh, -(-((i + 1) * h) // gh)
        for j in range(gw):
            x0, x1 = (j * w) // gw, -(-((j + 1) * w) // gw)
            m = np.zeros((h, w))
            m[y0:y1, x0:x1] = 1.0
            P[i * gw + j] = m.ravel() / m.sum()
    return P


def smooth_l1(e, delta: float):
    a = np.abs(e)
    small = a < delta
    return np.where(small, 0.5 * e * e / delta, a - 0.5 * delta), np.where(small, e / delta, np.sign(e))


def l3_init(k: int, d_in: int, rng, dtype=np.float32) -> dict:
    width, hidden = L3_WIDTH, L3_HIDDEN
    W2 = np.zeros((d_in, hidden))
    W2[-2:] = rng.normal(size=(2, hidden))
    return {
        "V": (rng.normal(size=(k, width)) * math.sqrt(2.0 / k)).astype(dtype),
        "c": np.zeros(width, dtype),
        "W2": W2.astype(dtype),
        "b2": np.zeros(hidden, dtype),
        "W3": np.zeros((hidden, 2), dtype),
        "b3": np.zeros(2, dtype),
    }


def l3_forward(theta, X, P, z_in):
    n, e, s, k = X.shape
    m = z_in.shape[0]
    A1 = np.matmul(X.reshape(1, n * e * s, k), theta["V"]) + theta["c"][:, None, :]
    H1, G1 = _hardswish_both(A1.reshape(m, n * e, s, -1))
    Q = np.matmul(P, H1)
    u = np.concatenate((Q.reshape(m, n, -1), z_in), axis=2)
    H2, G2 = _hardswish_both(np.matmul(u, theta["W2"]) + theta["b2"][:, None, :])
    delta = np.matmul(H2, theta["W3"]) + theta["b3"][:, None, :]
    return delta, (G1, u, G2, H2)


def l3_loss_grad(theta, theta0, X, P, z_in, target, w, decay=None, delta_h=None):
    decay = L3_DECAY if decay is None else decay
    delta_h = HUBER_DELTA if delta_h is None else delta_h
    n, e, s, k = X.shape
    m = z_in.shape[0]
    delta, (G1, u, G2, H2) = l3_forward(theta, X, P, z_in)
    loss, dl = smooth_l1(z_in + delta - target, delta_h)
    wl = w[:, :, None]
    total = (loss * wl).sum((1, 2))
    dD = dl * wl
    g = {"W3": np.matmul(H2.transpose(0, 2, 1), dD), "b3": dD.sum(1)}
    dA2 = np.matmul(dD, theta["W3"].transpose(0, 2, 1)) * G2
    g["W2"] = np.matmul(u.transpose(0, 2, 1), dA2)
    g["b2"] = dA2.sum(1)
    dQ = np.matmul(dA2, theta["W2"].transpose(0, 2, 1))[:, :, : u.shape[2] - 2]
    dQ = dQ.reshape(m, n * e, P.shape[0], -1)
    dA1 = np.matmul(P.T, dQ) * G1
    dA1 = dA1.reshape(m, n * e * s, -1)
    g["V"] = np.matmul(X.reshape(n * e * s, k).T, dA1)
    g["c"] = dA1.sum(1)
    for name in _L3_PARAMS:
        diff = theta[name] - theta0[name]
        total = total + decay * (diff * diff).reshape(m, -1).sum(1)
        g[name] = g[name] + 2.0 * decay * diff
    return total, g


def l3_train(theta0, X, P, z_in, target, w, steps=None, lr=None):
    steps, lr = steps or L3_STEPS, lr or L3_LR
    m = z_in.shape[0]
    theta = {k: np.repeat(v[None], m, 0).copy() for k, v in theta0.items()}
    anchor = {k: v[None] for k, v in theta0.items()}
    mom = {k: np.zeros_like(v) for k, v in theta.items()}
    var = {k: np.zeros_like(v) for k, v in theta.items()}
    b1, b2, eps = 0.9, 0.999, 1e-8
    for t in range(1, steps + 1):
        _, g = l3_loss_grad(theta, anchor, X, P, z_in, target, w)
        rate = lr * (0.1 + 0.45 * (1.0 + math.cos(math.pi * t / steps)))
        for k in theta:
            mom[k] = b1 * mom[k] + (1 - b1) * g[k]
            var[k] = b2 * var[k] + (1 - b2) * g[k] * g[k]
            theta[k] -= rate * (mom[k] / (1 - b1**t)) / (np.sqrt(var[k] / (1 - b2**t)) + eps)
    return theta


@dataclass
class SpatialAdapter:
    mu: np.ndarray
    sd: np.ndarray
    W1: np.ndarray
    c: np.ndarray
    W2: np.ndarray
    b2: np.ndarray
    W3: np.ndarray
    b3: np.ndarray
    grid: int = L3_GRID
    d_range: np.ndarray | None = None

    def arrays(self) -> list:
        return [self.mu, self.sd, self.W1, self.c, self.W2, self.b2, self.W3, self.b3]

    def delta(self, tap, z_in) -> np.ndarray | None:
        if tap is None:
            return None
        tap = np.asarray(tap, dtype=np.float32)
        if tap.ndim != 4 or tap.shape[1] != self.mu.shape[0]:
            return None
        e, c, h, w = tap.shape
        x = (tap.reshape(e, c, h * w) - self.mu[:, None]) / self.sd[:, None]
        h1 = hardswish(np.einsum("ecs,cr->esr", x, self.W1) + self.c)
        q = np.matmul(pool_matrix(h, w, self.grid), h1).ravel()
        u = np.concatenate((q, np.asarray(z_in, dtype=np.float32)))
        if u.shape[0] != self.W2.shape[0]:
            return None
        out = hardswish(u @ self.W2 + self.b2) @ self.W3 + self.b3
        out = np.where(np.isfinite(out), out, 0.0).astype(np.float64)
        if self.d_range is not None:
            out = np.clip(out, self.d_range[0], self.d_range[1])
        return out


def _reduce_taps(taps):
    n, e, c, h, w = taps.shape
    x = np.asarray(taps, dtype=np.float32).reshape(n, e, c, h * w).transpose(0, 1, 3, 2)
    flat = x.reshape(-1, c)
    mu = flat.mean(0)
    sd = flat.std(0)
    sd = np.where(sd > 1e-6, sd, 1.0).astype(np.float32)
    xs = (flat - mu) / sd
    cov = (xs.T @ xs) / max(len(xs), 1)
    vals, vecs = np.linalg.eigh(cov.astype(np.float64))
    k = min(TAP_RANK, c)
    top = np.argsort(vals)[::-1][:k]
    Pw = (vecs[:, top] / np.sqrt(np.maximum(vals[top], 1e-6))).astype(np.float32)
    return (xs @ Pw).reshape(n, e, h * w, k), mu.astype(np.float32), sd, Pw


def _dot_folds(groups):
    k = L3_FOLDS
    dots = np.unique(groups)
    order = np.random.default_rng(0).permutation(len(dots))
    fold_of = {dots[i]: j % min(k, len(dots)) for j, i in enumerate(order)}
    return np.array([fold_of[g] for g in groups]), min(k, len(dots))


def _per_dot_error(pred, target, groups) -> float:
    return float(np.mean([np.abs(pred[groups == g] - target[groups == g]).mean() for g in np.unique(groups)]))


def fit_spatial(z, z_target, groups, f, taps, l1_alpha):
    z = np.asarray(z, dtype=np.float64)
    T = np.asarray(z_target, dtype=np.float64)
    R = T - z
    fold, K = _dot_folds(groups)
    kernel = None if l1_alpha is None else _L1Kernel(z, R, f)

    n = len(z)
    z_in = np.repeat(z[None], K + 1, 0)
    if kernel is not None:
        for k in range(K + 1):
            train = fold != k
            z_in[k, train] += kernel.loo(train, groups[train], l1_alpha)
            if k < K:
                z_in[k, ~train] += kernel.predict(train, l1_alpha, ~train)
    counts = {g: int((groups == g).sum()) for g in np.unique(groups)}
    w = np.array([1.0 / counts[g] for g in groups])
    W = np.stack([np.where(fold != k, w, 0.0) for k in range(K)] + [w])
    W /= W.sum(1, keepdims=True)
    X, mu, sd, Pw = _reduce_taps(taps)
    P = pool_matrix(taps.shape[3], taps.shape[4], L3_GRID).astype(np.float32)
    d_in = taps.shape[1] * P.shape[0] * L3_WIDTH + 2
    theta0 = l3_init(X.shape[3], d_in, np.random.default_rng(0))
    theta = l3_train(theta0, X, P, z_in.astype(np.float32), T.astype(np.float32)[None], W.astype(np.float32))
    delta, _ = l3_forward(theta, X, P, z_in.astype(np.float32))
    held = np.zeros((n, 2))
    held_base = np.zeros((n, 2))
    for k in range(K):
        rows = fold == k
        held_base[rows] = z_in[k, rows]
        held[rows] = z[rows] + np.clip(z_in[k, rows] + delta[k, rows] - z[rows], -MAX_GAZE_DZ, MAX_GAZE_DZ)
    cv_base = _per_dot_error(z + np.clip(held_base - z, -MAX_GAZE_DZ, MAX_GAZE_DZ), T, groups)
    cv_l3 = _per_dot_error(held, T, groups)
    final = {k: v[K] for k, v in theta.items()}
    adapter = SpatialAdapter(
        mu=mu,
        sd=sd,
        W1=(Pw @ final["V"]).astype(np.float32),
        c=final["c"],
        W2=final["W2"],
        b2=final["b2"],
        W3=final["W3"],
        b3=final["b3"],
        grid=L3_GRID,
        d_range=held_range(delta[K]),
    )
    return adapter, cv_base, cv_l3


_MAGIC = b"NXR"
_PAYLOAD_VERSION = 3
_PAYLOAD_VERSION_V4 = 4
_PAYLOAD_VERSIONS = (2, 3, 4)
_HEADER = struct.Struct("<3sB8sHHHHB")
_SLOT = struct.Struct("<BBB")


def model_key(name) -> str:
    return hashlib.sha256(str(name).encode("utf-8")).hexdigest()[:16]


def _put(parts: list, a) -> None:
    a = np.asarray(a, dtype=np.float32)
    half = a.ndim == 2 and a.size >= 256 and float(np.abs(a).max(initial=0.0)) < 6e4
    data = np.ascontiguousarray(a, dtype=np.float16 if half else np.float32)
    parts.append(struct.pack("<BB", int(half), a.ndim) + struct.pack(f"<{a.ndim}H", *a.shape) + data.tobytes())


def _take(buf: bytes, at: int):
    half, ndim = struct.unpack_from("<BB", buf, at)
    shape = struct.unpack_from(f"<{ndim}H", buf, at + 2)
    at += 2 + 2 * ndim
    dtype = np.float16 if half else np.float32
    count = int(np.prod(shape, dtype=np.int64))
    size = count * np.dtype(dtype).itemsize
    if half > 1 or at + size > len(buf):
        raise ValueError("damaged gaze refinement")
    a = np.frombuffer(buf, dtype=dtype, count=count, offset=at).reshape(shape).astype(np.float32)
    if not np.all(np.isfinite(a)):
        raise ValueError("damaged gaze refinement")
    return a, at + size


def _range_out(r) -> np.ndarray:
    return np.zeros((0, 2)) if r is None else np.asarray(r, dtype=np.float64)


def _range_in(a):
    if a.size == 0:
        return None
    if not _valid_range(a):
        raise ValueError("damaged gaze refinement")
    return a


@dataclass
class GazeRefinement:
    model: str | None = None
    feat_dim: int | None = None
    tap_shape: tuple | None = None
    slots: dict = field(default_factory=dict)
    spatial: dict = field(default_factory=dict)
    tap_slots: dict = field(default_factory=dict)
    linear: bool = False

    def apply(self, vec, feat, valid_l: bool, valid_r: bool, tap=None) -> np.ndarray:
        out = np.array(vec, dtype=np.float64)
        if out.shape[0] < 8 or (feat is None and tap is None):
            return out
        if feat is not None:
            feat = np.asarray(feat, dtype=np.float64)
            fl, fr = feat[0], feat[1]
        else:
            fl, fr = None, None
        taps = {"fused": tap, "mono_l": None if tap is None else tap[0:1], "mono_r": None if tap is None else tap[1:2]}
        if valid_l and valid_r:
            fused = ("fused", None if fl is None or fr is None else np.concatenate((fl, fr)))
        elif valid_l:
            fused = ("mono_l", fl)
        elif valid_r:
            fused = ("mono_r", fr)
        else:
            fused = (None, None)
        jobs = [(slice(6, 8), *fused)]
        if out.shape[0] >= 12:
            jobs += [
                (slice(8, 10), "mono_l" if valid_l else None, fl),
                (slice(10, 12), "mono_r" if valid_r else None, fr),
            ]
        for cols, slot, f in jobs:
            l1 = self.slots.get(slot) if slot is not None else None
            tap_l1 = self.tap_slots.get(slot) if slot is not None else None
            l3 = self.spatial.get(slot) if slot is not None else None
            if l1 is None and tap_l1 is None and l3 is None:
                continue
            z = np.asarray(out[cols], dtype=np.float64) if self.linear else pre_tanh(out[cols])
            refined = z
            d = None if l1 is None else l1.delta(z, f)
            if d is not None:
                refined = refined + d
            if tap_l1 is not None and taps[slot] is not None:
                d = tap_l1.delta(refined, np.asarray(taps[slot], dtype=np.float64).reshape(-1))
                if d is not None:
                    refined = refined + d
            d = None if l3 is None else l3.delta(taps[slot], refined)
            if d is not None:
                refined = refined + d
            step = np.clip(refined - z, -MAX_GAZE_DZ, MAX_GAZE_DZ)
            # Fade ridge adapter smoothly during half-blinks/blinks (lid < 0.35) to kill
            # blink-edge gaze jumps; skip when expression channels are unpopulated (synthetic zeros).
            has_expr = float(np.max(np.abs(out[:6]))) > 1e-6
            if has_expr:
                if slot == "fused":
                    open_lid = min(float(out[1]), float(out[4]))
                elif slot == "mono_l":
                    open_lid = float(out[1])
                else:
                    open_lid = float(out[4])
                u_lid = min(max((open_lid - 0.18) / (0.35 - 0.18), 0.0), 1.0)
                fade = u_lid * u_lid * (3.0 - 2.0 * u_lid)
                step = step * fade
            if self.linear:
                out[cols] = np.clip(z + step, -LINEAR_GAZE_LIMIT, LINEAR_GAZE_LIMIT)
            else:
                out[cols] = np.tanh(np.clip(z + step, -pre_tanh(Z_CLIP), pre_tanh(Z_CLIP)))
        return out

    def to_payload(self) -> str:
        c, h, w = self.tap_shape or (0, 0, 0)
        names = [k for k in GAZE_SLOTS if k in self.slots or k in self.spatial or k in self.tap_slots]
        use_v4 = bool(self.linear or self.tap_slots)
        version = _PAYLOAD_VERSION_V4 if use_v4 else _PAYLOAD_VERSION
        parts = [
            _HEADER.pack(
                _MAGIC,
                version,
                bytes.fromhex(self.model or "0" * 16),
                int(self.feat_dim or 0),
                c,
                h,
                w,
                len(names),
            )
        ]
        if use_v4:
            parts.append(struct.pack("<B", int(bool(self.linear))))
        for name in names:
            l1, l3, tap_l1 = self.slots.get(name), self.spatial.get(name), self.tap_slots.get(name)
            slot_flags = (l1 is not None) | ((l3 is not None) << 1) | ((tap_l1 is not None) << 2)
            parts.append(_SLOT.pack(GAZE_SLOTS.index(name), slot_flags, 0 if l3 is None else l3.grid))
            if l1 is not None:
                for a in (
                    l1.A,
                    l1.b,
                    l1.U,
                    l1.mu,
                    l1.sd,
                    [l1.max_delta],
                    _range_out(l1.x_range),
                    _range_out(l1.f_range),
                ):
                    _put(parts, a)
            if l3 is not None:
                for a in (*l3.arrays(), _range_out(l3.d_range)):
                    _put(parts, a)
            if tap_l1 is not None:
                for a in (
                    tap_l1.A,
                    tap_l1.b,
                    tap_l1.U,
                    tap_l1.mu,
                    tap_l1.sd,
                    [tap_l1.max_delta],
                    _range_out(tap_l1.x_range),
                    _range_out(tap_l1.f_range),
                ):
                    _put(parts, a)
        body = b"".join(parts)
        return base64.b64encode(body + struct.pack("<I", zlib.crc32(body))).decode("ascii")

    @classmethod
    def from_payload(cls, text: str) -> "GazeRefinement":
        buf = base64.b64decode(text, validate=True)
        if len(buf) < _HEADER.size + 4 or struct.unpack("<I", buf[-4:])[0] != zlib.crc32(buf[:-4]):
            raise ValueError("damaged gaze refinement")
        buf = buf[:-4]
        magic, version, key, feat_dim, c, h, w, count = _HEADER.unpack_from(buf, 0)
        if magic != _MAGIC or version not in _PAYLOAD_VERSIONS:
            raise ValueError("unknown gaze refinement format")
        ranges = version >= 3
        at = _HEADER.size
        linear = False
        if version >= _PAYLOAD_VERSION_V4:
            if at + 1 > len(buf):
                raise ValueError("damaged gaze refinement")
            (model_flags,) = struct.unpack_from("<B", buf, at)
            at += 1
            linear = bool(model_flags & 1)
        state = cls(model=key.hex(), feat_dim=feat_dim or None, tap_shape=(c, h, w) if c else None, linear=linear)
        for _ in range(count):
            index, flags, grid = _SLOT.unpack_from(buf, at)
            at += _SLOT.size
            name = GAZE_SLOTS[index]
            if flags & 1:
                arrays = []
                for _ in range(8 if ranges else 6):
                    a, at = _take(buf, at)
                    arrays.append(a.astype(np.float64))
                A, b, U, mu, sd, max_delta = arrays[:6]
                x_range, f_range = (_range_in(a) for a in arrays[6:]) if ranges else (None, None)
                state.slots[name] = ResidualAdapter(
                    b=b, U=U, mu=mu, sd=sd, A=A, max_delta=float(max_delta[0]), x_range=x_range, f_range=f_range
                )
            if flags & 2:
                arrays = []
                for _ in range(9 if ranges else 8):
                    a, at = _take(buf, at)
                    arrays.append(a)
                d_range = _range_in(arrays[8].astype(np.float64)) if ranges else None
                state.spatial[name] = SpatialAdapter(*arrays[:8], grid=grid, d_range=d_range)
            if flags & 4:
                arrays = []
                for _ in range(8):
                    a, at = _take(buf, at)
                    arrays.append(a.astype(np.float64))
                A, b, U, mu, sd, max_delta = arrays[:6]
                x_range, f_range = (_range_in(a) for a in arrays[6:])
                state.tap_slots[name] = ResidualAdapter(
                    b=b, U=U, mu=mu, sd=sd, A=A, max_delta=float(max_delta[0]), x_range=x_range, f_range=f_range
                )
        if at != len(buf):
            raise ValueError("damaged gaze refinement")
        return state


def _lid_basis(g) -> np.ndarray:
    g = np.atleast_2d(np.asarray(g, dtype=np.float64))
    up, down = np.maximum(g[:, 1], 0.0), np.minimum(g[:, 1], 0.0)
    return np.c_[np.ones(len(g)), g[:, 0], up, down, g[:, 0] ** 2, g[:, 1] ** 2]


def fit_open_lid(lid, gaze, ridge: float = 0.05) -> np.ndarray:
    X = _lid_basis(gaze)
    pen = np.diag([0.0, 1.0, 1.0, 1.0, 1.0, 1.0]) * ridge * max(len(X), 1)
    return np.linalg.solve(X.T @ X + pen + 1e-9 * np.eye(6), X.T @ np.asarray(lid, dtype=np.float64))


def anchor_brow(value: float, neutral: float | None) -> float:
    if neutral is None or not 0.0 < float(neutral) < 1.0:
        return float(value)
    n, v = float(neutral), min(1.0, max(0.0, float(value)))
    # A brow resting at 0.05 has almost no travel below neutral. Stretching
    # that sliver to half the range would amplify camera noise tenfold.
    gain = BROW_NEUTRAL / n if v <= n else (1.0 - BROW_NEUTRAL) / (1.0 - n)
    return BROW_NEUTRAL + (v - n) * min(gain, MAX_BROW_GAIN)


@dataclass
class LidSurface:
    o: np.ndarray
    closed: float = 0.0
    box: tuple | None = None

    def open_at(self, gaze) -> np.ndarray:
        g = np.nan_to_num(np.atleast_2d(np.asarray(gaze, dtype=np.float64)))
        if self.box is not None:
            x0, x1, y0, y1 = self.box
            g = np.c_[np.clip(g[:, 0], x0, x1), np.clip(g[:, 1], y0, y1)]
        return np.clip(_lid_basis(g) @ self.o, self.closed + LID_SURFACE_EPS, 1.0)

    def usable(self) -> bool:
        # A mostly shut resting capture can pass the relative blink filter.
        # Check the fitted centre as well as the samples, including on reload.
        return 0.0 <= self.closed and float(self.open_at((0.0, 0.0))[0]) - self.closed >= LID_MIN_SPAN

    def apply(self, r, gaze) -> float:
        # Looking down can bring a good fit close to the closed end at the edge.
        o = max(float(self.open_at(gaze)[0]), self.closed + LID_MIN_SPAN)
        r = float(r)
        if r <= o:
            return LID_NEUTRAL * float(np.clip((r - self.closed) / max(o - self.closed, LID_SURFACE_EPS), 0.0, 1.0))
        return LID_NEUTRAL + (1.0 - LID_NEUTRAL) * float(np.clip((r - o) / max(1.0 - o, LID_SURFACE_EPS), 0.0, 1.0))


@dataclass
class EyeExpressionRefinement:
    surface: LidSurface | None = None
    brow_neutral: float | None = None
    pupil_range: tuple | None = None

    def apply(self, brow, lid, squeeze, gaze):
        brow, lid, squeeze = float(brow), float(lid), float(squeeze)
        brow = anchor_brow(brow, self.brow_neutral)
        if self.surface is not None:
            lid = self.surface.apply(lid, gaze)
        return brow, lid, squeeze

    def apply_pupil(self, pupil, present: bool, lid: float):
        if self.pupil_range is None or pupil is None or not present or lid < PUPIL_MIN_LID or not np.isfinite(pupil):
            return pupil
        bright, dim = self.pupil_range
        t = (float(pupil) - bright) / max(dim - bright, PUPIL_MIN_RANGE)
        return float(np.clip(PUPIL_BRIGHT_TARGET + t * (PUPIL_DIM_TARGET - PUPIL_BRIGHT_TARGET), 0.0, 1.0))

    def to_dict(self) -> dict:
        d = {}
        if self.surface is not None:
            d["surface"] = {"o": [float(v) for v in self.surface.o], "closed": float(self.surface.closed)}
            if self.surface.box is not None:
                d["surface"]["box"] = [float(v) for v in self.surface.box]
        if self.brow_neutral is not None:
            d["brow_neutral"] = float(self.brow_neutral)
        if self.pupil_range is not None:
            d["pupil_range"] = [float(v) for v in self.pupil_range]
        return d

    @classmethod
    def from_dict(cls, d: dict) -> "EyeExpressionRefinement":
        surface = None
        if d.get("surface"):
            s = d["surface"]
            surface = LidSurface(
                np.asarray(s["o"], dtype=np.float64),
                float(s["closed"]),
                tuple(float(v) for v in s["box"]) if s.get("box") else None,
            )
        return cls(
            surface=surface,
            brow_neutral=None if d.get("brow_neutral") is None else float(d["brow_neutral"]),
            pupil_range=tuple(d["pupil_range"]) if d.get("pupil_range") else None,
        )


@dataclass
class ExpressionRefinement:
    model: str | None = None
    feat_dim: int | None = None
    eyes: dict = field(default_factory=dict)

    def to_dict(self) -> dict:
        return {
            "format": FORMAT,
            "model": self.model,
            "feat_dim": self.feat_dim,
            "eyes": {k: v.to_dict() for k, v in self.eyes.items()},
        }

    @classmethod
    def from_dict(cls, d: dict) -> "ExpressionRefinement":
        if int(d.get("format", 0)) != FORMAT:
            raise ValueError("unknown expression refinement format")
        eyes = {}
        for key, value in (d.get("eyes") or {}).items():
            if key not in ("l", "r"):
                continue
            eye = EyeExpressionRefinement.from_dict(value)
            if eye.surface is not None and not eye.surface.usable():
                logger.warning("NEXT expression refinement (%s): ignoring a stored fit with too little lid range.", key)
                continue
            eyes[key] = eye
        return cls(model=d.get("model"), feat_dim=d.get("feat_dim"), eyes=eyes)


@dataclass
class PassRecord:
    t: float
    vec: np.ndarray
    feat: np.ndarray | None
    valid_l: bool
    valid_r: bool
    pupil: np.ndarray | None = None
    tap: np.ndarray | None = None

    def lid(self, eye: int) -> float:
        return float(self.vec[1 + 3 * eye])


def frames_between(frames, start: float, end: float) -> list:
    return [fr for fr in frames if start <= fr.t <= end]


def capture_windows(events) -> dict:
    windows, open_at = {}, {}
    for t, kind, key in events:
        if kind == "capture":
            open_at[key] = t
        elif kind == "captured" and key in open_at:
            windows.setdefault(key, []).append((open_at.pop(key), t))
    return windows


def invert_mapping(to_tangents, target, start, iterations: int = 30, tol: float = 1e-5, limit: float = 0.98):
    p = np.clip(np.asarray(start, dtype=np.float64), -limit, limit)
    t = np.asarray(target, dtype=np.float64)
    h = 1e-4
    for _ in range(iterations):
        f0 = np.asarray(to_tangents(*p), dtype=np.float64)
        r = f0 - t
        if not np.all(np.isfinite(r)):
            return None
        if float(np.abs(r).max()) < tol:
            return p
        J = np.empty((2, 2))
        for i in range(2):
            q = p.copy()
            q[i] += h
            J[:, i] = (np.asarray(to_tangents(*q), dtype=np.float64) - f0) / h
        try:
            step = np.linalg.solve(J + 1e-9 * np.eye(2), r)
        except np.linalg.LinAlgError:
            return None
        p = np.clip(p - np.clip(step, -0.25, 0.25), -limit, limit)
    f0 = np.asarray(to_tangents(*p), dtype=np.float64)
    return p if float(np.abs(f0 - t).max()) < 1e-3 else None


def trim_dot_frames(frames: list, cols: slice, eyes: tuple) -> list:
    if len(frames) <= MIN_FRAMES_PER_TARGET:
        return frames
    open_idx, vals = [], []
    for i, fr in enumerate(frames):
        if fr.vec.shape[0] >= cols.stop and all(
            (fr.valid_l, fr.valid_r)[e] and fr.lid(e) >= GAZE_MIN_LID for e in eyes
        ):
            v = np.asarray(fr.vec[cols], dtype=np.float64)
            if np.all(np.isfinite(v)):
                open_idx.append(i)
                vals.append(v)
    if len(vals) <= MIN_FRAMES_PER_TARGET:
        return frames
    arr = np.asarray(vals, dtype=np.float64)
    med = np.median(arr, axis=0)
    dist = np.hypot(arr[:, 0] - med[0], arr[:, 1] - med[1])
    mad = float(np.median(dist))
    thresh = max(DOT_MAD_FLOOR, DOT_MAD_MULT * 1.4826 * mad)
    kept_open = [open_idx[i] for i in range(len(open_idx)) if dist[i] <= thresh]
    if len(kept_open) < MIN_FRAMES_PER_TARGET:
        order = np.argsort(dist)[:MIN_FRAMES_PER_TARGET]
        kept_open = [open_idx[int(i)] for i in order]
    keep_set = set(kept_open)
    drop_set = set(open_idx) - keep_set
    return [fr for i, fr in enumerate(frames) if i not in drop_set]


def _slot_data(frames, slot, linear: bool = False):
    cols = _SLOT_COLUMNS[slot]
    eyes = (0, 1) if slot == "fused" else ((0,) if slot == "mono_l" else (1,))
    keep, Z, Fs, Ts = [], [], [], []
    for fr in frames:
        ok = fr.vec.shape[0] >= cols.stop and (fr.feat is not None or fr.tap is not None)
        ok = ok and all((fr.valid_l, fr.valid_r)[e] and fr.lid(e) >= GAZE_MIN_LID for e in eyes)
        keep.append(ok)
        if ok:
            Z.append(np.asarray(fr.vec[cols], dtype=np.float64) if linear else pre_tanh(fr.vec[cols]))
            Fs.append(None if fr.feat is None else np.concatenate([fr.feat[e] for e in eyes]))
            Ts.append(None if fr.tap is None else fr.tap[list(eyes)])
    has_feat = bool(Fs) and all(f is not None for f in Fs)
    d = Fs[0].shape[0] if has_feat else 0
    feat_arr = np.asarray(Fs, dtype=np.float64).reshape(-1, d) if has_feat else np.zeros((len(Z), 0), dtype=np.float64)
    taps = None
    if Ts and all(t is not None for t in Ts) and len({t.shape for t in Ts}) == 1:
        taps = np.stack(Ts).astype(np.float32)
    return (
        np.asarray(Z, dtype=np.float64).reshape(-1, 2),
        feat_arr,
        taps,
        np.asarray(keep, dtype=bool),
    )


def fit_gaze_slot(z, z_target, groups, f, taps=None):
    z, z_target = np.asarray(z, dtype=np.float64), np.asarray(z_target, dtype=np.float64)
    f, groups = np.asarray(f, dtype=np.float64), np.asarray(groups)
    keep = np.all(np.isfinite(z), 1) & np.all(np.isfinite(z_target), 1) & np.all(np.isfinite(f), 1)
    if taps is not None:
        keep &= np.all(np.isfinite(taps.reshape(len(taps), -1)), 1)
        taps = taps[keep]
    z, z_target, f, groups = z[keep], z_target[keep], f[keep], groups[keep]
    l1, report = fit_gaze_adapter(z, z_target, groups, f)
    if taps is None or report.targets < MIN_TARGETS:
        return l1, None, report
    l3, report.cv_base, report.cv_l3 = fit_spatial(z, z_target, groups, f, taps, None if l1 is None else report.alpha)
    cv_none = report.loto_none
    if report.cv_l3 <= L3_KEEP_IF_BELOW * report.cv_base and report.cv_l3 <= KEEP_IF_BELOW * cv_none:
        report.kind = "l3"
        return l1, l3, report
    return l1, None, report


def fit_gaze_refinement(
    dot_frames: dict, dot_targets: dict, slots, model=None, feat_dim=None, tap_shape=None, linear: bool = False
):
    refinement = GazeRefinement(
        model=model_key(model),
        feat_dim=feat_dim,
        tap_shape=None if tap_shape is None else tuple(tap_shape),
        linear=bool(linear),
    )
    reports = {}
    places = {}
    for dot, target in dot_targets.items():
        if target is not None:
            places.setdefault(tuple(np.round(np.asarray(target, dtype=np.float64), 6)), len(places))
    for slot in slots:
        Z, T, G, F, TP = [], [], [], [], []
        for dot, frames in dot_frames.items():
            target = dot_targets.get(dot)
            if target is None:
                continue
            z, f, taps, _ = _slot_data(frames, slot, linear=linear)
            if len(z) < MIN_FRAMES_PER_TARGET:
                continue
            Z.append(z)
            t_vec = np.asarray(target, dtype=np.float64) if linear else pre_tanh(target)
            T.append(np.repeat(t_vec[None], len(z), 0))
            G.append(np.full(len(z), places[tuple(np.round(np.asarray(target, dtype=np.float64), 6))]))
            F.append(f)
            TP.append(taps)
        if not Z:
            reports[slot] = FitReport("none", math.inf)
            continue
        taps = None
        if tap_shape is not None and all(t is not None and t.shape[2:] == tuple(tap_shape) for t in TP):
            taps = np.concatenate(TP)
        z_all, t_all, g_all, f_all = np.concatenate(Z), np.concatenate(T), np.concatenate(G), np.concatenate(F)
        if linear:
            tap_l1, tap_report = (None, None)
            if taps is not None:
                tap_l1, tap_report = fit_tap_adapter(z_all, t_all, g_all, taps)
            l1, l3, report = fit_gaze_slot(z_all, t_all, g_all, f_all, taps)
            best_feat_err = math.inf
            if l3 is not None and report.cv_l3 is not None:
                best_feat_err = report.cv_l3
            elif l1 is not None and report.loto_l1 is not None:
                best_feat_err = report.loto_l1
            if tap_l1 is not None and tap_report.loto_l1 is not None and tap_report.loto_l1 <= best_feat_err:
                reports[slot] = tap_report
                refinement.tap_slots[slot] = tap_l1
            else:
                reports[slot] = report
                if l1 is not None:
                    refinement.slots[slot] = l1
                if l3 is not None:
                    refinement.spatial[slot] = l3
        else:
            l1, l3, report = fit_gaze_slot(z_all, t_all, g_all, f_all, taps)
            reports[slot] = report
            if l1 is not None:
                refinement.slots[slot] = l1
            if l3 is not None:
                refinement.spatial[slot] = l3
    if not refinement.slots and not refinement.spatial and not refinement.tap_slots:
        return None, reports
    return GazeRefinement.from_payload(refinement.to_payload()), reports


def _median(values):
    values = [float(v) for v in values if np.isfinite(v)]
    return float(np.median(values)) if values else None


def closed_end(closed_reading, open_reading: float) -> float | None:
    if closed_reading is None or closed_reading > min(CLOSED_MAX, open_reading - CLOSED_MIN_GAP):
        return None
    return max(0.0, float(closed_reading)) + CLOSED_MARGIN


def fit_expression_eye(step_frames: dict, eye: int):
    base = 3 * eye
    name = "lr"[eye]

    def rows(step):
        return [fr for fr in step_frames.get(step, []) if (fr.valid_l if eye == 0 else fr.valid_r)]

    neutral = np.asarray([[*fr.vec[base : base + 2], *fr.vec[6:8]] for fr in rows(STEP_NEUTRAL)], dtype=np.float64)
    neutral = neutral.reshape(-1, 4)
    neutral = neutral[np.isfinite(neutral).all(1)]
    if len(neutral) < NEUTRAL_MIN_FRAMES:
        return None
    neutral = neutral[neutral[:, 1] >= NEUTRAL_BLINK_FRACTION * np.median(neutral[:, 1])]
    if len(neutral) < NEUTRAL_MIN_FRAMES:
        return None
    brow, lid, gaze = neutral[:, 0], neutral[:, 1], neutral[:, 2:4]
    result = EyeExpressionRefinement()

    open_reading = float(np.median(lid))
    closed_rows = rows(STEP_CLOSED)
    closed_reading = _median(fr.lid(eye) for fr in closed_rows) if len(closed_rows) >= MIN_FRAMES_PER_TARGET else None
    closed = closed_end(closed_reading, open_reading)
    if closed is None and closed_reading is not None:
        logger.warning(
            "NEXT expression refinement (%s): the closed capture read %.2f beside an open lid of %.2f, "
            "which is not a closed eye. Keeping the model's own closed end for this eye.",
            name,
            closed_reading,
            open_reading,
        )
    low, high = np.percentile(gaze, [2.0, 98.0], axis=0)
    result.surface = LidSurface(
        o=fit_open_lid(lid, gaze),
        closed=0.0 if closed is None else closed,
        box=(float(low[0]), float(high[0]), float(low[1]), float(high[1])),
    )
    if open_reading - result.surface.closed < LID_MIN_SPAN or not result.surface.usable():
        logger.warning(
            "NEXT expression refinement (%s): too little lid range (resting %.3f, closed %.3f). "
            "Keep the eye open and relaxed during the dots.",
            name,
            open_reading,
            result.surface.closed,
        )
        return None

    relaxed_brow = float(np.median(brow))
    if BROW_NEUTRAL_MIN <= relaxed_brow <= BROW_NEUTRAL_MAX:
        result.brow_neutral = relaxed_brow

    def pupils(step):
        return [
            float(fr.pupil[eye])
            for fr in rows(step)
            if fr.pupil is not None and fr.lid(eye) >= PUPIL_MIN_LID and np.isfinite(fr.pupil[eye])
        ]

    bright, dim = _median(pupils(STEP_PUPIL_BRIGHT)), _median(pupils(STEP_PUPIL_DIM))
    if bright is not None and dim is not None and dim - bright >= PUPIL_MIN_RANGE:
        result.pupil_range = (bright, dim)
    return result


def fit_expression_refinement(step_frames: dict, model=None, feat_dim=None):
    out = ExpressionRefinement(model=model, feat_dim=feat_dim)
    for key, eye in (("l", 0), ("r", 1)):
        fitted = fit_expression_eye(step_frames, eye)
        if fitted is not None:
            out.eyes[key] = fitted
    return out if out.eyes else None


class NextRefinement:
    def __init__(self, model: str | None = None, feat_dim: int | None = None, tap_shape=None, linear: bool = False):
        self.model = model
        self.feat_dim = feat_dim
        self.tap_shape = None if tap_shape is None else tuple(tap_shape)
        self.linear = bool(linear)
        self._model_key = model_key(model)
        self._lock = threading.Lock()
        self._sync_lock = threading.Lock()
        self._warned = set()
        self._gaze_entry = (None, False)
        self._expr_entry = (None, False)
        self.suspend_gaze = False
        self.suspend_expression = False
        self._sources = (object(), object())
        self._recording: list | None = None

    @property
    def needs_feat(self) -> bool:
        if self._recording is not None:
            return True
        gaze_state, gaze_ok = self._gaze_entry
        return bool(gaze_ok and not self.suspend_gaze and gaze_state is not None and gaze_state.slots)

    @property
    def needs_tap(self) -> bool:
        if self._recording is not None:
            return True
        gaze_state, gaze_ok = self._gaze_entry
        return bool(
            gaze_ok
            and not self.suspend_gaze
            and gaze_state is not None
            and (gaze_state.spatial or gaze_state.tap_slots)
        )

    @property
    def gaze(self) -> "GazeRefinement | None":
        return self._gaze_entry[0]

    @gaze.setter
    def gaze(self, state) -> None:
        self._gaze_entry = (state, state is not None and self.matches(state))

    @property
    def expression(self) -> "ExpressionRefinement | None":
        return self._expr_entry[0]

    @expression.setter
    def expression(self, state) -> None:
        self._expr_entry = (state, state is not None and self.matches(state))

    def sync(self, settings) -> None:
        gaze_src = getattr(settings, "next_refine_gaze", None)
        expr_src = getattr(settings, "next_refine_expression", None)
        if (gaze_src, expr_src) == self._sources:
            return
        with self._sync_lock:
            if (gaze_src, expr_src) == self._sources:
                return
            self.gaze = self._parse(gaze_src, GazeRefinement.from_payload, "gaze")
            self.expression = self._parse(expr_src, ExpressionRefinement.from_dict, "expression")
            self._sources = (gaze_src, expr_src)

    def _parse(self, src, load, what):
        if not src:
            return None
        try:
            state = load(src)
        except Exception as exc:
            logger.warning("NEXT refinement: ignoring the stored %s refinement (%s).", what, exc)
            return None
        return state

    def matches(self, state) -> bool:
        if isinstance(state, GazeRefinement):
            same = state.model == self._model_key and (state.feat_dim or None) == (self.feat_dim or None)
            same = same and (not (state.spatial or state.tap_slots) or state.tap_shape == self.tap_shape)
        else:
            same = state.model == self.model
        if not same:
            key = (type(state).__name__, state.model, state.feat_dim)
            with self._lock:
                first = key not in self._warned
                self._warned.add(key)
            if first:
                logger.info(
                    "NEXT refinement: the stored %s was fitted on model %s (features %s), "
                    "this is %s (features %s); it is off. Run it again on this model.",
                    type(state).__name__,
                    state.model,
                    state.feat_dim,
                    self.model,
                    self.feat_dim,
                )
        return same

    def start_recording(self) -> None:
        with self._lock:
            self._recording = []

    def stop_recording(self) -> list:
        with self._lock:
            frames, self._recording = self._recording or [], None
        return frames

    @property
    def recording(self) -> bool:
        return self._recording is not None

    @contextmanager
    def capturing(self, gaze: bool = True, expression: bool = False):
        self.suspend_gaze, self.suspend_expression = gaze, expression
        self.start_recording()
        try:
            yield self
        finally:
            self.suspend_gaze = self.suspend_expression = False
            if self._recording is not None:
                self.stop_recording()

    def process(self, raw, gaze_y_sign: float, feat, valid: dict, pupil, eye_ids=(None, None), tap=None):
        raw = np.asarray(raw, dtype=np.float32)
        gaze_state, gaze_ok = self._gaze_entry
        expr_state, expr_ok = self._expr_entry
        has_gaze_inputs = feat is not None or (
            tap is not None and gaze_state is not None and bool(gaze_state.tap_slots or gaze_state.spatial)
        )
        gaze_on = gaze_ok and not self.suspend_gaze and has_gaze_inputs
        expr_on = expr_ok and not self.suspend_expression
        if self._recording is None and not (gaze_on or expr_on):
            return raw, pupil
        valid_l = bool(valid.get(eye_ids[0], True))
        valid_r = bool(valid.get(eye_ids[1], True))
        vec = raw.astype(np.float64).copy()
        ys = [7, 9, 11] if vec.shape[0] >= 12 else [7]
        vec[ys] *= gaze_y_sign
        if feat is not None:
            feat = np.asarray(feat, dtype=np.float64)
            if feat.ndim != 2 or feat.shape[0] != 2:
                feat = None
        if tap is not None and (np.ndim(tap) != 4 or np.shape(tap)[0] != 2):
            tap = None
        pupil_arr = None if pupil is None else np.asarray(pupil, dtype=np.float64)
        with self._lock:
            if self._recording is not None:
                self._recording.append(
                    PassRecord(
                        time.monotonic(),
                        vec,
                        None if feat is None else feat.copy(),
                        valid_l,
                        valid_r,
                        None if pupil_arr is None else pupil_arr.copy(),
                        None if tap is None else np.asarray(tap, dtype=np.float16),
                    )
                )
        gaze_on = gaze_on and (
            feat is not None or (tap is not None and bool(gaze_state.tap_slots or gaze_state.spatial))
        )
        if not (gaze_on or expr_on):
            return raw, pupil
        out = vec.copy()
        base_gaze = vec[6:8].copy()
        if expr_on:
            for key, eye, present in (("l", 0, valid_l), ("r", 1, valid_r)):
                eye_state = expr_state.eyes.get(key)
                if eye_state is None or not present:
                    continue
                b = 3 * eye
                out[b : b + 3] = eye_state.apply(*vec[b : b + 3], base_gaze)
                if pupil_arr is not None:
                    pupil_arr[eye] = eye_state.apply_pupil(pupil_arr[eye], present, float(vec[b + 1]))
        if gaze_on:
            needs_tap = bool(gaze_state.spatial or gaze_state.tap_slots)
            spatial_tap = None if tap is None or not needs_tap else np.asarray(tap, dtype=np.float32)
            out[6:] = gaze_state.apply(out, feat, valid_l, valid_r, spatial_tap)[6:]
        out[ys] *= gaze_y_sign
        result_pupil = pupil if pupil_arr is None else pupil_arr.astype(np.float32)
        return out.astype(np.float32), result_pupil

    def expression_active(self, eye: int) -> bool:
        state, ok = self._expr_entry
        eye_state = None if state is None else state.eyes.get("l" if eye == 0 else "r")
        return eye_state is not None and eye_state.surface is not None and not self.suspend_expression and ok


@dataclass(frozen=True)
class CaptureStep:
    name: str
    text_key: str
    dot: tuple = (0.0, 0.0)
    settle_s: float = 1.5
    capture_s: float = 1.5


NEUTRAL_DOTS = ((0.0, 0.0), (-0.5, 0.0), (0.5, 0.0), (0.0, 0.5), (0.0, -0.5))


def expression_steps(pupil: bool = False) -> tuple:
    steps = [CaptureStep(STEP_NEUTRAL, "refine.neutral", dot, settle_s=1.0) for dot in NEUTRAL_DOTS]
    steps.append(CaptureStep(STEP_CLOSED, "refine.closed"))
    if pupil:
        steps += [
            CaptureStep(STEP_PUPIL_BRIGHT, "refine.pupil_bright", settle_s=4.0, capture_s=2.0),
            CaptureStep(STEP_PUPIL_DIM, "refine.pupil_dim", settle_s=4.0, capture_s=2.0),
        ]
    return tuple(steps)


class ExpressionCaptureController:
    PROMPT, SETTLE, CAPTURE, DONE = "prompt", "settle", "capture", "done"

    def __init__(self, steps):
        self.steps = tuple(steps)
        self.index = 0
        self.phase = self.PROMPT if self.steps else self.DONE
        self.phase_started = None
        self.windows: dict = {}

    @property
    def done(self) -> bool:
        return self.phase == self.DONE

    @property
    def step(self) -> CaptureStep | None:
        return None if self.done else self.steps[self.index]

    def tick(self, now: float) -> list:
        actions = []
        while not self.done:
            step = self.steps[self.index]
            if self.phase == self.PROMPT:
                actions += [("text", step.text_key), ("dot", step.dot)]
                self.phase, self.phase_started = self.SETTLE, None
                break
            elif self.phase == self.SETTLE:
                if self.phase_started is None:
                    self.phase_started = now
                if now - self.phase_started < step.settle_s:
                    break
                actions.append(("capture", step.name))
                self.phase, self.phase_started = self.CAPTURE, now
            elif self.phase == self.CAPTURE:
                if now - self.phase_started < step.capture_s:
                    break
                self.windows.setdefault(step.name, []).append((self.phase_started, now))
                actions.append(("captured", step.name))
                self.index += 1
                self.phase = self.PROMPT if self.index < len(self.steps) else self.DONE
        if self.done and (not actions or actions[-1][0] != "done"):
            actions.append(("done", None))
        return actions

    def step_frames(self, frames) -> dict:
        out = {}
        for name, windows in self.windows.items():
            for start, end in windows:
                out.setdefault(name, []).extend(frames_between(frames, start, end))
        return out
