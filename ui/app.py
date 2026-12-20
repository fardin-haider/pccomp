import json
import os
import re
import secrets
import shutil
import statistics
import struct
import subprocess
import tempfile
import threading
import time
import uuid
from pathlib import Path

from flask import Flask, Response, abort, jsonify, render_template, request, send_file
from werkzeug.utils import secure_filename


ROOT = Path(__file__).resolve().parents[1]
DEFAULT_BINARY = ROOT / "pressline"
EVENT_PREFIX = "PRESSLINE_EVENT "
STATS_RE = re.compile(r"(\d+) bytes -> (\d+) bytes \(ratio ([\d.]+)\), (\d+) chunks")
TIME_MEMORY_RE = re.compile(r"PRESSLINE_PEAK_MEMORY_KIB=(\d+)")
TIME_COMMAND = shutil.which("time")
PCC_MAGIC = b"PCC2"
PCC_RECORD_HEADER_SIZE = 9
PCC_END_PAYLOAD_SIZE = 8
PCC_MAX_RAW_LENGTH = 65536 * 1024
PCC_MAX_RLE_LENGTH = 2 * PCC_MAX_RAW_LENGTH
INSPECTOR_ACTIONS = {
    "truncate_halfway",
    "cut_before_end",
    "flip_byte",
    "append_bytes",
}


class PCCFormatError(Exception):
    def __init__(self, public_message):
        super().__init__(public_message)
        self.public_message = public_message


def _integer(form, name, default, minimum, maximum):
    value = form.get(name, str(default))
    try:
        parsed = int(value)
    except (TypeError, ValueError):
        raise ValueError(f"{name} must be an integer")
    if not minimum <= parsed <= maximum:
        raise ValueError(f"{name} must be between {minimum} and {maximum}")
    return parsed


def _metrics(lines, started):
    result = {
        "input_bytes": None,
        "output_bytes": None,
        "ratio": None,
        "chunks": None,
        "elapsed_seconds": time.perf_counter() - started,
        "peak_memory_mib": None,
    }
    for line in lines:
        match = STATS_RE.search(line)
        if match:
            result.update(
                input_bytes=int(match.group(1)),
                output_bytes=int(match.group(2)),
                ratio=float(match.group(3)),
                chunks=int(match.group(4)),
            )
        if "peak memory " in line and line.endswith(" MiB"):
            try:
                result["peak_memory_mib"] = float(line.rsplit("peak memory ", 1)[1][:-4])
            except ValueError:
                pass
    return result


def _wait_for_process(proc):
    stderr = proc.stderr.read() if proc.stderr is not None else ""
    proc.returncode = proc.wait()
    peak_memory_mib = None
    output = []
    for line in stderr.splitlines(keepends=True):
        match = TIME_MEMORY_RE.fullmatch(line.strip())
        if match:
            peak_memory_mib = int(match.group(1)) / 1024
        else:
            output.append(line)
    stderr = "".join(output)
    if proc.stderr is not None:
        proc.stderr.close()
    return proc.returncode, stderr, peak_memory_mib


def _process_command(command):
    if TIME_COMMAND is None:
        return command
    return [
        TIME_COMMAND,
        "-f",
        "PRESSLINE_PEAK_MEMORY_KIB=%M",
        "--",
        *command,
    ]


def _run_process(command):
    proc = subprocess.Popen(
        _process_command(command),
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
        shell=False,
    )
    return _wait_for_process(proc)


