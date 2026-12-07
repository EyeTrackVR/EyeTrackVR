"""On-device user refinement for the NEXT models, app-side, no training graph.

Copyright (c) 2026 EyeTrackVR <3
LICENSE: Babble Software Distribution License 1.0

Two independent parts, stored separately in the settings:

**Session gaze refinement** (``settings.next_refine_gaze``), refitted at the
end of every Smart Calib run and cleared with Smart Calib's reset. It corrects
the model's pre-tanh gaze from the export's ``feat`` (L1, closed form) and
``tap`` (L3, a small spatial adapter trained on the CPU in about a second)
outputs. Each part is kept only when it beats the simpler one on calibration
dots it did not see, and the total correction is clipped (``MAX_GAZE_DZ``).
Its targets are the raw gaze the Smart Calib mapping in effect reads as each
dot, so refined gaze then goes through Smart Calib as raw gaze did. It is
stored as one opaque versioned payload, keyed to the model it was fitted on.

**Per-user expression refinement** (``settings.next_refine_expression``),
captured once in its own guided sequence and kept across sessions and Smart
Calib runs: per eye a brow/lid/squeeze adapter on the eye's features, a
gaze-conditioned two-piece lid surface (neutral 0.75, widen above it) that
replaces Smart Calib's lid anchor, and an optional dim/bright pupil range.

Both are ignored, with one log line, on any other model.
"""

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

FORMAT = 1
Z_CLIP = 0.999
# Largest gaze correction in pre-tanh units (about 0.4 of the model's range
# near the centre): a calibration can refine the gaze, never fling it.
MAX_GAZE_DZ = 0.6
# Largest expression correction, in logits.
MAX_EXPR_DLOGIT = 2.5
LOGIT_EPS = 1e-3
# lambda = alpha * mean squared norm of a standardized feature row.
RIDGE_ALPHAS = tuple(10.0**k for k in np.arange(-3.0, 2.01, 0.5))
# A refinement is kept only when its leave-one-target-out error is at most this
# share of the error without it.
KEEP_IF_BELOW = 0.95
MIN_TARGETS = 5
MIN_FRAMES_PER_TARGET = 3
# A frame counts for gaze only with this much lid (a blink reads no gaze).
GAZE_MIN_LID = 0.3

LID_NEUTRAL = 0.75
BROW_NEUTRAL = 0.5
BROW_UP_TARGET = 0.95
BROW_DOWN_TARGET = 0.05
SQUEEZE_TARGET = 0.95
LID_SURFACE_EPS = 0.03
# Pupil: the user's bright and dim readings are mapped here (0 constricted .. 1 dilated).
PUPIL_BRIGHT_TARGET = 0.25
PUPIL_DIM_TARGET = 0.75
PUPIL_MIN_RANGE = 0.05
# Same as next_model.PUPIL_LID_HOLD: below it the lid hides the pupil.
PUPIL_MIN_LID = 0.25
# The expression adapter's error is checked on chunks of each capture.
EXPR_CHUNKS = 3
BROW_NEGATIVE_WEIGHT = 2.0

GAZE_SLOTS = ("fused", "mono_l", "mono_r")
# Where each slot sits in the 12-vector [brow_l lid_l sq_l brow_r lid_r sq_r gx gy gx_l gy_l gx_r gy_r].
_SLOT_COLUMNS = {"fused": slice(6, 8), "mono_l": slice(8, 10), "mono_r": slice(10, 12)}

# Expression capture steps (see ExpressionCaptureController).
STEP_NEUTRAL = "neutral"
STEP_CLOSED = "closed"
STEP_SQUEEZE = "squeeze"
STEP_WIDEN = "widen"
STEP_SQUINT = "squint"
STEP_BROW_UP = "brow_up"
STEP_BROW_DOWN = "brow_down"
STEP_PUPIL_BRIGHT = "pupil_bright"
STEP_PUPIL_DIM = "pupil_dim"


# ── numerics ──────────────────────────────────────────────────────────────────


def pre_tanh(y) -> np.ndarray:
    """atanh of a model gaze, clipped so a saturated output stays finite. Float64."""
    return np.arctanh(np.clip(np.asarray(y, dtype=np.float64), -Z_CLIP, Z_CLIP))


def logit(p) -> np.ndarray:
    p = np.clip(np.asarray(p, dtype=np.float64), LOGIT_EPS, 1.0 - LOGIT_EPS)
    return np.log(p / (1.0 - p))


def sigmoid(x) -> np.ndarray:
    return 1.0 / (1.0 + np.exp(-np.asarray(x, dtype=np.float64)))


def ridge_solve(X0, F, R, lam: float, w=None):
    """Least squares ``R ~ X0 B + F U`` with ``X0`` unpenalized and ``lam
    ||U||^2``; optional row weights ``w``. Returns (B, U). Either block may be
    None. Solved on the part of F and R that X0 does not explain (Frisch-Waugh),
    in the dual when there are fewer rows than features."""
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


def _standardize(F):
    mu = F.mean(0)
    sd = F.std(0)
    return mu, np.where(sd > 1e-6, sd, 1.0)


def _b64(a) -> str:
    return base64.b64encode(np.ascontiguousarray(a, dtype=np.float32).tobytes()).decode("ascii")


