"""Linux integration tests. Run from the repository root."""
import contextlib
import os
from pathlib import Path
import platform
import re
import resource
import select
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib

MARKET = {1: ("Bulbasaur", 300), 4: ("Charmander", 500), 7: ("Squirtle", 400),
          25: ("Pikachu", 600), 133: ("Eevee", 800)}
STATUS = ("SUCCESS", "INVALID_REQUEST", "INVALID_PLAYER", "INVALID_POKEMON",
          "INVALID_QUANTITY", "INSUFFICIENT_BALANCE", "INSUFFICIENT_STOCK",
          "INSUFFICIENT_INVENTORY", "INVALID_CHECKSUM", "INTERNAL_ERROR", "SERVER_BUSY")
BUY_ONE = "player_id=1 pokemon_id=25 quantity=1"
TARGETS = {"benchmark": (100, 100), "benchmark-heavy": (1000, 100),
           "benchmark-extreme": (10000, 100), "benchmark-million": (100, 10000)}
RESULTS = Path("docs/results")
TIMEOUT = 600


def check(condition, detail):
    if not condition:
        raise AssertionError(detail)


def packet(op, body="", status=0):
    data = body.encode("ascii")
    header = struct.pack("!IHHI", len(data), op, status, 0)
    return header[:8] + struct.pack("!I", zlib.crc32(header + data)) + data


def read_exact(sock, size):
    data = bytearray()
    while len(data) < size:
        part = sock.recv(size - len(data))
        check(part, "Unexpected EOF")
        data.extend(part)
    return bytes(data)


def response(sock, op, status=0):
    header = read_exact(sock, 12)
    size, code, result, crc = struct.unpack("!IHHI", header)
    check(size <= 4096, size)
    data = read_exact(sock, size)
    check(crc == zlib.crc32(header[:8] + bytes(4) + data), "Bad response CRC")
    check((code, result) == (op, status), (code, result, op, status, data))
    text = data.decode("ascii")
    if status:
        check(text == "error=" + STATUS[status], text)
    return text


def ask(sock, op, body="", status=0):
    sock.sendall(packet(op, body))
    return response(sock, op, status)


def connect(port):
    return socket.create_connection(("127.0.0.1", port), timeout=6)


def stats(sock):
    fields = {}
    for line in ask(sock, 6).splitlines():
        key, value = line.split("=")
        fields[key] = int(value)
    for name in ("total_requests", "successful_trades", "rejected_trades",
                 "active_connections", "peak_connections", "total_connections", "total_balance"):
        check(name in fields, name)
    return fields


def conservation(s, initial):
    check(min(s.values()) >= 0, s)
    value = s["total_balance"]
    for kind, (_, price) in MARKET.items():
        held = s[f"held_{kind}"]
        check(s[f"stock_{kind}"] + held == initial, s)
        value += held * price
    check(value == 10000 * 10000, s)


def assets(sock):
    return ask(sock, 1), ask(sock, 2, "player_id=1"), ask(sock, 3, "player_id=1")


def kill_group(proc):
    try:
        os.killpg(proc.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    proc.wait(timeout=5)


def group_exists(pid):
    try:
        os.killpg(pid, 0)
        return True
    except ProcessLookupError:
        return False


@contextlib.contextmanager
def server(*args):
    cmd = ["build/server", "--port", "0", *args]
    sys.stdout.flush()
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=sys.stdout,
                            text=True, start_new_session=True)
    shm = Path(f"/dev/shm/pokemon_trading_{proc.pid}")
    try:
        # poll 只等待一次啟動通知，避免固定延遲猜測服務狀態。
        poller = select.poll()
        poller.register(proc.stdout, select.POLLIN)
        check(poller.poll(5000), "READY timeout")
        line = proc.stdout.readline().strip()
        match = re.fullmatch(rf"READY port=(\d+) shm=/{shm.name}", line)
        check(match and shm.exists(), f"Startup failed: {line!r}")
        print(line, flush=True)
        yield proc, int(match[1])
    finally:
        try:
            if proc.poll() is None:
                proc.terminate()
            output, _ = proc.communicate(timeout=7)
            check(proc.returncode == 0 and "Server shutdown complete" in output,
                  (proc.returncode, output))
            check(not group_exists(proc.pid), "Child process remains")
            check(not shm.exists(), f"Residual shared memory: {shm}")
            print("Cleanup: PASS (exit 0, no process group, no shared memory)")
        except BaseException:
            kill_group(proc)
            if shm.exists():
                shm.unlink()
            print("Cleanup: FAIL (forced recovery)")
            raise
        finally:
            proc.stdout.close()


