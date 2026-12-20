# Web UI demo script (about 3–4 minutes)

The web UI is the main part of the video. Record the WSL terminal and browser
(for example with the Windows Game Bar, `Win + Alt + R`, or OBS). Make the
terminal font large and the browser zoom readable.

Before recording, install the UI dependency if needed and prepare a file with
both runs and noise so the pipeline animation has enough activity:

    python3 -m venv .venv
    . .venv/bin/activate
    python -m pip install -r ui/requirements.txt
    make build/gen_input
    ./build/gen_input 100 > build/pressline-demo-input.bin

Start the recording, then run `./ui/run.sh`. In the browser, choose
`build/pressline-demo-input.bin` from the project directory as the input file.

| Step | What to say (roughly) |
|---|---|
| 1. Start the UI (20 sec) | "This is pressline's local web interface. It runs the existing compressor on this machine and shows the pipeline as chunks move through the buffer, worker lanes, and ordered output." |
| 2. Compress with 4 workers (30 sec) | "I'll compress this sample file with four workers. The input file and worker count are set here; I'll start the pipeline and watch the chunks move." Select the sample file, leave Workers at 4, and click **Start pipeline**. |
| 3. Animation controls (45 sec) | "The chunks are assigned to workers and the writer emits them in order, even when workers finish at different times. I can pause the replay, advance it one event at a time with Step, and change the speed." Pause the animation, click **Step** once or twice, adjust **Speed**, then resume playback. |
| 4. Benchmark chart (30 sec) | "The benchmark runs the same file in serial mode and with one, two, four, and eight threads. This chart compares elapsed time, and the results below it show the measurements." Open **Benchmark**, choose the same file, and click **Run benchmark**. Show the chart and results. |
| 5. Compare terminal outputs (30 sec) | "Now I'll verify the command-line outputs are identical with one and four threads. The parallel scheduling changes, but the compressed file does not." Run the two commands below, then `cmp`. |
| 6. ThreadSanitizer (30 sec) | "Finally, `make tsan` runs the unit tests under ThreadSanitizer to check for data races." Run the command below and show the passing tests. |
| Outro (10 sec) | "The UI makes the parallel pipeline visible; the terminal checks confirm deterministic output and test the threaded code for races." |

Terminal checks:

    ./pressline compress -t 1 build/pressline-demo-input.bin build/pressline-one.pcc
    ./pressline compress -t 4 build/pressline-demo-input.bin build/pressline-four.pcc
    cmp build/pressline-one.pcc build/pressline-four.pcc && echo "outputs are byte-identical"
    make tsan

`sh demo/demo.sh` remains available as an optional terminal-only alternative.
After recording, check that the video is between 3 and 4 minutes and the text
is readable.