def _unb64(text: str, shape) -> np.ndarray:
    a = np.frombuffer(base64.b64decode(text), dtype=np.float32).astype(np.float64)
    return a.reshape(shape)


# ── residual adapter ─────────────────────────────────────────────────────────


@dataclass
class ResidualAdapter:
    """``delta = (x A + b) + ((f - mu) / sd) U``, clipped to +-max_delta.

    ``x`` is the adapted value itself (pre-tanh gaze, with its unpenalized
    affine ``A``) or nothing (expression adapters: ``A`` None)."""

    b: np.ndarray
    U: np.ndarray
    mu: np.ndarray
    sd: np.ndarray
    A: np.ndarray | None = None
    max_delta: float = MAX_GAZE_DZ
    alpha: float | None = None

    @property
    def feat_dim(self) -> int:
        return int(self.U.shape[0])

    def delta(self, x, f) -> np.ndarray | None:
        """The correction for one frame (or rows); None without features of
        this adapter's width."""
        if f is None:
            return None
        f = np.asarray(f, dtype=np.float64)
        if f.shape[-1] != self.U.shape[0]:
            return None
        out = np.array(self.b, dtype=np.float64) + ((f - self.mu) / self.sd) @ self.U
        if self.A is not None:
            out = out + np.asarray(x, dtype=np.float64) @ self.A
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
        )
        parts = (adapter.b, adapter.U, adapter.mu, adapter.sd) + (() if adapter.A is None else (adapter.A,))
        if not all(np.all(np.isfinite(v)) for v in parts):
            raise ValueError("non-finite adapter")
        return adapter


@dataclass
class FitReport:
    kind: str  # "none", "l1" or "l3"
    loto_none: float
    loto_l1: float | None = None
    alpha: float | None = None
    frames: int = 0
    targets: int = 0
    cv_base: float | None = None  # held-out dot error of what L3 builds on
    cv_l3: float | None = None


def _loto_errors(groups, fit_predict, R):
    """Mean absolute error of each held-out group's prediction."""
    errs = []
    for g in np.unique(groups):
        k = groups == g
        pred = fit_predict(~k, k)
        errs.append(float(np.abs(pred - R[k]).mean()))
    return float(np.mean(errs))


def _fit_l1(z, R, f, rows, alpha, max_delta: float = MAX_GAZE_DZ) -> ResidualAdapter:
    """Ridge residual ``R ~ z A + b + std(f) U`` on ``rows``, A and b free."""
    mu, sd = _standardize(f[rows])
    Ft = (f[rows] - mu) / sd
    lam = alpha * float((Ft**2).sum(1).mean() or 1.0)
    B, U = ridge_solve(np.c_[z[rows], np.ones(int(np.sum(rows)))], Ft, R[rows], lam)
    return ResidualAdapter(b=B[2], A=B[:2], U=U, mu=mu, sd=sd, max_delta=max_delta, alpha=alpha)


class _L1Kernel:
    """The L1 ridge in kernel form, on features standardized over every frame,
    for fast refits on row subsets: one eigendecomposition per subset gives
    every lambda, and leave-one-dot-out predictions come in closed form
    (``e_-g = (I - S_gg)^-1 e_g`` for a linear smoother ``S``)."""

    def __init__(self, z, R, f):
        mu, sd = _standardize(f)
        Fs = (f - mu) / sd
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
        """Each row's delta from the fit on ``rows`` without its own group."""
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
        """Deltas of the ``apply`` rows from the fit on ``rows``."""
        tr, P, _, IH, Ktt, vals, Q, energy = self._parts(rows)
        R = self.R[tr]
        v = IH @ (Q @ ((Q.T @ (IH @ R)) / (vals + alpha * energy)[:, None]))
        B = P @ (R - Ktt @ v)
        ap = np.flatnonzero(apply)
        return np.clip(self.X0[ap] @ B + self.K[np.ix_(ap, tr)] @ v, -max_delta, max_delta)


def fit_gaze_adapter(z, z_target, groups, f, max_delta: float = MAX_GAZE_DZ):
    """Fit one gaze slot. ``z`` (n, 2) pre-tanh model gaze, ``z_target`` (n, 2)
    where it should be, ``groups`` the target (dot) of each frame, ``f`` (n, d)
    features. Returns (ResidualAdapter or None, FitReport). The adapter is None
    when it does not beat leaving the gaze alone, one target left out at a time."""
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
    kernel = _L1Kernel(z, R, f)
    every = np.ones(len(z), dtype=bool)
    best = (math.inf, None)
    for alpha in RIDGE_ALPHAS:
        held = kernel.loo(every, groups, alpha, max_delta)
        err = float(np.mean([np.abs(held[groups == g] - R[groups == g]).mean() for g in np.unique(groups)]))
        if err < best[0]:
            best = (err, alpha)
    report.loto_l1, report.alpha = best
    if not best[0] <= KEEP_IF_BELOW * report.loto_none:
        return None, report
    report.kind = "l1"
    return _fit_l1(z, R, f, every, best[1], max_delta), report


# ── spatial gaze adapter (L3) ────────────────────────────────────────────────

