// OrderIdUtils.h
// 2026-12-23 审计整改共享工具 (CORE-08): 本地委托号有效性判定。
//
// 背景: TraderAdapter::doEntrust 在 SDK 本地同步拒发 (orderInsert<0) 时返回
// UINT_MAX (4294967295) 且 0 回调; 正常有效 localid 为 >0 且 != UINT32_MAX。
// 策略层所有下单返回值判断必须走 isValidLocalId, 不得只判 != 0。
#pragma once

#include <cstdint>
#include <vector>

namespace futu
{

/// 有效本地委托号: 排除 0 (无单号) 与 UINT32_MAX (同步拒发哨兵)
inline bool isValidLocalId(uint32_t id) noexcept
{
    return id != 0u && id != UINT32_MAX;
}

/// 统计一组 localid 中有效且互不重复的数量 (用于按有效子单手数记账)
inline std::size_t countValidDistinctLocalIds(const std::vector<uint32_t>& ids) noexcept
{
    std::size_t n = 0;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        if (!isValidLocalId(ids[i]))
            continue;
        bool dup = false;
        for (std::size_t j = 0; j < i; ++j) {
            if (ids[j] == ids[i]) {
                dup = true;
                break;
            }
        }
        if (!dup)
            ++n;
    }
    return n;
}

} // namespace futu
