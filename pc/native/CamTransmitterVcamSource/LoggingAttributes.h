#pragma once

#include "AttributeLog.h"
#include "Common.h"

namespace vcam {

/// 包在真正的属性仓库外面的一层薄壳，**唯一的作用是把查不到的键记下来**。
///
/// 它不是一个通用工具，存在的理由是一个已经发生过的事故：
/// `IMFVirtualCamera::Start` 返回 `MF_E_ATTRIBUTENOTFOUND`（0xC00D36E6），
/// 却不说是要找哪个键。而验证「是不是缺某个属性」的代价很高 ——
/// 重新编译、**提权**安装到 %ProgramFiles%、再启动一次。
/// 与其一次猜一个键，不如让源自己把「谁伸手要了什么、没要到」写进日志。
///
/// ★ 有个容易忽略、漏了就完全静默的点：**必须让 Frame Server 真的拿到这一层**。
///   也就是说 `QueryInterface(IMFAttributes)` 和
///   `IMFMediaSourceEx::GetSourceAttributes` 都得交还这个包装对象，
///   而不是内层那个原始仓库。只包一层、交出去的却还是原件，日志里一行都不会有 ——
///   而且表现得像「什么都没发生」，特别容易误判成「Frame Server 根本没读属性」。
class LoggingAttributes : public IMFAttributes {
public:
    /// `inner` 必须非空。`owner` 只用于日志，回答「是谁被问了」——
    /// 取值就是 `"activate"` / `"source"`。见 LogAttributeFailure 的注释。
    static HRESULT Create(IMFAttributes* inner, const char* owner,
                          LoggingAttributes** ppAttributes);

    // ---- IUnknown ----
    STDMETHOD(QueryInterface)(REFIID riid, void** ppv) override;
    STDMETHOD_(ULONG, AddRef)() override;
    STDMETHOD_(ULONG, Release)() override;

    // ---- IMFAttributes ----
    // 这张表在 AttributesForward.h 里，和 VcamActivate 共用一份 ——
    // 两处各抄一遍的话，将来漏改一处就是个很隐蔽的 bug。
#define VCM_ATTR_FWD(sig, keyExpr, call)                 \
    STDMETHODIMP sig override {                          \
        const HRESULT hr_ = m_attrs->call;               \
        if (FAILED(hr_)) AttrOnFailure(keyExpr, hr_);    \
        return hr_;                                      \
    }
#define VCM_ATTR_FWD_UNKNOWN(sig, keyExpr, riidExpr, call)                  \
    STDMETHODIMP sig override {                                            \
        const HRESULT hr_ = m_attrs->call;                                 \
        if (FAILED(hr_)) AttrOnUnknownFailure(keyExpr, riidExpr, hr_);     \
        return hr_;                                                        \
    }
#include "AttributesForward.h"
#undef VCM_ATTR_FWD
#undef VCM_ATTR_FWD_UNKNOWN

private:
    LoggingAttributes() = default;
    ~LoggingAttributes() = default;

    /// 失败出口，供 AttributesForward.h 里的宏调用。**这里才是唯一真正打日志的地方。**
    void AttrOnFailure(const GUID* key, HRESULT hr) const {
        LogAttributeFailure(m_owner, key, hr);
    }

    /// `GetUnknown` 单独的失败出口：多一个 `riid`，见 LogAttributeUnknownFailure。
    void AttrOnUnknownFailure(const GUID* key, REFIID riid, HRESULT hr) const {
        LogAttributeUnknownFailure(m_owner, key, riid, hr);
    }

    long m_refCount = 1;
    ComPtr<IMFAttributes> m_attrs;
    const char* m_owner = "?";
};

}  // namespace vcam
