# Review checklist

Check each item against the diff and the callers of the changed functions. For each one, write down what you checked, even if you find nothing.

1. **Cause.** Work out on your own how the problem happens. Does the change remove the cause, or only the symptom? Does the same cause remain anywhere else?
2. **Memory safety.** Look for reads and writes past the end, unsigned underflow, use after free, reference cycles, and listeners or timers that are never removed. Check error paths and early returns too.
3. **Threads.** Name the thread each changed object belongs to. Look for access from other threads, blocking calls on event loop threads, `sync()` between them, and callbacks made while holding a lock.
4. **Callback order.** Work through stop, restart and release inside a callback, and cancel, disconnect, normal end and reconnect. Success and end events must not repeat, come in the wrong order, or report the wrong result.
5. **Performance.** Look for new cost for every packet or frame. Conclusions need measurements.
6. **Existing behavior.** List every caller: pull, push, RTP, MP4, recording, C API, WebRTC, SRT. Test live streams with timestamp jumps, packet loss, bursts and frequent reconnects. The API, settings and public C++ methods must keep working as before, unless the pull request describes the change and what users must do.
7. **Size.** Is there anything to delete, or an existing function to use instead?
8. **Tests.** Does each new branch have a test that fails without it?

Report a finding with the file, the line, the input or state that triggers it, and the result. Do not report style preferences.
