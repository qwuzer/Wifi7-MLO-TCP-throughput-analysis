#!/usr/bin/env python3
"""
plot_rts_cts.py – Visualise RTS/CTS vs no-RTS/CTS comparison for 5x5 grid MANET.
Run from ns-3-dev root:   python3 scratch/plot_rts_cts.py
"""

import os
import numpy as np
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.colors as mcolors
from matplotlib.patches import FancyArrowPatch
import matplotlib.patches as mpatches

# ── helpers ───────────────────────────────────────────────────────────────────

def load_flow_stats(path):
    """Returns list of dicts, one per flow."""
    rows = []
    with open(path) as f:
        headers = f.readline().strip().split('\t')
        for line in f:
            parts = line.strip().split('\t')
            if len(parts) == len(headers):
                rows.append(dict(zip(headers, parts)))
    return rows

def load_phy_drops(path):
    """Returns 5x5 numpy array of total drops and collision drops."""
    total = np.zeros((5, 5), dtype=int)
    coll  = np.zeros((5, 5), dtype=int)
    with open(path) as f:
        f.readline()  # skip header
        for line in f:
            p = line.strip().split('\t')
            if len(p) >= 5:
                nid, row, col = int(p[0]), int(p[1]), int(p[2])
                total[row][col] = int(p[3])
                coll[row][col]  = int(p[4])
    return total, coll

# ── Figure 1: Throughput & loss comparison bar chart ─────────────────────────

def plot_flow_comparison():
    no_rts = load_flow_stats("no-rts-flow-stats.dat")
    rts    = load_flow_stats("rts-flow-stats.dat")

    # Map flow name → (tput, loss, tx, rx)
    def parse(rows):
        d = {}
        for r in rows:
            name = r["Name"].split(" ")[0]  # "Flow1", "Flow2", "Flow3"
            d[name] = {
                "tput": float(r["Tput_Mbps"]),
                "loss": float(r["LossRatio"]),
                "tx":   int(r["TxPkts"]),
                "rx":   int(r["RxPkts"]),
                "lost": int(r["LostPkts"]),
            }
        return d

    no = parse(no_rts)
    rt = parse(rts)

    flows  = ["Flow1\n(n0→n24\ndiag1)", "Flow2\n(n4→n20\ndiag2)", "Flow3\n(n10→n14\nmiddle)"]
    keys   = ["Flow1", "Flow2", "Flow3"]
    x      = np.arange(len(flows))
    w      = 0.35

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(13, 6))
    fig.suptitle("5×5 MANET Grid: RTS/CTS vs No-RTS/CTS Comparison\n"
                 "(3 UDP flows, 8 Mbps offered per flow, 802.11b, OLSR)",
                 fontsize=12, fontweight="bold")

    # — Throughput —
    tput_no = [no[k]["tput"] for k in keys]
    tput_rt = [rt[k]["tput"] for k in keys]
    b1 = ax1.bar(x - w/2, tput_no, w, label="No RTS/CTS", color="tab:red",   alpha=0.85)
    b2 = ax1.bar(x + w/2, tput_rt, w, label="RTS/CTS",    color="tab:green", alpha=0.85)
    ax1.bar_label(b1, fmt="%.3f", fontsize=8.5, padding=2)
    ax1.bar_label(b2, fmt="%.3f", fontsize=8.5, padding=2)
    ax1.set_xticks(x); ax1.set_xticklabels(flows, fontsize=9)
    ax1.set_ylabel("End-to-End Throughput (Mbps)")
    ax1.set_title("Throughput per Flow")
    ax1.legend(); ax1.grid(True, axis="y", alpha=0.3)
    ax1.set_ylim(0, max(max(tput_no), max(tput_rt)) * 1.35)

    # — Packet loss % —
    loss_no = [no[k]["loss"] for k in keys]
    loss_rt = [rt[k]["loss"] for k in keys]
    b3 = ax2.bar(x - w/2, loss_no, w, label="No RTS/CTS", color="tab:red",   alpha=0.85)
    b4 = ax2.bar(x + w/2, loss_rt, w, label="RTS/CTS",    color="tab:green", alpha=0.85)
    ax2.bar_label(b3, fmt="%.1f%%", fontsize=8.5, padding=2)
    ax2.bar_label(b4, fmt="%.1f%%", fontsize=8.5, padding=2)
    ax2.set_xticks(x); ax2.set_xticklabels(flows, fontsize=9)
    ax2.set_ylabel("Packet Loss (%)")
    ax2.set_title("Packet Loss per Flow")
    ax2.legend(); ax2.grid(True, axis="y", alpha=0.3)
    ax2.set_ylim(0, 100)

    plt.tight_layout()
    fig.savefig("grid_flow_comparison.png", dpi=150)
    print("  saved grid_flow_comparison.png")
    plt.close(fig)


