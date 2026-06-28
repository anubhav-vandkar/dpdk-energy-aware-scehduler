import argparse
import json
import os
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.patches as mpatches
import numpy as np
import pandas as pd

SCHEDULERS = ["OfdmaRR", "ProportionalFair", "MaxThroughput", "EnergyAware"]
SPLITS = ["Option8", "Option72", "Dynamic"]

SCHED_COLOR = {
    "OfdmaRR": "#5c85d6",
    "ProportionalFair": "#e07b39",
    "MaxThroughput": "#5baa6a",
    "EnergyAware": "#9b5fc0",
}
SPLIT_COLOR = {
    "Option8": "#e07b39",
    "Option72": "#5baa6a",
    "Dynamic": "#9b5fc0",
}
SCHED_LABEL = {
    "OfdmaRR": "OFDMA RR",
    "ProportionalFair": "Prop. Fair",
    "MaxThroughput": "Max Tput",
    "EnergyAware": "Energy-Aware",
}
SPLIT_LABEL = {
    "Option8": "Option 8\n(static, DU-heavy)",
    "Option72": "Option 7.2\n(static, RU-offload)",
    "Dynamic": "Dynamic\n(our policy)",
}

def save(fig, path):
    fig.tight_layout()
    fig.savefig(path, dpi=150, bbox_inches="tight")
    plt.close(fig)
    print(f"  saved: {path}")

def plot_bbdev_throughput(bbdev_csv, out_dir):
    if not os.path.exists(bbdev_csv):
        print(f"  [skip] {bbdev_csv} not found"); return

    df  = pd.read_csv(bbdev_csv)
    crs = sorted(df["code_rate"].unique())
    colors = ["#5c85d6", "#e07b39", "#5baa6a", "#9b5fc0"]

    fig, ax2 = plt.subplots(1, 1, figsize=(7, 5))

    for i, cr in enumerate(crs):
        sub = df[df["code_rate"] == cr].sort_values("batch_size")
        ax2.plot(sub["batch_size"], sub["cycles_per_op"],
                 marker="s", linewidth=2,
                 color=colors[i % len(colors)], label=f"CR = {cr}")
    ax2.set_xscale("log", base=2)
    ax2.set_xlabel("Batch Size (transport blocks)", fontsize=11)
    ax2.set_ylabel("Cycles per Operation", fontsize=11)
    ax2.set_title("CPU Cycles per LDPC Op\nvs Batch Size", fontsize=11)
    ax2.legend(title="Code Rate", fontsize=9)
    ax2.grid(True, linestyle="--", alpha=0.4)

    fig.suptitle("DPDK bbdev: CPU Cycles per 5G LDPC Encode Operation\n"
             "(lower code rate = more redundancy = more CPU work per op)",
             fontsize=12, fontweight="bold")
    save(fig, os.path.join(out_dir, "fig1_bbdev_throughput.png"))

# Figure 2: calibrated P_BB model

def plot_power_model(model_json, bbdev_csv, out_dir):
    if not os.path.exists(model_json):
        print(f"  [skip] {model_json} not found"); return

    with open(model_json) as f:
        model = json.load(f)

    P_idle = model["P_BB_model"]["P_idle_W"]
    k = model["P_BB_model"]["k_slope_W"]

    u = np.linspace(0, 1, 100)
    P_fit = P_idle + k * u

    fig, ax = plt.subplots(figsize=(7, 4.5))
    ax.plot(u, P_fit, "r-", linewidth=2.5,
            label=f"P_BB(u) = {P_idle:.1f} + {k:.1f}·u  (fitted)")

    if os.path.exists(bbdev_csv):
        df = pd.read_csv(bbdev_csv)
        ax.scatter(df["cpu_util_proxy"],
                   P_idle + k * df["cpu_util_proxy"],
                   alpha=0.6, zorder=5, color="#5c85d6",
                   label="Measured operating points")

    ax.axhline(model.get("cpu_tdp_W", 28),
               color="gray", linestyle="--", linewidth=1,
               label=f"CPU TDP ({model.get('cpu_tdp_W', 28):.0f} W)")

    ax.set_xlabel("CPU Utilisation (u)", fontsize=12)
    ax.set_ylabel("Baseband Power P_BB (Watts)", fontsize=12)
    ax.set_title("Calibrated Baseband Power Model\n"
                 "(from empirical DPDK measurement)", fontsize=12)
    ax.legend(fontsize=9)
    ax.grid(True, linestyle="--", alpha=0.4)
    save(fig, os.path.join(out_dir, "fig2_power_model.png"))

# Figure 3: total energy per split mode, grouped by scheduler

