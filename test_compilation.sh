#!/bin/bash
# Test AOT compilation of Vyb examples (`--build`) -- #158 (+ #166 aspect suite).
#
# The compiled executable must write the program's main-return value (JSON-serialized)
# to stdout and exit with it (an Int return is the exit status, low 8 bits), matching
# the JIT contract enforced by test/run_tests.vyb, OR (for the native/aspect
# conformance set) exit with the test's integer @expect-return (0 when it has none). Pass `--json <file>`
# for machine-readable per-test results + totals (reproducible release evidence);
# the exit code is 0 only when every test passes.

JSON_FILE=""
if [ "$1" == "--json" ] && [ -n "$2" ]; then
    JSON_FILE="$2"
fi

echo "=========================================="
echo "Vyb AOT Compilation Test Suite v0.5.0 (#158)"
echo "=========================================="
echo

TESTS_PASSED=0
TESTS_FAILED=0
# JSON entry per test: escaped minimal ("name":{"pass":bool,"note":str})
declare -a JENTRIES

test_compile() {
    local test_file=$1
    local expected_return=$2
    local test_name=$(basename "$test_file" .vyb)

    echo "Testing: $test_name"

    if ! build/vyb "$test_file" --build "test_output_$test_name" -O2 > /dev/null 2>&1; then
        echo "✗ Build failed: $test_name"
        TESTS_FAILED=$((TESTS_FAILED + 1))
        JENTRIES+=("\"$test_name\": {\"pass\":false, \"note\":\"build failed\"}")
        return 1
    fi

    local output
    output=$(./test_output_$test_name 2>&1)
    local actual_exit=$?

    local actual_return
    actual_return=$(printf '%s\n' "$output" | sed '/^$/d' | tail -1)
    local expected_exit=0
    if [[ "$expected_return" =~ ^-?[0-9]+$ ]]; then expected_exit=$(( expected_return & 255 )); fi

    if [ "$actual_exit" -eq "$expected_exit" ] && [ "$actual_return" = "$expected_return" ]; then
        echo "✓ Pass: $test_name (exit code: $actual_exit, return: $actual_return)"
        TESTS_PASSED=$((TESTS_PASSED + 1))
        JENTRIES+=("\"$test_name\": {\"pass\":true, \"return\":\"$actual_return\"}")
        rm -f "test_output_$test_name" "test_output_$test_name.o"
        return 0
    else
        echo "✗ Fail: $test_name (expected exit $expected_exit and return: $expected_return, got exit: $actual_exit, return: $actual_return)"
        TESTS_FAILED=$((TESTS_FAILED + 1))
        JENTRIES+=("\"$test_name\": {\"pass\":false, \"expected\":\"$expected_return\", \"exit\":$actual_exit, \"return\":\"$actual_return\"}")
        return 1
    fi
}

# #166: native (AOT) conformance for the generic/aspect suite. Each @expect:
# pass test is compiled natively and run; assertion is that it exits with its
# integer @expect-return (low 8 bits; 0 when it declares none), since an Int main()
# return is the exit status. VYB_STDLIB lets the module imports resolve for --build.
native_aspect() {
    local test_file=$1
    local test_name=$(basename "$test_file" .vyb)
    echo "Testing (native/aspect): $test_name"
    if ! VYB_STDLIB=stdlib build/vyb "$test_file" --build "test_output_$test_name" -O2 > /dev/null 2>&1; then
        echo "✗ Build failed: $test_name"
        TESTS_FAILED=$((TESTS_FAILED + 1))
        JENTRIES+=("\"$test_name (native)\": {\"pass\":false, \"note\":\"build failed\"}")
        return 1
    fi
    local expected_exit=0 declared
    declared=$(grep -m1 -o '// @expect-return: *-\?[0-9]\+ *$' "$test_file" | sed 's/.*: *//; s/ *$//')
    if [ -n "$declared" ]; then expected_exit=$(( declared & 255 )); fi
    local actual_exit
    ./test_output_$test_name > /dev/null 2>&1
    actual_exit=$?
    if [ "$actual_exit" -eq "$expected_exit" ]; then
        echo "✓ Pass: $test_name (native, exit $actual_exit)"
        TESTS_PASSED=$((TESTS_PASSED + 1))
        JENTRIES+=("\"$test_name (native)\": {\"pass\":true}")
    else
        echo "✗ Fail: $test_name (native, expected exit $expected_exit, got: $actual_exit)"
        TESTS_FAILED=$((TESTS_FAILED + 1))
        JENTRIES+=("\"$test_name (native)\": {\"pass\":false, \"exit\":$actual_exit}")
    fi
    rm -f "test_output_$test_name" "test_output_$test_name.o"
    return 0
}

