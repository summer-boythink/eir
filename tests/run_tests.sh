#!/usr/bin/env bash
set -euo pipefail

EIR="${1:?usage: run_tests.sh <eir> <examples-dir>}"
EXAMPLES="${2:?usage: run_tests.sh <eir> <examples-dir>}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
export EIR_SCHEDULERS="${EIR_SCHEDULERS:-4}"

check() {
  local name="$1"
  local expected="$2"
  local actual
  actual="$("$EIR" run "$EXAMPLES/$name.eir")"
  if [[ "$actual" != "$expected" ]]; then
    echo "FAIL $name"
    echo "--- expected ---"
    printf '%s\n' "$expected"
    echo "--- actual ---"
    printf '%s\n' "$actual"
    return 1
  fi
  echo "PASS $name"
}

check hello $'hello\n{eir,3}\n[1,2,3]'
check fact "3628800"
check pingpong "{pong,42}"
check fib "832040"
check tail "500000500000"
check crash "alive"
check pingstress "done"
check parallel "done"
check edge $'42\n{positive,5}\n[one,two]'
check gc $'{1,[2,3],[97,98,99]}\n{1,[2,3],[97,98,99]}\nafter_loop\n[4,5,6]\nhold_ok\n{guard,7}\n[9,10]'
check gc2 $'{[1,{1,[1]}],ok,[2,{2,[2]}]}\n[[3,{3,[3]}],ok,[4,{4,[4]}]]\n{closure,[5,6]}\n[7,8]\ndone'
check gc3 $'true\n{1,[1,{1,[1]}]}\n{same_outer,9,{9,[9,{9,[9]}]}}\n{exit_reason,{big,[1,2,3,4]}}\ndone'
check deepeq $'true\ntrue\nfalse'
check bigmsg "100000"
check supervision $'{old_trap,false}\n{caught,error}\n{normal_exit,normal}\ndone'
check linkkill $'{propagated,error}'
check linkdead "dead_link_handled"
check linknormal "alive"
check features $'{selective,3}\none\ntwo\n{same,7}\n{outer,8}\n{adult,21}\n{case_outer,7}\n[negative,zero,positive]\n10\n[true,false]\n[false,true]\n42\n42\n120\n35\n[3.5,1.5,3,1]\n[false,true,true]\n[104,105]'

args_output="$("$EIR" run "$EXAMPLES/args.eir" -- one two)"
args_expected=$'2\n[[111,110,101],[116,119,111]]'
if [[ "$args_output" != "$args_expected" ]]; then
  echo "FAIL args"
  printf -- '--- expected ---\n%s\n--- actual ---\n%s\n' "$args_expected" "$args_output"
  exit 1
fi
echo "PASS args"

multi_output="$("$EIR" run "$EXAMPLES/multi/app.eir" "$EXAMPLES/multi/math.eir")"
if [[ "$multi_output" != $'42\n55\n{7,[7,7]}' ]]; then
  echo "FAIL multi"
  printf -- '%s\n' "$multi_output"
  exit 1
fi
echo "PASS multi"

explicit_main="$("$EIR" run "$EXAMPLES/multi/math.eir" "$EXAMPLES/multi/app.eir" -main app)"
if [[ "$explicit_main" != $'42\n55\n{7,[7,7]}' ]]; then
  echo "FAIL multi -main"
  printf -- '%s\n' "$explicit_main"
  exit 1
fi
echo "PASS multi -main"

"$EIR" emit-llvm "$EXAMPLES/multi/app.eir" "$EXAMPLES/multi/math.eir" \
  -o "$TMP/multi.ll"
if ! grep -q "load atomic ptr, ptr @eir_slot_" "$TMP/multi.ll" ||
   ! grep -q "call i32 @eir_register_export" "$TMP/multi.ll"; then
  echo "FAIL multi slots"
  exit 1
fi
echo "PASS multi slots"

cat > "$TMP/bad.eir" <<'EOF'
-module(bad).
-export([main/0]).
main() -> math:hidden().
EOF
if "$EIR" run "$EXAMPLES/multi/math.eir" "$TMP/bad.eir" >/dev/null 2>"$TMP/bad.err"; then
  echo "FAIL unexported"
  exit 1
fi
if ! grep -q "is not exported" "$TMP/bad.err"; then
  echo "FAIL unexported diagnostic"
  cat "$TMP/bad.err"
  exit 1
fi
echo "PASS unexported"

echo "all tests passed"
