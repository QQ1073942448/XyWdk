/**
 * @file xyddk.h
 * @brief XyWdk 唯一对外总头 —— 第三方 Ring-0 驱动只需包含这一个文件
 *
 * @details
 * ============================================================================
 * 一、这个 SDK 是什么
 * ============================================================================
 *
 * XyWdk 是 XyOS 微内核提供给**第三方**驱动作者的 Ring-0 开发包。
 * 它和 XyOS 内部使用的 XyDDK（`xyoskrnlLib`）是两套不同的东西：
 *
 * | | XyWdk（本仓库） | XyDDK（`xyoskrnlLib`） |
 * |---|---|---|
 * | 面向对象 | 第三方 / 外部驱动 | XyOS 内部各模块 |
 * | 接口范围 | 39 个白名单 API 的精简子集 | 14 张接口表、114 个槽位的全集 |
 * | 权限模型 | 句柄隐身注入 + 内核侧白名单 | 全量 Caller 显式传参 |
 * | 头文件数 | 5 个自包含头 | 7 个头 + 总线大结构 |
 * | 链接产物 | `XyWdk.lib` + `XyOSCore.lib` | `xyoskrnlLib.lib` |
 *
 * 这样切分是刻意的：内部模块之间需要互相调用大量能力，但一旦把所有
 * 槽位都暴露给第三方，任何一个驱动都能轻松接管调度器或改写内核数据。
 * 因此对外只放行经过审计的 39 个函数，其余能力在内核侧就不可达。
 *
 * ============================================================================
 * 二、为什么头文件的包含顺序不能改
 * ============================================================================
 *
 * 这 4 个头文件之间存在真实的类型依赖，顺序被打乱会直接编译失败：
 *
 * @verbatim
 *   xyos_def.h     没有任何依赖。定义 UINT8..UINT64 / XYOS_STATUS /
 *                  XYOS_HANDLE / XYOS_IRP / XYOS_DRIVER_OBJECT
 *        |
 *        v
 *   xyos_arch.h    依赖 xyos_def.h 的 UINT* 与 XYOS_STATUS。
 *                  定义 XYOS_TRAP_FRAME（寄存器现场快照）与
 *                  XYOS_ISR_CALLBACK（中断回调签名）
 *        |
 *        v
 *   xyos_seh.h     依赖 xyos_arch.h 的 XYOS_TRAP_FRAME（异常处理
 *                  回调要读它）、依赖 xyos_def.h 的状态码。
 *                  定义 kernel_exception / kernel_try / kernel_except
 *        |
 *        v
 *   xyos_inline.h  依赖上面全部。声明 39 个 Xy* API，并使用
 *                  XYOS_ISR_CALLBACK（在 arch 里）与 XYOS_STATUS
 * @endverbatim
 *
 * 举个具体的例子：`xyos_seh.h` 里 `ExceptionHandlerStub` 的形参是
 * `XYOS_TRAP_FRAME*`。如果先包含 `xyos_seh.h`，编译器在那一刻还不知道
 * `XYOS_TRAP_FRAME` 是什么，会按 C 的旧式规则把它当成一个未声明的
 * 结构体标签 —— 在 C++ 里是直接报错，在 C 里是生成一个不完整的类型，
 * 之后即使补上定义，函数签名也已经固化成错误版本了。这就是"AST 脑裂"。
 *
 * @warning 【严禁】单独 `#include "xyos_def.h"` 或其他子头文件。
 *          只包含本文件 `xyddk.h`，其它一切由它负责。
 *
 * ============================================================================
 * 三、最小可用骨架
 * ============================================================================
 *
 * @code
 * #include "xyddk.h"
 *
 * // 注意：函数名必须是 XyDriverEntry，不能改。
 * //       XyWdk.lib 里的 GsXyDriverEntry 会转调它（见 xyddk.cpp）。
 * extern "C" XYOS_STATUS __cdecl XyDriverEntry(XYOS_DRIVER_OBJECT* DriverObject)
 * {
 *     XyDbgPrint("我的驱动开始加载\n");
 *
 *     UINT64 tid = XyCreateThread(MyWorkerThread, nullptr,
 *                                 XYOS_THREAD_PRIORITY_NORMAL);
 *     if (tid == 0) {
 *         return XYOS_UNSUCCESSFUL;
 *     }
 *
 *     return XYOS_SUCCESS;
 * }
 * @endcode
 *
 * 链接时需要同时提供两个库：
 * - `XyWdk.lib`    ：本 SDK 的实现（包装函数 + `GsXyDriverEntry` 垫片）
 * - `XyOSCore.lib` ：导入库，只提供 `XySys*` 的符号名，运行时由加载器填 IAT
 *
 * ============================================================================
 * 四、驱动卸载时不可省略的两步
 * ============================================================================
 *
 * @code
 * void MyUnload(XYOS_DRIVER_OBJECT* DriverObject)
 * {
 *     XyDisconnectInterrupt(MyVector);        // ① 摘掉 ISR
 *     XyDeleteSymbolicLink("\\DosDevices\\MyDev"); // ② 删掉符号链接
 * }
 * @endcode
 *
 * 漏掉 ①，中断会跳进已经被回收的驱动镜像；漏掉 ②，下次加载同驱动
 * 时创建符号链接会失败。两者都不会立刻报错，属于"下次一定崩"。
 *
 * @copyright Copyright (c) XyOS Core Team. All rights reserved.
 * @version 1.0.0 (VMI Memory Engine Edition)
 */

#pragma once

/* 标识当前编译处于 XyWdk 第三方驱动 SDK 环境（用于 bstd 头文件自动路由到 WDK 导出表） */
#ifndef XYOS_WDK_SDK
#define XYOS_WDK_SDK 1
#endif

/* =========================================================================
 * XyOS 核心组件按依赖树拓扑顺序装载（顺序不可更改，理由见文件头第二节）
 * ========================================================================= */

#include "xyos_def.h"     /* 1. 地基：基础类型 / 状态码 / IRP / 驱动对象契约 */
#include "xyos_arch.h"    /* 2. 硬件抽象：寄存器现场快照 / 中断回调签名 */
#include "xyos_seh.h"     /* 3. 异常保护：kernel_try / kernel_except 宏 */
#include "xyos_inline.h"  /* 4. 对外 API：39 个 Xy* 函数声明 + VMI 高阶封装 */