def _inspect_pcc(stream):
    stream.seek(0, os.SEEK_END)
    stored_size = stream.tell()
    stream.seek(0)

    def invalid(record, offset, reason):
        raise PCCFormatError(
            f"corrupt input at record {record} (byte offset {offset}): {reason}"
        )

    magic = stream.read(4)
    if len(magic) != 4:
        invalid(0, 0, "file is shorter than the 4-byte header")
    if magic != PCC_MAGIC:
        invalid(0, 0, "not a .pcc file (bad magic)")

    offset = len(PCC_MAGIC)
    chunks = []
    total_original_size = 0
    rle_chunks = 0
    raw_chunks = 0
    while True:
        record_offset = offset
        header = stream.read(PCC_RECORD_HEADER_SIZE)
        if not header:
            invalid(len(chunks), offset, "missing end record (file is truncated)")
        if len(header) != PCC_RECORD_HEADER_SIZE:
            invalid(len(chunks), offset, "truncated record header")
        offset += PCC_RECORD_HEADER_SIZE
        method_byte = header[0]
        raw_length, payload_length = struct.unpack_from("<II", header, 1)

        if method_byte == 0xFF:
            if payload_length != PCC_END_PAYLOAD_SIZE:
                invalid(len(chunks), record_offset, "end record with the wrong payload_len")
            end_payload = stream.read(PCC_END_PAYLOAD_SIZE)
            if len(end_payload) != PCC_END_PAYLOAD_SIZE:
                invalid(len(chunks), record_offset, "truncated end record")
            offset += PCC_END_PAYLOAD_SIZE
            declared_chunks = raw_length
            declared_size = struct.unpack("<Q", end_payload)[0]
            if stream.read(1):
                invalid(len(chunks), record_offset, "extra bytes after the end record")
            if declared_chunks != len(chunks) or declared_size != total_original_size:
                invalid(
                    len(chunks),
                    record_offset,
                    "end record does not match the data (chunk count or size)",
                )
            return {
                "magic": "PCC2",
                "total_chunks": len(chunks),
                "total_original_size": total_original_size,
                "total_stored_size": stored_size,
                "ratio": stored_size / total_original_size if total_original_size else 0,
                "rle_chunks": rle_chunks,
                "raw_chunks": raw_chunks,
                "chunks": chunks,
                "_end_record_offset": record_offset,
            }

        if raw_length == 0 or raw_length > PCC_MAX_RAW_LENGTH:
            invalid(len(chunks), record_offset, "raw_len is 0 or larger than the biggest chunk")
        if method_byte == 0:
            if payload_length != raw_length:
                invalid(
                    len(chunks),
                    record_offset,
                    "RAW record whose payload_len differs from raw_len",
                )
            method = "RAW"
        elif method_byte == 1:
            if (
                payload_length == 0
                or payload_length % 2
                or payload_length > min(PCC_MAX_RLE_LENGTH, 2 * raw_length)
            ):
                invalid(len(chunks), record_offset, "RLE payload_len is empty, odd or too large")
            method = "RLE"
        else:
            invalid(len(chunks), record_offset, "unknown method byte")

        remaining = payload_length
        decoded_length = 0
        while remaining:
            amount = min(65536, remaining)
            if method == "RLE":
                amount -= amount % 2
            payload = stream.read(amount)
            if len(payload) != amount:
                invalid(len(chunks), record_offset, "payload runs past the end of the file")
            remaining -= amount
            offset += amount
            if method == "RLE":
                for position in range(0, len(payload), 2):
                    count = payload[position]
                    decoded_length += count
                    if count == 0 or decoded_length > raw_length:
                        invalid(
                            len(chunks),
                            record_offset,
                            "RLE payload does not decode to exactly raw_len bytes",
                        )
        if method == "RLE" and decoded_length != raw_length:
            invalid(
                len(chunks),
                record_offset,
                "RLE payload does not decode to exactly raw_len bytes",
            )
        chunks.append({
            "index": len(chunks),
            "method": method,
            "original_length": raw_length,
            "stored_length": payload_length,
            "ratio": payload_length / raw_length,
        })
        total_original_size += raw_length
        if method == "RLE":
            rle_chunks += 1
        else:
            raw_chunks += 1


def _copy_prefix(source, destination, length):
    remaining = length
    while remaining:
        block = source.read(min(1024 * 1024, remaining))
        if not block:
            break
        destination.write(block)
        remaining -= len(block)


