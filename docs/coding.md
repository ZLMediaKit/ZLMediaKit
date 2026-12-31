# Coding rules

## Before writing

- Search this repository and `3rdpart/ZLToolKit` for an existing implementation. Reuse it if it fits.
- Read every caller of a function before you change it.
- Fix the component that causes the problem. Do not hide it with a null check, a delay, a retry or a special case at the place where it shows.
- Fix the same cause everywhere it occurs, including other protocols.

## Language and format

- C++11 only. The code must compile with GCC 4.8, MSVC and Apple Clang, on x86 and ARM64.
- Follow `.clang-format`. Format only the lines you change.
- Save `.c`, `.cc`, `.cpp` and `.h` files as UTF-8 with BOM.
- Start new files with the same license header as the other files.
- Names: `ClassName`, `methodName`, `_member`, `local_variable`, `kConstant`.
- Comments explain why, not what. Write Chinese first and English on the next line.
- Write log messages in English: what happened, then `key=value` pairs. Never log passwords, secrets or full authentication parameters.

## Threads

- Every connection and media object belongs to one `EventPoller` thread. Read and write its state only on that thread.
- For a media source, that thread is `MediaSource::getOwnerPoller()`. It can change, so do not store it. It throws `std::runtime_error` while the source is closing, so catch that.
- Switch threads with `async()`. It runs at once if you are already on that thread. Pass `false` as the second argument if it must run later.
- Never call `sync()` from an event loop thread to wait for another one.
- Never block an event loop thread: no `sleep`, synchronous network calls, database queries, large file reads or long computation. Use `WorkThreadPool`.
- Do not hold a lock while you call a callback or emit a `NoticeCenter` event.
- `getOwnership()` is an exclusive flag of a media source. It does not tell you the thread.

## Object lifetime

- Never capture a bare `this` in a callback that runs later, such as an `async()` task, a timer or an event listener. Capture a `weak_ptr` and `lock()` it when the callback runs.
- A callback that an object stores must not hold a `shared_ptr` to that object, or the object is never released.
- A callback may release or restart the object that called it. Do not use members after the callback returns, unless you hold a strong reference. Even then, check that the object has not been stopped or restarted.
- Remove listeners and cancel timers when the object is destroyed.
- Call `Frame::getCacheAbleFrame` before you keep a frame or pass it to another thread.

## Untrusted input

- Treat network packets, files and API parameters as hostile.
- Check the remaining length before every read.
- Compare before you subtract unsigned lengths. Check additions, multiplications and shifts for overflow.
- On bad input, return an error or close the connection. Do not crash.

## Performance

- Code that runs for every packet or frame must not add memory allocations, copies, locks, logs or loops without a measured reason.
- Live streaming must not become slower. Measure before and after.

## Keep it small

- Do not add a class, a setting or an abstraction if a few lines solve the problem.
- Every new state, parameter and branch must solve a problem you can name.
- Do not change unrelated code.