# ── Figure 2: PHY-drop heatmaps ───────────────────────────────────────────────

def plot_heatmaps():
    total_no, coll_no = load_phy_drops("no-rts-phy-drops.dat")
    total_rt, coll_rt = load_phy_drops("rts-phy-drops.dat")

    # Node labels for the grid
    labels = [[f"n{r*5+c}" for c in range(5)] for r in range(5)]

    fig, axes = plt.subplots(1, 2, figsize=(13, 5.5))
    fig.suptitle("PHY-RX Drop Heatmap per Node (5×5 Grid)",
                 fontsize=13, fontweight="bold")

    for ax, data, title in [
        (axes[0], total_no, "No RTS/CTS — Total PHY Drops"),
        (axes[1], total_rt, "RTS/CTS Enabled — Total PHY Drops"),
    ]:
        im = ax.imshow(data, cmap="hot_r", interpolation="nearest",
                       origin="lower", aspect="equal")
        plt.colorbar(im, ax=ax, fraction=0.046, pad=0.04)
        ax.set_title(title, fontsize=11)
        ax.set_xlabel("Column (x / 200 m)")
        ax.set_ylabel("Row (y / 200 m)")
        ax.set_xticks(range(5)); ax.set_yticks(range(5))

        # Annotate cells
        for r in range(5):
            for c in range(5):
                val = data[r, c]
                txt_col = "white" if val > data.max() * 0.55 else "black"
                ax.text(c, r, f"{labels[r][c]}\n{val:,}",
                        ha="center", va="center", fontsize=7.5,
                        color=txt_col, fontweight="bold")

        # Highlight flow paths
        # Flow 1: n0→n6→n12→n18→n24 (bottom-left to top-right diagonal)
        for (r, c) in [(0,0),(1,1),(2,2),(3,3),(4,4)]:
            ax.add_patch(plt.Rectangle((c-0.47, r-0.47), 0.94, 0.94,
                         fill=False, edgecolor="blue", linewidth=2, linestyle="--"))
        # Flow 2: n4→n8→n12→n16→n20 (bottom-right to top-left diagonal)
        for (r, c) in [(0,4),(1,3),(2,2),(3,1),(4,0)]:
            ax.add_patch(plt.Rectangle((c-0.47, r-0.47), 0.94, 0.94,
                         fill=False, edgecolor="orange", linewidth=2, linestyle="--"))
        # Flow 3: n10→n11→n12→n13→n14 (middle row)
        for (r, c) in [(2,0),(2,1),(2,2),(2,3),(2,4)]:
            ax.add_patch(plt.Rectangle((c-0.47, r-0.47), 0.94, 0.94,
                         fill=False, edgecolor="cyan", linewidth=2, linestyle="-."))

    # Legend for flow paths
    leg = [
        mpatches.Patch(fill=False, edgecolor="blue",   linestyle="--", label="Flow 1 path (n0→n24)"),
        mpatches.Patch(fill=False, edgecolor="orange", linestyle="--", label="Flow 2 path (n4→n20)"),
        mpatches.Patch(fill=False, edgecolor="cyan",   linestyle="-.", label="Flow 3 path (n10→n14)"),
    ]
    fig.legend(handles=leg, loc="lower center", ncol=3, fontsize=9,
               bbox_to_anchor=(0.5, -0.02))
    plt.tight_layout(rect=[0, 0.05, 1, 1])
    fig.savefig("grid_drop_heatmap.png", dpi=150)
    print("  saved grid_drop_heatmap.png")
    plt.close(fig)


