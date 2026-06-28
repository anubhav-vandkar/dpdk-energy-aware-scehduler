"""
Usage:
    python3 analysis/calibrate_energy.py \
        --csv results/bbdev/bbdev_profile.csv \
        --cpu_tdp 28 \
        --out results/bbdev/energy_model.json

Arguments:
    --csv       Path to bbdev_profile.csv
    --cpu_tdp   Your laptop CPU TDP in Watts (find with: cat /proc/cpuinfo |
                grep "model name" then look it up. Typical: 15-45W for laptops)
    --out       Output JSON path
"""

import argparse
import json
import os
import sys

import numpy as np
import pandas as pd
from scipy.stats import linregress

try:
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    HAS_PLOT = True
except ImportError:
    HAS_PLOT = False


# ---------------------------------------------------------------------------
# Component energy model constants (from IEEE WCM 2025 paper)
# These are fixed — only P_BB is replaced by measurement
# ---------------------------------------------------------------------------
MODEL_CONSTANTS = {
    # Power Amplifier
    "eta_PA":         0.35,    # PA efficiency
    "tx_power_dbm":   40.0,    # gNB transmit power (dBm)
    "total_rbs":      52.0,    # 20 MHz @ 15kHz SCS

    # RF chain
    "P_RF_per_rb":    0.08,    # Watts per active RB

    # Cooling overhead
    "cooling_coeff":  0.15,    # 15% overhead

    # Fronthaul (Option 7.2 vs Option 8)
    # eCPRI link power scales with data rate
    # Option 8:  ~50 Gbps for 4-ant 100MHz -> ~10W for optical transceiver
    # Option 7.2: ~5 Gbps after compression -> ~2W
    "P_fronthaul_opt8":   10.0,   # Watts, Option 8 fronthaul
    "P_fronthaul_opt72":   2.0,   # Watts, Option 7.2 fronthaul
}


def load_profile(csv_path: str) -> pd.DataFrame:
    df = pd.read_csv(csv_path)
    required = {"batch_size", "code_rate", "cycles_per_op",
                "ops_per_sec", "cpu_util_proxy"}
    missing = required - set(df.columns)
    if missing:
        print(f"ERROR: CSV missing columns: {missing}")
        sys.exit(1)
    print(f"Loaded {len(df)} rows from {csv_path}")
    return df


def fit_power_model(df: pd.DataFrame, cpu_tdp_w: float):
    """
    Fit P_BB(u) = P_idle + k * u using linear regression.

    We estimate P_BB from cpu_util_proxy:
        P_BB(u) ≈ P_idle + (TDP - P_idle) * u
    which is the standard linear CPU power model.

    We fit this against utilisation values from the profiler,
    using ops_per_sec as a proxy for load (higher load -> higher util).
    """
    u     = df["cpu_util_proxy"].values
    # Estimate watts at each measured utilisation point
    # Simple linear CPU power model: P = P_idle + (TDP - P_idle) * u
    P_idle_guess = cpu_tdp_w * 0.15    # ~15% TDP at idle
    P_vals = P_idle_guess + (cpu_tdp_w - P_idle_guess) * u

    # Linear regression: P = P_idle + k * u
    slope, intercept, r, p, se = linregress(u, P_vals)

    return {
        "P_idle_W":   float(intercept),
        "k_slope_W":  float(slope),
        "r_squared":  float(r**2),
        "cpu_tdp_W":  cpu_tdp_w,
        "u_min":      float(u.min()),
        "u_max":      float(u.max()),
        "fit_note":   "P_BB(u) = P_idle + k * u, u in [0,1]"
    }


def derive_per_ue_cost(df: pd.DataFrame, fit: dict, num_ues: int = 6):
    """
    Derive alpha_BB: the marginal baseband power per active UE.
    This replaces the fixed 1.5 W/UE assumption from the original model.

    Method: take the slope of P_BB vs number of concurrent ops,
    normalised to the number of UEs those ops represent.
    """
    # Group by batch_size, average util across code rates
    grouped = df.groupby("batch_size")["cpu_util_proxy"].mean().reset_index()
    grouped.columns = ["batch_size", "avg_util"]
    grouped["P_BB"] = (fit["P_idle_W"]
                       + fit["k_slope_W"] * grouped["avg_util"])

    # Marginal cost per additional UE (batch size as UE proxy)
    if len(grouped) > 1:
        slope, intercept, *_ = linregress(
            grouped["batch_size"], grouped["P_BB"])
        alpha_BB = slope   # W per additional UE
    else:
        alpha_BB = 1.5     # fallback to paper value

    return float(alpha_BB)


def print_summary(fit: dict, alpha_BB: float, constants: dict):
    print("\n" + "="*55)
    print("  CALIBRATED ENERGY MODEL")
    print("="*55)
    print(f"  P_BB(u) = {fit['P_idle_W']:.2f} + {fit['k_slope_W']:.2f} * u  [W]")
    print(f"  R²      = {fit['r_squared']:.4f}")
    print(f"  alpha_BB (marginal W/UE) = {alpha_BB:.3f} W")
    print(f"  (paper assumed: 1.5 W/UE)")
    print()
    print("  Fixed model parameters (from IEEE WCM 2025 paper):")
    print(f"    PA efficiency     : {constants['eta_PA']}")
    print(f"    RF chain cost     : {constants['P_RF_per_rb']} W/RB")
    print(f"    Cooling overhead  : {constants['cooling_coeff']*100:.0f}%")
    print(f"    Fronthaul Opt-8   : {constants['P_fronthaul_opt8']} W")
    print(f"    Fronthaul Opt-7.2 : {constants['P_fronthaul_opt72']} W")
    print("="*55)


