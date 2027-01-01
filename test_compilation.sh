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

# Build a standalone program from $2, run it from directory $3, and require
# exit 0 with $4 present as a complete stdout line. Records a JSON entry under
# name $1.
aot_build_run_ok() {
    local name=$1 src=$2 dir=$3 marker=$4
    local bin="$dir/$name"
    if ! VYB_STDLIB="$PWD/stdlib" build/vyb "$src" --build "$bin" -O2 > /dev/null 2>&1; then
        echo "✗ Build failed: $name"
        TESTS_FAILED=$((TESTS_FAILED + 1))
        JENTRIES+=("\"$name\": {\"pass\":false, \"note\":\"build failed\"}")
        return 1
    fi
    local out rc
    out=$(cd "$dir" && ulimit -c 0 && "$bin" 2>&1)
    rc=$?
    if [ "$rc" -eq 0 ] && printf '%s\n' "$out" | grep -qx "$marker"; then
        echo "✓ Pass: $name (exit $rc)"
        TESTS_PASSED=$((TESTS_PASSED + 1))
        JENTRIES+=("\"$name\": {\"pass\":true}")
        return 0
    else
        echo "✗ Fail: $name (expected exit 0 and '$marker', got exit $rc, output: $out)"
        TESTS_FAILED=$((TESTS_FAILED + 1))
        JENTRIES+=("\"$name\": {\"pass\":false, \"exit\":$rc}")
        return 1
    fi
}

# #519 follow-up, file primitives: the same interposition class as fs::mkdir,
# for pread/pwrite. The program defines bare Vyb `pread`/`pwrite` wrappers that
# return sentinel failures; the runtime reaches the kernel through
# vyb_raw_pread/vyb_raw_pwrite, so io read_at/write_at see the real file data.
aot_pread_pwrite_no_interpose() {
    local work
    work=$(mktemp -d)
    cat > "$work/file.vyb" <<'VYB'
import io::{open, open_write, write_str, read_at, write_at, close, FileFlag}

share(all)
pread(a<Int>, b<Int>, c<Int>, d<Int>)<Int> -> { return -101 }
share(all)
pwrite(a<Int>, b<Int>, c<Int>, d<Int>)<Int> -> { return -102 }

main()<Int> -> {
    path<String> = "probe.bin"
    match (open_write(path)) {
        w -> {
            n<Int> = write_str(w, "hello vyb") else -1
            if (n != 9) { close(w); return 1 }
            close(w)
        }
        ? -> { return 2 }
    }
    match (open(path, FileFlag::RDWR)) {
        f -> {
            s<String> = read_at(f, 0, 5) else "ERR"
            if (s != "hello") { close(f); return 3 }
            v<Vec<UInt8>> = Vec()
            v.push(65 as UInt8)
            v.push(66 as UInt8)
            n2<Int> = write_at(f, 1, v) else -1
            if (n2 != 2) { close(f); return 4 }
            check<String> = read_at(f, 0, 100) else "ERR"
            if (check != "hABlo vyb") { close(f); return 5 }
            close(f)
        }
        ? -> { return 6 }
    }
    println("interpose-file-ok")
    return 0
}
VYB
    echo "Testing (aot/pread-pwrite-interpose): #519 follow-up"
    aot_build_run_ok "aot_pread_pwrite_no_interpose" "$work/file.vyb" "$work" "interpose-file-ok"
    local r=$?
    rm -rf "$work"
    return $r
}

