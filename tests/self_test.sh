#!/bin/sh
set -eu

RUNTEST=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
WORKDIR=$(mktemp -d "${HOME}/tmp/runtest-self.XXXXXX" 2>/dev/null || mktemp -d)
trap 'rm -rf "$WORKDIR"' EXIT

fail() {
    printf 'FAIL: %s\n' "$1" >&2
    exit 1
}

TDIR="$WORKDIR/suite"
mkdir -p "$TDIR/unit" "$TDIR/golden"

# 1. Exit-code tests (pass, skip, fail)
cat > "$TDIR/unit/pass.sh" <<'EOF'
#!/bin/sh
echo "isolated cwd: $(pwd)"
exit 0
EOF
chmod +x "$TDIR/unit/pass.sh"

cat > "$TDIR/unit/skip.sh" <<'EOF'
#!/bin/sh
exit 77
EOF
chmod +x "$TDIR/unit/skip.sh"

cat > "$TDIR/unit/fail.sh" <<'EOF'
#!/bin/sh
echo "boom detail"
exit 3
EOF
chmod +x "$TDIR/unit/fail.sh"

# 2. Golden-file (.exp) test
cat > "$TDIR/golden/greet.sh" <<'EOF'
#!/bin/sh
echo "hello from $0"
EOF
chmod +x "$TDIR/golden/greet.sh"
cat > "$TDIR/golden/greet.exp" <<'EOF'
hello from SCRIPT
[status 0]
EOF

# 3. Slow test for timeout
cat > "$TDIR/unit/slow.sh" <<'EOF'
#!/bin/sh
sleep 5
EOF
chmod +x "$TDIR/unit/slow.sh"

# Test -l (list) and -k (filter)
LIST=$("$RUNTEST" -l -k pass -k greet "$TDIR")
printf '%s\n' "$LIST" | grep -q 'unit/pass.sh' || fail "list missing pass.sh"
printf '%s\n' "$LIST" | grep -q 'golden/greet.sh' || fail "list missing greet.sh"
if printf '%s\n' "$LIST" | grep -q 'fail.sh'; then
    fail "filter leaked fail.sh"
fi

# Test bundled short flags (-vt, -j2) and --option=value long flags
OUT=$("$RUNTEST" -vt -j2 --pattern=pass --pattern=skip --pattern=greet "$TDIR")
printf '%s\n' "$OUT" | grep -q '2 passed, 1 skipped, 0 failed' || fail "unexpected pass/skip summary: $OUT"

# Test TAP output
TAP=$("$RUNTEST" --tap -k pass -k skip "$TDIR")
printf '%s\n' "$TAP" | grep -q '^TAP version 13$' || fail "missing TAP header"
printf '%s\n' "$TAP" | grep -q '^1\.\.2$' || fail "missing TAP plan"
printf '%s\n' "$TAP" | grep -q '# SKIP$' || fail "missing TAP skip"

# Test failure + -F (rerun-failed)
STATE="$WORKDIR/failed.state"
set +e
RUNTEST_STATE="$STATE" "$RUNTEST" -k pass -k fail "$TDIR" >/dev/null 2>&1
RC=$?
set -e
[ "$RC" -eq 1 ] || fail "expected exit 1 on failure, got $RC"
grep -q '^unit/fail\.sh$' "$STATE" || fail "state file missing failed test"

RERUN_LIST=$(RUNTEST_STATE="$STATE" "$RUNTEST" -l -F "$TDIR")
[ "$RERUN_LIST" = "unit/fail.sh" ] || fail "rerun-failed list mismatch: $RERUN_LIST"

# Test timeout (-T 1)
set +e
TOUT=$(RUNTEST_STATE="$STATE" "$RUNTEST" -T 1 -k slow "$TDIR" 2>&1)
RC=$?
set -e
[ "$RC" -eq 1 ] || fail "expected exit 1 on timeout, got $RC"
printf '%s\n' "$TOUT" | grep -q 'TIMEOUT unit/slow.sh' || fail "missing TIMEOUT output: $TOUT"

# Test -u (update golden file)
printf 'wrong\n' > "$TDIR/golden/greet.exp"
"$RUNTEST" -u -k greet "$TDIR" >/dev/null || fail "golden update failed"
grep -q '^hello from SCRIPT$' "$TDIR/golden/greet.exp" || fail "golden file not updated"

printf 'PASS: all runtest self-tests passed\n'