def children(pid):
    count = 0
    for name in os.listdir("/proc"):
        if not name.isdecimal():
            continue
        try:
            with open(f"/proc/{name}/status") as stream:
                for line in stream:
                    if line.startswith("PPid:"):
                        if int(line.split()[1]) == pid:
                            count += 1
                        break
        except (FileNotFoundError, ProcessLookupError, PermissionError):
            continue
    return count


def build():
    for cmd in (["make", "clean"], ["make"]):
        result = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                timeout=90, text=True, env=dict(os.environ, LC_ALL="C"))
        print(result.stdout, end="")
        check(result.returncode == 0 and "warning:" not in result.stdout, cmd)
    print("Compiler warnings: 0")


def protocol():
    check(zlib.crc32(b"123456789") == 0xCBF43926, "Python vector")
    # 直接連結提交的函式庫，測試程式只在 build/ 暫存。
    source = '''#include "protocol.h"
int main(void) {
    return crc32_bytes((const uint8_t *)"123456789", 9) != 0xCBF43926u;
}'''
    subprocess.run(["gcc", "-std=c11", "-Iprotocol", "-x", "c", "-", "-x", "none",
                    "build/libprotocol.a", "-o", "build/crc_test"],
                   input=source, text=True, timeout=30, check=True)
    subprocess.run(["build/crc_test"], timeout=5, check=True)
    check(packet(1).hex() == "0000000000010000dda2cddb", "LIST vector")
    with server() as (_, port), connect(port) as sock:
        check(ask(sock, 2, "player_id=1") == "player_id=1 balance=10000", "wire format")


def functional():
    with server() as (_, port), connect(port) as sock:
        market = "".join(f"id={i} name={n} price={p} stock=100\n"
                         for i, (n, p) in MARKET.items())
        check(ask(sock, 1) == market, "market")
        check(ask(sock, 2, "player_id=10000") == "player_id=10000 balance=10000", "balance")
        check(ask(sock, 4, BUY_ONE) == "pokemon_id=25 quantity=1 balance=9400", "buy")
        check(ask(sock, 3, "player_id=1") == "player_id=1 p1=0 p4=0 p7=0 p25=1 p133=0",
              "inventory")
        s = stats(sock)
        conservation(s, 100)
        check(s["stock_25"] == 99 and s["held_25"] == 1 and s["successful_trades"] == 1
              and s["total_requests"] == 5 and s["active_connections"] == 1
              and s["peak_connections"] == s["total_connections"] == 1, s)
        check(ask(sock, 5, BUY_ONE) == "pokemon_id=25 quantity=1 balance=10000", "sell")
        check(ask(sock, 1) == market, "restore")
        check(ask(sock, 7) == "" and sock.recv(1) == b"", "QUIT")


def business():
    with server("--stock", "1") as (_, port), connect(port) as sock:
        cases = [(4, "0", "25", "1", 2), (4, "10001", "25", "1", 2),
                 (4, "1", "99", "1", 3), (4, "1", "25", "100", 5),
                 (4, "1", "25", "2", 6), (5, "1", "25", "1", 7)]
        for q in ("0", "101", "-1", "abc", "999999999999999999999"):
            cases.append((4, "1", "25", q, 4))
        for op, p, kind, q, code in cases:
            before = assets(sock)
            ask(sock, op, f"player_id={p} pokemon_id={kind} quantity={q}", code)
            check(assets(sock) == before, (op, p, kind, q))
            conservation(stats(sock), 1)
        check(stats(sock)["rejected_trades"] == len(cases), "rejections")


