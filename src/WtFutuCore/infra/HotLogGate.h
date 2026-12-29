/*!
 * \file HotLogGate.h
 * \brief 热路径日志闸门 (F-core P0-B, 2026-09-18; P-3 TLS 批汇总 2026-12-23)
 *
 * 背景: 2026-09-17 单日 Runner 日志 342,544 行 / 47MB, 其中 debug 级别占 86.6%;
 *   热路径日志经 hit() 采样, 消除每拍 fmt::format + 同步落盘开销。
 *
 * 设计:
 *   - 全局静态开关 (启动时由配置注入) + thread_local 计数采样, 无新锁、无跨线程竞争。
 *     注意: hit()/configure() 为全进程静态接口 (StrategyCoordinator/SignalAggregator/
 *     SpreadOptimizer/FutuQuoter 均按静态调用), configure 仍保持既有静态注入语义。
 *   - emitted/skipped 统计改为 thread_local 累加, 每累计 64 次批量 fetch_add 到全局原子,
 *     消除每拍 1~2 次跨线程共享缓存行 lock add RFO 互踢。
 *   - 读取 emitted()/skipped() 会先 flush 本线程未汇总的零头 (单线程单测读取严格精确);
 *     跨线程并发读取时, 最多差其它线程尚未达到 64 批次的零头 (<64/线程)。需要全局精确值时
 *     (如线程退出前) 可先调用该线程的 flushTls()。
 */
#pragma once

#include <atomic>
#include <cstdint>

namespace futu
{

class HotLogGate
{
public:
    static constexpr uint32_t TLS_FLUSH_BATCH = 64;

    /// 配置注入 (启动时调用一次; 亦可在运行期切换)
    static void configure(bool enabled, uint32_t sample_every)
    {
        _enabled.store(enabled, std::memory_order_relaxed);
        _sample_every.store(sample_every == 0 ? 1u : sample_every, std::memory_order_relaxed);
    }

    static bool enabled() { return _enabled.load(std::memory_order_relaxed); }
    static uint32_t sampleEvery() { return _sample_every.load(std::memory_order_relaxed); }

    /// 本次是否输出。采样按 thread_local 计数, 避免多线程争抢同一原子。
    /// emitted/skipped 先累加进 TLS 计数器, 满 64 条批量汇总到全局原子。
    static bool hit()
    {
        if (!_enabled.load(std::memory_order_relaxed))
        {
            addTlsSkip();
            return false;
        }

        const uint32_t n = _sample_every.load(std::memory_order_relaxed);
        if (n <= 1)
        {
            addTlsEmit();
            return true;
        }

        if (++_local_counter >= n)
        {
            _local_counter = 0;
            addTlsEmit();
            return true;
        }

        addTlsSkip();
        return false;
    }

    /// 将本线程尚未满批的 emitted/skipped 零头汇总到全局原子 (其它线程的零头不受影响)
    static void flushTls()
    {
        if (_tls_emitted != 0)
        {
            _emitted.fetch_add(_tls_emitted, std::memory_order_relaxed);
            _tls_emitted = 0;
        }
        if (_tls_skipped != 0)
        {
            _skipped.fetch_add(_tls_skipped, std::memory_order_relaxed);
            _tls_skipped = 0;
        }
        _tls_batch_count = 0;
    }

    /// 先 flush 本线程未汇总零头, 保证单线程读取精确; 跨线程读最多差其它线程未 flush 零头 (<64/线程)
    static uint64_t emitted()
    {
        flushTls();
        return _emitted.load(std::memory_order_relaxed);
    }

    static uint64_t skipped()
    {
        flushTls();
        return _skipped.load(std::memory_order_relaxed);
    }

private:
    static void addTlsEmit()
    {
        ++_tls_emitted;
        if (++_tls_batch_count >= TLS_FLUSH_BATCH)
        {
            _emitted.fetch_add(_tls_emitted, std::memory_order_relaxed);
            _skipped.fetch_add(_tls_skipped, std::memory_order_relaxed);
            _tls_emitted = 0;
            _tls_skipped = 0;
            _tls_batch_count = 0;
        }
    }

    static void addTlsSkip()
    {
        ++_tls_skipped;
        if (++_tls_batch_count >= TLS_FLUSH_BATCH)
        {
            _emitted.fetch_add(_tls_emitted, std::memory_order_relaxed);
            _skipped.fetch_add(_tls_skipped, std::memory_order_relaxed);
            _tls_emitted = 0;
            _tls_skipped = 0;
            _tls_batch_count = 0;
        }
    }

    static inline std::atomic<bool> _enabled{true};
    static inline std::atomic<uint32_t> _sample_every{10};
    static inline std::atomic<uint64_t> _emitted{0};
    static inline std::atomic<uint64_t> _skipped{0};
    static inline thread_local uint32_t _local_counter{0};
    static inline thread_local uint64_t _tls_emitted{0};
    static inline thread_local uint64_t _tls_skipped{0};
    static inline thread_local uint32_t _tls_batch_count{0};
};

} // namespace futu