TAP_RANK = 12
L3_WIDTH = 4
L3_GRID = 3
L3_HIDDEN = 16
L3_STEPS = 150
L3_LR = 0.03
L3_DECAY = 1e-3
HUBER_DELTA = 0.05
L3_FOLDS = 4
# L3 is kept only when its held-out dot error is at most this share of L1's
# (or of no refinement's, when L1 was not kept).
L3_KEEP_IF_BELOW = 0.9
_L3_PARAMS = ("V", "c", "W2", "b2", "W3", "b3")


def hardswish(a):
    return a * np.clip(a + 3.0, 0.0, 6.0) / 6.0


def _hardswish_both(a):
    """Hardswish and its derivative."""
    c = np.clip(a + 3.0, 0.0, 6.0)
    return a * c / 6.0, (c + a * ((a > -3.0) & (a < 3.0))) / 6.0


@lru_cache(maxsize=8)
def pool_matrix(h: int, w: int, grid: int) -> np.ndarray:
    """(cells, h * w) adaptive average pooling onto a grid of at most grid x grid
    (cached: do not modify)."""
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
    """(loss, d loss / d e) elementwise."""
    a = np.abs(e)
    small = a < delta
    return np.where(small, 0.5 * e * e / delta, a - 0.5 * delta), np.where(small, e / delta, np.sign(e))


def l3_init(k: int, d_in: int, rng, dtype=np.float32) -> dict:
    """Zero output layer and zero tap inputs to the MLP: the adapter starts as
    the identity and the decay pulls it back toward ignoring the tap."""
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
    """Batched over M models. theta: {name: (M, ...)}, X (N, E, S, k) the
    reduced tap, P (G, S) pooling, z_in (M, N, 2). Returns (delta (M, N, 2), cache)."""
    n, e, s, k = X.shape
    m = z_in.shape[0]
    A1 = np.matmul(X.reshape(1, n * e * s, k), theta["V"]) + theta["c"][:, None, :]
    H1, G1 = _hardswish_both(A1.reshape(m, n * e, s, -1))
    Q = np.matmul(P, H1)  # (M, N*E, G, r)
    u = np.concatenate((Q.reshape(m, n, -1), z_in), axis=2)
    H2, G2 = _hardswish_both(np.matmul(u, theta["W2"]) + theta["b2"][:, None, :])
    delta = np.matmul(H2, theta["W3"]) + theta["b3"][:, None, :]
    return delta, (G1, u, G2, H2)


def l3_loss_grad(theta, theta0, X, P, z_in, target, w, decay=None, delta_h=None):
    """Per-model loss (M,) and gradients of sum_n w_mn * smooth_l1(z_in + delta
    - target) + decay * ||theta - theta0||^2; rows of w sum to one."""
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
    """Full-batch Adam from theta0 (broadcast over the M models) with a cosine
    learning rate."""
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
    """``delta = MLP([pool(hardswish(conv1x1(std(tap)))), z_in])``, the tap of
    the slot's eye(s) ``(E, C, H, W)``; clipped by the caller with L1."""

    mu: np.ndarray  # (C,)
    sd: np.ndarray  # (C,)
    W1: np.ndarray  # (C, r)
    c: np.ndarray
    W2: np.ndarray
    b2: np.ndarray
    W3: np.ndarray
    b3: np.ndarray
    grid: int = L3_GRID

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
        return np.where(np.isfinite(out), out, 0.0).astype(np.float64)


def _reduce_taps(taps):
    """Standardize (N, E, C, H, W) taps per channel and project onto the
    whitened top principal channels: (X (N, E, H*W, k), mu, sd, Pw (C, k))."""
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
    """L3 on top of L1 (``l1_alpha`` None: on the model's own gaze), checked
    on held-out dots. Returns (SpatialAdapter fitted on every dot, held-out
    dot error without it, held-out dot error with it)."""
    z = np.asarray(z, dtype=np.float64)
    T = np.asarray(z_target, dtype=np.float64)
    R = T - z
    fold, K = _dot_folds(groups)
    kernel = None if l1_alpha is None else _L1Kernel(z, R, f)

    # z_in per model: models 0..K-1 hold fold k out, model K sees every dot.
    # Training rows read L1 fitted without their own dot, so L3 learns what L1
    # leaves on an unseen dot, not L1's in-sample residual.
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
    )
    return adapter, cv_base, cv_l3


# ── session gaze refinement ──────────────────────────────────────────────────


_MAGIC = b"NXR"
_PAYLOAD_VERSION = 2
_HEADER = struct.Struct("<3sB8sHHHHB")
_SLOT = struct.Struct("<BBB")


def model_key(name) -> str:
    """Opaque key of a model file name (what a stored refinement is bound to)."""
    return hashlib.sha256(str(name).encode("utf-8")).hexdigest()[:16]


def _put(parts: list, a) -> None:
    """One array: dtype code (0 float32, 1 float16), ndim, dims, data. Large
    weight matrices that fit go as float16; offsets and scales stay float32."""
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


