# Wi-Fi 7 MLO TCP Throughput Analysis

Research project investigating TCP throughput behaviour over IEEE 802.11be (Wi-Fi 7) Multi-Link Operation (MLO) using ns-3.

## Research Questions

1. **TCP Reordering** — Does packet reordering across MLO dual-link paths explain the TCP throughput gap seen in real-world deployments, and can per-flow link assignment (TTLM pinning) close it?
2. **Video Steering** — Can HOL-delay-triggered dynamic TTLM improve 4K video delivery over MLO compared to static link assignment?

## Simulations

| File | Description |
|------|-------------|
| `mlo-tcp-reorder.cc` | Compares ax-5G, be-6G, MLO-default, and MLO-perflow configurations for TCP bulk transfer; measures throughput and cwnd-halving events |
| `mlo-video-steering.cc` | Phases 1–6 video steering study: no-TTLM vs static TTLM vs dynamic HOL-triggered TTLM for 4K UDP video traffic |

## Requirements

- [ns-3-dev](https://gitlab.com/nsnam/ns-3-dev) (Wi-Fi 7 / 802.11be support required — use a recent build)
- CMake build system
- Python 3 with `matplotlib`, `pandas`, `numpy` for plotting scripts

## Running

Place the `.cc` files in the `scratch/` directory of your ns-3 build, then:

```bash
# Configure ns-3 (once)
./ns3 configure --enable-examples --enable-tests

# TCP reordering study
./ns3 run "mlo-tcp-reorder --nMld=4 --nLegacy=2 --prefix=results/mlo"

# Video steering study (workflow A/B/C)
./ns3 run "mlo-video-steering --workflow=A --nLegacy=4 --prefix=results/video"
./ns3 run "mlo-video-steering --workflow=B --nLegacy=4 --prefix=results/video"
./ns3 run "mlo-video-steering --workflow=C --nLegacy=4 --prefix=results/video"
```

Pass `--help` to either program for the full list of configurable parameters.

## Plotting

```bash
python3 plot_hw2.py        # Dumbbell TCP throughput figures
python3 plot_rts_cts.py    # RTS/CTS grid topology figures
python3 plot_manet.py      # MANET OLSR figures
python3 plot_queue_vary.py # Queue-vary sweep figures
python3 sweep_wifi_channels.py  # Wi-Fi channel sweep
```

## Report

`61447011s.Final-Report.pdf` — full write-up covering methodology, results, and analysis.

## Key Findings

- MLO-default scheduling introduces TCP cwnd collapses due to inter-link reordering
- Per-flow TTLM pinning (MLO-perflow) recovers throughput to near the single-link ceiling
- Dynamic HOL-triggered TTLM (Workflow C) outperforms static TTLM for video under asymmetric interference

## Built With

- [ns-3](https://www.nsnam.org/) — discrete-event network simulator
- IEEE 802.11be (Wi-Fi 7) MLO module
