"""Linux integration tests. Run from the repository root."""
import contextlib
import os
from pathlib import Path
import platform
import re
import resource
import select
import shlex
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


XOR_KEY = b"pokemon"


def xor(data):
    # 與 protocol.c 的 xor_body 相同：加密與解密是同一個運算。
    return bytes(b ^ XOR_KEY[i % len(XOR_KEY)] for i, b in enumerate(data))


def packet(op, body="", status=0):
    data = xor(body.encode("ascii"))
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
    text = xor(data).decode("ascii")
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
def server(*args, executable="build/server", shutdown=None):
    cmd = [executable, "--port", "0", *args]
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
            if shutdown is not None:
                shutdown["total_requests"] = int(re.search(r"Shutdown total_requests=(\d+)", output)[1])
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
    # 測試用小程式也要連結與主程式相同的 sanitizer runtime。
    compiler = shlex.split(os.environ.get("CC", "gcc"))
    subprocess.run([*compiler, "-std=c11", "-Iprotocol", "-x", "c", "-", "-x", "none",
                    "build/libprotocol.a", "-o", "build/crc_test"],
                   input=source, text=True, timeout=30, check=True)
    subprocess.run(["build/crc_test"], timeout=5, check=True)
    check(packet(1).hex() == "0000000000010000dda2cddb", "LIST vector")
    check(xor(xor(b"player_id=1")) == b"player_id=1", "XOR round trip")
    with server() as (_, port), connect(port) as sock:
        check(ask(sock, 2, "player_id=1") == "player_id=1 balance=10000", "wire format")
        # 線上看到的 Body 必須不是明文。
        request = packet(2, "player_id=1")
        check(b"player_id" not in request, "Request body is plaintext")
        sock.sendall(request)
        header = read_exact(sock, 12)
        raw = read_exact(sock, struct.unpack("!I", header[:4])[0])
        check(b"balance" not in raw and xor(raw) == b"player_id=1 balance=10000",
              "Reply body is plaintext")
        print("XOR: request and reply bodies are not plaintext on the wire")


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


def stopped_child(parent):
    # 只挑這個測試 server 已停在持鎖檢查點的子行程。
    path = Path(f"/proc/{parent}/task/{parent}/children")
    end = time.monotonic() + 4
    while time.monotonic() < end:
        for pid in path.read_text().split():
            try:
                status = Path(f"/proc/{pid}/status").read_text()
            except (FileNotFoundError, ProcessLookupError):
                continue
            if re.search(r"^State:\s+T\b", status, re.M) and re.search(
                    rf"^PPid:\s+{parent}$", status, re.M):
                return int(pid)
        time.sleep(0.005)
    raise TimeoutError("Child did not stop while holding the mutex")


def owner_death():
    exe = "build/server_owner_death"
    compiler = shlex.split(os.environ.get("CC", "gcc"))
    subprocess.run([*compiler, "-std=c11", "-Wall", "-Wextra", "-D_POSIX_C_SOURCE=200809L",
                    "-DTEST_OWNER_DEATH", "-Ilibrary", "-Iprotocol", "server/server.c",
                    "build/libprotocol.a", "build/libcommon.a", "-pthread", "-lrt", "-o", exe],
                   timeout=30, check=True)
    with server(executable=exe) as (proc, port), connect(port) as observer:
        # 先用 LIST 通過第一筆請求，再建立一隻可供 SELL 的持有量。
        ask(observer, 1)
        ask(observer, 4, BUY_ONE)
        before = assets(observer)
        for op in (6, 4, 5) * 8:
            with connect(port) as victim:
                victim.sendall(packet(op, "" if op == 6 else BUY_ONE))
                os.kill(stopped_child(proc.pid), signal.SIGKILL)
                check(victim.recv(1) == b"", "Killed child still serving")
            s = stats(observer)
            conservation(s, 100)
            check(s["successful_trades"] == 1 and assets(observer) == before, (op, s))
        with connect(port) as fresh:
            check(assets(fresh) == before, "New connection after owner death")
            ask(fresh, 5, BUY_ONE)
            conservation(stats(fresh), 100)
        print("SIGKILL under lock: 8 STATS, 8 partial BUY, 8 uncommitted SELL")
        proc.send_signal(signal.SIGINT)
        check(proc.wait(timeout=7) == 0, "SIGINT after recovery")