def security():
    with server() as (_, port), connect(port) as sock:
        before = assets(sock)
        bad = bytearray(packet(4, BUY_ONE))
        bad[8] ^= 1
        for wire, code in [(bad, 8), (struct.pack("!IHHI", 0xFFFFFFFF, 4, 0, 0), 1)]:
            with connect(port) as other:
                other.sendall(wire)
                response(other, 4, code)
                check(other.recv(1) == b"", "Fatal packet must close")
            check(assets(sock) == before, "Corruption changed state")
        ask(sock, 65535, "", 1)
        sock.sendall(packet(4, BUY_ONE, 5))
        response(sock, 4, 1)
        check(assets(sock) == before, "Bad request changed state")
        with connect(port) as new:
            check(assets(new) == before, "New connection")


def robustness():
    with server() as (_, port), connect(port) as sock:
        wire = packet(2, "player_id=1")
        for byte in wire:
            sock.sendall(bytes([byte]))
        check(response(sock, 2).endswith("balance=10000"), "fragmentation")
        sock.sendall(packet(1) + packet(6))
        response(sock, 1)
        response(sock, 6)
        before = assets(sock)
        for cut in (6, 16):
            with connect(port) as other:
                other.sendall(packet(4, BUY_ONE)[:cut])
        for body in (BUY_ONE + " ", BUY_ONE + " x=1", BUY_ONE + "\0", BUY_ONE + "x",
                     BUY_ONE.replace(" ", "  "), "pokemon_id=25 player_id=1 quantity=1",
                     "player_id=1", "x" * 4096):
            ask(sock, 4, body, 1)
        ask(sock, 7, "extra", 1)
        check(assets(sock) == before, "Malformed body")


def reliability():
    with server("--idle-timeout", "2") as (_, port), connect(port) as sock:
        ask(sock, 1)
        begin = time.monotonic()
        check(sock.recv(1) == b"" and time.monotonic() - begin >= 1.8, "Idle timeout")
    with server() as (proc, port), contextlib.ExitStack() as opened:
        sockets = [opened.enter_context(connect(port)) for _ in range(20)]
        for sock in sockets:
            ask(sock, 1)
        check(stats(sockets[0])["active_connections"] == 20, "20 clients")
        proc.send_signal(signal.SIGINT)
        check(proc.wait(timeout=7) == 0, "SIGINT")
        for sock in sockets:
            check(sock.recv(1) == b"", "Shutdown EOF")


def capacity():
    with server("--max-clients", "1") as (_, port), connect(port) as sock:
        ask(sock, 1)
        with connect(port) as extra:
            response(extra, 0, 10)
            check(extra.recv(1) == b"", "Busy EOF")
        check(stats(sock)["active_connections"] == 1, "Capacity")


def cli():
    with server() as (_, port):
        result = subprocess.run(["build/client", "--interactive", "--player", "1",
                                 "--port", str(port)], input="abc\n4\n25\n0\n1\n5\n25\n1\n7\n",
                                text=True, capture_output=True, timeout=12, check=True)
        check(result.stdout.count("Invalid input") == 2 and "balance=9400" in result.stdout
              and "balance=10000" in result.stdout, result.stdout)
    # 在已關閉的 port 驗證 connect 失敗時 gate 能結束。
    failed = subprocess.run(["build/client", "--stress", "--threads", "4", "--requests", "1",
                             "--port", str(port)], text=True, capture_output=True, timeout=25)
    check(failed.returncode != 0 and "Connections Established: 0\n" in failed.stdout,
          failed.stdout)