# ── Figure 3: Top-N dropping nodes bar chart ──────────────────────────────────

def plot_top_drops():
    total_no, coll_no = load_phy_drops("no-rts-phy-drops.dat")
    total_rt, coll_rt = load_phy_drops("rts-phy-drops.dat")

    # Flatten and sort
    def top_nodes(data, n=12):
        flat = [(f"n{r*5+c}", data[r,c]) for r in range(5) for c in range(5)]
        flat.sort(key=lambda x: x[1], reverse=True)
        return flat[:n]

    top_no = top_nodes(total_no)
    top_rt = top_nodes(total_rt)

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(14, 5))
    fig.suptitle("Top Dropping Nodes — All Flow Paths Converge at n12 (Center)",
                 fontsize=12, fontweight="bold")

    colors_no = ["#d62728" if n == "n12" else
                 "#ff7f0e" if n in ["n6","n8","n11","n13","n16","n18"] else
                 "#aec7e8" for n, _ in top_no]
    colors_rt = ["#d62728" if n == "n12" else
                 "#ff7f0e" if n in ["n6","n8","n11","n13","n16","n18"] else
                 "#aec7e8" for n, _ in top_rt]

    for ax, top, colors, title in [
        (ax1, top_no, colors_no, "No RTS/CTS"),
        (ax2, top_rt, colors_rt, "RTS/CTS Enabled"),
    ]:
        names  = [n for n, _ in top]
        values = [v for _, v in top]
        bars = ax.barh(range(len(names)), values, color=colors, alpha=0.9)
        ax.set_yticks(range(len(names)))
        ax.set_yticklabels(names, fontsize=9)
        ax.invert_yaxis()
        ax.set_xlabel("Total PHY-RX Drops")
        ax.set_title(title, fontsize=11)
        ax.bar_label(bars, fmt="%d", padding=3, fontsize=8)
        ax.grid(True, axis="x", alpha=0.3)

    leg = [
        mpatches.Patch(color="#d62728", label="Center node n12 (all 3 flows)"),
        mpatches.Patch(color="#ff7f0e", label="Intermediate relay nodes"),
        mpatches.Patch(color="#aec7e8", label="Other nodes"),
    ]
    fig.legend(handles=leg, loc="lower center", ncol=3, fontsize=9,
               bbox_to_anchor=(0.5, -0.02))
    plt.tight_layout(rect=[0, 0.06, 1, 1])
    fig.savefig("grid_top_drops.png", dpi=150)
    print("  saved grid_top_drops.png")
    plt.close(fig)


# ── Figure 4: Topology diagram ────────────────────────────────────────────────