def shutdown_load():
    n, m = 12, 100000
    final = {}
    with server(shutdown=final) as (proc, port), connect(port) as observer:
        cmd = ["build/client", "--stress", "--threads", str(n), "--requests", str(m),
               "--port", str(port)]
        client = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                  text=True, start_new_session=True)
        try:
            # 使用 STATS 確認已通過 gate 並開始正式流量，另計每次探測。
            probes = 0
            while True:
                probes += 1
                if stats(observer)["total_requests"] - probes >= n + 50:
                    break
                check(client.poll() is None, "Stress client stopped before SIGINT")
                time.sleep(0.005)
            proc.send_signal(signal.SIGINT)
            output, _ = client.communicate(timeout=12)
            check(proc.wait(timeout=7) == 0, "Shutdown under load")
        finally:
            if client.poll() is None:
                kill_group(client)
            client.stdout.close()
    metrics = counters(output)
    check(client.returncode == 1 and metrics.get("Connections Established") == n, output)
    check(0 < metrics["Completed Requests"] < n * m, output)
    check(metrics["Unsent Requests"] == n * m - metrics["Sent Requests"], output)
    completed = metrics["Completed Requests"]
    check(metrics["Failed Requests"] == metrics["Sent Requests"] - completed, output)
    check(metrics["Successful Operations"] == completed, output)
    print("Shutdown processed:", final["total_requests"], "completed:", completed,
          "warm-ups:", n, "STATS probes:", probes)
    check(final["total_requests"] == completed + n + probes, "Missing shutdown response")


def slow_frame():
    with server("--idle-timeout", "2") as (_, port), connect(port) as sock:
        ask(sock, 1)
        start = time.monotonic()
        try:
            for byte in packet(4, BUY_ONE):
                sock.sendall(bytes([byte]))
                if select.select([sock], [], [], 0.1)[0]:
                    break
            check(sock.recv(1) == b"", "Unexpected response to incomplete frame")
        except (BrokenPipeError, ConnectionResetError):
            # 期限屆滿時若仍有新資料抵達，Linux 也可能以 RST 結束連線。
            pass
        elapsed = time.monotonic() - start
        check(1.8 <= elapsed < 2.8, ("Frame deadline", elapsed))
        with connect(port) as fresh:
            check(stats(fresh)["successful_trades"] == 0, "Incomplete BUY applied")
        print(f"Slow header and body disconnected after {elapsed:.3f} s")


def idle_cli():
    with server("--idle-timeout", "1") as (_, port):
        cmd = ["build/client", "--interactive", "--player", "1", "--port", str(port)]
        with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True) as client:
            try:
                client.stdin.write("2\n")
                client.stdin.flush()
                first = b""
                while b"balance=10000" not in first:
                    check(select.select([client.stdout], [], [], 5)[0], "Menu timeout")
                    chunk = os.read(client.stdout.fileno(), 4096)
                    check(chunk, "Client exited before idle period")
                    first += chunk
                time.sleep(1.5)
                output, _ = client.communicate("4\n25\n1\n2\n7\n", timeout=10)
            finally:
                if client.poll() is None:
                    client.kill()
        check(client.returncode == 0 and "Reconnected" in output
              and output.count("balance=9400") == 2, output)
        with connect(port) as fresh:
            s = stats(fresh)
            check(s["successful_trades"] == 1 and s["total_connections"] == 3, s)


def heartbeat():
    # 閒置逾時 2 秒、心跳 1 秒：停 3.5 秒後連線仍在，不需要重連。
    with server("--idle-timeout", "2") as (_, port):
        cmd = ["build/client", "--interactive", "--player", "1", "--heartbeat", "1",
               "--port", str(port)]
        with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True) as client:
            try:
                client.stdin.write("2\n")
                client.stdin.flush()
                first = b""
                while b"balance=10000" not in first:
                    check(select.select([client.stdout], [], [], 5)[0], "Menu timeout")
                    chunk = os.read(client.stdout.fileno(), 4096)
                    check(chunk, "Client exited before idle period")
                    first += chunk
                time.sleep(3.5)
                output, _ = client.communicate("4\n25\n1\n2\n7\n", timeout=10)
            finally:
                if client.poll() is None:
                    client.kill()
        check(client.returncode == 0 and "Reconnected" not in output
              and output.count("balance=9400") == 2, output)
        with connect(port) as fresh:
            s = stats(fresh)
            check(s["successful_trades"] == 1 and s["total_connections"] == 2, s)
        print("Heartbeat kept the idle session alive for 3.5 s (idle timeout 2 s)")


