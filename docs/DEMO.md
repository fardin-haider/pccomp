# Demo video script (2-3 minutes)

The requirement is a 2-5 minute video. This script fits in about 3 minutes.
Record the WSL terminal (for example with the Windows Game Bar, `Win + Alt + R`,
or OBS). Make the terminal font large so the numbers are readable.

Before recording, run the demo once without recording so everything is built:

    cd ~/pccomp
    sh demo/demo.sh --no-pause

Then record:

    sh demo/demo.sh

The script pauses before each step. Press Enter when you have finished
talking about the step.

| Step | What to say (roughly) |
|---|---|
| Intro (before starting) | "This is pccomp, a parallel file compressor in C for CSE323. A producer thread reads chunks into a bounded buffer, worker threads compress them with run-length encoding, and the main thread writes them back in order." |
| 1. Build | "It builds with all warnings as errors." |
| 2. Test file | "A 100 MiB test file with runs and random noise. It is generated, so it is identical on any machine." |
| 3. 1 thread | "One worker. Note the ratio, the time, and the peak memory." |
| 4. 4 threads | "Four workers. The per-worker counts show the chunks were shared out. The time is lower." |
| 5. cmp | "The output is byte-identical to the 1-thread output. Workers finish in any order, but the writer waits on a condition variable for the next chunk in sequence." |
| 6. Round trip | "Decompressing gives back the exact original file." |
| 7. Corrupt input | "A truncated file is rejected with exit code 3 and a clear message. Every file ends with an end record, so even a cut between two records is caught." |
| 8. tsan | "All tests pass under ThreadSanitizer, so there are no data races. The full suite also runs under AddressSanitizer and valgrind." |
| Outro | "Semaphores guard the bounded buffer, a sliding-window semaphore bounds memory, and poison pills shut the workers down cleanly. The report has the benchmark results." |

After recording, check that the video is between 2 and 5 minutes and that the
text is readable.
