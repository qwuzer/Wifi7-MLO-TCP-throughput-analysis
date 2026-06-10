#!/usr/bin/env python3
"""
plot_hw2.py  –  Plot results from dumbbell-hw2 simulation.

Usage (run from the ns-3-dev root after ./ns3 run dumbbell-hw2):
    python3 scratch/plot_hw2.py [--datadir <path>]

Produces:
    throughput_time.png      – throughput/time for all 3 flows
    cwnd_time.png            – cwnd/time for all 3 flows
    drops_time.png           – cumulative packet drops/time (Node5 & Node6)
    flow0_tput_vs_cwnd.png   – throughput vs cwnd for Flow 0
    flow0_drops_vs_cwnd.png  – packet drops vs cwnd for Flow 0
"""

import argparse
import os
import numpy as np
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

# ── helpers ───────────────────────────────────────────────────────────────────

def load(path):
    """Return (time_array, value_array) or ([], []) if file missing/empty."""
    if not os.path.exists(path):
        print(f"  [warn] {path} not found")
        return np.array([]), np.array([])
    data = []
    with open(path) as f:
        for line in f:
            parts = line.split()
            if len(parts) >= 2:
                try:
                    data.append((float(parts[0]), float(parts[1])))
                except ValueError:
                    pass
    if not data:
        return np.array([]), np.array([])
    t, v = zip(*data)
    return np.array(t), np.array(v)


def interp_at(ref_t, ref_v, query_t):
    """Interpolate ref_v(ref_t) at query_t values (clamp to boundaries)."""
    if len(ref_t) == 0:
        return np.zeros_like(query_t)
    return np.interp(query_t, ref_t, ref_v,
                     left=ref_v[0] if len(ref_v) else 0,
                     right=ref_v[-1] if len(ref_v) else 0)


# ── 1. throughput / time ──────────────────────────────────────────────────────

def plot_throughput_time(datadir, out="throughput_time.png"):
    fig, ax = plt.subplots(figsize=(10, 5))
    labels  = ["Flow 0 (N1→N3)", "Flow 1 (N2→N3)", "Flow 2 (N2→N4)"]
    colors  = ["tab:blue", "tab:orange", "tab:green"]
    start_t = [1.0, 15.0, 15.0]

    for i in range(3):
        t, v = load(os.path.join(datadir, f"flow{i}-throughput.dat"))
        if len(t):
            ax.step(t, v, where="post", label=labels[i], color=colors[i])
        ax.axvline(start_t[i], color=colors[i], linestyle="--", alpha=0.4)

    ax.set_xlabel("Time (s)")
    ax.set_ylabel("Throughput (Mbps)")
    ax.set_title("Throughput vs Time")
    ax.legend()
    ax.grid(True, alpha=0.3)
    fig.tight_layout()
    fig.savefig(os.path.join(datadir, out), dpi=150)
    print(f"  saved {out}")
    plt.close(fig)


# ── 2. cwnd / time ────────────────────────────────────────────────────────────

def plot_cwnd_time(datadir, out="cwnd_time.png"):
    fig, ax = plt.subplots(figsize=(10, 5))
    labels = ["Flow 0 (N1→N3)", "Flow 1 (N2→N3)", "Flow 2 (N2→N4)"]
    colors = ["tab:blue", "tab:orange", "tab:green"]

    for i in range(3):
        t, v = load(os.path.join(datadir, f"flow{i}-cwnd.dat"))
        if len(t):
            v_kb = v / 1024
            ax.plot(t, v_kb, label=labels[i], color=colors[i], linewidth=0.8)

    ax.set_xlabel("Time (s)")
    ax.set_ylabel("Congestion Window (KB)")
    ax.set_title("CWND vs Time")
    ax.legend()
    ax.grid(True, alpha=0.3)
    fig.tight_layout()
    fig.savefig(os.path.join(datadir, out), dpi=150)
    print(f"  saved {out}")
    plt.close(fig)


# ── 3. packet drops / time ────────────────────────────────────────────────────

def plot_drops_time(datadir, out="drops_time.png"):
    fig, ax = plt.subplots(figsize=(10, 5))

    for node, color in [("node5", "tab:red"), ("node6", "tab:purple")]:
        t, v = load(os.path.join(datadir, f"{node}-drops.dat"))
        if len(t):
            ax.step(t, v, where="post", label=f"{node} drops", color=color)

    ax.set_xlabel("Time (s)")
    ax.set_ylabel("Cumulative Packet Drops")
    ax.set_title("Packet Drops vs Time")
    ax.legend()
    ax.grid(True, alpha=0.3)
    fig.tight_layout()
    fig.savefig(os.path.join(datadir, out), dpi=150)
    print(f"  saved {out}")
    plt.close(fig)


# ── 4 & 5. Flow 0: throughput/cwnd and drops/cwnd ────────────────────────────

def plot_flow0_vs_cwnd(datadir):
    t_tput, v_tput = load(os.path.join(datadir, "flow0-throughput.dat"))
    t_cwnd, v_cwnd = load(os.path.join(datadir, "flow0-cwnd.dat"))
    t_drop, v_drop = load(os.path.join(datadir, "node5-drops.dat"))

    if not len(t_cwnd):
        print("  [warn] No cwnd data for flow 0 – skipping cwnd plots")
        return

    # ── 4. throughput vs cwnd ──
    if len(t_tput):
        # sample cwnd at throughput measurement times
        cwnd_at_tput = interp_at(t_cwnd, v_cwnd / 1024, t_tput)  # KB

        fig, ax = plt.subplots(figsize=(8, 5))
        ax.scatter(cwnd_at_tput, v_tput, s=20, alpha=0.7, color="tab:blue")
        ax.set_xlabel("CWND (KB)")
        ax.set_ylabel("Throughput (Mbps)")
        ax.set_title("Flow 0: Throughput vs CWND")
        ax.grid(True, alpha=0.3)
        fig.tight_layout()
        fig.savefig(os.path.join(datadir, "flow0_tput_vs_cwnd.png"), dpi=150)
        print("  saved flow0_tput_vs_cwnd.png")
        plt.close(fig)

    # ── 5. drops vs cwnd ──
    if len(t_drop):
        # sample cwnd at drop event times
        cwnd_at_drop = interp_at(t_cwnd, v_cwnd / 1024, t_drop)  # KB

        fig, ax = plt.subplots(figsize=(8, 5))
        ax.scatter(cwnd_at_drop, v_drop, s=10, alpha=0.6, color="tab:red")
        ax.set_xlabel("CWND (KB)")
        ax.set_ylabel("Cumulative Drops (Node5)")
        ax.set_title("Flow 0: Packet Drops vs CWND")
        ax.grid(True, alpha=0.3)
        fig.tight_layout()
        fig.savefig(os.path.join(datadir, "flow0_drops_vs_cwnd.png"), dpi=150)
        print("  saved flow0_drops_vs_cwnd.png")
        plt.close(fig)


# ── entry point ───────────────────────────────────────────────────────────────

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--datadir", default=".",
                    help="Directory containing .dat files (default: current dir)")
    args = ap.parse_args()
    d = args.datadir

    print(f"Reading data from: {os.path.abspath(d)}")
    plot_throughput_time(d)
    plot_cwnd_time(d)
    plot_drops_time(d)
    plot_flow0_vs_cwnd(d)
    print("Done.")


if __name__ == "__main__":
    main()
