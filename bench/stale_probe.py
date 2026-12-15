#!/usr/bin/env python3
"""Run a concurrent reader and unlimited writer, then count stale cache rows.

Usage: stale_probe.py pglc|valkey uniform|zipf SECONDS
"""
import json
import os
import selectors
import shlex
import subprocess
import sys
import time

SSH = os.environ.get("PGLC_SSH", "ssh")
DB = os.environ.get("PGLC_DB_HOST", "pglc-db")
LOAD = os.environ.get("PGLC_LOAD_HOST", "pglc-load")
DB_ADDR = os.environ.get("PGLC_DB_ADDR", "192.168.0.4")
TOKEN_FILE = os.environ.get("PGLC_TOKEN_FILE", "/root/pglc.token")
KEY_SPACE = 60_000
CHECK_IDS = list(range(900_000_001, 900_000_009))
ANY_SQL = ("SELECT id::text AS key, row_to_json(i)::text AS row "
           "FROM public.{table} AS i WHERE id = ANY($1::bigint[])")


def ssh(host, command, stdin=None, timeout=600):
    return subprocess.run([SSH, host, command], input=stdin, text=True,
                          capture_output=True, timeout=timeout, check=True).stdout


def ensure_check_rows():
    sql_items = ("INSERT INTO public.items(id, value, revision) "
                 "SELECT id, repeat(chr(120), 8), 0 "
                 "FROM generate_series(900000001, 900000008) AS ids(id) "
                 "ON CONFLICT (id) DO NOTHING")
    sql_direct = sql_items.replace("public.items", "public.direct_items")
    command = ("su postgres -c \"psql -qX -v ON_ERROR_STOP=1 -d pglc_demo "
               f"-c '{sql_items}' -c '{sql_direct}'\"")
    ssh(DB, command, timeout=300)


def flush_valkey(token):
    command = (f"valkey-cli -a {shlex.quote(token)} --no-auth-warning "
               "-n 0 FLUSHDB")
    ssh(DB, command)


def config(token, mode, seconds, read_table, resp_port, key_dist, **extra):
    return {"clients": 64, "batch": 1, "seconds": seconds, "mode": mode,
            "any_sql": ANY_SQL.format(table=read_table), "port": 5432,
            "resp_port": resp_port, "resp_token": token,
            "key_space": KEY_SPACE, "key_dist": key_dist,
            "check_ids": CHECK_IDS, **extra}


def start_client(cfg):
    process = subprocess.Popen(
        [SSH, LOAD, f"PGLC_BENCH_HOST={shlex.quote(DB_ADDR)} /root/bench-client"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, bufsize=1)
    process.stdin.write(json.dumps(cfg, separators=(",", ":")) + "\n")
    process.stdin.flush()
    selector = selectors.DefaultSelector()
    selector.register(process.stdout, selectors.EVENT_READ)
    deadline = time.monotonic() + 45
    ready = None
    try:
        while time.monotonic() < deadline:
            if not selector.select(deadline - time.monotonic()):
                break
            ready_line = process.stdout.readline()
            if not ready_line:
                break
            try:
                ready = json.loads(ready_line)
            except json.JSONDecodeError:
                continue
            if isinstance(ready, dict) and ready.get("ready") is True:
                break
            stop_client(process)
            raise RuntimeError(f"bench client not ready: {ready!r}")
    finally:
        selector.close()
    if not isinstance(ready, dict) or ready.get("ready") is not True:
        stop_client(process)
        raise TimeoutError("bench client ready timeout")
    return process


def release_client(process):
    process.stdin.write("go\n\n")
    process.stdin.flush()
    process.stdin.close()
    process.stdin = None


def finish_client(process, timeout):
    try:
        output, stderr = process.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        process.kill()
        output, stderr = process.communicate()
        raise TimeoutError(f"bench client timed out: {stderr[-500:]}")
    if process.returncode:
        raise RuntimeError(
            f"bench client exit {process.returncode}: {stderr[-1000:]}\n{output[-1000:]}")
    for line in reversed(output.splitlines()):
        try:
            value = json.loads(line)
        except json.JSONDecodeError:
            continue
        if isinstance(value, dict) and "result" in value:
            return value["result"]
    raise RuntimeError("bench client returned no result JSON: " + stderr[-500:])


def stop_client(process):
    if process is not None and process.poll() is None:
        process.kill()
        process.communicate()


def run_client(cfg):
    process = start_client(cfg)
    release_client(process)
    return finish_client(process, cfg["seconds"] + 120)


def capture(process, seconds, result):
    try:
        result.append(finish_client(process, seconds + 120))
    except Exception as error:
        result.append({"error": str(error)})


def main():
    if len(sys.argv) != 4:
        raise ValueError(f"usage: {sys.argv[0]} pglc|valkey uniform|zipf SECONDS")
    stack, key_dist, seconds_text = sys.argv[1:]
    if stack not in ("pglc", "valkey"):
        raise ValueError("stack must be pglc or valkey")
    if key_dist not in ("uniform", "zipf"):
        raise ValueError("key_dist must be uniform or zipf")
    seconds = int(seconds_text)
    if not 1 <= seconds <= 120:
        raise ValueError("SECONDS must be between 1 and 120")

    ensure_check_rows()
    token = ssh(LOAD, f"cat {shlex.quote(TOKEN_FILE)}").strip()
    if stack == "valkey":
        flush_valkey(token)
        table, read_mode, resp_port = "direct_items", "valkey-aside", 6379
    else:
        table, read_mode, resp_port = "items", "resp-mget", 6380

    writer_cfg = config(token, "write", seconds, table, 6379, key_dist, op="update_value",
                        table=table, rate=0, synchronous_commit="off",
                        insert_start=200001, valkey_del=(stack == "valkey"))
    reader_cfg = config(token, read_mode, seconds, table, resp_port, key_dist)

    writer_proc = None
    reader_proc = None
    writer_result = []
    reader_result = []
    try:
        writer_proc = start_client(writer_cfg)
        reader_proc = start_client(reader_cfg)
        release_client(writer_proc)
        release_client(reader_proc)
        capture(reader_proc, seconds, reader_result)
        capture(writer_proc, seconds, writer_result)
    finally:
        stop_client(reader_proc)
        stop_client(writer_proc)

    stale_result = [{"error": "stale check did not run"}]
    try:
        stale_result = [run_client(config(token, "stale-check", 1, table, resp_port,
                                          key_dist, target=stack))]
    except Exception as error:
        stale_result = [{"error": str(error)}]
    reader, writer, stale = reader_result[0], writer_result[0], stale_result[0]
    errors = [value["error"] for value in (reader, writer, stale) if "error" in value]
    result = {"stack": stack, "dist": key_dist, "seconds": seconds,
              "reads_s": round(reader.get("requests_s", 0)),
              "read_p99_ms": reader.get("latency", {}).get("p99_ms"),
              "hits": reader.get("cache_hits"), "misses": reader.get("cache_misses"),
              "writes_s": round(writer.get("tx_s", 0)),
              "stale": stale.get("stale"), "cached": stale.get("cached"),
              "examples": stale.get("examples"), "errors": errors}
    print(json.dumps(result, separators=(",", ":")))
    return 1 if errors else 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as error:
        print(json.dumps({"error": str(error)}, separators=(",", ":")))
        raise SystemExit(1)