def _make_corrupt_copy(source_path, destination_path, action, end_record_offset):
    if action == "truncate_halfway":
        with source_path.open("rb") as source, destination_path.open("wb") as destination:
            source.seek(0, os.SEEK_END)
            _copy_prefix(source, destination, source.tell() // 2)
    elif action == "cut_before_end":
        with source_path.open("rb") as source, destination_path.open("wb") as destination:
            _copy_prefix(source, destination, end_record_offset)
    elif action == "flip_byte":
        shutil.copyfile(source_path, destination_path)
        with destination_path.open("r+b") as damaged:
            damaged.seek(secrets.randbelow(destination_path.stat().st_size))
            byte = damaged.read(1)
            damaged.seek(-1, os.SEEK_CUR)
            damaged.write(bytes([byte[0] ^ 1]))
    else:
        shutil.copyfile(source_path, destination_path)
        with destination_path.open("ab") as damaged:
            damaged.write(b"\x00")


def create_app(binary=DEFAULT_BINARY, output_dir=None):
    app = Flask(__name__)
    app.config["MAX_CONTENT_LENGTH"] = 1024 * 1024 * 1024
    app.config["PRESSLINE_BINARY"] = str(binary)
    app.config["OUTPUT_DIR"] = Path(
        output_dir or tempfile.mkdtemp(prefix="pressline-ui-")
    ).resolve()
    app.config["OUTPUT_DIR"].mkdir(parents=True, exist_ok=True)
    app.config["OUTPUTS"] = {}
    app.config["OUTPUTS_LOCK"] = threading.Lock()

    @app.errorhandler(413)
    def request_too_large(_error):
        return jsonify(error="The uploaded file exceeds the configured size limit."), 413

    @app.get("/")
    def index():
        return render_template("index.html")

    @app.get("/inspect")
    def inspect_page():
        return render_template("inspect.html")

    @app.post("/api/inspect")
    def inspect_file():
        uploaded = request.files.get("file")
        if uploaded is None or not uploaded.filename:
            return jsonify(error="Choose a .pcc file to inspect."), 400
        action = request.form.get("action")
        if action and action not in INSPECTOR_ACTIONS:
            return jsonify(error="Unknown corruption action."), 400

        with tempfile.TemporaryDirectory(prefix="inspect-") as temp_dir:
            source_path = Path(temp_dir) / "source.pcc"
            uploaded.save(source_path)
            try:
                with source_path.open("rb") as source:
                    inspection = _inspect_pcc(source)
            except PCCFormatError as error:
                return jsonify(error=error.public_message), 400
            end_record_offset = inspection.pop("_end_record_offset")
            if not action:
                return jsonify(inspection)

            damaged_path = Path(temp_dir) / "damaged.pcc"
            output_path = Path(temp_dir) / "decompressed.out"
            try:
                _make_corrupt_copy(
                    source_path, damaged_path, action, end_record_offset
                )
                completed = subprocess.run(
                    [
                        app.config["PRESSLINE_BINARY"],
                        "decompress",
                        str(damaged_path),
                        str(output_path),
                    ],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.PIPE,
                    text=True,
                    encoding="utf-8",
                    errors="replace",
                    shell=False,
                    timeout=120,
                )
                return jsonify(
                    action=action,
                    exit_code=completed.returncode,
                    error_message=completed.stderr.strip(),
                    rejected=completed.returncode == 3,
                    decompressed=completed.returncode == 0,
                )
            except (OSError, subprocess.TimeoutExpired):
                app.logger.exception("pressline corruption test failed")
                return jsonify(error="Could not complete the corruption test."), 500

    @app.post("/api/process")
    def process_file():
        uploaded = request.files.get("file")
        if uploaded is None or not uploaded.filename:
            return jsonify(error="Choose a file to process."), 400
        mode = request.form.get("mode", "compress")
        if mode not in ("compress", "decompress"):
            return jsonify(error="Mode must be compress or decompress."), 400
        try:
            threads = _integer(request.form, "threads", 4, 1, 64)
            chunk_kib = _integer(request.form, "chunk_kib", 1024, 4, 65536)
            window = _integer(request.form, "window", threads * 2, 1, 1024)
        except ValueError:
            return jsonify(
                error="Invalid options. Use 1-64 threads, 4-65536 KiB chunks, and a 1-1024 window."
            ), 400

        input_name = secure_filename(uploaded.filename) or "upload.bin"
        suffix = ".pcc" if mode == "compress" else ".out"
        output_name = f"{Path(input_name).stem}{suffix}"
        job_dir = Path(tempfile.mkdtemp(prefix="job-", dir=app.config["OUTPUT_DIR"]))
        input_path = job_dir / "input"
        output_path = job_dir / "output"
        uploaded.save(input_path)

        if mode == "compress":
            command = [
                app.config["PRESSLINE_BINARY"],
                "compress",
                "-t",
                str(threads),
                "-c",
                str(chunk_kib),
                "-w",
                str(window),
                "-v",
                "--events",
                str(input_path),
                str(output_path),
            ]
        else:
            command = [
                app.config["PRESSLINE_BINARY"],
                "decompress",
                "-v",
                str(input_path),
                str(output_path),
            ]

        def stream():
            lines = []
            started = time.perf_counter()
            proc = None
            try:
                proc = subprocess.Popen(
                    _process_command(command),
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.PIPE,
                    text=True,
                    encoding="utf-8",
                    errors="replace",
                    bufsize=1,
                    shell=False,
                )
                peak_memory_mib = None
                for line in proc.stderr:
                    line = line.rstrip("\r\n")
                    match = TIME_MEMORY_RE.fullmatch(line)
                    if match:
                        peak_memory_mib = int(match.group(1)) / 1024
                        continue
                    if line.startswith(EVENT_PREFIX):
                        try:
                            event = json.loads(line[len(EVENT_PREFIX):])
                            yield "data: " + json.dumps(
                                {"type": "event", "event": event}
                            ) + "\n\n"
                        except json.JSONDecodeError:
                            lines.append(line)
                    else:
                        lines.append(line)
                return_code, _, measured_peak_memory_mib = _wait_for_process(proc)
                if measured_peak_memory_mib is not None:
                    peak_memory_mib = measured_peak_memory_mib
                metrics = _metrics(lines, started)
                if peak_memory_mib is not None:
                    metrics["peak_memory_mib"] = peak_memory_mib
                if return_code == 0:
                    token = uuid.uuid4().hex
                    saved_path = app.config["OUTPUT_DIR"] / f"{token}.bin"
                    os.replace(output_path, saved_path)
                    with app.config["OUTPUTS_LOCK"]:
                        app.config["OUTPUTS"][token] = (saved_path, output_name)
                        while len(app.config["OUTPUTS"]) > 20:
                            old_token = next(iter(app.config["OUTPUTS"]))
                            old_path, _ = app.config["OUTPUTS"].pop(old_token)
                            old_path.unlink(missing_ok=True)
                    payload = {
                        "type": "complete",
                        "ok": True,
                        "metrics": metrics,
                        "download_url": f"/download/{token}",
                        "download_name": output_name,
                    }
                else:
                    payload = {
                        "type": "complete",
                        "ok": False,
                        "error": "\n".join(lines) or f"pressline exited with code {return_code}",
                        "exit_code": return_code,
                        "metrics": metrics,
                    }
                yield "data: " + json.dumps(payload) + "\n\n"
            except OSError:
                app.logger.exception("pressline processing failed")
                yield "data: " + json.dumps(
                    {
                        "type": "complete",
                        "ok": False,
                        "error": "Could not complete processing due to a local I/O error.",
                    }
                ) + "\n\n"
            finally:
                if proc is not None:
                    if proc.poll() is None:
                        proc.terminate()
                        try:
                            proc.wait(timeout=2)
                        except subprocess.TimeoutExpired:
                            proc.kill()
                            proc.wait()
                    if proc.stderr is not None:
                        proc.stderr.close()
                input_path.unlink(missing_ok=True)
                output_path.unlink(missing_ok=True)
                try:
                    job_dir.rmdir()
                except OSError:
                    pass

        return Response(
            stream(),
            mimetype="text/event-stream",
            headers={"Cache-Control": "no-cache", "X-Accel-Buffering": "no"},
        )

    @app.post("/api/benchmark")
    def benchmark():
        uploaded = request.files.get("file")
        if uploaded is None or not uploaded.filename:
            return jsonify(error="Choose a file to benchmark."), 400
        try:
            chunk_kib = _integer(request.form, "chunk_kib", 1024, 4, 65536)
            window = _integer(request.form, "window", 8, 1, 1024)
            runs = _integer(request.form, "runs", 5, 1, 25)
        except ValueError:
            return jsonify(
                error="Chunk size must be 4-65536 KiB, window must be 1-1024, and runs must be 1-25."
            ), 400
        job_dir = Path(tempfile.mkdtemp(prefix="bench-", dir=app.config["OUTPUT_DIR"]))
        input_path = job_dir / "input"
        uploaded.save(input_path)
        results = []
        modes = [("Serial", None)] + [(f"{count} thread(s)", count) for count in (1, 2, 4, 8)]
        try:
            for index, (label, threads) in enumerate(modes):
                if threads is None:
                    options = ["compress", "-s", "-c", str(chunk_kib), "-v"]
                else:
                    options = [
                        "compress", "-t", str(threads), "-c", str(chunk_kib),
                        "-w", str(window), "-v",
                    ]
                run_metrics = []
                for run in range(runs):
                    output_path = job_dir / f"result-{index}-{run}.pcc"
                    command = [
                        app.config["PRESSLINE_BINARY"], *options, str(input_path), str(output_path)
                    ]
                    started = time.perf_counter()
                    return_code, stderr, peak_memory_mib = _run_process(command)
                    metrics = _metrics(stderr.splitlines(), started)
                    if peak_memory_mib is not None:
                        metrics["peak_memory_mib"] = peak_memory_mib
                    if return_code != 0:
                        return jsonify(
                            error=stderr.strip() or f"pressline exited with {return_code}",
                            label=label,
                        ), 500
                    run_metrics.append(metrics)
                results.append({
                    "label": label,
                    "threads": threads,
                    "runs": runs,
                    **run_metrics[-1],
                    "elapsed_seconds": statistics.median(
                        metric["elapsed_seconds"] for metric in run_metrics
                    ),
                    "peak_memory_mib": statistics.median(
                        metric["peak_memory_mib"] for metric in run_metrics
                        if metric["peak_memory_mib"] is not None
                    ) if any(metric["peak_memory_mib"] is not None for metric in run_metrics) else None,
                })
            serial_time = results[0]["elapsed_seconds"]
            for result in results:
                result["speedup"] = (
                    serial_time / result["elapsed_seconds"]
                    if result["elapsed_seconds"] > 0 else None
                )
            return jsonify(results=results)
        except OSError:
            app.logger.exception("pressline benchmark failed")
            return jsonify(error="Could not complete the benchmark due to a local I/O error."), 500
        finally:
            for path in job_dir.iterdir():
                path.unlink(missing_ok=True)
            job_dir.rmdir()

    @app.get("/download/<token>")
    def download(token):
        with app.config["OUTPUTS_LOCK"]:
            saved = app.config["OUTPUTS"].get(token)
        if saved is None or not saved[0].is_file():
            abort(404)
        return send_file(saved[0], as_attachment=True, download_name=saved[1])

    return app


app = create_app()


if __name__ == "__main__":
    app.run(host="127.0.0.1", port=5000, debug=False, threaded=True)
