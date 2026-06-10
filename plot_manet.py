#!/usr/bin/env python3
"""
plot_manet.py – Visualise results from manet-olsr simulation.

Run from ns-3-dev root:
    python3 scratch/plot_manet.py

Produces:
    manet_bytes_vs_time.png   – Cumulative bytes received at Node3 + Node2 position
    manet_pcap_timeline.png   – Node2 packet reception (PCAP) vs mobility phases
    manet_combined.png        – Side-by-side summary figure
"""

import os
import subprocess
import numpy as np
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.patches as mpatches

# ── helpers ───────────────────────────────────────────────────────────────────

def load(path):
    if not os.path.exists(path):
        print(f"  [warn] {path} not found"); return np.array([]), np.array([])
    rows = []
    with open(path) as f:
        for line in f:
            parts = line.split()
            if len(parts) >= 2:
                try: rows.append(tuple(float(x) for x in parts[:2]))
                except ValueError: pass
    if not rows: return np.array([]), np.array([])
    t, v = zip(*rows); return np.array(t), np.array(v)

def load3(path):
    """Load file with 3 columns."""
    if not os.path.exists(path):
        return np.array([]), np.array([]), np.array([])
    rows = []
    with open(path) as f:
        for line in f:
            parts = line.split()
            if len(parts) >= 3:
                try: rows.append((float(parts[0]), float(parts[1]), float(parts[2])))
                except ValueError: pass
    if not rows: return np.array([]), np.array([]), np.array([])
    t, x, y = zip(*rows); return np.array(t), np.array(x), np.array(y)

# ── Mobility phase shading ─────────────────────────────────────────────────────
PHASE_COLORS = {
    "No route\n(out of range)":    ("#ffcccc", (1.0,  22.0)),
    "OLSR\nconvergence":           ("#fff4cc", (22.0, 26.53)),
    "Relay active\n(data flows)":  ("#ccffcc", (26.53, 35.41)),
    "Route lost\n(out of range)":  ("#ffcccc", (35.41, 60.0)),
}

def shade_phases(ax, ymin, ymax):
    colors = ["#ffcccc", "#fff4cc", "#ccffcc", "#ffcccc"]
    spans  = [(1.0, 22.0), (22.0, 26.53), (26.53, 35.41), (35.41, 60.0)]
    labels = ["No route", "OLSR convergence", "Relay active", "Route lost"]
    for (x0, x1), color, label in zip(spans, colors, labels):
        ax.axvspan(x0, x1, alpha=0.25, color=color, label=label)

# ── Figure 1: Bytes received vs time + Node2 Y-position ───────────────────────

