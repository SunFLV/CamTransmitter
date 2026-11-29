#pragma once

#include "Common.h"

namespace vcam {

/// `HANDLE` 的 RAII 包装。
///
/// 存在的理由写在契约第 6 节里：这份 DLL 会被 Frame Server 反复加载卸载，
/// 「句柄泄漏是这个设计的头号敌人」。手写 `CloseHandle` 的话，每一条错误返回路径
/// 都是一个漏点，而漏掉的症状（第 300 次加载之后打不开事件）离原因太远，查不动。
///
/// 之所以不用 WIL 的 `unique_handle`：这个 SDK 里没有 WIL。
/// 之所以不用 `std::unique_ptr` + 自定义 deleter：那需要 `<memory>`，
/// 而且 `HANDLE` 的无效值是 `NULL` 和 `INVALID_HANDLE_VALUE` 两个，`unique_ptr` 只认一个。
class UniqueHandle {
public:
    UniqueHandle() noexcept = default;

    explicit UniqueHandle(HANDLE h) noexcept {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) m_h = h;
    }

    ~UniqueHandle() { reset(); }

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    UniqueHandle(UniqueHandle&& other) noexcept : m_h(other.m_h) { other.m_h = nullptr; }

    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            reset();
            m_h = other.m_h;
            other.m_h = nullptr;
        }
        return *this;
    }

    void reset(HANDLE h = nullptr) noexcept {
        if (m_h != nullptr) CloseHandle(m_h);
        m_h = (h != nullptr && h != INVALID_HANDLE_VALUE) ? h : nullptr;
    }

    HANDLE get() const noexcept { return m_h; }
    bool valid() const noexcept { return m_h != nullptr; }
    explicit operator bool() const noexcept { return valid(); }

    /// 交出去。调用方从此负责关闭。
    HANDLE release() noexcept {
        HANDLE h = m_h;
        m_h = nullptr;
        return h;
    }

private:
    HANDLE m_h = nullptr;
};

}  // namespace vcam
