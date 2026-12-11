# XyWdk v2.3.0 (XyOS Ring-0 Driver Development Kit)

`XyWdk` 是 **XyOS v2.3.0 (ABI: `0x00020300`)** 裸金属微内核的纯源码第三方驱动开发套件，已一体化整合：

- **XyWdk 核心封装 (`xyddk.cpp` + `Xyddk.def` + `include/xy*.h`)**：112 条受控白名单内核符号自动通过 `XyOSCore.exe` IAT 绑定。
- **XyCRT 裸机 C 运行时 (`runtime/c/`)**：`printf.c` + `CRT.cpp` + 纯 NASM 汇编 `Asm.nasm`（12 个底层内存/字符串与 `__chkstk` / `___chkstk_ms` 例程）。
- **XyCppRuntime / bstd 裸机 C++ 运行时 (`runtime/cpp/` + `include/bstd/`)**：全局 `new`/`delete` 走 `XyAllocatePool` / `XyFreePool`、软件异常跳板 `Stl_Seh.nasm`（`int 0x2F`）以及 `vector` / `list` / `unordered_map` / `spin_lock` / `thread` / `random_engine` 模板容器。

## 一键构建 (MinGW-w64 GCC + NASM + CMake)

```bash
cmake -S . -B build -G "MinGW Makefiles" -DXYWDK_BUILD_EXAMPLES=ON
cmake --build build -j
```

## 在驱动工程中引入 (3 行接入)

```cmake
add_subdirectory(XyWdk)
xyos_add_driver(my_vmi_driver
    SOURCES src/Driver.cpp asm/stub.nasm
    SUFFIX  ".sys"
)
```

## 与 XyOsStudio IDE 协作

直接将本仓库推送至 GitHub（`https://github.com/QQ1073942448/XyWdk`），XyOsStudio 自动探测根目录 `xyddk.cpp`、`Xyddk.def` 及 `include/`，配合内置 MinGW-w64 GCC 与 NASM 即可一键拉取并构建 `.sys` 驱动，无需再手工维护和上传 `.lib` 二进制产物。
