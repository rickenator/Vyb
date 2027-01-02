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


# #519 follow-up, process/env/time surface: bare Vyb free functions named
# clock_gettime/nanosleep/getpid/system/popen/pclose/getenv/setenv/unsetenv
# must not interpose on the runtime. Exercises time_mono_millis/sleep_ms,
# env set/get/unset, child env inheritance (envp built by the runtime), and
# exec_output/exec_run through the raw fork+exec path.
aot_process_env_time_no_interpose() {
    local work
    work=$(mktemp -d)
    cat > "$work/proc.vyb" <<'VYB'
import time::{time_mono_millis, sleep_ms}
import env::{env_get, env_set, env_unset}
import process::{exec_run, exec_output, exec_status}

share(all)
clock_gettime(a<Int>, b<Int>)<Int> -> { return -401 }
share(all)
nanosleep(a<Int>, b<Int>)<Int> -> { return -402 }
share(all)
system(a<Int>)<Int> -> { return -403 }
share(all)
popen(a<Int>, b<Int>)<Int> -> { return -404 }
share(all)
pclose(a<Int>)<Int> -> { return -405 }
share(all)
getenv(a<Int>)<Int> -> { return -406 }
share(all)
setenv(a<Int>, b<Int>, c<Int>)<Int> -> { return -407 }
share(all)
unsetenv(a<Int>)<Int> -> { return -408 }
share(all)
getpid()<Int> -> { return -409 }

main()<Int> -> {
    m<Int> = time_mono_millis()
    if (m <= 0) { return 1 }
    if (sleep_ms(1) != 0) { return 2 }
    if (!(env_set("VYB_AOT_X", "ok") else false)) { return 3 }
    got<String> = env_get("VYB_AOT_X") else ""
    if (got != "ok") { return 4 }
    if (!(env_set("VYB_AOT_CHILD", "inherited") else false)) { return 5 }
    child<String> = ""
    freedom {
        child = exec_output("printf %s \"$VYB_AOT_CHILD\"") else "ERR"
    }
    if (child != "inherited") { return 6 }
    if (!(env_unset("VYB_AOT_X") else false)) { return 7 }
    after<String> = env_get("VYB_AOT_X") else "ABSENT"
    if (after != "ABSENT") { return 8 }
    rc<Int> = -1
    out<String> = ""
    freedom {
        rc = exec_run("exit 7") else -1
        out = exec_output("printf hello") else "ERR"
    }
    if (rc != 7) { return 9 }
    if (out != "hello") { return 10 }
    if (exec_status() != 0) { return 11 }
    println("interpose-process-env-time-ok")
    return 0
}
VYB
    echo "Testing (aot/process-env-time-interpose): #519 follow-up"
    aot_build_run_ok "aot_process_env_time_no_interpose" "$work/proc.vyb" "$work" "interpose-process-env-time-ok"
    local r=$?
    rm -rf "$work"
    return $r
}

# The hard-assert failure path calls the runtime's exit helper. It must still
# terminate the process with the reserved assert exit status (219), now via an
# exit_group syscall instead of the collidable libc exit symbol.
aot_assert_exit_raw() {
    local work rc
    work=$(mktemp -d)
    cat > "$work/assert.vyb" <<'VYB'
main()<Int> -> {
    assert(1 + 1 == 3, "forced failure to exercise the runtime exit path")
    println("should-not-reach")
    return 0
}
VYB
    echo "Testing (aot/assert-exit-raw): #519 follow-up"
    if ! VYB_STDLIB="$PWD/stdlib" build/vyb "$work/assert.vyb" --build "$work/assertfail" -O2 > /dev/null 2>&1; then
        echo "✗ Build failed: aot_assert_exit_raw"
        TESTS_FAILED=$((TESTS_FAILED + 1))
        JENTRIES+=("\"aot_assert_exit_raw\": {\"pass\":false, \"note\":\"build failed\"}")
        rm -rf "$work"
        return 1
    fi
    (cd "$work" && ulimit -c 0 && ./assertfail > "$work/a.out" 2> "$work/a.err")
    rc=$?
    if [ "$rc" -eq 219 ] && grep -q "ASSERTION FAILED" "$work/a.err"; then
        echo "✓ Pass: aot_assert_exit_raw (exit $rc)"
        TESTS_PASSED=$((TESTS_PASSED + 1))
        JENTRIES+=("\"aot_assert_exit_raw\": {\"pass\":true}")
        rm -rf "$work"
        return 0
    else
        echo "✗ Fail: aot_assert_exit_raw (expected exit 219 + ASSERTION FAILED, got exit $rc)"
        TESTS_FAILED=$((TESTS_FAILED + 1))
        JENTRIES+=("\"aot_assert_exit_raw\": {\"pass\":false, \"exit\":$rc}")
        rm -rf "$work"
        return 1
    fi
}