@dataclass
class GazeRefinement:
    """Per-session gaze refinement of the fused gaze and each eye's own gaze:
    L1 adapters (``slots``) and L3 adapters (``spatial``) per slot."""

    model: str | None = None  # model_key() of the model it was fitted on
    feat_dim: int | None = None
    tap_shape: tuple | None = None  # (C, H, W) of the tap output, or None
    slots: dict = field(default_factory=dict)  # slot -> ResidualAdapter
    spatial: dict = field(default_factory=dict)  # slot -> SpatialAdapter

    def apply(self, vec, feat, valid_l: bool, valid_r: bool, tap=None) -> np.ndarray:
        """Refined copy of a 12-vector (app convention, gaze +up). The fused gaze
        is the monocular gaze of the one present eye when the other is absent
        (the model's own routing), so it then uses that eye's adapters."""
        out = np.array(vec, dtype=np.float64)
        if out.shape[0] < 8 or feat is None:
            return out
        feat = np.asarray(feat, dtype=np.float64)
        fl, fr = feat[0], feat[1]
        taps = {"fused": tap, "mono_l": None if tap is None else tap[0:1], "mono_r": None if tap is None else tap[1:2]}
        if valid_l and valid_r:
            fused = ("fused", np.concatenate((fl, fr)))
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
            l3 = self.spatial.get(slot) if slot is not None else None
            if l1 is None and l3 is None:
                continue
            z = pre_tanh(out[cols])
            refined = z
            d = None if l1 is None else l1.delta(z, f)
            if d is not None:
                refined = z + d
            d = None if l3 is None else l3.delta(taps[slot], refined)
            if d is not None:
                refined = refined + d
            step = np.clip(refined - z, -MAX_GAZE_DZ, MAX_GAZE_DZ)
            out[cols] = np.tanh(np.clip(z + step, -pre_tanh(Z_CLIP), pre_tanh(Z_CLIP)))
        return out

    def to_payload(self) -> str:
        """Compact versioned binary (base64) of the whole state."""
        c, h, w = self.tap_shape or (0, 0, 0)
        names = [k for k in GAZE_SLOTS if k in self.slots or k in self.spatial]
        parts = [
            _HEADER.pack(
                _MAGIC,
                _PAYLOAD_VERSION,
                bytes.fromhex(self.model or "0" * 16),
                int(self.feat_dim or 0),
                c,
                h,
                w,
                len(names),
            )
        ]
        for name in names:
            l1, l3 = self.slots.get(name), self.spatial.get(name)
            parts.append(
                _SLOT.pack(
                    GAZE_SLOTS.index(name), (l1 is not None) | ((l3 is not None) << 1), 0 if l3 is None else l3.grid
                )
            )
            if l1 is not None:
                for a in (l1.A, l1.b, l1.U, l1.mu, l1.sd, [l1.max_delta]):
                    _put(parts, a)
            if l3 is not None:
                for a in l3.arrays():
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
        if magic != _MAGIC or version != _PAYLOAD_VERSION:
            raise ValueError("unknown gaze refinement format")
        state = cls(model=key.hex(), feat_dim=feat_dim or None, tap_shape=(c, h, w) if c else None)
        at = _HEADER.size
        for _ in range(count):
            index, flags, grid = _SLOT.unpack_from(buf, at)
            at += _SLOT.size
            name = GAZE_SLOTS[index]
            if flags & 1:
                arrays = []
                for _ in range(6):
                    a, at = _take(buf, at)
                    arrays.append(a.astype(np.float64))
                A, b, U, mu, sd, max_delta = arrays
                state.slots[name] = ResidualAdapter(b=b, U=U, mu=mu, sd=sd, A=A, max_delta=float(max_delta[0]))
            if flags & 2:
                arrays = []
                for _ in range(8):
                    a, at = _take(buf, at)
                    arrays.append(a)
                state.spatial[name] = SpatialAdapter(*arrays, grid=grid)
        if at != len(buf):
            raise ValueError("damaged gaze refinement")
        return state


# ── per-user expression refinement ───────────────────────────────────────────


def _lid_basis(g) -> np.ndarray:
    """Quadratic in gaze (x, y; +y up) with separate up and down slopes."""
    g = np.atleast_2d(np.asarray(g, dtype=np.float64))
    up, down = np.maximum(g[:, 1], 0.0), np.minimum(g[:, 1], 0.0)
    return np.c_[np.ones(len(g)), g[:, 0], up, down, g[:, 0] ** 2, g[:, 1] ** 2]


def fit_open_lid(lid, gaze, ridge: float = 0.05) -> np.ndarray:
    """o(g) weights from neutral open-eye readings at the gaze they were made
    at. The slopes are ridged, so a capture at one gaze gives a constant."""
    X = _lid_basis(gaze)
    pen = np.diag([0.0, 1.0, 1.0, 1.0, 1.0, 1.0]) * ridge * max(len(X), 1)
    return np.linalg.solve(X.T @ X + pen + 1e-9 * np.eye(6), X.T @ np.asarray(lid, dtype=np.float64))


@dataclass
class LidSurface:
    o: np.ndarray  # 6 weights of o(g)
    closed: float
    wide: float

    def open_at(self, gaze) -> np.ndarray:
        return np.clip(_lid_basis(gaze) @ self.o, self.closed + LID_SURFACE_EPS, 1.0)

    def apply(self, r, gaze) -> float:
        o = float(self.open_at(gaze)[0])
        r = float(r)
        if r <= o:
            return LID_NEUTRAL * float(np.clip((r - self.closed) / max(o - self.closed, LID_SURFACE_EPS), 0.0, 1.0))
        return LID_NEUTRAL + (1.0 - LID_NEUTRAL) * float(
            np.clip((r - o) / max(self.wide - o, LID_SURFACE_EPS), 0.0, 1.0)
        )