def plot_bytes_vs_time():
    t_rx, v_rx     = load("node3-rx.dat")
    t_pos, _, y_pos = load3("node2-position.dat")

    fig, (ax1, ax2) = plt.subplots(2, 1, figsize=(12, 7), sharex=True,
                                   gridspec_kw={"height_ratios": [2, 1]})
    fig.suptitle("MANET-OLSR: Data Delivery vs Node2 Mobility", fontsize=13, fontweight="bold")

    # — Top: cumulative bytes at Node3 —
    shade_phases(ax1, 0, 50000)

    # Build step plot including zeros before/after
    t_full = np.concatenate([[0], t_rx, [60]])
    v_full = np.concatenate([[0], v_rx, [v_rx[-1] if len(v_rx) else 0]])
    ax1.step(t_full, v_full / 1024, where="post",
             color="tab:blue", linewidth=2, label="Bytes received at Node3")

    # Annotate key events
    ax1.axvline(22.0,  color="darkorange", linestyle="--", linewidth=1.5, label="Node2 arrives (t=22s)")
    ax1.axvline(26.53, color="green",      linestyle="--", linewidth=1.5, label="1st packet at Node3 (t=26.5s)")
    ax1.axvline(35.0,  color="red",        linestyle="--", linewidth=1.5, label="Node2 starts leaving (t=35s)")
    ax1.axvline(35.41, color="darkred",    linestyle=":",  linewidth=1.5, label="Last packet (t=35.4s)")

    ax1.set_ylabel("Cumulative Bytes Received (KB)", fontsize=11)
    ax1.legend(fontsize=8, loc="upper left")
    ax1.grid(True, alpha=0.3)
    ax1.set_ylim(bottom=-1)

    # — Bottom: Node2 Y-position —
    ax2.plot(t_pos, y_pos, color="tab:purple", linewidth=2, label="Node2 Y-position")
    ax2.axhline(0,    color="green",  linestyle="--", alpha=0.7, label="Relay position (y=0)")
    ax2.axhline(-500, color="gray",   linestyle=":",  alpha=0.7, label="Out-of-range position (y=−500)")
    ax2.axhline(-146, color="orange", linestyle="--", alpha=0.5, label="Range boundary (y≈−146 m)")

    ax2.fill_between(t_pos, y_pos, -500,
                     where=(y_pos > -300), alpha=0.15, color="green", label="Within relay range")

    ax2.set_xlabel("Simulation Time (s)", fontsize=11)
    ax2.set_ylabel("Node2 Y-position (m)", fontsize=11)
    ax2.set_ylim(-620, 80)
    ax2.legend(fontsize=8, loc="lower right")
    ax2.grid(True, alpha=0.3)
    ax2.set_xlim(0, 60)

    plt.tight_layout()
    fig.savefig("manet_bytes_vs_time.png", dpi=150)
    print("  saved manet_bytes_vs_time.png")
    plt.close(fig)


# ── Figure 2: PCAP timeline at Node2 ─────────────────────────────────────────

def plot_pcap_timeline():
    # Read pcap-udp.dat (per-second counts) and pcap-olsr.dat if available
    t_udp, v_udp = load("node2-pcap-udp.dat")

    # Build full timeline (0..59), filling missing seconds with 0
    t_full = np.arange(0, 60)
    v_full = np.zeros(60)
    for ti, vi in zip(t_udp.astype(int), v_udp):
        if 0 <= ti < 60:
            v_full[ti] = vi

    fig, ax = plt.subplots(figsize=(12, 5))
    fig.suptitle("Node2 WiFi PCAP: UDP Packet Reception Timeline vs Mobility",
                 fontsize=13, fontweight="bold")

    shade_phases(ax, 0, 25)

    ax.bar(t_full, v_full, width=0.8, color="tab:blue", alpha=0.8,
           label="UDP frames at Node2 (per second)")

    # Mobility event lines
    ax.axvline(20.0,  color="purple",   linestyle="--", linewidth=1.5,
               label="Node2 starts moving (t=20s)")
    ax.axvline(22.0,  color="darkorange", linestyle="--", linewidth=1.5,
               label="Node2 arrives at relay (t=22s)")
    ax.axvline(26.53, color="green",    linestyle="--", linewidth=1.5,
               label="First UDP data (t=26.5s)")
    ax.axvline(35.0,  color="red",      linestyle="--", linewidth=1.5,
               label="Node2 starts leaving (t=35s)")
    ax.axvline(35.41, color="darkred",  linestyle=":",  linewidth=1.5,
               label="Last UDP data (t=35.4s)")

    # Annotations
    ax.annotate("OLSR handshake\n(4.5 s convergence)",
                xy=(24.3, 2), xytext=(17, 18),
                arrowprops=dict(arrowstyle="->", color="darkorange"),
                fontsize=9, color="darkorange", ha="center")

    ax.annotate("2×10=20 frames/s:\nNode1→Node2 + Node2→Node3",
                xy=(30, 20), xytext=(30, 22.5),
                fontsize=8.5, ha="center", color="tab:blue",
                bbox=dict(boxstyle="round,pad=0.3", fc="white", alpha=0.8))

    ax.annotate("Node2 exits range\n→ no more frames",
                xy=(36, 0.5), xytext=(44, 10),
                arrowprops=dict(arrowstyle="->", color="red"),
                fontsize=9, color="darkred", ha="center")

    ax.set_xlabel("Simulation Time (s)", fontsize=11)
    ax.set_ylabel("UDP Frames Captured at Node2 (per second)", fontsize=11)
    ax.set_ylim(0, 26)
    ax.set_xlim(0, 60)

    # Phase legend patches
    patches = [
        mpatches.Patch(color="#ffcccc", alpha=0.5, label="No route (out of range)"),
        mpatches.Patch(color="#fff4cc", alpha=0.5, label="OLSR convergence"),
        mpatches.Patch(color="#ccffcc", alpha=0.5, label="Relay active (data flows)"),
    ]
    handles, lbls = ax.get_legend_handles_labels()
    ax.legend(handles=handles + patches, fontsize=8, loc="upper right", ncol=2)
    ax.grid(True, alpha=0.3, axis="y")

    plt.tight_layout()
    fig.savefig("manet_pcap_timeline.png", dpi=150)
    print("  saved manet_pcap_timeline.png")
    plt.close(fig)


