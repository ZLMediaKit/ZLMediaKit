# Testing rules

## Run the tests

```bash
mkdir -p build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Debug
cmake --build . -- -j4
ctest --output-on-failure
```

On Windows, use `cmake --build . --config Debug` and `ctest -C Debug --output-on-failure` for the last two lines.

The WebRTC tests are skipped without an error if CMake does not find libsrtp. Check its output.

CI runs all tests a second time with AddressSanitizer. For every change to parsing, callbacks or object lifetime, do the same before you open a pull request. Commit first, or the copy below does not contain your change (read [pull-request.md](pull-request.md) before you commit). Then run this from the source root:

```bash
git worktree add --detach ../ZLMediaKit-asan && cd ../ZLMediaKit-asan
git submodule update --init
mkdir -p build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Debug -DENABLE_ASAN=ON
cmake --build . -- -j4
ctest --output-on-failure
```

Do not use a second build folder in the same source tree: builds of the same type write their programs to the same `release/<system>/<build type>` and overwrite each other. The copy needs a few GB. Remove it afterwards, from the original source root:

```bash
git worktree remove --force ../ZLMediaKit-asan
```

## Write a test

- Every bug fix and every new branch needs a test.
- Run the test on the code without your change. It must fail there.
- Create `tests/test_<name>.cpp` and run `cmake ..` again. Return 0 from `main` on success and another value on failure.
- Call `Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());` first in `main`. Without a writer, log lines from several threads can crash the test or show up as leaks. Do not do it in a static object, which crashes at exit.
- If only another thread uses OpenSSL, call `SSL_Initor::Instance();` in `main` first. Otherwise a leak is reported.
- Add the name to `GATING_TESTS` in `tests/CMakeLists.txt`, or CI does not run it.
- If the test needs WebRTC or SRT, also add it to the matching filter in the same file.
- No internet access, command line arguments or external files.
- Let the system choose the ports.
- Do not wait with a fixed `sleep`. Wait for the event, with a time limit.
- A test usually finishes within seconds. It fails after 120 seconds.

## Check with a real client

Changes to push, playback or protocol conversion also need a run of `MediaServer` with a real client, such as FFmpeg. Cover:

- start, stop, and stop right after start
- the same stream name again after a stop
- a lost connection and a new push
- closing the stream while somebody is watching

Compare the results before and after the change.

## Measure performance

For code that runs for every packet or frame, use `test_bench_pull`, `test_bench_push`, `test_bench_proxy` or `test_bench_forward`. Build with `-DCMAKE_BUILD_TYPE=Release`. Use the same machine and parameters before and after. Report the machine, the commands and both results.
