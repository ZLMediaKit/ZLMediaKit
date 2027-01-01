# Testing

## Run the tests

```bash
mkdir -p build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Debug
cmake --build . -- -j4
ctest --output-on-failure
```

On Windows, use `cmake --build . --config Debug` and `ctest -C Debug --output-on-failure` for the last two lines.

The WebRTC tests are skipped without an error if CMake does not find libsrtp. Check its output.

With several pull requests open at once, build and test each branch on its own.

## Write a test

- Write tests for the cases listed in the [plan](plan.md).
- Every bug fix needs a test. Run it on the code without your change. It must fail there.
- Every new branch and guard also needs a test. Take them out one at a time, and the test must fail. If a test really cannot cover one, write down why and how you verified it.
- Create `tests/test_<name>.cpp` and run `cmake ..` again. Return 0 from `main` on success and another value on failure.
- Add the name to `GATING_TESTS` in `tests/CMakeLists.txt`, or CI does not run it. If the test needs WebRTC or SRT, also add it to the matching filter in the same file. If it calls the C API, handle it there as `test_rtp_server_c_api` is handled: link `mk_api`, and skip the test when there is no `mk_api` target.
- Set the log writer on the first line of `main`, except in a test that starts child processes (see below):

  ```cpp
  Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
  ```

  Without it, log lines from several threads can crash the test or be reported as leaks. Do not set it in a static object, which crashes at exit.
- Do not use a global `Ticker`. It creates the log object too early, which causes errors at exit.
- If only another thread uses OpenSSL, call `SSL_Initor::Instance();` in `main` first. Otherwise a leak is wrongly reported.
- A test must not need internet access, command line arguments or external files.
- Let the system assign the ports. When you pick a free port yourself, turn port reuse off (pass `false` for `enable_reuse`).
- Wait for the event, with a time limit; do not wait for a result with a fixed `sleep`. Judge the time limit by a clock, not by counting `sleep` calls: on Windows, a `sleep` of 1 millisecond may actually sleep 15 milliseconds.
- For a test that starts child processes, do not start extra threads before starting them. The log writer starts a thread too.
- A test usually finishes within seconds. It fails after 120 seconds.
- If a test sometimes passes and sometimes fails, find the reason. Do not get it to pass by lengthening a `sleep`, rerunning CI or skipping a platform.

## Check for memory problems

CI runs the tests a second time with AddressSanitizer, but not the C API tests. If you changed parsing, callbacks or object lifetime, run it yourself before you open a pull request.

Commit first, or the copy below does not contain your change (read [pull-request.md](pull-request.md) before you commit). Then run this from the source root:

```bash
git worktree add --detach ../ZLMediaKit-asan && cd ../ZLMediaKit-asan
git submodule update --init
mkdir -p build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Debug -DENABLE_ASAN=ON
cmake --build . -- -j4
ctest --output-on-failure
```

Do not create another build folder in the same source tree: builds of the same type all write to `release/<system>/<build type>` and overwrite each other. The copy takes a few GB. When you have finished, go back to the original source root and remove it:

```bash
git worktree remove --force ../ZLMediaKit-asan
```

## Check with a real client

If you changed push, playback or protocol conversion, also start `MediaServer`, test these cases with a real client such as FFmpeg, and compare with before the change:

- start, stop, and stop right after start
- the same stream name again after a stop
- a new push after a lost connection
- closing the stream while somebody is watching

Put the results from before and after the change in a table. If anything got worse, you must not send it for review. If it cannot be avoided, write down the reason and the options, and let the user decide.

## Measure performance

For code that runs for every packet or every frame, measure with `test_bench_pull`, `test_bench_push`, `test_bench_proxy` or `test_bench_forward`. Build with `-DCMAKE_BUILD_TYPE=Release`. Use the same machine and the same parameters before and after. Report the machine, the commands and both results.
