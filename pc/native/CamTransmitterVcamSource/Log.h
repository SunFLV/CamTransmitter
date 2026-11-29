#pragma once

#include "Common.h"

#include <string>

namespace vcam {

// ---------------------------------------------------------------------------
// 文件日志。
//
// **这不是可有可无的调试工具，是这个 DLL 唯一能看见自己的方式。**
//
// 这个 DLL 被加载进 session 0 的 svchost（Frame Server），那个进程我们既附加不上调试器，
// 也看不到 OutputDebugString。而计划里三条最危险的不确定项 —— Frame Server 到底拉不拉
// RequestSample、它 QI 了哪些接口、事件顺序对不对 —— 全靠这个文件回答。
//
// 路径：`%ProgramData%\CamTransmitter\vcam.log`
//   * 用 ProgramData 而不是 DLL 同目录：DLL 部署在 %ProgramFiles% 下，那个目录
//     LocalService 写不了。
//   * 也不用 %TEMP%：session 0 的 TEMP 和用户会话的 TEMP 是两个不同的目录，
//     写进去之后人找不到。
//
// 所有失败都是静默的 —— 日志写不进去绝不能影响摄像头。这条比日志本身重要。
//
// ---------------------------------------------------------------------------
// ★★ 格式串和所有 %s 参数**必须是 UTF-8 的窄字符串**（也就是源码里的字面量
//    直接传就行，源文件是 UTF-8 且带 /utf-8 编译）。★★
//
// 两条禁令，都是踩过的坑：
//
//   1) **不要用 %ls**。传宽字符串要先用 WideToUtf8() 转成 UTF-8 再 %s。
//   2) 不要指望进程的 CRT locale 帮你做任何转换。
//
// 为什么这么严：日志流是按**二进制**追加打开的（不是 ccs=UTF-8）。原来那个
// `_wfopen_s(..., L"a, ccs=UTF-8")` 加窄 fprintf 的组合会在第一次写中文时
// 直接让进程 fastfail（0xC0000409，STATUS_STACK_BUFFER_OVERRUN）——
// 因为 UCRT 要拿当前 locale（默认 "C"）在「locale 多字节」和「宽字符」之间往返转换，
// 而 "C" locale 编码不了任何非 ASCII，转换失败就走 _invalid_parameter，
// 默认策略是直接杀进程。
//
// 症状极具误导性：日志文件被建出来了，但大小正好 3 字节（只有 UTF-8 BOM），
// 一行都没有，注册流程则在中途「无声崩溃」。二进制模式把 CRT 的转换整个绕开，
// 源文件里的 UTF-8 字节原样落盘。
// ---------------------------------------------------------------------------

/// 打开一次（幂等）。第一次调用时创建目录和文件。失败就再也不写，不报错。
void LogOpenOnce();

/// 追加一行。自动带时间戳（毫秒）和进程 id —— 因为最多可能有四个进程同时往这个文件写。
/// 见上面那段：fmt 和所有 %s 都必须是 UTF-8，不要用 %ls。
void Log(const char* fmt, ...);

/// 宽字符串 -> UTF-8。走 Win32 的 CP_UTF8，**不碰 CRT locale**。
/// 只给日志用；GUID 那类纯 ASCII 的东西直接就是窄字符，不需要经过这里。
std::string WideToUtf8(const wchar_t* s);

}  // namespace vcam