def persistence():
    folder = Path(tempfile.mkdtemp())
    path = folder / "market.dat"
    try:
        with server("--save", str(path)) as (_, port), connect(port) as sock:
            ask(sock, 4, BUY_ONE)
        check(path.exists() and not Path(str(path) + ".tmp").exists(), "Save file missing")
        with server("--save", str(path)) as (_, port), connect(port) as sock:
            check(ask(sock, 2, "player_id=1") == "player_id=1 balance=9400", "Balance restored")
            s = stats(sock)
            conservation(s, 100)
            check(s["stock_25"] == 99 and s["held_25"] == 1, s)
        # 壞掉的存檔必須拒絕啟動，不能用初始資料蓋掉它。
        path.write_bytes(b"broken")
        result = subprocess.run(["build/server", "--port", "0", "--save", str(path)],
                                capture_output=True, text=True, timeout=5)
        check(result.returncode != 0 and "READY" not in result.stdout
              and path.read_bytes() == b"broken", (result.stdout, result.stderr))
        print("Save, restart, restore and corrupt-file refusal: PASS")
    finally:
        for item in folder.iterdir():
            item.unlink()
        folder.rmdir()


def capacity():
    with server("--max-clients", "1") as (_, port), connect(port) as sock:
        ask(sock, 1)
        with connect(port) as extra:
            response(extra, 0, 10)
            check(extra.recv(1) == b"", "Busy EOF")
        # connect 成功但 LIST 暖身失敗，所有 worker 都必須回報並離開 gate。
        cmd = ["build/client", "--stress", "--threads", "4", "--requests", "3",
               "--port", str(port)]
        failed = subprocess.run(cmd, text=True, capture_output=True, timeout=25)
        metrics = counters(failed.stdout)
        check(failed.returncode == 1 and metrics["Threads Created"] == 4
              and metrics["Connections Established"] == metrics["Sent Requests"] == 0
              and metrics["Unsent Requests"] == 12 and "Start gate timed out" not in failed.stderr,
              (failed.stdout, failed.stderr))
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
    check(failed.returncode != 0 and "Connections Established: 0\n" in failed.stdout
          and "Unsent Requests: 4\n" in failed.stdout and "Failed Requests: 0\n" in failed.stdout,
          failed.stdout)

    # CRC 正確但 opcode 不符也不能放行。暖身失敗仍應喚醒主執行緒。
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        listener.settimeout(5)
        cmd = ["build/client", "--stress", "--threads", "1", "--requests", "3",
               "--port", str(listener.getsockname()[1])]
        with subprocess.Popen(cmd, text=True, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE) as client:
            try:
                with listener.accept()[0] as peer:
                    peer.settimeout(5)
                    check(read_exact(peer, 12) == packet(1), "Expected warm-up LIST")
                    peer.sendall(packet(2, "player_id=1 balance=10000"))
                    check(peer.recv(1) == b"", "Workload started after mismatched warm-up")
                output, errors = client.communicate(timeout=5)
            finally:
                if client.poll() is None:
                    client.kill()
        metrics = counters(output)
        check(client.returncode == 1 and metrics["Connections Established"] == 0
              and metrics["Unsent Requests"] == 3 and metrics["Sent Requests"] == 0,
              (output, errors))


def counters(text):
    metrics = {}
    for line in text.splitlines():
        key, sep, value = line.partition(": ")
        if sep and value.isdecimal():
            metrics[key] = int(value)
    return metrics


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
    metrics = counters(text)
    with connect(port) as sock:
        s = stats(sock)
    print("Server peak:", s["peak_connections"])
    print("Server STATS:", s)
    check(client.returncode == 0, f"Client exit {client.returncode}")
    expected = {"Target Connections": n, "Threads Created": n, "Connections Established": n,
                "Peak Concurrent Connections (client)": n, "Planned Requests": n * m,
                "Sent Requests": n * m, "Completed Requests": n * m, "Failed Requests": 0,
                "Unsent Requests": 0}
    check(s["peak_connections"] >= n, "Concurrency goal missed")
    check(s["total_requests"] == n + n * m + 1, "Warm-up or workload count mismatch")
    latency = [float(re.search(rf"^{key} Latency: ([0-9.]+) ms$", text, re.M)[1])
               for key in ("P95", "P99", "Max")]
    check(0 <= latency[0] <= latency[1] <= latency[2], latency)
    if race:
        expected.update({"Successful Operations": 1, "Rejected Operations": n - 1,
                         "INSUFFICIENT_STOCK": n - 1})
    else:
        expected.update({"Successful Operations": n * m, "Rejected Operations": 0})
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


def preflight(n, m):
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
    budget = 65536 + n * 384 + (n * m * 8 + 1023) // 1024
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
            issues = preflight(n, m)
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
        elif name == "owner_death":
            owner_death()
        elif name == "shutdown_load":
            shutdown_load()
        elif name == "slow_frame":
            slow_frame()
        elif name == "idle_cli":
            idle_cli()
        elif name == "heartbeat":
            heartbeat()
        elif name == "persistence":
            persistence()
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
                            "robustness", "reliability", "owner_death", "shutdown_load",
                            "slow_frame", "idle_cli", "heartbeat", "persistence", "capacity",
                            "cli", "race", "benchmark"]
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