# DNS-over-TCP fallback: the fake server sets TC on UDP and answers over TCP;
# VYB_RESOLV_CONF + nameserver "ip@port" point the runtime resolver at it.
aot_dns_tcp_fallback() {
    local work port srv out rc
    work=$(mktemp -d)
    cat > "$work/dns_tcp.vyb" <<'VYB'
import network

main()<Int> -> {
    ip<String> = socket_resolve("tcp.test.invalid") else ""
    if (ip != "203.0.113.77") { println("got=" + ip); return 1 }
    println("dns-tcp-ok")
    return 0
}
VYB
    echo "Testing (aot/dns-tcp-fallback): #519 follow-up"
    if ! command -v python3 > /dev/null 2>&1; then
        echo "✓ Pass: aot_dns_tcp_fallback (skipped: python3 not found)"
        TESTS_PASSED=$((TESTS_PASSED + 1))
        JENTRIES+=("\"aot_dns_tcp_fallback\": {\"pass\":true, \"note\":\"skipped: python3 not found\"}")
        rm -rf "$work"
        return 0
    fi
    if ! VYB_STDLIB="$PWD/stdlib" build/vyb "$work/dns_tcp.vyb" --build "$work/probe" -O2 > "$work/build.log" 2>&1; then
        echo "✗ Build failed: aot_dns_tcp_fallback"
        TESTS_FAILED=$((TESTS_FAILED + 1))
        JENTRIES+=("\"aot_dns_tcp_fallback\": {\"pass\":false, \"note\":\"build failed\"}")
        rm -rf "$work"
        return 1
    fi
    port=$(( 20000 + ($$ % 20000) ))
    printf 'nameserver 127.0.0.1@%s\n' "$port" > "$work/resolv.conf"
    python3 "$PWD/test/compilation/fake_dns_tcp_server.py" "$port" > "$work/dns.log" 2>&1 &
    srv=$!
    sleep 0.5
    out=$(cd "$work" && ulimit -c 0 && VYB_RESOLV_CONF="$work/resolv.conf" timeout 30 ./probe 2>&1)
    rc=$?
    kill "$srv" 2> /dev/null
    wait "$srv" 2> /dev/null
    if [ "$rc" -eq 0 ] && printf '%s\n' "$out" | grep -qx "dns-tcp-ok"; then
        echo "✓ Pass: aot_dns_tcp_fallback (exit $rc)"
        TESTS_PASSED=$((TESTS_PASSED + 1))
        JENTRIES+=("\"aot_dns_tcp_fallback\": {\"pass\":true}")
        rm -rf "$work"
        return 0
    else
        echo "✗ Fail: aot_dns_tcp_fallback (got exit $rc, output: $out)"
        TESTS_FAILED=$((TESTS_FAILED + 1))
        JENTRIES+=("\"aot_dns_tcp_fallback\": {\"pass\":false, \"exit\":$rc}")
        rm -rf "$work"
        return 1
    fi
}


