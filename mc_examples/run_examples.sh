#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OCAMLRUN="$ROOT/runtime/ocamlrun"
OCAMLC="$ROOT/ocamlc"
OCAMLMC="$ROOT/tools/ocamlmc"
DIR="$ROOT/mc_examples"

echo "=== Compiling examples ==="
for src in "$DIR"/*.ml; do
  out="${src%.ml}.byte"
  "$OCAMLRUN" "$OCAMLC" -I "$ROOT/stdlib" -o "$out" "$src"
done
rm -f "$DIR"/*.cmo "$DIR"/*.cmi

echo ""
echo "=== 1. counter_unlocked (expected: BUG caught in full mode + replayed) ==="
set +e
"$OCAMLMC" -n 30 -s random -g full --trace-out /tmp/ex_counter_unlocked.trace "$DIR/counter_unlocked.byte"
echo "-> exit code: $?"
"$OCAMLMC" -g full --replay /tmp/ex_counter_unlocked.trace "$DIR/counter_unlocked.byte"
echo "-> replay exit code: $?"
set -e

echo ""
echo "=== 2. counter_locked (expected: PASS in sync and full modes) ==="
"$OCAMLMC" -n 20 -s random -g sync "$DIR/counter_locked.byte"
"$OCAMLMC" -n 10 -s pct --pct-depth 2 --pct-steps 30 -g full "$DIR/counter_locked.byte"

echo ""
echo "=== 3. counter_atomic (expected: PASS in sync and full modes) ==="
"$OCAMLMC" -n 20 -s random -g sync "$DIR/counter_atomic.byte"
"$OCAMLMC" -n 10 -s pct --pct-depth 2 --pct-steps 30 -g full "$DIR/counter_atomic.byte"

echo ""
echo "=== 4. counter_atomic_buggy (expected: BUG caught in sync mode + replayed) ==="
set +e
"$OCAMLMC" -n 30 -s pct --pct-depth 2 --pct-steps 20 -g sync --trace-out /tmp/ex_counter_atomic_buggy.trace "$DIR/counter_atomic_buggy.byte"
echo "-> exit code: $?"
"$OCAMLMC" -g sync --replay /tmp/ex_counter_atomic_buggy.trace "$DIR/counter_atomic_buggy.byte"
echo "-> replay exit code: $?"
set -e

echo ""
echo "=== 5. bank_transfer_deadlock (expected: DEADLOCK caught in sync mode + replayed) ==="
set +e
"$OCAMLMC" -n 30 -s random -g sync --trace-out /tmp/ex_bank_deadlock.trace "$DIR/bank_transfer_deadlock.byte"
echo "-> exit code: $?"
"$OCAMLMC" -g sync --replay /tmp/ex_bank_deadlock.trace "$DIR/bank_transfer_deadlock.byte"
echo "-> replay exit code: $?"
set -e

echo ""
echo "=== 6. Systematic SC TruSt DPOR (bank_transfer_deadlock, counter_atomic_buggy, counter_unlocked) ==="
set +e
"$OCAMLMC" -n 100 -s trust -g sync --trace-out /tmp/ex_trust_deadlock.trace "$DIR/bank_transfer_deadlock.byte"
echo "-> trust deadlock exit code: $?"
"$OCAMLMC" -n 100 -s trust -g sync --trace-out /tmp/ex_trust_atomic.trace "$DIR/counter_atomic_buggy.byte"
echo "-> trust atomic bug exit code: $?"
"$OCAMLMC" -n 100 -s trust -g full --trace-out /tmp/ex_trust_unlocked.trace "$DIR/counter_unlocked.byte"
echo "-> trust unlocked counter exit code: $?"
set -e
"$OCAMLMC" -n 200 -s trust -g sync "$DIR/counter_atomic.byte"