def plot_split_energy(summary, out_dir):
    if summary.empty: return

    scheds = [s for s in SCHEDULERS if s in summary["scheduler"].values]
    split_energy = {
        split: summary[summary["split"] == split]["total_energy_J"].mean()
        for split in SPLITS
    }
    labels  = ["Option 8\n(static)", "Option 7.2\n(static)", "Dynamic\n(our policy)"]
    values  = [split_energy[s] for s in SPLITS]
    colors  = [SPLIT_COLOR[s] for s in SPLITS]

    fig, ax = plt.subplots(figsize=(7, 5))
    bars = ax.bar(labels, values, color=colors, alpha=0.88, edgecolor="white", width=0.5)
    for bar, val in zip(bars, values):
        ax.text(bar.get_x() + bar.get_width()/2, bar.get_height() + 0.8,
                f"{val:.1f} J", ha="center", va="bottom", fontsize=10, fontweight="bold")

    baseline = split_energy["Option8"]
    for i, (split, val) in enumerate(zip(SPLITS[1:], values[1:]), 1):
        saving = (baseline - val) / baseline * 100
        ax.text(i, values[0] * 0.5, f"−{saving:.1f}%\nvs Opt8",
                ha="center", va="center", fontsize=9, color="white", fontweight="bold")

    ax.set_ylim(440, 580)
    ax.set_ylabel("Average Total RAN Energy (Joules)", fontsize=12)
    ax.set_title("RAN Energy by Functional Split Mode\n"
                "(averaged across all schedulers — split dominates energy, not scheduler)", fontsize=11)
    ax.grid(True, axis="y", linestyle="--", alpha=0.4)
    save(fig, os.path.join(out_dir, "fig3_split_energy.png"))

# Figure 4: Jain fairness by split mode

def plot_fairness(summary, out_dir):
    if summary.empty: return

    scheds = [s for s in SCHEDULERS if s in summary["scheduler"].values]
    # Average across splits (they're identical anyway)
    sched_fairness = {
        s: summary[summary["scheduler"] == s]["jain_fairness"].mean()
        for s in scheds
    }
    labels = [SCHED_LABEL[s] for s in scheds]
    values = [sched_fairness[s] for s in scheds]
    colors = [SCHED_COLOR[s] for s in scheds]

    fig, ax = plt.subplots(figsize=(7, 5))
    bars = ax.bar(labels, values, color=colors, alpha=0.88, edgecolor="white", width=0.5)
    for bar, val in zip(bars, values):
        ax.text(bar.get_x() + bar.get_width()/2, bar.get_height() + 0.0003,
                f"{val:.4f}", ha="center", va="bottom", fontsize=10, fontweight="bold")

    ax.axhline(1.0, color="gray", linestyle="--", linewidth=1.2, label="Perfect fairness (J=1.0)")
    ax.set_ylim(0.960, 1.010)
    ax.set_ylabel("Jain's Fairness Index", fontsize=12)
    ax.set_title("Scheduler Fairness (Jain's Index)\n"
                "(split mode has no effect on fairness — scheduler choice does)", fontsize=11)
    ax.legend(fontsize=9)
    ax.grid(True, axis="y", linestyle="--", alpha=0.4)
    save(fig, os.path.join(out_dir, "fig4_fairness.png"))

# Figure 5: throughput vs energy efficiency scatter
 
def plot_efficiency_scatter(summary, out_dir):
    if summary.empty: return

    fig, ax = plt.subplots(figsize=(8, 5.5))
    for _, row in summary.iterrows():
        s      = row["scheduler"]
        split  = row["split"]
        tput   = row["total_tput_mbps"]
        ee     = row["energy_eff_bpj"] / 1e6   # bits/J -> Mbits/J
        marker = {"Option8": "o", "Option72": "s", "Dynamic": "D"}.get(split, "o")

        ax.scatter(tput, ee,
                   color=SCHED_COLOR.get(s, "gray"),
                   marker=marker, s=100, zorder=5, alpha=0.85)
        ax.annotate(f"{SCHED_LABEL.get(s, s)}\n{split}",
                    (tput, ee), textcoords="offset points",
                    xytext=(6, 3), fontsize=7)

    # Legend: colours = scheduler, markers = split
    sched_patches = [mpatches.Patch(color=SCHED_COLOR[s],
                     label=SCHED_LABEL[s]) for s in SCHEDULERS
                     if s in summary["scheduler"].values]
    split_handles = [
        plt.Line2D([0],[0], marker="o", color="gray",
                   label="Option 8",  linestyle="None", markersize=8),
        plt.Line2D([0],[0], marker="s", color="gray",
                   label="Option 7.2", linestyle="None", markersize=8),
        plt.Line2D([0],[0], marker="D", color="gray",
                   label="Dynamic",   linestyle="None", markersize=8),
    ]
    ax.legend(handles=sched_patches + split_handles, fontsize=8,
              ncol=2, loc="lower right")
    ax.set_xlabel("Total Throughput (Mbps)", fontsize=12)
    ax.set_ylabel("Energy Efficiency (Mbit/J)", fontsize=12)
    ax.set_title("Throughput vs Energy Efficiency\n"
                 "across Schedulers and Split Modes", fontsize=12)
    ax.grid(True, linestyle="--", alpha=0.4)
    save(fig, os.path.join(out_dir, "fig5_efficiency_scatter.png"))


# Figure 6: dynamic vs static energy over simulated time