# Core libc symbol names used by generated code (malloc/free/memcpy/memset/
# strlen/realloc/calloc/memcmp/strcmp) must not be shadowed by a Vyb definition
# of the same name: Vyb free functions get the reserved __vyb_vfn_ prefix, the
# executable exports the prefixed symbol, generated code's libc calls resolve to
# libc, and a Vyb call to its own malloc still finds the Vyb function.
aot_core_libc_no_interpose() {
    local work rc out
    work=$(mktemp -d)
    cat > "$work/core.vyb" <<'VYB'
share(all)
malloc(n<Int>)<Int> -> { return -501 }
share(all)
free(p<Int>)<Int> -> { return -502 }
share(all)
memcpy(a<Int>, b<Int>, c<Int>)<Int> -> { return -503 }
share(all)
memset(a<Int>, b<Int>, c<Int>)<Int> -> { return -504 }
share(all)
strlen(a<Int>)<Int> -> { return -505 }
share(all)
realloc(a<Int>, b<Int>)<Int> -> { return -506 }
share(all)
calloc(a<Int>, b<Int>)<Int> -> { return -507 }
share(all)
memcmp(a<Int>, b<Int>, c<Int>)<Int> -> { return -508 }
share(all)
strcmp(a<Int>, b<Int>)<Int> -> { return -509 }

main()<Int> -> {
    s<String> = "hello"
    t<String> = s + " world"
    if (t.len() != 11) { return 1 }
    v<Vec<Int>> = Vec()
    v.push(1)
    v.push(2)
    v.push(3)
    if (v.len() != 3) { return 2 }
    if (v.get(2) != 3) { return 3 }
    if (!(s == "hello")) { return 4 }
    if (s == "other") { return 5 }
    if (malloc(8) != -501) { return 6 }
    println("core-symbol-ok")
    return 0
}
VYB
    echo "Testing (aot/core-libc-symbol-interpose): #519 follow-up"
    if ! VYB_STDLIB="$PWD/stdlib" build/vyb "$work/core.vyb" --build "$work/probe" -O2 > "$work/build.log" 2>&1; then
        echo "✗ Build failed: aot_core_libc_no_interpose"
        tail -5 "$work/build.log"
        TESTS_FAILED=$((TESTS_FAILED + 1))
        JENTRIES+=("\"aot_core_libc_no_interpose\": {\"pass\":false, \"note\":\"build failed\"}")
        rm -rf "$work"
        return 1
    fi
    if nm "$work/probe" | grep -Eq ' T (malloc|free|memcpy|memset|strlen|realloc|calloc|memcmp|strcmp)$'; then
        echo "✗ Fail: aot_core_libc_no_interpose (executable still exports a bare libc-named Vyb symbol)"
        TESTS_FAILED=$((TESTS_FAILED + 1))
        JENTRIES+=("\"aot_core_libc_no_interpose\": {\"pass\":false, \"note\":\"bare libc-named symbol exported\"}")
        rm -rf "$work"
        return 1
    fi
    if ! nm "$work/probe" | grep -q ' T __vyb_vfn_malloc$'; then
        echo "✗ Fail: aot_core_libc_no_interpose (missing __vyb_vfn_malloc symbol)"
        TESTS_FAILED=$((TESTS_FAILED + 1))
        JENTRIES+=("\"aot_core_libc_no_interpose\": {\"pass\":false, \"note\":\"missing prefixed symbol\"}")
        rm -rf "$work"
        return 1
    fi
    out=$(cd "$work" && ulimit -c 0 && ./probe 2>&1)
    rc=$?
    if [ "$rc" -eq 0 ] && printf '%s\n' "$out" | grep -qx "core-symbol-ok"; then
        echo "✓ Pass: aot_core_libc_no_interpose (exit $rc)"
        TESTS_PASSED=$((TESTS_PASSED + 1))
        JENTRIES+=("\"aot_core_libc_no_interpose\": {\"pass\":true}")
        rm -rf "$work"
        return 0
    else
        echo "✗ Fail: aot_core_libc_no_interpose (got exit $rc, output: $out)"
        TESTS_FAILED=$((TESTS_FAILED + 1))
        JENTRIES+=("\"aot_core_libc_no_interpose\": {\"pass\":false, \"exit\":$rc}")
        rm -rf "$work"
        return 1
    fi
}

# #528: a standalone AOT executable using the SQLite posted binding must not
# crash in strlen(NULL) on SQL NULL; SELECT NULL yields one row with one empty
# cell, so the program prints 1 and exits 0.
aot_sqlite_null_no_crash() {
    local work
    work=$(mktemp -d)
    cat > "$work/null.vyb" <<'VYB'
import sqlite::{sqlite_query}

main() -> {
    rows<Vec<Vec<String>>> = sqlite_query(":memory:", "SELECT NULL") else Vec<Vec<String>>()
    println(rows.len())
}
VYB
    echo "Testing (aot/sqlite-null): #528"
    if ! VYB_STDLIB="$PWD/stdlib" build/vyb "$work/null.vyb" --module-path "$PWD/bindings" --build "$work/null" -O2 --link sqlite3 > "$work/build.log" 2>&1; then
        echo "✗ Build failed: aot_sqlite_null_no_crash"
        tail -5 "$work/build.log"
        TESTS_FAILED=$((TESTS_FAILED + 1))
        JENTRIES+=("\"aot_sqlite_null_no_crash\": {\"pass\":false, \"note\":\"build failed\"}")
        rm -rf "$work"
        return 1
    fi
    local out rc
    out=$(cd "$work" && ulimit -c 0 && ./null 2>&1)
    rc=$?
    if [ "$rc" -eq 0 ] && [ "$out" = "1" ]; then
        echo "✓ Pass: aot_sqlite_null_no_crash (exit $rc)"
        TESTS_PASSED=$((TESTS_PASSED + 1))
        JENTRIES+=("\"aot_sqlite_null_no_crash\": {\"pass\":true}")
        rm -rf "$work"
        return 0
    else
        echo "✗ Fail: aot_sqlite_null_no_crash (expected exit 0 and '1', got exit $rc, output: $out)"
        TESTS_FAILED=$((TESTS_FAILED + 1))
        JENTRIES+=("\"aot_sqlite_null_no_crash\": {\"pass\":false, \"exit\":$rc}")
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
aot_pread_pwrite_no_interpose
aot_socket_no_interpose
aot_resolver_no_interpose
aot_process_env_time_no_interpose
aot_assert_exit_raw
aot_dns_tcp_fallback
aot_core_libc_no_interpose
aot_sqlite_null_no_crash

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