@dataclass
class EyeExpressionRefinement:
    adapter: ResidualAdapter | None = None  # logits of [brow, lid, squeeze], features of this eye
    surface: LidSurface | None = None
    pupil_range: tuple | None = None  # raw (bright, dim) readings

    def apply(self, brow, lid, squeeze, gaze, f):
        """(brow, lid, squeeze) refined for one frame of this eye. ``gaze`` is
        the model's own fused gaze (+up), ``f`` this eye's features."""
        brow, lid, squeeze = float(brow), float(lid), float(squeeze)
        d = None if self.adapter is None else self.adapter.delta(None, f)
        if d is not None:
            brow, lid, squeeze = (float(v) for v in sigmoid(logit([brow, lid, squeeze]) + d))
        if self.surface is not None:
            lid = self.surface.apply(lid, gaze)
        return brow, lid, squeeze

    def apply_pupil(self, pupil, present: bool, lid: float):
        """The user's bright..dim range onto PUPIL_BRIGHT..DIM_TARGET, only for
        a present eye whose lid shows the pupil; anything else passes as is (0
        on an absent eye must stay "absent", never "constricted")."""
        if self.pupil_range is None or pupil is None or not present or lid < PUPIL_MIN_LID or not np.isfinite(pupil):
            return pupil
        bright, dim = self.pupil_range
        t = (float(pupil) - bright) / max(dim - bright, PUPIL_MIN_RANGE)
        return float(np.clip(PUPIL_BRIGHT_TARGET + t * (PUPIL_DIM_TARGET - PUPIL_BRIGHT_TARGET), 0.0, 1.0))

    def to_dict(self) -> dict:
        d = {}
        if self.adapter is not None:
            d["adapter"] = self.adapter.to_dict()
        if self.surface is not None:
            d["surface"] = {
                "o": [float(v) for v in self.surface.o],
                "closed": self.surface.closed,
                "wide": self.surface.wide,
            }
        if self.pupil_range is not None:
            d["pupil_range"] = [float(v) for v in self.pupil_range]
        return d

    @classmethod
    def from_dict(cls, d: dict) -> "EyeExpressionRefinement":
        surface = None
        if d.get("surface"):
            s = d["surface"]
            surface = LidSurface(np.asarray(s["o"], dtype=np.float64), float(s["closed"]), float(s["wide"]))
        return cls(
            adapter=ResidualAdapter.from_dict(d["adapter"]) if d.get("adapter") else None,
            surface=surface,
            pupil_range=tuple(d["pupil_range"]) if d.get("pupil_range") else None,
        )


@dataclass
class ExpressionRefinement:
    model: str | None = None
    feat_dim: int | None = None
    eyes: dict = field(default_factory=dict)  # "l" / "r" -> EyeExpressionRefinement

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
        eyes = {k: EyeExpressionRefinement.from_dict(v) for k, v in (d.get("eyes") or {}).items() if k in ("l", "r")}
        return cls(model=d.get("model"), feat_dim=d.get("feat_dim"), eyes=eyes)


# ── captured passes ──────────────────────────────────────────────────────────


@dataclass
class PassRecord:
    """One shared-model pass as the model gave it, before any refinement:
    the 12-vector in app convention (gaze +up), this pass's features or None,
    which eyes were real, the raw pupil pair or None and the tap (2, C, H, W,
    float16) or None."""

    t: float  # time.monotonic()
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
    """{key: [(start, end), ...]} from (time, "capture", key) / (time,
    "captured", key) event pairs (Smart Calib's run events)."""
    windows, open_at = {}, {}
    for t, kind, key in events:
        if kind == "capture":
            open_at[key] = t
        elif kind == "captured" and key in open_at:
            windows.setdefault(key, []).append((open_at.pop(key), t))
    return windows


# ── fitting: gaze ────────────────────────────────────────────────────────────


def invert_mapping(to_tangents, target, start, iterations: int = 30, tol: float = 1e-5):
    """The raw model gaze (x, y) that ``to_tangents(x, y)`` maps onto
    ``target`` (tangents), by damped Gauss-Newton from ``start``. None when it
    does not converge inside the model's range."""
    p = np.clip(np.asarray(start, dtype=np.float64), -0.98, 0.98)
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
        p = np.clip(p - np.clip(step, -0.25, 0.25), -0.98, 0.98)
    f0 = np.asarray(to_tangents(*p), dtype=np.float64)
    return p if float(np.abs(f0 - t).max()) < 1e-3 else None


