#!/usr/bin/env bash
# R1 static gate: forbid re-introducing the retired MoonBit bridge (moonbit.h / pion_rp_bridge.c / pion_mb_*).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

if [ -e native/moonbit.h ] || [ -e native/pion_rp_bridge.c ]; then
  echo "R1 gate failed: retired bridge file present under native/" >&2
  exit 1
fi

if git grep -niE 'moonbit|pion_mb_|pion_rp_bridge' -- src/ native/ pion.toml; then
  echo "R1 gate failed: forbidden MoonBit bridge reference found in src/, native/, or pion.toml" >&2
  exit 1
fi

echo "R1 gate passed: 0 MoonBit bridge references in src/, native/, pion.toml"
