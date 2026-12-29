/*!
 * \file FutuConfig.cpp
 * \brief 配置工具方法实现
 */
#include "config/FutuConfig.h"
#include "config/FutuConfigAudit.h" // F-core P1-4(2026-09-19): 配置读取审计 (单一插桩点)
#include <cstring>
#include <cmath>
#include <cstdlib>
#include <cerrno>

namespace futu
{

namespace
{
// V8-R5: "键存在但值无效" 判定 — 旧实现 node->asDouble() 对 VT_Null/空串/
// 类型错(Object/Array) 一律返回 0.0 而非默认值 (protectTicks: 空值 → 价格保护
// 静默关闭)。以下情况一律回落默认值: 节点为 Null、Object/Array 容器、空字符串。
inline bool isInvalidScalar(const wtp::WTSVariant* node)
{
    if (!node)
        return true;
    switch (node->type())
    {
    case wtp::WTSVariant::VT_Null:
    case wtp::WTSVariant::VT_Object:
    case wtp::WTSVariant::VT_Array:
        return true;
    case wtp::WTSVariant::VT_String:
        return node->asCString()[0] == '\0';
    default:
        return false;
    }
}
} // namespace

double FutuConfig::readDouble(wtp::WTSVariant* cfg, const char* key, double defVal)
{
    if (!cfg)
        return defVal;
    ConfigAudit::instance().noteRead(cfg, key); // F-core P1-4: 审计
    wtp::WTSVariant* node = cfg->get(key);
    if (isInvalidScalar(node))
        return defVal;
    // V10-P2-18: 标量路径双守卫 ——
    //  (a) 字符串标量: 全串 strtod 校验 + finite。YAML ".nan"/".inf" 字面量被
    //      WTSVariant 存为字符串, atof 解析失败静默返回 0.0 (protectTicks 误配 0
    //      即静默关价格保护), 必须 fail 回默认值; glibc strtod 可解析的 "nan"/"inf"
    //      也要被 finite 拦下。
    //  (b) 数值标量: 旧校验 `x<=0 || x>max` 双向比较对 NaN 恒 false 全放行,
    //      isfinite 补上数值路径的防线。
    if (node->type() == wtp::WTSVariant::VT_String)
    {
        const char* s = node->asCString();
        char* end = nullptr;
        double v = std::strtod(s, &end);
        bool ok = (end != s && *end == '\0' && std::isfinite(v));
        return ok ? v : defVal;
    }
    double v = node->asDouble();
    return std::isfinite(v) ? v : defVal;
}

uint32_t FutuConfig::readUInt32(wtp::WTSVariant* cfg, const char* key, uint32_t defVal)
{
    if (!cfg)
        return defVal;
    ConfigAudit::instance().noteRead(cfg, key); // F-core P1-4: 审计
    wtp::WTSVariant* node = cfg->get(key);
    if (isInvalidScalar(node))
        return defVal;

    // C3-01: 旧 node->asUInt32() 内部是 atof 强转 —— "abc"→0, "-1"→0 或超界回绕, 均不回落 defVal。
    switch (node->type())
    {
    case wtp::WTSVariant::VT_String:
    case wtp::WTSVariant::VT_Int32:
    case wtp::WTSVariant::VT_Uint32:
    case wtp::WTSVariant::VT_Int64:
    case wtp::WTSVariant::VT_Uint64:
    {
        const char* s = node->asCString();
        const char* p = s;
        while (*p == ' ' || *p == '\t')
            ++p;
        if (*p == '-' || *p == '\0')
            return defVal;
        errno = 0;
        char* end = nullptr;
        unsigned long long v = std::strtoull(p, &end, 10);
        if (end == p || *end != '\0' || errno == ERANGE || v > static_cast<unsigned long long>(UINT32_MAX))
            return defVal;
        return static_cast<uint32_t>(v);
    }
    case wtp::WTSVariant::VT_Real:
    {
        const double d = node->asDouble();
        if (!std::isfinite(d) || d < 0.0 || d > static_cast<double>(UINT32_MAX) || std::floor(d) != d)
            return defVal;
        return static_cast<uint32_t>(d);
    }
    case wtp::WTSVariant::VT_Boolean:
        return node->asBoolean() ? 1u : 0u;
    default:
        return defVal;
    }
}

bool FutuConfig::readBool(wtp::WTSVariant* cfg, const char* key, bool defVal)
{
    if (!cfg)
        return defVal;
    ConfigAudit::instance().noteRead(cfg, key); // F-core P1-4: 审计
    wtp::WTSVariant* node = cfg->get(key);
    if (isInvalidScalar(node))
        return defVal;
    // C3-05: 支持 true/yes/on/1 与 false/no/off/0 (字符串与数值), 无法识别字符串回落 defVal
    // (旧实现对任意非 true 字符串一律返回 false, 会把拼错的 "ture" 静默读成 false)。
    switch (node->type())
    {
    case wtp::WTSVariant::VT_Int32:
    case wtp::WTSVariant::VT_Uint32:
    case wtp::WTSVariant::VT_Int64:
    case wtp::WTSVariant::VT_Uint64:
    case wtp::WTSVariant::VT_Real: {
        const double v = node->asDouble();
        return std::isfinite(v) ? (v != 0.0) : defVal;
    }
    case wtp::WTSVariant::VT_String:
    case wtp::WTSVariant::VT_Boolean: {
        const char* s = node->asCString();
        if (wt_stricmp(s, "true") == 0 || wt_stricmp(s, "yes") == 0 || wt_stricmp(s, "on") == 0 ||
            strcmp(s, "1") == 0)
            return true;
        if (wt_stricmp(s, "false") == 0 || wt_stricmp(s, "no") == 0 || wt_stricmp(s, "off") == 0 ||
            strcmp(s, "0") == 0)
            return false;
        return defVal;
    }
    default:
        return defVal;
    }
}

std::string FutuConfig::readString(wtp::WTSVariant* cfg, const char* key, const char* defVal)
{
    if (!cfg)
        return defVal;
    ConfigAudit::instance().noteRead(cfg, key); // F-core P1-4: 审计
    wtp::WTSVariant* node = cfg->get(key);
    // VT_Null/容器 → 默认值; 空字符串保留原语义 (调用方可能合法地配空串)
    if (!node || node->type() == wtp::WTSVariant::VT_Null || node->type() == wtp::WTSVariant::VT_Object ||
        node->type() == wtp::WTSVariant::VT_Array)
        return defVal;
    return node->asString();
}

} // namespace futu