def _slot_data(frames, slot):
    """(z (n, 2), features (n, d), taps (n, E, C, H, W) or None, keep mask) of
    a gaze slot over PassRecords; frames whose eye(s) are absent or closed are
    dropped. Taps are None unless every kept frame has one."""
    cols = _SLOT_COLUMNS[slot]
    eyes = (0, 1) if slot == "fused" else ((0,) if slot == "mono_l" else (1,))
    keep, Z, Fs, Ts = [], [], [], []
    for fr in frames:
        ok = fr.vec.shape[0] >= cols.stop and fr.feat is not None
        ok = ok and all((fr.valid_l, fr.valid_r)[e] and fr.lid(e) >= GAZE_MIN_LID for e in eyes)
        keep.append(ok)
        if ok:
            Z.append(pre_tanh(fr.vec[cols]))
            Fs.append(np.concatenate([fr.feat[e] for e in eyes]))
            Ts.append(None if fr.tap is None else fr.tap[list(eyes)])
    d = Fs[0].shape[0] if Fs else 0
    taps = None
    if Ts and all(t is not None for t in Ts) and len({t.shape for t in Ts}) == 1:
        taps = np.stack(Ts).astype(np.float32)
    return (
        np.asarray(Z, dtype=np.float64).reshape(-1, 2),
        np.asarray(Fs, dtype=np.float64).reshape(-1, d),
        taps,
        np.asarray(keep, dtype=bool),
    )


def fit_gaze_slot(z, z_target, groups, f, taps=None):
    """One gaze slot: L1 (kept by leaving one dot out), then L3 on top of it
    when taps are given (kept by held-out dot folds). Returns (ResidualAdapter
    or None, SpatialAdapter or None, FitReport)."""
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


def fit_gaze_refinement(dot_frames: dict, dot_targets: dict, slots, model=None, feat_dim=None, tap_shape=None):
    """Fit the session gaze refinement. ``dot_frames`` {dot: [PassRecord]},
    ``dot_targets`` {dot: (raw x, raw y)} the model-space gaze each dot should
    read (see invert_mapping), ``slots`` the gaze slots to fit, ``model`` the
    model file name. Returns (GazeRefinement or None, {slot: FitReport}); the
    state returned is the stored one, read back from its payload."""
    refinement = GazeRefinement(
        model=model_key(model), feat_dim=feat_dim, tap_shape=None if tap_shape is None else tuple(tap_shape)
    )
    reports = {}
    # Dots shown at the same place (the layout repeats the centre) are one
    # target: a held-out target is then never also a training one.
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
            z, f, taps, _ = _slot_data(frames, slot)
            if len(z) < MIN_FRAMES_PER_TARGET:
                continue
            Z.append(z)
            T.append(np.repeat(pre_tanh(target)[None], len(z), 0))
            G.append(np.full(len(z), places[tuple(np.round(np.asarray(target, dtype=np.float64), 6))]))
            F.append(f)
            TP.append(taps)
        if not Z:
            reports[slot] = FitReport("none", math.inf)
            continue
        taps = None
        if tap_shape is not None and all(t is not None and t.shape[2:] == tuple(tap_shape) for t in TP):
            taps = np.concatenate(TP)
        l1, l3, report = fit_gaze_slot(np.concatenate(Z), np.concatenate(T), np.concatenate(G), np.concatenate(F), taps)
        reports[slot] = report
        if l1 is not None:
            refinement.slots[slot] = l1
        if l3 is not None:
            refinement.spatial[slot] = l3
    if not refinement.slots and not refinement.spatial:
        return None, reports
    return GazeRefinement.from_payload(refinement.to_payload()), reports


# ── fitting: expressions ─────────────────────────────────────────────────────


