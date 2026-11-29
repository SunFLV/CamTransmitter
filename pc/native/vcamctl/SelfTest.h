#pragma once

#include "Common.h"

#include <string>

namespace vcamctl {

/// 把 DLL 当成一个媒体源**直接驱动一遍**：`LoadLibrary` → `DllGetClassObject` →
/// `CreateInstance(IID_IMFMediaSource)` → 按 Frame Server 的节奏 Start / RequestSample。
///
/// 为什么要有这个东西：
///
///   1. **它不碰注册表、不碰 Frame Server，所以不要提权。** DLL 直接从不远处
///      `bin\x64\Release\` 拿，改一次测一次的成本是「重新编译」而不是「一次 UAC」。
///      装进 `%ProgramFiles%` 的那份只有到真要在 App 里验的时候才需要更新。
///   2. 它跑的是**和 Frame Server 一样的剧本**，包括最容易漏的那一步：Frame Server
///      是**一个源实例服务所有会话**，第二个消费端上来时它会在**没有 Stop 的情况下
///      再 Start 一次**。这个剧本在真实 App 里出现的频率比「Stop 完再 Start」高得多，
///      而它只在有消费端的时候才被触发 —— 光看日志是等不到的。
///   3. 它回答的是计划里风险 1 那个问题的反面：不是「Frame Server 拉不拉」，
///      而是「**被拉的时候这个源给不给得出帧**」。这两件事分开之后，
///      「源的契约实现错了」和「Frame Server 加载不了」就不会再混成一个症状。
///
/// `dllPath` 为空时用 vcamctl 旁边那个（两个工程的 OutDir 是同一个）。
HRESULT RunSelfTest(const std::wstring& dllPath);

}  // namespace vcamctl
