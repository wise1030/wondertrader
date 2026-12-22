/*!
 * \file CtpRfqRules.h
 * \brief CTP RFQ 纯规则辅助（header-only、无 SDK/链接依赖，供 TraderCTP 与 TestUnits 共享）
 *
 * 规则依据（仓库内官方《CTP客户端开发指南 V3.5-中文.pdf》）：
 *  - p.27 §4.1.6：上期所/中金所询价流经交易接口传输（做市商登录免订阅）；
 *    大商所/郑商所询价流经行情接口传输，做市商必须先调用 SubscribeForQuoteRsp。
 *  - p.45 §4.2.10：大商所和郑商所报价应将 OnRtnForQuoteRsp 的 ForQuoteSysID 填入报价域；
 *    中金所做市商不需要填入 ForQuoteSysID（按询价后规定时间窗内是否对该合约报价认定）。
 */
#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <unordered_set>
#include <vector>

namespace ctp_rfq {

inline std::string trimCopy(const std::string& s)
{
    std::size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

inline std::string toUpperCopy(const std::string& s)
{
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(),
        [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return out;
}

// 支持逗号/分号/空白分隔的列表解析，去空白、去空项
inline std::vector<std::string> splitList(const std::string& csv)
{
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&]() {
        const std::string t = trimCopy(cur);
        if (!t.empty()) out.push_back(t);
        cur.clear();
    };
    for (char c : csv) {
        if (c == ',' || c == ';' || std::isspace(static_cast<unsigned char>(c)))
            flush();
        else
            cur.push_back(c);
    }
    flush();
    return out;
}

inline std::vector<std::string> parseUpperList(const std::string& csv)
{
    std::vector<std::string> raw = splitList(csv);
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    for (auto& item : raw) {
        std::string up = toUpperCopy(item);
        if (seen.insert(up).second) out.push_back(std::move(up));
    }
    return out;
}

inline std::unordered_set<std::string> toUpperSet(const std::vector<std::string>& items)
{
    std::unordered_set<std::string> out;
    for (const auto& s : items) {
        const std::string up = toUpperCopy(trimCopy(s));
        if (!up.empty()) out.insert(up);
    }
    return out;
}

// 剥离 "EXCH." 前缀，返回原生合约代码（如 DCE.m2605-C-3000 -> m2605-C-3000）
inline std::string stripExchangePrefix(const std::string& code)
{
    const std::string t = trimCopy(code);
    const std::size_t dot = t.find('.');
    return dot == std::string::npos ? t : t.substr(dot + 1);
}

inline std::vector<std::string> normalizeExplicitInstruments(const std::vector<std::string>& rawList)
{
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    for (const auto& raw : rawList) {
        for (const auto& part : splitList(raw)) {
            std::string native = stripExchangePrefix(part);
            if (!native.empty() && seen.insert(native).second)
                out.push_back(std::move(native));
        }
    }
    return out;
}

// 交易所是否豁免填写 ForQuoteSysID（默认集合含 CFFEX，可由 rfq_omit_forquotesysid_exchanges 覆盖）
inline bool omitsForQuoteSysId(const std::string& exchg,
    const std::unordered_set<std::string>& omitExchgUpper)
{
    return omitExchgUpper.count(toUpperCopy(trimCopy(exchg))) > 0;
}

// 计算实际写入 CThostFtdcInputQuoteField::ForQuoteSysID（char[21]）的字符串：
// - rfqId 为空、超长（>=21）或在豁免交易所集合（默认 CFFEX）→ 返回空串（wire 不填）
inline std::string wireForQuoteSysId(const std::string& exchg, const std::string& rfqId,
    const std::unordered_set<std::string>& omitExchgUpper, std::size_t maxFieldSize = 21)
{
    if (rfqId.empty() || rfqId.size() >= maxFieldSize)
        return "";
    if (omitsForQuoteSysId(exchg, omitExchgUpper))
        return "";
    return rfqId;
}

// MD 询价订阅品种/类型过滤：productsUpper 可含 "M" 或 "DCE.M"（大小写不敏感）
inline bool passesSubscriptionFilter(const std::string& exchg, const std::string& product,
    bool isOption, bool optionsOnly, const std::unordered_set<std::string>& productsUpper)
{
    if (optionsOnly && !isOption) return false;
    if (!productsUpper.empty()) {
        const std::string prodUp = toUpperCopy(trimCopy(product));
        const std::string exUp = toUpperCopy(trimCopy(exchg));
        if (productsUpper.count(prodUp) == 0 && productsUpper.count(exUp + "." + prodUp) == 0)
            return false;
    }
    return true;
}

} // namespace ctp_rfq
