#pragma once

#include "Common.h"

namespace vcam {

/// IID -> `{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}`，写进一个 40 字节的窄缓冲。
///
/// 计划里风险 2 是「到底哪些接口是必须实现的」，而唯一的答案来源就是
/// 把 Frame Server QI 过来的每个 IID 记下来。人肉读一串十六进制字节不现实，
/// 得能直接拿去搜。
///
/// **窄字符，不是宽字符**：GUID 的文本形式是纯 ASCII，宽窄都一样，
/// 而 `Log()` 只吃 UTF-8 窄字符串（见 Log.h 里那两条禁令 ——
/// 用 `%ls` 会撞上 CRT 的 locale 转换，中文一上去就 fastfail，纯 ASCII 也犯不着冒这个险）。
inline void GuidToString(REFGUID g, char out[40]) {
    sprintf_s(out, 40, "{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", g.Data1, g.Data2,
              g.Data3, g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5],
              g.Data4[6], g.Data4[7]);
}

}  // namespace vcam
