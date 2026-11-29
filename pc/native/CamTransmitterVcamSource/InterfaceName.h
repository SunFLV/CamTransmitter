#pragma once

#include "Common.h"
#include "KsControl.h"

namespace vcam {

/// 已知接口的名字，**只服务于日志**。
///
/// 计划里的风险 2 是「到底必须实现哪些接口」—— 这个问题没有任何文档能给出
/// 确定答案（答案取决于是哪个进程、哪条路径来创建这个源），唯一可靠的信息渠道
/// 就是「把每一个进来的 IID 打出来」。所以这张表的价值不在名字好看，
/// 而在于让日志里那一行**一眼能读懂**，而不是一个去搜索引擎里碰运气的 GUID。
///
/// 实测已经靠它拿到了两个答案：
///   - Frame Server 会 QI `IMFMediaEventGenerator` / `IMFAttributes`（第一版就实现了）
///   - Frame Server **要的是 `IMFActivate`** —— 那是第一版失败的唯一原因，
///     日志里它当时显示成一个裸 GUID。现在它在表里了。
///
/// 认不出来返回 nullptr，调用方退化成打 GUID 字符串。
/// 往表里加东西的唯一标准是「日志里真的见过它」，不要凭想象加 ——
/// 一张靠猜维护的表会让人以为「表里没有 = 不会有」，而那正好是错的。
inline const char* InterfaceName(REFIID riid) {
    if (riid == __uuidof(IUnknown)) return "IUnknown";
    if (riid == __uuidof(IMFAttributes)) return "IMFAttributes";
    if (riid == __uuidof(IMFActivate)) return "IMFActivate";
    if (riid == __uuidof(IMFMediaSource)) return "IMFMediaSource";
    if (riid == __uuidof(IMFMediaSourceEx)) return "IMFMediaSourceEx";
    if (riid == __uuidof(IMFMediaEventGenerator)) return "IMFMediaEventGenerator";
    if (riid == __uuidof(IMFGetService)) return "IMFGetService";
    if (riid == __uuidof(IMFRateControl)) return "IMFRateControl";
    if (riid == __uuidof(IMFRateSupport)) return "IMFRateSupport";
    if (riid == __uuidof(IMFRealTimeClient)) return "IMFRealTimeClient";
    if (riid == __uuidof(IMFQualityAdvise)) return "IMFQualityAdvise";
    if (riid == __uuidof(IMFLocalMFTRegistration)) return "IMFLocalMFTRegistration";
    if (riid == __uuidof(IMFPresentationDescriptor)) return "IMFPresentationDescriptor";
    if (riid == __uuidof(IMFStreamDescriptor)) return "IMFStreamDescriptor";
    // ★ 这两个不是「想到就加」，是日志里真的出现了：
    //   `{5BC8A76B-...}` 和 `{C95EA55B-...}` 都是 Frame Server 直接 QI 过来的。
    //   它们长得像、又都跟「集合」有关，但不通用 —— 名字打出来的价值就在这里：
    //   一个是通用容器（`IMFCollection`），另一个是摄像头 profile 列表
    //   （`IMFSensorProfileCollection`），而 `MF_DEVICEMFT_SENSORPROFILE_COLLECTION`
    //   那个键要的是**后者**。混了的症状是一个裸的 E_NOINTERFACE。
    if (riid == __uuidof(IMFCollection)) return "IMFCollection";
    if (riid == __uuidof(IMFSensorProfileCollection)) return "IMFSensorProfileCollection";
    // ★ 这两个也是「日志里真的出现过」才加进来的，而且是**必需接口**那一类：
    //   * `IMFMediaStream2` 由 MENewStream 交给框架，框架会 QI 它；
    //   * `IKsControl` 被 QI 了 18 次。
    //   第一轮里两个都被我们回绝了，而当时**都没有名字**、日志里是两个裸 GUID ——
    //   这正是这张表存在的理由：裸 GUID 当时被读成了「探一下，非致命」。
    //   （`IKsControlCompat` 是本文件自己的声明，见 KsControl.h。
    //     所以现在列它**不再**需要 ks.h/ksguid.lib。）
    if (riid == __uuidof(IMFMediaStream2)) return "IMFMediaStream2";
    if (riid == __uuidof(IKsControlCompat)) return "IKsControl";
    return nullptr;
}

}  // namespace vcam
