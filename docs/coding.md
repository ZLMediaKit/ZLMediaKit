# Writing code

## Directories

| Path | Content |
| :-- | :-- |
| `src/` | Core library: protocols, protocol conversion, recording, pull and push |
| `ext-codec/` | Codec plugins |
| `webrtc/`, `srt/` | WebRTC and SRT |
| `server/` | `MediaServer`: HTTP API, web hooks, configuration |
| `api/` | C API |
| `tests/` | Tests and manual tools |
| `3rdpart/` | Mostly submodules. Change those in their own repositories |

## Before you start

- Search this repository and `3rdpart/ZLToolKit` for an existing implementation first. Reuse it if it fits.
- Read every caller of a function before you change it.

## Threads

- Every connection and media object belongs to one `EventPoller` thread. Read and write its state only on that thread.
- Get the thread of a media source with `MediaSource::getOwnerPoller()`. It can change, so do not store it. It throws `std::runtime_error` while the source is closing, so catch that.
- `getOwnership()` is an exclusive flag of a media source. It does not tell you the thread.
- Switch threads with `async()`. It runs at once if you are already on the target thread; it is not queued. Pass `false` as the second argument if it must run later.
- Do not use `sync()` on an event loop thread to wait for another event loop thread.
- Do not block an event loop thread: no `sleep`, synchronous network requests, database queries, large file reads or long computation. Use `WorkThreadPool`.
- Do not hold a lock while you call a callback or emit a `NoticeCenter` event.
- For waiting and notifying between threads, use only locks, condition variables, `future` or atomics with acquire/release. `shared_ptr::use_count()` and `sleep` are not synchronization: testing on x86 does not show the problem, and it may go wrong on ARM64.
- For check-then-act, do both steps under the same lock, or on the same thread.
- A signal handler may call only async-signal-safe functions: no logging, no memory allocation, no `exit`.

## Object lifetime

- Do not capture `this` directly in a callback that runs later (an `async()` task, a timer, an event listener). Capture a `weak_ptr` and `lock()` it when the callback runs.
- A callback that an object stores must not hold a `shared_ptr` to that object, or the object is never released.
- A callback may release or restart the object that called it. Do not use members after the callback returns, unless you hold a strong reference. Even then, check whether the object has been stopped or restarted.
- Remove listeners and cancel timers when the object is destroyed.
- Call `Frame::getCacheAbleFrame` before you keep a frame or pass it to another thread.

## Untrusted input

- Check the remaining length before every read.
- Compare before you subtract unsigned lengths. Check additions, multiplications and shifts for overflow.
- Limit the depth of recursion.
- On bad input, return an error or close the connection. Do not crash.

## Performance

- Code that runs for every packet or every frame must not add memory allocations, copies, locks, logs or loops without a measured reason.
- Measure both before and after the change, including the worst case and many streams arriving at once. Looking only at averages misses problems.
- If it is slower, use another approach. If there is none, do not accept the loss yourself: give the user the numbers and the options, and let the user decide.

## Do not over-design

- Do not add a class, a setting or an abstraction if a few lines solve the problem.
- Do not change unrelated code.

## Compatibility

- Use only C++11. The code must compile with GCC 4.8, MSVC and Apple Clang, on x86 and ARM64.
- With a feature switch off, such as `ENABLE_HLS`, `ENABLE_MP4`, `ENABLE_RTPPROXY`, `ENABLE_WEBRTC` or `ENABLE_OPENSSL`, your change must not add build errors or failing tests. CI does not check this. `master` itself does not pass with every switch off, so compare with it.
- Write `::bind()` to call the system `bind()`, or on macOS it may be taken as `std::bind`.
- The API, settings and public C++ methods must keep working as before. If one has to change, tell the user first.
- When you make a check stricter, reject only clearly harmful input, and do not block legitimate use. If it may affect other people's services, make it optional and off by default.

## Format

- Follow `.clang-format`. Format only the lines you change.
- Save `.c`, `.cc`, `.cpp` and `.h` files as UTF-8 with BOM, or CI fails.
- Give new files the same license header as the other files.
- Names: `ClassName`, `methodName`, `_member`, `local_variable`, `kConstant`.
- Comments explain why; they do not repeat the code. Write the whole comment in Chinese first and the whole English translation below it, not line by line.
- Explain a risk that is left unfixed in a comment next to the code, not only in the pull request.
- Write log messages in English: what happened, then `key=value`. Do not log passwords, secrets or full authentication parameters.
