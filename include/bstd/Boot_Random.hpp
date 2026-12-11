/**
 * @file Boot_Random.hpp
 * @brief XyOS 内核级轻量级伪随机数引擎（Xorshift64 + RDTSC 取种）
 * @details 裸机内核需要一个"足够随机、绝不阻塞、绝不调用操作系统"的随机源：
 *          - 不能用 `rand()`：那是 CRT 的东西，且内部带全局状态锁，裸机没有；
 *          - 不能用 `CryptGenRandom` / `RtlGenRandom`：都要操作系统；
 *          - 不能用 Mersenne Twister：状态 2.5 KB，初始化慢，对内核太过奢侈。
 *
 *          **为什么选 Xorshift64？**
 *          它只有状态（8 字节）与三次移位异或，全部是单周期整数指令，
 *          没有乘除、没有查表、没有内存访问，非常适合在中断上下文里调用。
 *          其周期为 2^64 - 1（几乎不会重复），统计质量足以胜任哈希扰动、
 *          退避抖动（jitter）、内核对象句柄/临时 ID 生成。
 *
 *          **为什么用 RDTSC 当熵源？**
 *          RDTSC 读取的是自开机以来的 CPU 时间戳计数器。它单调递增，但
 *          **取值的低位非常"脏"**：受流水线、缓存命中、中断插入的影响，
 *          不同次上电、不同时间点读到的值不可预测。对于非密码学用途而言，
 *          这就是零成本熵源（一条指令，不需要任何硬件外设）。
 *
 * @warning **本引擎不是密码学安全的**。Xorshift64 是线性结构，
 *          观察到连续若干输出即可反推全部内部状态。绝不能用来生成
 *          加密密钥、会话令牌、ASLR 偏移等安全相关数据。
 *          内核若需要密码学随机，必须走专门的硬件熵源（RDRAND / TPM /
 *          平台固件提供的种子），届时请替换本引擎。
 * @version 1.1.0
 */

#pragma once

#include "xyddk.h"
#if defined(_MSC_VER)
#include <intrin.h>   ///< 提供 __rdtsc()（读取时间戳计数器）
#else
static inline UINT64 __rdtsc(void) noexcept {
    UINT32 lo = 0, hi = 0;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return (static_cast<UINT64>(hi) << 32) | static_cast<UINT64>(lo);
}
#endif

namespace bstd {

    /**
     * @class random_engine
     * @brief Xorshift64 伪随机数引擎（8 字节状态，零依赖，可重入）
     * @details 每个实例持有独立的 8 字节状态，互不干扰，因此**无需加锁**。
     *          多核场景下建议"每 CPU 一个实例"，避免多个核共享同一状态
     *          （共享会导致状态竞争，虽然不会崩溃，但会破坏随机性）。
     * @note 本类刻意不继承任何基类、不含虚函数 —— 裸机内核里对象的内存布局
     *       必须可预测，虚函数表会引入额外的间接跳转与只读数据段占用。
     */
    class random_engine {
    private:
        UINT64 m_state;   ///< Xorshift64 的全部内部状态；绝不能为 0，否则永远输出 0

    public:
        /**
         * @brief 默认构造：窃取 CPU 时间戳计数器作为初始熵源
         * @details 用 __rdtsc() 而不是固定常量，是为了让"两次上电"或
         *          "两个不同启动时刻"的内核拿到不同的随机序列。
         *          如果用固定种子，攻击者/复现者能直接预测所有输出。
         */
        random_engine() {
            m_state = __rdtsc();

            // Xorshift64 的数学特性：状态为 0 时无论怎么移位异或，结果永远是 0。
            // 这会让引擎彻底"卡死"在 0 上，因此必须替换成一个非零常量。
            // 该常量本身没有特殊含义，只是一个好记的非零 64 位字。
            if (m_state == 0) m_state = 0xDEADBEEFCAFEBABE;
        }

        /**
         * @brief 指定种子的构造函数
         * @param seed 外部提供的种子。相同种子必然产生相同序列（这既是优点
         *             ——可复现测试，也是缺点——可被预测）
         * @note 同样做零种子置换，理由见默认构造函数。
         */
        explicit random_engine(UINT64 seed) : m_state(seed) {
            if (m_state == 0) m_state = 0xDEADBEEFCAFEBABE;
        }

        /**
         * @brief 生成下一个 64 位伪随机数（引擎核心，极速位运算）
         * @return 伪随机 64 位整数
         * @details Xorshift64 的经典参数 （13, 7, 17）：
         *          ① 左移 13 位异或：把高位信息扩散到低位；
         *          ② 右移 7 位异或：把低位信息扩散回高位；
         *          ③ 左移 17 位异或：进一步混合，打散线性结构。
         *          这三步都必须是"先异或回自身"（`^=`），而不是把结果写到
         *          临时变量里 —— 状态必须被真正更新，否则就退化成纯函数，
         *          每次调用返回同样的值。
         *          这三个移位量是经过数学验证的"最大周期"参数组合之一，
         *          换来 2^64 - 1 的周期，不要随意改动。
         */
        UINT64 operator()() {
            m_state ^= m_state << 13;
            m_state ^= m_state >> 7;
            m_state ^= m_state << 17;
            return m_state;
        }

        /**
         * @brief 生成闭区间 [min, max] 内的伪随机整数
         * @param min 下界（包含）
         * @param max 上界（包含）
         * @return 落在 [min, max] 内的值；若 min >= max 则直接返回 min
         * @details 空区间（min >= max）直接返回 min，避免 `max - min + 1` 下溢
         *          导致取模除零或产生越界值。
         * @note 这里用的是取模（%）而不是 std::uniform_int_distribution 的
         *       拒绝采样，因此存在轻微的**模偏差**（bias）：当区间长度不是
         *       2 的幂时，靠前的几个值被选中的概率略高。
         *       对于内核里的退避抖动、随机 ID 等用途完全无害；
         *       若要用于抽奖/配牌这类对均匀性敏感的场合，请改用拒绝采样。
         */
        UINT64 uniform_int(UINT64 min, UINT64 max) {
            if (min >= max) return min;
            return min + (operator()() % (max - min + 1));
        }
    };
}