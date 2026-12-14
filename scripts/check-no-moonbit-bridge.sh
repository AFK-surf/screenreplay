#!/usr/bin/env bash
# R1 static gate: forbid re-introducing the retired MoonBit bridge or private Pion runtime C ABI bypasses.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

if [ -e native/moonbit.h ] || [ -e native/pion_rp_bridge.c ]; then
  echo "R1 gate failed: retired bridge file present under native/" >&2
  exit 1
fi

if git grep -niE 'moonbit|pion_mb_|pion_rp_bridge|pion_world_|pion_rc_dec' -- src/ native/ pion.toml; then
  echo "R1 gate failed: forbidden bridge or private runtime symbol reference found in src/, native/, or pion.toml" >&2
  exit 1
fi

echo "R1 gate passed: 0 MoonBit bridge or private runtime ABI references in src/, native/, pion.toml"
