# Independent review

There are two reviews: one of the plan before you start, and one of the code after you finish writing. For the questions a plan review must answer, see [plan.md](plan.md); "Who reviews" applies to both, and the other sections are for reviewing code.

## Who reviews

- Give it to a reviewer who took no part in the design or the writing: start another subagent or a new conversation, or ask another person.
- Give it the repository path, the commit to review and the scope of the change (for a plan review, the plan), and ask it to read the documents it needs by following the index in `AGENTS.md`. Do not give it your conclusions, and do not say where there should be no problem.
- Before a code review, all tests must pass, and the results must already have been compared with before the change. Before you commit, read "Before you commit" in [pull-request.md](pull-request.md).
- If your tool cannot start a separate reviewer, tell the user and let the user decide. You must not present your own check as an independent review.

## What the reviewer does

- Review only; do not change code. Only record the problems found, however small.
- Read the change and the callers of the changed functions line by line. Use search and tools only to locate things; they cannot replace reading.
- If the consequences of a problem can be confirmed by running something, run it. Say that the rest is inferred.
- Write a conclusion and evidence for each of the 9 items below. Where you found no problem, still write what you checked.

## Checklist

1. **Root cause:** Work out on your own how the problem happens. Does the change alter the component that causes the problem, or only keep the symptom from showing? Will it appear again in another scenario?
2. **Scope:** Are the other places with the same root cause all fixed? Will code that depends on the old behavior break because of this? Are changes with a different root cause mixed in?
3. **Memory safety:** Look for out-of-bounds reads and writes, unsigned underflow, use after free, reference cycles, and listeners and timers that are not removed. Check error branches and early returns too.
4. **Threads:** Name the thread each changed object belongs to. Look for cross-thread access, blocking on event loop threads, threads that `sync()` on each other, callbacks called while holding a lock, and unreliable waiting and notifying.
5. **Callback order:** Work through stop, restart and release inside a callback, and cancel, disconnect, normal end and reconnect. Success and end events must not repeat, come in the wrong order, or report the wrong result.
6. **Performance:** Is there new cost for every packet or every frame? The conclusion needs measurements, including the worst case.
7. **Existing features:** List every caller: pull, push, RTP, MP4, recording, C API, WebRTC, SRT. Consider abnormal live streams: timestamp jumps or wraparound, packet loss, sudden bursts of large amounts of data, uneven speed, joining midway, low frame rate, frequent reconnects. The API, settings and public C++ methods must keep working as before, unless the pull request states the change and what users must do.
8. **Over-design:** Is there anything that can be deleted, or an existing function that can be used instead? If you remove it, which real scenario breaks?
9. **Tests:** For each new branch and guard, will a test fail once it is taken out?

## Conclusion

- For each problem, give the file, the line number, the input or state that triggers it, and the result. Do not report style preferences.
- Divide them into "must fix" and "no fix needed". List the ones that need no fix one by one too: whether this change brought it in, and why it needs no fix.
- It passes only when all 9 items have a conclusion and evidence, and there is no must-fix problem.
- Only that one commit has passed. After any later change, including conflict resolution and test-only changes, the changed part must be reviewed again.