def _chunks(n: int, k: int = EXPR_CHUNKS) -> np.ndarray:
    return np.minimum((np.arange(n) * k) // max(n, 1), k - 1)


def _median(values):
    values = [float(v) for v in values if np.isfinite(v)]
    return float(np.median(values)) if values else None


def fit_expression_eye(step_frames: dict, eye: int):
    """Fit one eye's EyeExpressionRefinement from {step: [PassRecord]}. None
    when there is no usable neutral capture of this eye."""
    base = 3 * eye

    def rows(step):
        return [
            fr for fr in step_frames.get(step, []) if (fr.valid_l if eye == 0 else fr.valid_r) and fr.feat is not None
        ]

    neutral = rows(STEP_NEUTRAL)
    if len(neutral) < 10:
        return None
    vals = {
        step: np.asarray([fr.vec[base : base + 3] for fr in rows(step)], dtype=np.float64).reshape(-1, 3)
        for step in step_frames
    }
    gaze = {
        step: np.asarray([fr.vec[6:8] for fr in rows(step)], dtype=np.float64).reshape(-1, 2) for step in step_frames
    }
    result = EyeExpressionRefinement()

    # Feature adapter: residual targets per step in logits of [brow, lid, squeeze].
    neutral_open = fit_open_lid(vals[STEP_NEUTRAL][:, 1], gaze[STEP_NEUTRAL])
    X, Y, W, G = [], [], [], []
    group = 0
    for step, frames in step_frames.items():
        if step in (STEP_PUPIL_BRIGHT, STEP_PUPIL_DIM):
            continue
        v, g = vals[step], gaze[step]
        if len(v) < MIN_FRAMES_PER_TARGET:
            continue
        target = logit(v)  # positives keep their own reading...
        if step in (STEP_BROW_UP, STEP_BROW_DOWN):
            # ...brows move the brow, never the lid: the lid target is the
            # neutral lid at that gaze.
            target[:, 0] = logit(BROW_UP_TARGET if step == STEP_BROW_UP else BROW_DOWN_TARGET)
            target[:, 1] = logit(np.clip(_lid_basis(g) @ neutral_open, 0.0, 1.0))
        else:
            # ...and lids and squeeze never move the brow.
            target[:, 0] = logit(BROW_NEUTRAL)
        if step == STEP_SQUEEZE:
            target[:, 2] = logit(SQUEEZE_TARGET)
        elif step == STEP_CLOSED and STEP_SQUEEZE in step_frames:
            target[:, 2] = logit(0.02)  # a relaxed close is not a squeeze
        X.append(np.asarray([fr.feat[eye] for fr in rows(step)], dtype=np.float64))
        Y.append(target - logit(v))
        W.append(np.full(len(v), BROW_NEGATIVE_WEIGHT if step in (STEP_BROW_UP, STEP_BROW_DOWN) else 1.0))
        G.append(group + _chunks(len(v)))
        group += EXPR_CHUNKS
    if X:
        Fm, R, Wt, Gr = np.concatenate(X), np.concatenate(Y), np.concatenate(W), np.concatenate(G)
        result.adapter = _fit_expression_adapter(Fm, R, Wt, Gr)

    # The lid surface, on the lid as the adapter leaves it.
    def adapted_lid(step):
        out = []
        for fr in rows(step):
            b, lid, s = fr.vec[base : base + 3]
            if result.adapter is not None:
                d = result.adapter.delta(None, fr.feat[eye])
                if d is not None:
                    lid = float(sigmoid(logit(lid) + d[1]))
            out.append(lid)
        return np.asarray(out, dtype=np.float64)

    lid_n = adapted_lid(STEP_NEUTRAL)
    o = fit_open_lid(lid_n, gaze[STEP_NEUTRAL])
    closed = _median(adapted_lid(STEP_CLOSED)) if rows(STEP_CLOSED) else None
    wide = _median(adapted_lid(STEP_WIDEN)) if rows(STEP_WIDEN) else None
    o_med = float(np.median(lid_n))
    closed = 0.0 if closed is None or closed >= o_med - 0.05 else max(0.0, closed)
    wide = 1.0 if wide is None or wide <= o_med + 0.02 else min(1.0, wide)
    result.surface = LidSurface(o=o, closed=closed, wide=wide)

    # Pupil range, present open eyes only.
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


def _fit_expression_adapter(Fm, R, W, G):
    """Ridge residual on standardized features (intercept free), lambda by
    leaving one capture chunk out; None unless it beats no adapter there."""
    if len(np.unique(G)) < 4:
        return None
    X0 = np.ones((len(Fm), 1))

    def weighted_err(pred, k):
        return float((np.abs(pred - R[k]).mean(1) * W[k]).sum() / W[k].sum())

    none = float(np.mean([weighted_err(np.zeros_like(R[G == g]), G == g) for g in np.unique(G)]))
    best = (math.inf, None)
    for alpha in RIDGE_ALPHAS:
        errs = []
        for g in np.unique(G):
            k = G == g
            mu, sd = _standardize(Fm[~k])
            Ft = (Fm[~k] - mu) / sd
            lam = alpha * float((Ft**2).sum(1).mean() or 1.0)
            B, U = ridge_solve(X0[~k], Ft, R[~k], lam, W[~k])
            pred = np.clip(B[0] + ((Fm[k] - mu) / sd) @ U, -MAX_EXPR_DLOGIT, MAX_EXPR_DLOGIT)
            errs.append(weighted_err(pred, k))
        err = float(np.mean(errs))
        if err < best[0]:
            best = (err, alpha)
    if not best[0] <= KEEP_IF_BELOW * none:
        return None
    mu, sd = _standardize(Fm)
    Fs = (Fm - mu) / sd
    lam = best[1] * float((Fs**2).sum(1).mean() or 1.0)
    B, U = ridge_solve(X0, Fs, R, lam, W)
    return ResidualAdapter(b=B[0], U=U, mu=mu, sd=sd, max_delta=MAX_EXPR_DLOGIT, alpha=best[1])


def fit_expression_refinement(step_frames: dict, model=None, feat_dim=None):
    """Both eyes' expression refinement from {step: [PassRecord]}, or None."""
    out = ExpressionRefinement(model=model, feat_dim=feat_dim)
    for key, eye in (("l", 0), ("r", 1)):
        fitted = fit_expression_eye(step_frames, eye)
        if fitted is not None:
            out.eyes[key] = fitted
    return out if out.eyes else None


# ── the live state a shared NEXT model applies ───────────────────────────────


class NextRefinement:
    """What one shared NEXT session applies to each raw pass, plus the pass
    recorder the calibration runs read. Built by the stereo coordinator; the
    eye threads sync it from the settings, the runner calls process()."""

    def __init__(self, model: str | None = None, feat_dim: int | None = None, tap_shape=None):
        self.model = model
        self.feat_dim = feat_dim
        self.tap_shape = None if tap_shape is None else tuple(tap_shape)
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

    # settings -> state
    def sync(self, settings) -> None:
        """Pick up the stored refinements when the settings objects changed."""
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
        except Exception as exc:  # a damaged entry never stops tracking
            logger.warning("NEXT refinement: ignoring the stored %s refinement (%s).", what, exc)
            return None
        return state

    def matches(self, state) -> bool:
        """A refinement only applies on the model (and output shapes) it was fitted on."""
        if isinstance(state, GazeRefinement):
            same = state.model == self._model_key and (state.feat_dim or None) == (self.feat_dim or None)
            same = same and (not state.spatial or state.tap_shape == self.tap_shape)
        else:
            same = state.model == self.model and (state.feat_dim or None) == (self.feat_dim or None)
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

    # recording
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
        """Record passes and bypass the named refinements meanwhile, so the
        recording is what the model itself read."""
        self.suspend_gaze, self.suspend_expression = gaze, expression
        self.start_recording()
        try:
            yield self
        finally:
            self.suspend_gaze = self.suspend_expression = False
            if self._recording is not None:
                self.stop_recording()

    # per pass
    def process(self, raw, gaze_y_sign: float, feat, valid: dict, pupil, eye_ids=(None, None), tap=None):
        """Refine one raw pass in the model's own convention (gaze Y as the
        export gives it); returns (raw, pupil). Records the unrefined pass first
        while a recording is on. ``tap`` (2, C, H, W) is read only while
        recording or when a spatial adapter applies."""
        raw = np.asarray(raw, dtype=np.float32)
        gaze_state, gaze_ok = self._gaze_entry
        expr_state, expr_ok = self._expr_entry
        gaze_on = gaze_ok and not self.suspend_gaze
        expr_on = expr_ok and not self.suspend_expression
        if self._recording is None and (feat is None or not (gaze_on or expr_on)):
            return raw, pupil
        valid_l = bool(valid.get(eye_ids[0], True))
        valid_r = bool(valid.get(eye_ids[1], True))
        vec = raw.astype(np.float64).copy()
        ys = [7, 9, 11] if vec.shape[0] >= 12 else [7]
        vec[ys] *= gaze_y_sign  # app convention: +up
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
        if feat is None or not (gaze_on or expr_on):
            return raw, pupil
        out = vec.copy()
        base_gaze = vec[6:8].copy()
        if expr_on:
            for key, eye, present in (("l", 0, valid_l), ("r", 1, valid_r)):
                eye_state = expr_state.eyes.get(key)
                if eye_state is None or not present:
                    continue
                b = 3 * eye
                out[b : b + 3] = eye_state.apply(*vec[b : b + 3], base_gaze, feat[eye])
                if pupil_arr is not None:
                    pupil_arr[eye] = eye_state.apply_pupil(pupil_arr[eye], present, float(vec[b + 1]))
        if gaze_on:
            spatial_tap = None if tap is None or not gaze_state.spatial else np.asarray(tap, dtype=np.float32)
            out[6:] = gaze_state.apply(out, feat, valid_l, valid_r, spatial_tap)[6:]
        out[ys] *= gaze_y_sign
        result_pupil = pupil if pupil_arr is None else pupil_arr.astype(np.float32)
        return out.astype(np.float32), result_pupil

    def expression_active(self, eye: int) -> bool:
        """Whether this eye's lid surface replaces Smart Calib's lid anchor."""
        state, ok = self._expr_entry
        eye_state = None if state is None else state.eyes.get("l" if eye == 0 else "r")
        return eye_state is not None and eye_state.surface is not None and not self.suspend_expression and ok


# ── expression capture sequence ──────────────────────────────────────────────


@dataclass(frozen=True)
class CaptureStep:
    name: str
    text_key: str  # lang key shown in the headset
    dot: tuple = (0.0, 0.0)
    settle_s: float = 1.6
    capture_s: float = 1.6


# Neutral at several gaze points so o(g) can follow the gaze.
NEUTRAL_DOTS = ((0.0, 0.0), (-0.5, 0.0), (0.5, 0.0), (0.0, 0.5), (0.0, -0.5))


def expression_steps(pupil: bool = False, squeeze: bool = True) -> tuple:
    steps = [
        CaptureStep(STEP_NEUTRAL, "refine.neutral", dot, settle_s=1.2 if i else 2.5, capture_s=1.2)
        for i, dot in enumerate(NEUTRAL_DOTS)
    ]
    steps += [
        CaptureStep(STEP_CLOSED, "refine.closed"),
        CaptureStep(STEP_WIDEN, "refine.widen"),
        CaptureStep(STEP_SQUINT, "refine.squint"),
        CaptureStep(STEP_BROW_UP, "refine.brow_up"),
        CaptureStep(STEP_BROW_DOWN, "refine.brow_down"),
    ]
    if squeeze:
        steps.insert(len(NEUTRAL_DOTS) + 1, CaptureStep(STEP_SQUEEZE, "refine.squeeze"))
    if pupil:
        steps += [
            CaptureStep(STEP_PUPIL_BRIGHT, "refine.pupil_bright", settle_s=4.0, capture_s=2.0),
            CaptureStep(STEP_PUPIL_DIM, "refine.pupil_dim", settle_s=4.0, capture_s=2.0),
        ]
    return tuple(steps)


class ExpressionCaptureController:
    """The expression capture as a state machine over time: each step shows
    its prompt and dot, waits ``settle_s`` for the face to get there, then
    captures for ``capture_s``. tick(now) returns the actions due (for the
    overlay) and the capture windows build up in ``windows``."""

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
                self.phase, self.phase_started = self.SETTLE, now
            elif self.phase == self.SETTLE:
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
        """{step name: [PassRecord]} of the recorded frames inside each window."""
        out = {}
        for name, windows in self.windows.items():
            for start, end in windows:
                out.setdefault(name, []).extend(frames_between(frames, start, end))
        return out
