import json
import shutil
import sys
import tempfile
import unittest
from io import BytesIO
from pathlib import Path

from ui.app import _run_process, create_app


ROOT = Path(__file__).resolve().parents[1]


class UiAppTests(unittest.TestCase):
    def setUp(self):
        self.temp_dir = tempfile.TemporaryDirectory()
        self.app = create_app(ROOT / "pressline", self.temp_dir.name)
        self.app.config["TESTING"] = True
        self.client = self.app.test_client()

    def tearDown(self):
        self.temp_dir.cleanup()

    def test_pipeline_homepage_has_animation_controls_and_stages(self):
        response = self.client.get("/")
        self.assertEqual(response.status_code, 200)
        page = response.get_data(as_text=True)
        for element_id in (
            "replay-restart",
            "replay-back",
            "play-replay",
            "pause-replay",
            "step-replay",
            "replay-end",
            "replay-speed",
            "replay-progress",
            "replay-count",
            "input-chunks",
            "buffer-chunks",
            "worker-lanes",
            "results-chunks",
            "output-chunks",
            "window-slots",
        ):
            self.assertIn(f'id="{element_id}"', page)
        self.assertIn('id="play-replay" class="control-button primary" aria-label="Play animation" aria-pressed="true"', page)
        self.assertIn('id="pause-replay" class="control-button" aria-label="Pause animation" aria-pressed="false"', page)
        self.assertIn("0 / 0", page)
        self.assertIn("Replaying 0 events", page)
        self.assertIn('name="threads" min="1" max="64" value="4"', page)
        self.assertIn('name="chunk_kib" min="4" max="65536" value="1024"', page)
        self.assertIn('name="window" min="1" max="1024" value="8"', page)
        self.assertIn('name="runs" min="1" max="25" value="5"', page)
        self.assertIn("Small inputs are dominated by process start-up", page)
        self.assertIn("Watch your data move.", page)

    @staticmethod
    def events(response):
        messages = []
        for frame in response.get_data(as_text=True).split("\n\n"):
            if frame.startswith("data: "):
                messages.append(json.loads(frame[6:]))
        return messages

    def test_compress_events_and_decompress_download(self):
        source = b"abc" * 3000
        response = self.client.post(
            "/api/process",
            data={
                "mode": "compress",
                "threads": "2",
                "chunk_kib": "4",
                "window": "1",
                "file": (BytesIO(source), "source.bin"),
            },
            content_type="multipart/form-data",
        )
        messages = self.events(response)
        event_names = {message["event"]["event"] for message in messages if message["type"] == "event"}
        self.assertTrue({"chunk_read", "worker_started", "worker_finished", "chunk_written"} <= event_names)
        self.assertTrue(all("buffer_used" in message["event"] for message in messages if message["type"] == "event"))
        completed = messages[-1]
        self.assertTrue(completed["ok"])
        self.assertEqual(completed["metrics"]["input_bytes"], len(source))
        self.assertIsNotNone(completed["metrics"]["peak_memory_mib"])
        compressed_response = self.client.get(completed["download_url"])
        compressed = compressed_response.data
        compressed_response.close()

        restored = self.client.post(
            "/api/process",
            data={
                "mode": "decompress",
                "file": (BytesIO(compressed), "source.pcc"),
            },
            content_type="multipart/form-data",
        )
        restored_result = self.events(restored)[-1]
        self.assertTrue(restored_result["ok"])
        restored_response = self.client.get(restored_result["download_url"])
        self.assertEqual(restored_response.data, source)
        restored_response.close()

    def test_benchmark_compares_serial_and_thread_counts(self):
        response = self.client.post(
            "/api/benchmark",
            data={
                "chunk_kib": "4",
                "window": "8",
                "runs": "5",
                "file": (BytesIO(b"z" * 8192), "bench.bin"),
            },
            content_type="multipart/form-data",
        )
        self.assertEqual(response.status_code, 200)
        results = response.get_json()["results"]
        self.assertEqual([result["label"] for result in results],
                         ["Serial", "1 thread(s)", "2 thread(s)", "4 thread(s)", "8 thread(s)"])
        self.assertTrue(all(result["output_bytes"] for result in results))
        self.assertTrue(all(result["runs"] == 5 for result in results))
        self.assertTrue(all(result["speedup"] > 0 for result in results))

    @unittest.skipUnless(shutil.which("time"), "time is unavailable")
    def test_peak_memory_is_measured_for_each_child_process(self):
        script = (
            "import sys\n"
            "data = bytearray(int(sys.argv[1]))\n"
            "for index in range(0, len(data), 4096): data[index] = 1\n"
            "print('child complete', file=sys.stderr)\n"
        )
        small_code, small_stderr, small_peak = _run_process(
            [sys.executable, "-c", script, str(4 * 1024)]
        )
        large_code, large_stderr, large_peak = _run_process(
            [sys.executable, "-c", script, str(48 * 1024 * 1024)]
        )
        self.assertEqual(small_code, 0)
        self.assertEqual(large_code, 0)
        self.assertEqual(small_stderr.strip(), "child complete")
        self.assertEqual(large_stderr.strip(), "child complete")
        self.assertGreater(large_peak, small_peak + 20)

    def test_rejects_invalid_compression_options(self):
        response = self.client.post(
            "/api/process",
            data={
                "mode": "compress",
                "threads": "65",
                "file": (BytesIO(b"x"), "small.bin"),
            },
            content_type="multipart/form-data",
        )
        self.assertEqual(response.status_code, 400)
        self.assertIn("threads", response.get_json()["error"])

    def test_oversized_upload_has_json_error(self):
        self.app.config["MAX_CONTENT_LENGTH"] = 128
        response = self.client.post(
            "/api/process",
            data={"file": (BytesIO(b"x" * 256), "large.bin")},
            content_type="multipart/form-data",
        )
        self.assertEqual(response.status_code, 413)
        self.assertIn("size limit", response.get_json()["error"])


if __name__ == "__main__":
    unittest.main()
