#!/usr/bin/env python3
"""
sweep_wifi_channels.py
======================
Sweeps distance, TX power, and node height across multiple propagation models
using the wifi-channels ns-3 simulation.

Outputs:
  wifi_channels_results.csv        -- all raw RESULT data
  pdr_vs_distance.png              -- PDR vs distance for all 7 models
  pdr_vs_distance_zoom.png         -- zoomed version (0-200 m)
  pdr_vs_txpower.png               -- PDR vs TX power (friis + logdist3, d=100m)
  pdr_vs_height.png                -- PDR vs node height (tworay, d=100m)
  pdr_vs_height_near.png           -- PDR vs node height (tworay, d=30m) -- near-field fading
"""

import subprocess, os, csv, itertools, sys
from pathlib import Path
import numpy as np
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.ticker as ticker

# ── paths ─────────────────────────────────────────────────────────────────────
SCRIPT_DIR = Path(__file__).parent
ROOT       = SCRIPT_DIR.parent
BINARY     = ROOT / "build/scratch/ns3-dev-wifi-channels-default"
OUT_DIR    = ROOT                  # put output in project root next to reports
CSV_FILE   = OUT_DIR / "wifi_channels_results.csv"

if not BINARY.exists():
    sys.exit(f"Binary not found: {BINARY}\nRun: ./ns3 build wifi-channels")

# ── helper to run one simulation ──────────────────────────────────────────────
def run_sim(model, distance, tx_power=16.0, node_height=1.5, sim_time=None):
    """Return (sent, recv, pdr) for given parameters."""
    # Nakagami needs longer simTime for statistics to stabilise
    if sim_time is None:
        sim_time = 10.0 if model == "nakagami" else 5.0
    cmd = [
        str(BINARY),
        f"--model={model}",
        f"--distance={distance}",
        f"--txPower={tx_power}",
        f"--nodeHeight={node_height}",
        f"--simTime={sim_time}",
    ]
    result = subprocess.run(cmd, capture_output=True, text=True)
    for line in result.stdout.splitlines():
        if line.startswith("RESULT"):
            parts = line.split()
            # RESULT model dist txPow height sent recv pdr
            return int(parts[5]), int(parts[6]), float(parts[7])
    return 0, 0, 0.0

# ── sweep configuration ───────────────────────────────────────────────────────
MODELS = [
    "friis",
    "logdist2",
    "logdist3",
    "logdist4",
    "tworay",
    "threelogdist",
    "nakagami",
]

# Per-model max useful distance (beyond this PDR stays 0)
MODEL_MAX_DIST = {
    "friis":        500,
    "logdist2":     500,
    "logdist3":     200,
    "logdist4":      80,
    "tworay":       300,
    "threelogdist": 400,
    "nakagami":     150,
}

MODEL_COLORS = {
    "friis":        "#1f77b4",
    "logdist2":     "#aec7e8",
    "logdist3":     "#ff7f0e",
    "logdist4":     "#d62728",
    "tworay":       "#2ca02c",
    "threelogdist": "#9467bd",
    "nakagami":     "#8c564b",
}

MODEL_LABELS = {
    "friis":        "Friis (free-space)",
    "logdist2":     "Log-distance n=2",
    "logdist3":     "Log-distance n=3",
    "logdist4":     "Log-distance n=4",
    "tworay":       "Two-Ray Ground",
    "threelogdist": "Three-segment log-dist",
    "nakagami":     "Log-dist n=3 + Nakagami",
}