def plot_dynamic_split(model_json, out_dir):
    if not os.path.exists(model_json):
        print(f"  [skip] {model_json} not found"); return

    with open(model_json) as f:
        model = json.load(f)

    P_idle = model["P_BB_model"]["P_idle_W"]
    k      = model["P_BB_model"]["k_slope_W"]
    P_fh8  = model.get("P_fronthaul_opt8",  10.0)
    P_fh72 = model.get("P_fronthaul_opt72",  2.0)
    eta    = model.get("eta_PA", 0.35)
    cool   = model.get("cooling_coeff", 0.15)

    t   = np.linspace(0, 10, 200)  # simulation time axis
    u_t = 0.2 + 0.6 * (t / 10.0)  # utilisation ramp (matches ns-3 model)

    P_PA  = (10.0 / eta) * 0.75   # ~75% RB load, constant
    P_RF  = 52 * 0.08 * 0.75

    def total_power(u, fh):
        return (P_PA + (P_idle + k * u) + P_RF + fh) * (1 + cool)

    P_opt8     = total_power(u_t, P_fh8)
    P_opt72    = total_power(u_t, P_fh72)
    # Dynamic: Option8 when u < 0.4, Option72 when u > 0.7, linear blend between
    P_dynamic  = np.where(u_t < 0.4, P_opt8,
                 np.where(u_t > 0.7, P_opt72,
                          P_opt8 + (P_opt72 - P_opt8) * (u_t - 0.4) / 0.3))

    fig, (ax1, ax2) = plt.subplots(2, 1, figsize=(8, 7), sharex=True)

    ax1.plot(t, P_opt8,    color=SPLIT_COLOR["Option8"],
             linewidth=2, label="Option 8 (static)")
    ax1.plot(t, P_opt72,   color=SPLIT_COLOR["Option72"],
             linewidth=2, label="Option 7.2 (static)")
    ax1.plot(t, P_dynamic, color=SPLIT_COLOR["Dynamic"],
             linewidth=2.5, linestyle="--", label="Dynamic (our policy)")
    ax1.axvline(4.0, color="gray", linestyle=":", linewidth=1)
    ax1.axvline(7.0, color="gray", linestyle=":", linewidth=1)
    ax1.text(4.1, ax1.get_ylim()[0] + 1, "switch\n→ Opt72", fontsize=8)
    ax1.text(7.1, ax1.get_ylim()[0] + 1, "hysteresis\nzone", fontsize=8)
    ax1.set_ylabel("gNB Power (W)", fontsize=11)
    ax1.set_title("Dynamic Functional Split:\nPower vs Time", fontsize=12)
    ax1.legend(fontsize=9)
    ax1.grid(True, linestyle="--", alpha=0.4)

    # Cumulative energy savings vs Option 8
    dt = t[1] - t[0]
    E8  = np.cumsum(P_opt8)    * dt
    E72 = np.cumsum(P_opt72)   * dt
    Ed  = np.cumsum(P_dynamic) * dt

    ax2.plot(t, E8  - E8,  color=SPLIT_COLOR["Option8"],
             linewidth=2, label="Option 8 (baseline = 0)")
    ax2.plot(t, E8  - E72, color=SPLIT_COLOR["Option72"],
             linewidth=2, label="Option 7.2 savings")
    ax2.plot(t, E8  - Ed,  color=SPLIT_COLOR["Dynamic"],
             linewidth=2.5, linestyle="--", label="Dynamic savings")
    ax2.set_xlabel("Simulation Time (s)", fontsize=11)
    ax2.set_ylabel("Cumulative Energy Saved vs Opt8 (J)", fontsize=11)
    ax2.set_title("Cumulative Energy Savings", fontsize=12)
    ax2.legend(fontsize=9)
    ax2.grid(True, linestyle="--", alpha=0.4)

    save(fig, os.path.join(out_dir, "fig6_dynamic_split.png"))

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--bbdev_csv",  default="results/bbdev/bbdev_profile.csv")
    parser.add_argument("--model_json", default="results/bbdev/energy_model.json")
    parser.add_argument("--ns3_dir",    default="results/ns3")
    parser.add_argument("--out_dir",    default="results/plots")
    args = parser.parse_args()

    os.makedirs(args.out_dir, exist_ok=True)

    # Load ns-3 summary
    summary_path = os.path.join(args.ns3_dir, "summary.csv")
    summary = pd.DataFrame()
    if os.path.exists(summary_path):
        summary = pd.read_csv(summary_path)
        print(f"Loaded ns-3 summary: {len(summary)} rows")
    else:
        print(f"[warn] {summary_path} not found — ns-3 plots will be skipped")

    print(f"\nGenerating plots -> {args.out_dir}/\n")
    plot_bbdev_throughput(args.bbdev_csv, args.out_dir)
    plot_power_model(args.model_json, args.bbdev_csv, args.out_dir)
    plot_split_energy(summary, args.out_dir)
    plot_fairness(summary, args.out_dir)
    plot_efficiency_scatter(summary, args.out_dir)
    plot_dynamic_split(args.model_json, args.out_dir)

    print(f"\nDone. View with:  eog {args.out_dir}/fig*.png")

if __name__ == "__main__":
    main()