# ── Figure 3: Network diagram ─────────────────────────────────────────────────

def plot_network_diagram():
    fig, axes = plt.subplots(1, 3, figsize=(14, 5))
    fig.suptitle("MANET Topology — Three Phases", fontsize=13, fontweight="bold")

    phases = [
        ("Phase 1: t = 1–22 s\n(Node2 out of range)",
         [(0,0), (2.75,-5), (5.5,0)],
         [False, False, False],
         "No delivery"),
        ("Phase 2/3: t = 22–35 s\n(Node2 acts as relay)",
         [(0,0), (2.75,0), (5.5,0)],
         [True,  True,  True],
         "Delivery: 90 pkts"),
        ("Phase 4: t > 35 s\n(Node2 out of range again)",
         [(0,0), (2.75,-5), (5.5,0)],
         [False, False, False],
         "No delivery"),
    ]

    for ax, (title, positions, links, result) in zip(axes, phases):
        ax.set_xlim(-1, 6.5); ax.set_ylim(-7, 2)
        ax.set_aspect("equal"); ax.axis("off")
        ax.set_title(title, fontsize=10, fontweight="bold")

        labels = ["Node1\n(10.0.0.1)", "Node2\n(relay)", "Node3\n(10.0.0.3)"]
        colors = ["tab:blue", "tab:orange", "tab:green"]

        # Draw range circles (radius ≈ 1.5 units = 300 m)
        for i, (x, y) in enumerate(positions):
            circle = plt.Circle((x, y), 1.45, color=colors[i], fill=False,
                                 linestyle="--", alpha=0.25, linewidth=1.5)
            ax.add_patch(circle)

        # Draw links
        if links[0] and links[1]:
            ax.plot([positions[0][0], positions[1][0]],
                    [positions[0][1], positions[1][1]],
                    "g-", linewidth=2.5, zorder=1)
        if links[1] and links[2]:
            ax.plot([positions[1][0], positions[2][0]],
                    [positions[1][1], positions[2][1]],
                    "g-", linewidth=2.5, zorder=1)

        # Draw nodes
        for i, (x, y) in enumerate(positions):
            ax.scatter(x, y, s=300, color=colors[i], zorder=5)
            ax.text(x, y + 0.7, labels[i], ha="center", va="bottom",
                    fontsize=8.5, color=colors[i], fontweight="bold")

        # Result box
        col = "green" if "90" in result else "red"
        ax.text(2.75, -6.5, result, ha="center", va="center",
                fontsize=10, color=col, fontweight="bold",
                bbox=dict(boxstyle="round,pad=0.4", fc="white",
                          ec=col, linewidth=1.5))

    plt.tight_layout()
    fig.savefig("manet_topology_phases.png", dpi=150)
    print("  saved manet_topology_phases.png")
    plt.close(fig)


# ── entry ─────────────────────────────────────────────────────────────────────

if __name__ == "__main__":
    print("Generating MANET plots...")
    plot_bytes_vs_time()
    plot_pcap_timeline()
    plot_network_diagram()
    print("Done.")