# Distance grid: fine near origin, coarser at longer range
def dist_grid(dmax, n_fine=20, fine_end=50):
    pts = list(range(1, min(fine_end, dmax) + 1, max(1, fine_end // n_fine)))
    coarse_step = max(5, (dmax - fine_end) // 30)
    pts += list(range(fine_end + coarse_step, dmax + 1, coarse_step))
    if dmax not in pts:
        pts.append(dmax)
    return sorted(set(pts))

# TX power sweep (Friis and LogDist3 at d=100 m)
TX_POWERS  = list(range(0, 21, 2))          # 0..20 dBm in steps of 2
HEIGHT_MOD = "tworay"
# Node-height sweep (TwoRay)  at two distances
HEIGHTS_D100  = [0.1, 0.5, 1.0, 1.5, 2.0, 3.0, 5.0, 8.0, 10.0, 15.0, 20.0]
HEIGHTS_D30   = [0.1, 0.5, 1.0, 1.5, 2.0, 3.0, 5.0, 8.0, 10.0, 15.0, 20.0]

# ── collect / cache all results ───────────────────────────────────────────────
rows = []  # each row: dict with all params + results

def collect(model, distance, tx_power=16.0, node_height=1.5,
            sweep_type="distance"):
    sent, recv, pdr = run_sim(model, distance, tx_power, node_height)
    rows.append({
        "sweep_type": sweep_type,
        "model":      model,
        "distance":   distance,
        "tx_power":   tx_power,
        "node_height":node_height,
        "sent":       sent,
        "recv":       recv,
        "pdr":        pdr,
    })
    return pdr

print("=== Distance sweep ===")
dist_data = {}   # model -> list of (dist, pdr)
for model in MODELS:
    dmax  = MODEL_MAX_DIST[model]
    dlist = dist_grid(dmax)
    dist_data[model] = []
    for d in dlist:
        pdr = collect(model, d, sweep_type="distance")
        dist_data[model].append((d, pdr))
        print(f"  {model:15s}  d={d:5.0f} m  PDR={pdr:.3f}")

print("\n=== TX-power sweep (d=100 m) ===")
txp_data = {}    # model -> list of (txpow, pdr)
for model in ["friis", "logdist3"]:
    txp_data[model] = []
    for tp in TX_POWERS:
        pdr = collect(model, 100.0, tx_power=tp, sweep_type="txpower")
        txp_data[model].append((tp, pdr))
        print(f"  {model:15s}  txPow={tp:4.0f} dBm  PDR={pdr:.3f}")

print("\n=== Node-height sweep (TwoRay) ===")
height_data_100 = []
height_data_30  = []
for h in HEIGHTS_D100:
    pdr = collect(HEIGHT_MOD, 100.0, node_height=h, sweep_type="height_100")
    height_data_100.append((h, pdr))
    print(f"  tworay  d=100m  h={h:5.1f} m  PDR={pdr:.3f}")
for h in HEIGHTS_D30:
    pdr = collect(HEIGHT_MOD, 30.0, node_height=h, sweep_type="height_30")
    height_data_30.append((h, pdr))
    print(f"  tworay  d= 30m  h={h:5.1f} m  PDR={pdr:.3f}")

# ── save CSV ──────────────────────────────────────────────────────────────────
fieldnames = ["sweep_type","model","distance","tx_power","node_height",
              "sent","recv","pdr"]
with open(CSV_FILE, "w", newline="") as f:
    w = csv.DictWriter(f, fieldnames=fieldnames)
    w.writeheader()
    w.writerows(rows)
print(f"\nCSV saved: {CSV_FILE}")

# ── plotting helpers ──────────────────────────────────────────────────────────
def save(fig, name):
    path = OUT_DIR / name
    fig.savefig(path, dpi=150, bbox_inches="tight")
    plt.close(fig)
    print(f"Saved: {path}")

# ── Plot 1: PDR vs distance, all models (full range) ─────────────────────────
fig, ax = plt.subplots(figsize=(10, 6))
for model in MODELS:
    xs = [d for d, _ in dist_data[model]]
    ys = [p for _, p in dist_data[model]]
    ax.plot(xs, ys, "o-", color=MODEL_COLORS[model],
            label=MODEL_LABELS[model], linewidth=1.8, markersize=4)
ax.set_xlabel("Node separation (m)", fontsize=12)
ax.set_ylabel("Packet Delivery Ratio (PDR)", fontsize=12)
ax.set_title("PDR vs Distance — all propagation models\n"
             "(802.11b, 3 Mbps offered, TX=16 dBm, h=1.5 m)", fontsize=12)
ax.set_xlim(left=0)
ax.set_ylim(-0.05, 1.05)
ax.yaxis.set_major_formatter(ticker.PercentFormatter(xmax=1))
ax.legend(loc="upper right", fontsize=9)
ax.grid(True, alpha=0.3)
save(fig, "pdr_vs_distance.png")

# ── Plot 2: PDR vs distance, zoomed 0-200 m ──────────────────────────────────
fig, ax = plt.subplots(figsize=(10, 6))
for model in MODELS:
    xs = [d for d, _ in dist_data[model] if d <= 200]
    ys = [p for d, p in dist_data[model] if d <= 200]
    if xs:
        ax.plot(xs, ys, "o-", color=MODEL_COLORS[model],
                label=MODEL_LABELS[model], linewidth=1.8, markersize=4)
ax.set_xlabel("Node separation (m)", fontsize=12)
ax.set_ylabel("Packet Delivery Ratio (PDR)", fontsize=12)
ax.set_title("PDR vs Distance (0–200 m) — all propagation models\n"
             "(802.11b, 3 Mbps offered, TX=16 dBm, h=1.5 m)", fontsize=12)
ax.set_xlim(0, 200)
ax.set_ylim(-0.05, 1.05)
ax.yaxis.set_major_formatter(ticker.PercentFormatter(xmax=1))
ax.legend(loc="upper right", fontsize=9)
ax.grid(True, alpha=0.3)
save(fig, "pdr_vs_distance_zoom.png")

# ── Plot 3: PDR vs TX power ───────────────────────────────────────────────────
fig, ax = plt.subplots(figsize=(8, 5))
for model in ["friis", "logdist3"]:
    xs = [t for t, _ in txp_data[model]]
    ys = [p for _, p in txp_data[model]]
    ax.plot(xs, ys, "o-", color=MODEL_COLORS[model],
            label=MODEL_LABELS[model], linewidth=2, markersize=6)
ax.set_xlabel("TX Power (dBm)", fontsize=12)
ax.set_ylabel("Packet Delivery Ratio (PDR)", fontsize=12)
ax.set_title("PDR vs TX Power (d=100 m, h=1.5 m)\n"
             "Friis vs Log-distance n=3", fontsize=12)
ax.set_xlim(TX_POWERS[0] - 1, TX_POWERS[-1] + 1)
ax.set_ylim(-0.05, 1.05)
ax.yaxis.set_major_formatter(ticker.PercentFormatter(xmax=1))
ax.legend(fontsize=10)
ax.grid(True, alpha=0.3)
save(fig, "pdr_vs_txpower.png")

# ── Plot 4: PDR vs node height (TwoRay, d=100 m and d=30 m) ──────────────────
fig, axes = plt.subplots(1, 2, figsize=(12, 5), sharey=True)
for ax, data, dist_label in zip(
        axes,
        [height_data_100, height_data_30],
        ["d = 100 m", "d = 30 m"]):
    xs = [h for h, _ in data]
    ys = [p for _, p in data]
    ax.plot(xs, ys, "s-", color=MODEL_COLORS["tworay"],
            linewidth=2, markersize=6)
    ax.set_xlabel("Node height above ground (m)", fontsize=11)
    ax.set_ylabel("Packet Delivery Ratio (PDR)", fontsize=11)
    ax.set_title(f"PDR vs Node Height — Two-Ray Ground\n({dist_label}, TX=16 dBm)",
                 fontsize=11)
    ax.set_ylim(-0.05, 1.05)
    ax.yaxis.set_major_formatter(ticker.PercentFormatter(xmax=1))
    ax.grid(True, alpha=0.3)
fig.tight_layout()
save(fig, "pdr_vs_height.png")

print("\nAll plots saved. Done.")
