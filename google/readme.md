# Monitor Google domain

The Qt-free domain contains the complete watchdog implementation and its
console entry point. The fixed shared-state contract and producer client stay
Qt-free. Linux process/shared-memory primitives live under `monitor/platform`.
The optional QtCore event-loop adapter `monitor/qt` is a separate artifact in
the [`qt/` domain](../qt); it links the client here, never the reverse.

`src/main.cpp` only translates process arguments and signals into the reusable
`monitor/console_watch` orchestration. `monitor/observed_process` owns one
process/session, sampling baseline, bounded trend and latest raw/derived data;
console formatting consumes that observation without process or clock reads.
The external process remains essential:
an observer linked only into a producer would disappear with the crash or fatal
stall it is intended to diagnose.

`tools/inspect_recording.py` validates durable recordings without Qt. The
Kcuckoounter observer and its Qt preload driver live in `../qt/tools/`.