def plot_topology():
    fig, ax = plt.subplots(figsize=(8, 8))
    ax.set_xlim(-0.5, 4.5); ax.set_ylim(-0.5, 4.5)
    ax.set_aspect("equal"); ax.axis("off")
    ax.set_title("5×5 Grid Topology — Flow Paths\n"
                 "(MaxRange=300 m, Spacing=200 m, Diagonal links at 283 m)",
                 fontsize=11, fontweight="bold")

    # Draw grid links (orthogonal + diagonal within 300 m)
    for r in range(5):
        for c in range(5):
            for dr, dc in [(0,1),(1,0),(1,1),(1,-1)]:
                nr, nc = r+dr, c+dc
                if 0 <= nr < 5 and 0 <= nc < 5:
                    dist = 200*np.sqrt(dr**2+dc**2)
                    if dist <= 300:
                        ax.plot([c, nc], [r, nr], "k-", alpha=0.15, linewidth=0.8, zorder=1)

    # Flow paths
    paths = [
        ([(0,0),(1,1),(2,2),(3,3),(4,4)], "blue",   "Flow 1: n0→n24 (diag1, t=1.0s)"),
        ([(0,4),(1,3),(2,2),(3,1),(4,0)], "orange", "Flow 2: n4→n20 (diag2, t=1.5s)"),
        ([(2,0),(2,1),(2,2),(2,3),(2,4)], "green",  "Flow 3: n10→n14 (middle, t=2.0s)"),
    ]
    for path, color, label in paths:
        xs = [c for r, c in path]
        ys = [r for r, c in path]
        ax.plot(xs, ys, "-", color=color, linewidth=3, alpha=0.6, label=label, zorder=2)
        # Arrow at end
        ax.annotate("", xy=(xs[-1], ys[-1]), xytext=(xs[-2], ys[-2]),
                    arrowprops=dict(arrowstyle="->", color=color, lw=2.5))

    # Draw nodes
    for r in range(5):
        for c in range(5):
            nid = r*5+c
            # Classify node role
            if nid == 12:
                color, size, zord = "red", 350, 5
            elif nid in [0, 4, 10]:  # sources
                color, size, zord = "blue", 250, 4
            elif nid in [24, 20, 14]:  # sinks
                color, size, zord = "green", 250, 4
            elif nid in [6, 8, 11, 13, 16, 18]:  # intermediate relays
                color, size, zord = "orange", 180, 3
            else:
                color, size, zord = "lightgray", 120, 2
            ax.scatter(c, r, s=size, color=color, zorder=zord,
                       edgecolors="black", linewidths=0.5)
            ax.text(c, r-0.35, f"n{nid}", ha="center", va="top",
                    fontsize=7.5, fontweight="bold", color="black")

    # Legend
    node_leg = [
        mpatches.Patch(color="blue",      label="Source nodes (n0, n4, n10)"),
        mpatches.Patch(color="green",     label="Sink nodes (n24, n20, n14)"),
        mpatches.Patch(color="red",       label="n12 — center (all 3 flows)"),
        mpatches.Patch(color="orange",    label="Intermediate relay nodes"),
        mpatches.Patch(color="lightgray", label="Other grid nodes"),
    ]
    handles, labels = ax.get_legend_handles_labels()
    ax.legend(handles=handles + node_leg, fontsize=8, loc="upper right",
              bbox_to_anchor=(1.32, 1.0))

    ax.set_xticks(range(5)); ax.set_yticks(range(5))
    ax.set_xticklabels([f"{c*200}m" for c in range(5)])
    ax.set_yticklabels([f"{r*200}m" for r in range(5)])
    ax.tick_params(labelbottom=True, labelleft=True, left=True, bottom=True)

    plt.tight_layout()
    fig.savefig("grid_topology.png", dpi=150, bbox_inches="tight")
    print("  saved grid_topology.png")
    plt.close(fig)


# ── Figure 5: Drop delta heatmap (RTS - no-RTS) ───────────────────────────────

def plot_delta_heatmap():
    total_no, _ = load_phy_drops("no-rts-phy-drops.dat")
    total_rt, _ = load_phy_drops("rts-phy-drops.dat")
    delta = total_rt.astype(int) - total_no.astype(int)

    labels = [[f"n{r*5+c}" for c in range(5)] for r in range(5)]

    fig, ax = plt.subplots(figsize=(7, 6))
    fig.suptitle("PHY Drop Δ = RTS/CTS − No-RTS/CTS\n"
                 "(+ve = more drops with RTS/CTS, −ve = fewer drops)",
                 fontsize=11, fontweight="bold")

    vmax = max(abs(delta.min()), abs(delta.max()))
    im = ax.imshow(delta, cmap="RdYlGn_r", interpolation="nearest",
                   origin="lower", vmin=-vmax, vmax=vmax)
    plt.colorbar(im, ax=ax, fraction=0.046, pad=0.04, label="Δ Drops")

    for r in range(5):
        for c in range(5):
            val = delta[r, c]
            sign = "+" if val >= 0 else ""
            ax.text(c, r, f"{labels[r][c]}\n{sign}{val:,}",
                    ha="center", va="center", fontsize=8, fontweight="bold")

    ax.set_xticks(range(5)); ax.set_yticks(range(5))
    ax.set_xlabel("Column"); ax.set_ylabel("Row")
    plt.tight_layout()
    fig.savefig("grid_delta_heatmap.png", dpi=150)
    print("  saved grid_delta_heatmap.png")
    plt.close(fig)


# ── entry ─────────────────────────────────────────────────────────────────────

if __name__ == "__main__":
    print("Generating RTS/CTS comparison plots...")
    plot_flow_comparison()
    plot_heatmaps()
    plot_top_drops()
    plot_topology()
    plot_delta_heatmap()
    print("Done.")
