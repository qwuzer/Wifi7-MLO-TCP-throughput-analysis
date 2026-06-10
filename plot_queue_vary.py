#!/usr/bin/env python3
"""
plot_queue_vary.py – Produce queue-variation comparison plots for Flow 0.
Run from ns-3-dev root:
    python3 scratch/plot_queue_vary.py
"""
import os
import numpy as np
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

VARDIR = "scratch/queue_vary"

CONFIGS = [
    ("q5_5_q6_200",  "QS5=5 / QS6=200",  "tab:red"),
    ("q5_20_q6_20",  "QS5=20 / QS6=20",  "tab:blue"),
    ("q5_200_q6_5",  "QS5=200 / QS6=5",  "tab:green"),
]

def load(path):
    if not os.path.exists(path):
        return np.array([]), np.array([])
    rows = []
    with open(path) as f:
        for line in f:
            p = line.split()
            if len(p) >= 2:
                try:
                    rows.append((float(p[0]), float(p[1])))
                except ValueError:
                    pass
    if not rows:
        return np.array([]), np.array([])
    t, v = zip(*rows)
    return np.array(t), np.array(v)

# ── 1. CWND / time comparison ─────────────────────────────────────────────────
fig, ax = plt.subplots(figsize=(11, 5))
for key, label, color in CONFIGS:
    t, v = load(os.path.join(VARDIR, f"flow0-cwnd-{key}.dat"))
    if len(t):
        ax.plot(t, v / 1024, label=label, color=color, linewidth=0.9, alpha=0.85)
ax.set_xlabel("Time (s)")
ax.set_ylabel("CWND (KB)")
ax.set_title("Flow 0 CWND vs Time – Queue Size Variation")
ax.legend()
ax.grid(True, alpha=0.3)
fig.tight_layout()
fig.savefig("queue_vary_cwnd.png", dpi=150)
print("saved queue_vary_cwnd.png")
plt.close(fig)

# ── 2. Throughput / time comparison ───────────────────────────────────────────
fig, ax = plt.subplots(figsize=(11, 5))
for key, label, color in CONFIGS:
    t, v = load(os.path.join(VARDIR, f"flow0-tput-{key}.dat"))
    if len(t):
        ax.step(t, v, where="post", label=label, color=color, linewidth=1.3)
ax.set_xlabel("Time (s)")
ax.set_ylabel("Throughput (Mbps)")
ax.set_title("Flow 0 Throughput vs Time – Queue Size Variation")
ax.legend()
ax.grid(True, alpha=0.3)
fig.tight_layout()
fig.savefig("queue_vary_tput.png", dpi=150)
print("saved queue_vary_tput.png")
plt.close(fig)

# ── 3. Cumulative drops / time comparison ─────────────────────────────────────
fig, ax = plt.subplots(figsize=(11, 5))
for key, label, color in CONFIGS:
    t, v = load(os.path.join(VARDIR, f"node5-drops-{key}.dat"))
    if len(t):
        ax.step(t, v, where="post", label=label, color=color, linewidth=1.3)
ax.set_xlabel("Time (s)")
ax.set_ylabel("Cumulative Drops (Node5)")
ax.set_title("Node5 Packet Drops vs Time – Queue Size Variation")
ax.legend()
ax.grid(True, alpha=0.3)
fig.tight_layout()
fig.savefig("queue_vary_drops.png", dpi=150)
print("saved queue_vary_drops.png")
plt.close(fig)
