#!/usr/bin/env bash

# Usage:
#   cd ~/ns-3-dev
#   bash ~/ran-energy-project/ns3-sim/run_all.sh

set -e

NS3_DIR="${NS3_DIR:-$HOME/Projects/ns-3-dev}"
RESULT_DIR="results/ns3"

SCHEDULERS=("OfdmaRR" "ProportionalFair" "MaxThroughput" "EnergyAware")
SPLITS=("Option8" "Option72" "Dynamic")

cd "$NS3_DIR"

echo "========================================"
echo " Building energy-split-sched..."
echo "========================================"
./ns3 build scratch/energy-split-sched 2>&1 | tail -5

mkdir -p "$RESULT_DIR"
# Clear old summary so it doesn't accumulate across runs
rm -f "$RESULT_DIR/summary.csv"

TOTAL=$((${#SCHEDULERS[@]} * ${#SPLITS[@]}))
COUNT=0

for SPLIT in "${SPLITS[@]}"; do
  for SCHED in "${SCHEDULERS[@]}"; do
    COUNT=$((COUNT + 1))
    echo ""
    echo "[$COUNT/$TOTAL] split=$SPLIT  scheduler=$SCHED"
    echo "--------------------------------------------"

    ./ns3 run "scratch/energy-split-sched \
      --split=$SPLIT \
      --scheduler=$SCHED \
      --numUes=6 \
      --simDuration=10 \
      --trafficLoad=medium" 2>&1 | grep -E "UE|Summary|split|energy|tput|jain"

    echo "  -> results/ns3/split_${SPLIT}_sched_${SCHED}.csv"
  done
done