def stress(proc, port, n, m, race=False):
    cmd = ["build/client", "--stress", "--port", str(port), "--threads", str(n),
           "--requests", str(m)]
    if race:
        cmd += ["--workload", "race", "--pokemon", "25"]
    high = 0
    with tempfile.TemporaryFile(mode="w+") as log:
        client = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT,
                                  start_new_session=True)
        try:
            while client.poll() is None:
                if not race and high < n:
                    high = max(high, children(proc.pid))
                # 僅控制採樣頻率，起跑由 C 端的條件變數控制。
                time.sleep(0.005 if high < n else 0.05)
        finally:
            if client.poll() is None:
                kill_group(client)
            log.seek(0)
            text = log.read()
            print(text, end="")
            if not race:
                print("Observed child count (PPid sample):", high)
    metrics = {}
    for line in text.splitlines():
        key, sep, value = line.partition(": ")
        if sep and value.isdecimal():
            metrics[key] = int(value)
    with connect(port) as sock:
        s = stats(sock)
    print("Server peak:", s["peak_connections"])
    print("Server STATS:", s)
    check(client.returncode == 0, f"Client exit {client.returncode}")
    expected = {"Target Connections": n, "Threads Created": n, "Connections Established": n,
                "Peak Concurrent Connections (client)": n, "Planned Requests": n * m,
                "Sent Requests": n * m, "Completed Requests": n * m, "Failed Requests": 0}
    if race:
        expected.update({"Successful Operations": 1, "Rejected Operations": n - 1,
                         "INSUFFICIENT_STOCK": n - 1})
    else:
        expected.update({"Successful Operations": n * m, "Rejected Operations": 0})
        check(high >= n and s["peak_connections"] >= n, "Concurrency goal missed")
    for key, value in expected.items():
        check(metrics.get(key) == value, (key, metrics.get(key), value))
    return s


def race_test():
    with server("--stock", "1") as (proc, port):
        s = stress(proc, port, 100, 1, race=True)
        conservation(s, 1)
        check(s["stock_25"] == 0 and s["held_25"] == 1 and s["successful_trades"] == 1
              and s["rejected_trades"] == 99, s)
        with connect(port) as sock:
            balances = []
            for i in range(1, 101):
                answer = ask(sock, 2, f"player_id={i}")
                check(answer.startswith(f"player_id={i} balance="), answer)
                balances.append(int(answer.split("=")[-1]))
            check(sorted(balances) == [9400] + [10000] * 99, balances)
            print("Balances checked: 1 x 9400, 99 x 10000")


def read_limit(name):
    return Path("/proc/sys", name).read_text().strip()