# #519 follow-up, socket surface: a standalone program defining bare Vyb
# `socket`/`listen`/`accept`/`connect`/`send`/`recv`/`sendto`/`recvfrom`/
# `setsockopt`/`getsockopt`/`getsockname`/`poll` wrappers must still be able to
# open, bind, listen, connect, accept, send/receive over a TCP loopback pair and
# send/receive a UDP datagram.
aot_socket_no_interpose() {
    local work
    work=$(mktemp -d)
    cat > "$work/net.vyb" <<'VYB'
import network

share(all)
socket(a<Int>, b<Int>, c<Int>)<Int> -> { return -201 }
share(all)
listen(a<Int>, b<Int>)<Int> -> { return -203 }
share(all)
accept(a<Int>, b<Int>, c<Int>)<Int> -> { return -204 }
share(all)
connect(a<Int>, b<Int>, c<Int>)<Int> -> { return -205 }
share(all)
send(a<Int>, b<Int>, c<Int>, d<Int>)<Int> -> { return -206 }
share(all)
recv(a<Int>, b<Int>, c<Int>, d<Int>)<Int> -> { return -207 }
share(all)
sendto(a<Int>, b<Int>, c<Int>, d<Int>)<Int> -> { return -208 }
share(all)
recvfrom(a<Int>, b<Int>, c<Int>, d<Int>)<Int> -> { return -209 }
share(all)
setsockopt(a<Int>, b<Int>, c<Int>, d<Int>, e<Int>)<Int> -> { return -210 }
share(all)
getsockopt(a<Int>, b<Int>, c<Int>, d<Int>, e<Int>)<Int> -> { return -211 }
share(all)
getsockname(a<Int>, b<Int>, c<Int>)<Int> -> { return -212 }
share(all)
poll(a<Int>, b<Int>, c<Int>)<Int> -> { return -213 }

main()<Int> -> {
    match (tcp_listen("127.0.0.1", 0, 4)) {
        l -> {
            port<Int> = l.local_port()
            if (port <= 0) { l.close(); return 1 }
            cli<Int> = socket_open(Socket::AF_INET, Socket::SOCK_STREAM, 0) else -1
            if (cli < 0) { l.close(); return 2 }
            if (!(socket_set_timeout(cli, 2000) else false)) { socket_close(cli); l.close(); return 3 }
            if (!(socket_connect(cli, "127.0.0.1", port) else false)) { socket_close(cli); l.close(); return 4 }
            conn<Int> = socket_accept(l.fd) else -1
            if (conn < 0) { socket_close(cli); l.close(); return 5 }
            n<Int> = socket_send(cli, "ping") else -1
            if (n != 4) { socket_close(conn); socket_close(cli); l.close(); return 6 }
            got<String> = socket_recv(conn, 4) else ""
            if (got != "ping") { socket_close(conn); socket_close(cli); l.close(); return 7 }
            socket_close(conn)
            socket_close(cli)
            l.close()
        }
        ? -> { return 8 }
    }
    match (udp_bind("127.0.0.1", 0)) {
        s -> {
            sp<Int> = s.local_port()
            if (sp <= 0) { s.close(); return 9 }
            match (udp_bind("127.0.0.1", 0)) {
                c -> {
                    n2<Int> = udp_send_to(c, "127.0.0.1", sp, "dgram") else -1
                    if (n2 != 5) { c.close(); s.close(); return 10 }
                    got2<String> = udp_recv_from(s, 16) else ""
                    if (got2 != "dgram") { c.close(); s.close(); return 11 }
                    c.close()
                    s.close()
                }
                ? -> { s.close(); return 12 }
            }
        }
        ? -> { return 13 }
    }
    println("interpose-net-ok")
    return 0
}
VYB
    echo "Testing (aot/socket-interpose): #519 follow-up"
    aot_build_run_ok "aot_socket_no_interpose" "$work/net.vyb" "$work" "interpose-net-ok"
    local r=$?
    rm -rf "$work"
    return $r
}

# #519 follow-up, non-syscall socket helpers: getaddrinfo/freeaddrinfo and
# inet_pton/inet_ntop cannot be routed through raw syscalls, so on Linux the
# runtime parses/formats addresses locally and resolves names via /etc/hosts +
# a minimal DNS client. A standalone program defining bare Vyb functions with
# those names must still resolve "localhost"/a literal and complete a UDP
# loopback exchange whose peer address is formatted by the runtime.
aot_resolver_no_interpose() {
    local work
    work=$(mktemp -d)
    cat > "$work/resolve.vyb" <<'VYB'
import network

share(all)
inet_pton(a<Int>, b<Int>, c<Int>)<Int> -> { return -301 }
share(all)
inet_ntop(a<Int>, b<Int>, c<Int>)<Int> -> { return -302 }
share(all)
getaddrinfo(a<Int>, b<Int>, c<Int>, d<Int>)<Int> -> { return -303 }
share(all)
freeaddrinfo(a<Int>)<Int> -> { return -304 }

main()<Int> -> {
    ip<String> = socket_resolve("localhost") else ""
    if (ip != "127.0.0.1") { return 1 }
    ip2<String> = socket_resolve("127.0.0.1") else "ERR"
    if (ip2 != "127.0.0.1") { return 2 }
    match (udp_bind("127.0.0.1", 0)) {
        s -> {
            sp<Int> = s.local_port()
            if (sp <= 0) { s.close(); return 3 }
            match (udp_bind("127.0.0.1", 0)) {
                c -> {
                    n<Int> = udp_send_to(c, "127.0.0.1", sp, "dgram") else -1
                    if (n != 5) { c.close(); s.close(); return 4 }
                    got<String> = udp_recv_from(s, 16) else ""
                    if (got != "dgram") { c.close(); s.close(); return 5 }
                    peer<String> = udp_last_peer_ip() else ""
                    if (peer != "127.0.0.1") { c.close(); s.close(); return 6 }
                    c.close()
                    s.close()
                }
                ? -> { s.close(); return 7 }
            }
        }
        ? -> { return 8 }
    }
    println("interpose-resolver-ok")
    return 0
}
VYB
    echo "Testing (aot/resolver-interpose): #519 follow-up"
    aot_build_run_ok "aot_resolver_no_interpose" "$work/resolve.vyb" "$work" "interpose-resolver-ok"
    local r=$?
    rm -rf "$work"
    return $r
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
aot_pread_pwrite_no_interpose
aot_socket_no_interpose
aot_resolver_no_interpose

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