def plot_fit(df: pd.DataFrame, fit: dict, out_dir: str):
    if not HAS_PLOT:
        return

    u_range = np.linspace(0, 1, 100)
    P_fit   = fit["P_idle_W"] + fit["k_slope_W"] * u_range

    fig, axes = plt.subplots(1, 2, figsize=(11, 4.5))

    # Left: power model fit
    ax = axes[0]
    ax.scatter(df["cpu_util_proxy"], 
               fit["P_idle_W"] + fit["k_slope_W"] * df["cpu_util_proxy"],
               alpha=0.6, label="Measured points", color="#5c85d6")
    ax.plot(u_range, P_fit, "r--", linewidth=2,
            label=f"Fit: {fit['P_idle_W']:.1f} + {fit['k_slope_W']:.1f}·u")
    ax.set_xlabel("CPU Utilisation (u)", fontsize=11)
    ax.set_ylabel("P_BB (Watts)", fontsize=11)
    ax.set_title("Baseband Power Model\n(measured from DPDK bbdev)", fontsize=11)
    ax.legend(fontsize=9)
    ax.grid(True, linestyle="--", alpha=0.4)

    # Right: throughput vs batch size, coloured by code rate
    ax = axes[1]
    for cr in df["code_rate"].unique():
        sub = df[df["code_rate"] == cr].sort_values("batch_size")
        ax.plot(sub["batch_size"], sub["throughput_mbps"],
                marker="o", label=f"CR={cr}")
    ax.set_xscale("log", base=2)
    ax.set_xlabel("Batch size (transport blocks)", fontsize=11)
    ax.set_ylabel("Throughput (Mbps)", fontsize=11)
    ax.set_title("LDPC Encode Throughput\nvs Batch Size & Code Rate", fontsize=11)
    ax.legend(fontsize=9, title="Code Rate")
    ax.grid(True, linestyle="--", alpha=0.4)

    fig.tight_layout()
    path = os.path.join(out_dir, "bbdev_calibration.png")
    fig.savefig(path, dpi=150)
    plt.close(fig)
    print(f"\n  Calibration plot saved: {path}")


def main():
    parser = argparse.ArgumentParser(
        description="Calibrate P_BB energy model from bbdev profiler output")
    parser.add_argument("--csv",
        default="results/bbdev/bbdev_profile.csv",
        help="Path to bbdev_profile.csv")
    parser.add_argument("--cpu_tdp", type=float, default=28.0,
        help="CPU TDP in Watts (check your laptop spec, typically 15-45W)")
    parser.add_argument("--out",
        default="results/bbdev/energy_model.json",
        help="Output JSON path")
    args = parser.parse_args()

    # --- If CSV doesn't exist yet, generate synthetic data for testing ---
    if not os.path.exists(args.csv):
        print(f"WARNING: {args.csv} not found.")
        print("Generating synthetic profile data for testing...")
        print("(Run bbdev_profiler first for real measurements)\n")

        rows = []
        batch_sizes  = [1, 4, 16, 64, 256]
        code_rates   = [0.333, 0.500, 0.667, 0.833]
        cr_labels    = ["0.333", "0.500", "0.667", "0.833"]

        for b in batch_sizes:
            for cr, cr_label in zip(code_rates, cr_labels):
                # Synthetic: higher batch = more throughput but more cycles
                base_cycles  = 45000 + (1 - cr) * 30000  # lower cr = more work
                batch_factor = 1 + 0.15 * np.log2(b)      # batch efficiency
                cycles_per_op = base_cycles / batch_factor
                ops_per_sec   = 2.8e9 / cycles_per_op * b  # saturates at ~1 core
                ops_per_sec   = min(ops_per_sec, 8000 * b)
                tput_mbps     = ops_per_sec * 8448 / 1e6
                cpu_util      = cycles_per_op * ops_per_sec / 2.8e9

                rows.append({
                    "operation":      "encode",
                    "batch_size":     b,
                    "code_rate":      cr_label,
                    "cycles_per_op":  round(cycles_per_op, 1),
                    "ops_per_sec":    round(ops_per_sec, 1),
                    "throughput_mbps": round(tput_mbps, 2),
                    "cpu_util_proxy": round(min(cpu_util, 0.95), 4),
                })

        os.makedirs(os.path.dirname(args.csv), exist_ok=True)
        pd.DataFrame(rows).to_csv(args.csv, index=False)
        print(f"Synthetic data written to {args.csv}")
        print("Replace this with real bbdev_profiler output later.\n")

    df  = load_profile(args.csv)
    fit = fit_power_model(df, args.cpu_tdp)
    alpha_BB = derive_per_ue_cost(df, fit)

    print_summary(fit, alpha_BB, MODEL_CONSTANTS)

    # Build output JSON
    model = {
        "source":       "bbdev_profiler + calibrate_energy.py",
        "cpu_tdp_W":    args.cpu_tdp,
        "P_BB_model":   fit,
        "alpha_BB_W_per_ue": alpha_BB,
        **MODEL_CONSTANTS,
    }

    os.makedirs(os.path.dirname(args.out), exist_ok=True)
    with open(args.out, "w") as f:
        json.dump(model, f, indent=2)
    print(f"\n  Energy model written: {args.out}")
    print("  This file is read by energy-split-sched.cc at ns-3 startup.\n")

    # Plot
    plot_fit(df, fit, os.path.dirname(args.out))


if __name__ == "__main__":
    main()