def preflight(n):
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    procs, _ = resource.getrlimit(resource.RLIMIT_NPROC)
    pid_max = int(read_limit("kernel/pid_max"))
    threads_max = int(read_limit("kernel/threads-max"))
    low, high = map(int, read_limit("net/ipv4/ip_local_port_range").split())
    backlog = int(read_limit("net/core/somaxconn"))
    mem = Path("/proc/meminfo").read_text()
    available = int(re.search(r"MemAvailable:\s+(\d+)", mem)[1])
    print("System:", platform.system(), platform.release(), platform.machine(),
          "CPUs:", os.cpu_count(), "Python:", platform.python_version())
    print("ulimit -n:", soft, "hard:", hard)
    print("ulimit -u:", procs)
    print("/proc/sys/kernel/pid_max:", pid_max)
    print("/proc/sys/kernel/threads-max:", threads_max)
    print("/proc/sys/net/ipv4/ip_local_port_range:", low, high)
    print("/proc/sys/net/core/somaxconn:", backlog)
    print("MemAvailable (KiB):", available)
    issues = []
    if hard != -1 and hard < n + 4:
        issues.append("RLIMIT_NOFILE hard limit below client socket requirement")
    if procs != -1 and procs < 2 * n + 2:
        issues.append("RLIMIT_NPROC below thread and process demand")
    if min(pid_max, threads_max) < 2 * n + 2:
        issues.append("Kernel PID or task limit too low")
    if high - low + 1 < n:
        issues.append("Insufficient ephemeral ports")
    if backlog < n:
        print("Risk: accept backlog may fill during burst")
    if sys.maxsize < 2**32 and n * 256 >= 2 * 1024 * 1024:
        issues.append("Thread stacks exceed conservative 32-bit address budget")
    # 檢查 cgroup v2 可見的剩餘配額，避免容器內只看到主機上限。
    for line in Path("/proc/self/cgroup").read_text().splitlines():
        if not line.startswith("0::"):
            continue
        root = Path("/sys/fs/cgroup")
        path = root / line[3:].lstrip("/")
        if ".." in path.parts or not path.exists():
            path = root
        while path == root or root in path.parents:
            for key in ("pids", "memory"):
                limit = path / (key + ".max")
                if limit.exists() and limit.read_text().strip() != "max":
                    left = int(limit.read_text()) - int((path / (key + ".current")).read_text())
                    print(limit, "remaining:", left)
                    if key == "pids" and left < 2 * n + 4:
                        issues.append("Insufficient cgroup tasks")
                    if key == "memory":
                        available = min(available, left // 1024)
            path = path.parent
    budget = 65536 + n * 384
    print("Safety budget (KiB):", budget)
    if available < budget:
        issues.append("Insufficient available memory for stack, process and socket budget")
    return issues


def deadline_expired(signum, frame):
    raise TimeoutError("Scenario deadline reached")


def benchmark(target):
    n, m = TARGETS[target]
    path = RESULTS / (target + ".txt")
    outcome = "FAIL"
    preamble = 0
    with path.open("w", encoding="utf-8") as output, contextlib.redirect_stdout(output):
        print("Target:", target, "connections:", n, "requests/thread:", m, "timeout:", TIMEOUT)
        try:
            issues = preflight(n)
            output.flush()
            print(output.name, file=sys.__stdout__, flush=True)
            preamble = output.tell()
            print(path.read_text(), file=sys.__stdout__, end="", flush=True)
            if issues:
                print("BLOCKED:", " | ".join(issues))
                print("Established, client/server peak, failures, errno: NOT RUN")
                print("Cleanup: no processes started")
                outcome = "BLOCKED"
            else:
                print("Possible bottlenecks: fork, shared mutex, scheduler, TCP and CRC CPU cost")
                with server("--stock", "100000", "--max-clients", str(max(2000, n)),
                            "--idle-timeout", "90") as (proc, port):
                    s = stress(proc, port, n, m)
                    conservation(s, 100000)
                    check(s["successful_trades"] == n * (m // 4) * 2, "Trade count")
                    check(s["total_balance"] == 100000000, "Final balances")
                    print("Stock and currency conservation: PASS")
                outcome = "PASS"
        except Exception as exc:
            print("Failure:", repr(exc))
        output.flush()
        if "errno=" not in path.read_text() and outcome != "BLOCKED":
            print("Observed errno: none logged")
        print("Outcome:", outcome)
    print(path.read_bytes()[preamble:].decode(), end="")
    return outcome


def run(name):
    signal.alarm(TIMEOUT if name in TARGETS else 180 if name == "build" else 60)
    try:
        if name in TARGETS:
            return benchmark(name)
        if name == "build":
            build()
        elif name == "protocol":
            protocol()
        elif name == "functional":
            functional()
        elif name == "business":
            business()
        elif name == "security":
            security()
        elif name == "robustness":
            robustness()
        elif name == "reliability":
            reliability()
        elif name == "capacity":
            capacity()
        elif name == "cli":
            cli()
        elif name == "race":
            race_test()
        else:
            raise ValueError(name)
        return "PASS"
    except Exception as exc:
        print("Failure:", repr(exc))
        return "FAIL"
    finally:
        signal.alarm(0)


def main():
    RESULTS.mkdir(parents=True, exist_ok=True)
    signal.signal(signal.SIGALRM, deadline_expired)
    names = sys.argv[1:] or ["build", "protocol", "functional", "business", "security",
                            "robustness", "reliability", "capacity", "cli", "race", "benchmark"]
    counts = dict.fromkeys(("PASS", "FAIL", "SKIPPED", "BLOCKED"), 0)
    built = True
    for name in names:
        result = run(name) if built else "SKIPPED"
        if name == "build" and result != "PASS":
            built = False
        counts[result] += 1
        print(f"{name}: {result}", flush=True)
    print("Total:", len(names), counts)
    return int(counts["FAIL"] > 0 or counts["BLOCKED"] > 0)


if __name__ == "__main__":
    sys.exit(main())
