这个目录里的每个 `.cpp` 编译成一个程序。自动测试由 `ctest` 运行，名单是 `CMakeLists.txt` 里的 `GATING_TESTS`，其余大多是手动工具。

- [怎么写测试](https://docs.zlmediakit.com/zh/contributing/testing)
- [有哪些测试和工具](https://docs.zlmediakit.com/zh/reference/architecture/extend)

`DeviceHK/` 是海康摄像头的接入程序，不会自动编译，要先下载海康的 SDK。

Each `.cpp` file in this folder is built as one program. `ctest` runs the ones listed in `GATING_TESTS` in `CMakeLists.txt`. Most of the others are manual tools.

- [How to write a test](https://docs.zlmediakit.com/contributing/testing)
- [The tests and tools](https://docs.zlmediakit.com/reference/architecture/extend)

`DeviceHK/` connects Hikvision cameras. It is not built automatically and needs the Hikvision SDK.
