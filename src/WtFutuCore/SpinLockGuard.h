#pragma once

#include <atomic>
#include <cstdint>
#include <thread>

#if defined(__i386__) || defined(__x86_64__) || defined(_M_IX86) || defined(_M_X64)
#include <immintrin.h>
#endif

#if defined(_MSC_VER)
#define FUTU_SPIN_INLINE __forceinline
#else
#define FUTU_SPIN_INLINE inline __attribute__((always_inline))
#endif

namespace futu
{

namespace spin_detail
{
FUTU_SPIN_INLINE void cpuPause() noexcept
{
#if defined(__i386__) || defined(__x86_64__) || defined(_M_IX86) || defined(_M_X64)
    _mm_pause();
#else
    std::this_thread::yield();
#endif
}

/// TTAS 退避: 前 64 次失败轻自旋 (1 pause), 连续失败超过 64 次后增加每轮 pause 次数
/// (16~32 次/轮), 降低超线程/少物理核 VM 上等待者猛砸持锁者缓存行与抢占持锁线程的概率。
FUTU_SPIN_INLINE void backoff(uint32_t& spins) noexcept
{
    ++spins;
    const uint32_t pauses = (spins <= 64u) ? 1u : ((spins <= 4096u) ? 16u : 32u);
    for (uint32_t i = 0; i < pauses; ++i)
        cpuPause();
}
} // namespace spin_detail

/// 自旋锁守卫 (TTAS + 退避)。
/// 主重载接收 std::atomic<bool> (本库锁原语统一类型); 同时保留 std::atomic_flag 兼容重载,
/// 因为 WtFutuCore 内若干非本组独占成员 (RiskMonitor/AsyncArb/SpreadArb/SideFillBreaker 等)
/// 的成员变量仍为 std::atomic_flag, 本头不能强迫它们同步改类型导致跨组编译断裂。
struct SpinLockGuard
{
    std::atomic<bool>* bool_flag = nullptr;
    std::atomic_flag* compat_flag = nullptr;

    explicit SpinLockGuard(std::atomic<bool>& f) : bool_flag(&f)
    {
        uint32_t spins = 0;
        for (;;) {
            // TTAS: 先只读等待, 不污染缓存行独占权
            while (f.load(std::memory_order_relaxed))
                spin_detail::backoff(spins);
            bool expected = false;
            if (f.compare_exchange_weak(expected, true, std::memory_order_acquire, std::memory_order_relaxed))
                return;
            spin_detail::backoff(spins);
        }
    }

    explicit SpinLockGuard(std::atomic_flag& f) : compat_flag(&f)
    {
        // C++17 std::atomic_flag 无只读 load (C++20 才有 test), 退避后重试降低 xchg 频率
        uint32_t spins = 0;
        while (f.test_and_set(std::memory_order_acquire)) {
            spin_detail::backoff(spins);
            const uint32_t extra = (spins > 64u) ? 16u : 4u;
            for (uint32_t i = 0; i < extra; ++i)
                spin_detail::cpuPause();
        }
    }

    SpinLockGuard(const SpinLockGuard&) = delete;
    SpinLockGuard& operator=(const SpinLockGuard&) = delete;

    ~SpinLockGuard()
    {
        if (bool_flag)
            bool_flag->store(false, std::memory_order_release);
        else if (compat_flag)
            compat_flag->clear(std::memory_order_release);
    }
};

//==========================================================================
// RecursiveSpinLock: 可重入自旋锁 (std::atomic<bool> TTAS + 退避)
//   owner tid + 递归计数语义保持不变; lock/unlock 类内强制内联定义, 消除 PLT 间接调用。
//==========================================================================
struct RecursiveSpinLock
{
    // flag 独占缓存行: 自旋等待者只读 flag, 不读写 owner/count, 避免 owner 写入踢掉自旋缓存行
    alignas(64) std::atomic<bool> flag{false};
    alignas(64) std::atomic<std::thread::id> owner{std::thread::id{}};
    // count 非原子 — 正确性依赖不变式: 仅 owner 线程可读写
    // (owner==tid 判定本身意味着已持锁; 非 owner 线程不会触达)。
    // 不得将此锁用于跨线程移交所有权 (如 lock in A / unlock in B)。
    uint32_t count = 0;

    RecursiveSpinLock() noexcept = default;
    RecursiveSpinLock(const RecursiveSpinLock&) = delete;
    RecursiveSpinLock& operator=(const RecursiveSpinLock&) = delete;

    FUTU_SPIN_INLINE void lock() noexcept
    {
        const std::thread::id tid = std::this_thread::get_id();
        if (owner.load(std::memory_order_relaxed) == tid) {
            ++count;
            return;
        }
        uint32_t spins = 0;
        for (;;) {
            while (flag.load(std::memory_order_relaxed))
                spin_detail::backoff(spins);
            bool expected = false;
            if (flag.compare_exchange_weak(expected, true, std::memory_order_acquire, std::memory_order_relaxed))
                break;
            spin_detail::backoff(spins);
        }
        owner.store(tid, std::memory_order_relaxed);
        count = 1;
    }

    FUTU_SPIN_INLINE void unlock() noexcept
    {
        if (count == 0)
            return; // 防御非配对 unlock 导致无符号下溢
        if (--count == 0) {
            owner.store(std::thread::id{}, std::memory_order_relaxed);
            flag.store(false, std::memory_order_release);
        }
    }
};

struct RecursiveSpinGuard
{
    RecursiveSpinLock& lk;
    explicit RecursiveSpinGuard(RecursiveSpinLock& l) : lk(l) { lk.lock(); }
    RecursiveSpinGuard(const RecursiveSpinGuard&) = delete;
    RecursiveSpinGuard& operator=(const RecursiveSpinGuard&) = delete;
    ~RecursiveSpinGuard() { lk.unlock(); }
};

} // namespace futu

#undef FUTU_SPIN_INLINE
