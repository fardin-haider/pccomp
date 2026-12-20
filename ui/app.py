import json
import os
import re
import shutil
import statistics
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