# #519: a standalone executable that defines a bare Vyb `mkdir` (the stdlib
# fs::mkdir) must not interpose on the runtime's own directory creation. The
# runtime reaches the kernel through a raw syscall (vyb_raw_mkdir), so the
# program creates the directory, exits 0, and the directory exists. Before the
# fix the runtime's libc mkdir() bound to the Vyb wrapper and recursed until
# SIGSEGV (exit 139).
aot_mkdir_no_interpose() {
    local work rc
    work=$(mktemp -d)
    cat > "$work/mkdir.vyb" <<'VYB'
import fs::{mkdir}
main()<Int> -> {
    match (mkdir("child")) { ok -> { println("true"); return 0 } ? -> { return 1 } }
}
VYB
    echo "Testing (aot/mkdir-interpose): #519"
    if ! VYB_STDLIB="$PWD/stdlib" build/vyb "$work/mkdir.vyb" --build "$work/repro" -O2 > /dev/null 2>&1; then
        echo "✗ Build failed: #519 mkdir interpose"
        TESTS_FAILED=$((TESTS_FAILED + 1))
        JENTRIES+=("\"aot_mkdir_no_interpose\": {\"pass\":false, \"note\":\"build failed\"}")
        rm -rf "$work"
        return 1
    fi
    (cd "$work" && ulimit -c 0 && ./repro > /dev/null 2>&1)
    rc=$?
    if [ "$rc" -eq 0 ] && [ -d "$work/child" ]; then
        echo "✓ Pass: aot_mkdir_no_interpose (exit $rc, directory created)"
        TESTS_PASSED=$((TESTS_PASSED + 1))
        JENTRIES+=("\"aot_mkdir_no_interpose\": {\"pass\":true}")
        rm -rf "$work"
        return 0
    else
        echo "✗ Fail: aot_mkdir_no_interpose (expected exit 0 and child/ to exist, got exit $rc, dir_exists=$([ -d "$work/child" ] && echo yes || echo no))"
        TESTS_FAILED=$((TESTS_FAILED + 1))
        JENTRIES+=("\"aot_mkdir_no_interpose\": {\"pass\":false, \"exit\":$rc}")
        rm -rf "$work"
        return 1
    fi
}

echo "Running compilation tests..."
echo

test_compile "test/compilation/test_compile.vyb" 49
test_compile "test/compilation/binary_tree.vyb" 60
test_compile "test/compilation/binary_tree_complex.vyb" 350

echo "Running native/aspect conformance tests (#166)..."
echo

native_aspect test/aspect/test_aspect_inheritance_valid.vyb
native_aspect test/aspect/test_bind_concrete_generic.vyb
native_aspect test/aspect/test_bind_precedence_bounded_first.vyb
native_aspect test/aspect/test_bind_precedence_bounded_last.vyb
native_aspect test/aspect/test_mono_direct.vyb
native_aspect test/aspect/test_generic_fn_string_ret.vyb
native_aspect test/aspect/test_qualified_call_on_type_param.vyb
native_aspect test/aspect/test_unqualified_call_on_type_param.vyb
native_aspect test/aspect/test_associated_type_positive.vyb
native_aspect test/aspect/test_associated_type_constraint_default.vyb
native_aspect test/aspect/test_associated_type_default.vyb
native_aspect test/aspect/test_bind_primitive_target.vyb
native_aspect test/aspect/test_method_call.vyb
native_aspect test/aspect/test_trait_impl.vyb
native_aspect test/aspect/test_receiver_bare_self_basic.vyb

echo "Running AOT symbol-interposition regressions..."
echo
aot_mkdir_no_interpose

echo
echo "=========================================="
echo "Test Summary"
echo "=========================================="
echo "Passed: $TESTS_PASSED"
echo "Failed: $TESTS_FAILED"
echo

if [ -n "$JSON_FILE" ]; then
    # Machine-readable evidence: revision + per-test results + totals.
    local_rev=$(git rev-parse HEAD 2>/dev/null || echo "unknown")
    {
        echo "{"
        echo "  \"suite\": \"aot-native\","
        echo "  \"revision\": \"$local_rev\","
        echo "  \"command\": \"test_compilation.sh --json $JSON_FILE\","
        echo "  \"tests\": {"
        for ((i = 0; i < ${#JENTRIES[@]}; i++)); do
            if [ $i -gt 0 ]; then echo ","; fi
            printf "    %s" "${JENTRIES[$i]}"
        done
        echo ""
        echo "  },"
        echo "  \"total\": $((TESTS_PASSED + TESTS_FAILED)),"
        echo "  \"passed\": $TESTS_PASSED,"
        echo "  \"failed\": $TESTS_FAILED"
        echo "}"
    } > "$JSON_FILE"
    echo "AOT evidence written to $JSON_FILE"
fi

if [ $TESTS_FAILED -eq 0 ]; then
    echo "All tests passed! ✓"
    exit 0
else
    echo "Some tests failed! ✗"
    exit 1
fi
