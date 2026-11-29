#include "VcamConfig.h"

#include <cstdio>

namespace vcam {

namespace {

constexpr wchar_t kSubDir[] = L"CamTransmitter";
constexpr wchar_t kFileName[] = L"vcamrc";

/// 落盘用的缓冲区。**必须留足** —— 内容里有大段中文注释（每个汉字 3 字节 UTF-8），
/// 用 `_snprintf_s` 截断的话最坏情况是把结尾的 `width=` / `height=` / `fps=` 三行
/// 整个丢掉，而文件照样写成了、大小还是对的 —— 症状是「配置写进去了但不生效」。
/// 下面那行 `n <= 0` 是兜底，但真正的防线是这个尺寸。
constexpr size_t kFileTextBytes = 4096;

/// 配置文件最大就这么大。超过就说明这不是我们写的那份，别读进内存。
constexpr DWORD kMaxConfigBytes = 64 * 1024;

std::wstring ProgramDataDir() {
    wchar_t pd[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"ProgramData", pd, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        // session 0 里理论上一定有这个变量；真没有就认了（和 Log.cpp 同一个回落）。
        return std::wstring(L"C:\\ProgramData");
    }
    return std::wstring(pd);
}

bool IsSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

std::string Trim(const std::string& s) {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && IsSpace(s[b])) ++b;
    while (e > b && IsSpace(s[e - 1])) --e;
    return s.substr(b, e - b);
}

/// 解析一个十进制无符号整数。**只认纯数字** —— 不接受 `0x`、正负号、尾随垃圾。
/// 这样 `width=abc`、`width=1920px`、`width=-1` 一律被判定为「这个值不可用」，
/// 而不会悄悄解析出一个半截的数。
bool ParseUint32(const std::string& s, UINT32* out) {
    if (s.empty() || s.size() > 9) return false;  // 9 位十进制最大 999999999，不会溢出
    UINT32 v = 0;
    for (const char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<UINT32>(c - '0');
    }
    *out = v;
    return true;
}

/// 把结果规整到合法范围。返回是否动过任何一个值。
///
/// 取舍：**能 clamp 的就 clamp，而不是整份配置作废**。
/// 写了 `fps=60` 的人想要的是「尽量高」，给他 30 比给他缺省值更贴近意图；
/// 而写错一个字符（`width=abc`）没法猜，那就那个键回落缺省 —— 见下面 `ParseUint32` 的用法。
bool NormalizeGeometry(VcamGeometry* g) {
    // 先 clamp 后抹平偶数。**四个边界必须都是偶数**，否则抹平可能把值推回下限之下
    // （比如下限 17 → clamp 到 17 → 抹平成 16 → 又低于下限）。与其在下面对着
    // 这个不可能发生的组合写一段兜底代码，不如在这里把前提钉死。
    static_assert((kMinDimension & 1u) == 0, "下限要偶数，见上面那段");
    static_assert((kMaxWidth & 1u) == 0, "上限要偶数，见上面那段");
    static_assert((kMaxHeight & 1u) == 0, "上限要偶数，见上面那段");

    bool changed = false;
    const UINT32 rawW = g->width;
    const UINT32 rawH = g->height;
    const UINT32 rawF = g->fps;

    if (g->width < kMinDimension) g->width = kMinDimension;
    if (g->height < kMinDimension) g->height = kMinDimension;
    if (g->width > kMaxWidth) g->width = kMaxWidth;
    if (g->height > kMaxHeight) g->height = kMaxHeight;

    // NV12 的色度是 2x2 下采样，宽高必须是偶数。抹平而不是报错 ——
    // 写 1281 的人要的是「大约 1280」。
    g->width &= ~1u;
    g->height &= ~1u;

    // fps == 0 是「没写」，不是「要 0 帧」。kMaxFps 的理由见 Common.h。
    if (g->fps == 0) g->fps = kDefaultFps;
    else if (g->fps > kMaxFps) g->fps = kMaxFps;

    if (g->width != rawW || g->height != rawH || g->fps != rawF) changed = true;
    return changed;
}

/// 整个文件读进内存。失败返回 false。**超过 kMaxConfigBytes 直接拒收**。
bool ReadWholeFile(const std::wstring& path, std::string* out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER size = {};
    if (!GetFileSizeEx(h, &size) || size.QuadPart < 0 ||
        size.QuadPart > static_cast<LONGLONG>(kMaxConfigBytes)) {
        CloseHandle(h);
        return false;
    }

    out->resize(static_cast<size_t>(size.QuadPart));
    DWORD read = 0;
    const BOOL ok = out->empty() ||
                    (ReadFile(h, &(*out)[0], static_cast<DWORD>(out->size()), &read, nullptr) &&
                     read == out->size());
    CloseHandle(h);
    return ok != FALSE;
}

}  // namespace

std::wstring VcamConfigPath() {
    // CreateDirectoryW 只在 WriteVcamConfig 里做 —— 这个函数只算路径，
    // 被读路径调用时不该有副作用。
    return ProgramDataDir() + L"\\" + kSubDir + L"\\" + kFileName;
}

VcamGeometry ReadVcamConfig() {
    VcamGeometry g;  // 成员初值就是缺省值

    std::string text;
    if (!ReadWholeFile(VcamConfigPath(), &text)) {
        // 文件不存在是**常态**（从来没配过），不报错、不打日志、也不置 fromFile。
        return g;
    }
    g.fromFile = true;

    // 手改过的文件可能带 UTF-8 BOM。不去掉的话第一行会变成 `\xEF\xBB\xBFwidth=1920`，
    // 键名对不上而被当成废行 —— 表现是「第一项配置莫名其妙不生效」。
    size_t pos = 0;
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) {
        pos = 3;
    }

    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        const std::string line = Trim(text.substr(pos, eol - pos));
        pos = eol + 1;

        if (line.empty() || line[0] == '#' || line[0] == ';') continue;

        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;  // 没有 '=' 的行直接忽略，不吵

        std::string key = Trim(line.substr(0, eq));
        const std::string value = Trim(line.substr(eq + 1));

        // 键名按 ASCII 小写比。中文不会被误伤 —— 它在这里只会落到「不认识的键」。
        for (char& c : key) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }

        UINT32 parsed = 0;
        if (key == "width") {
            // 键认识、值不合法 → 这个键回落缺省（已经在 g 里），并标记 adjusted。
            // 不整份作废：另外两个键多半是好的。
            if (ParseUint32(value, &parsed)) g.width = parsed;
            else g.adjusted = true;
        } else if (key == "height") {
            if (ParseUint32(value, &parsed)) g.height = parsed;
            else g.adjusted = true;
        } else if (key == "fps") {
            if (ParseUint32(value, &parsed)) g.fps = parsed;
            else g.adjusted = true;
        }
        // 不认识的键忽略 —— 这样将来加键时，旧版 DLL 读到新文件不会炸。
    }

    if (NormalizeGeometry(&g)) g.adjusted = true;
    return g;
}

HRESULT WriteVcamConfig(UINT32 width, UINT32 height, UINT32 fps) {
    VcamGeometry g;
    g.width = width;
    g.height = height;
    g.fps = fps;
    NormalizeGeometry(&g);  // 落盘的永远是规整过的值，免得「写了 1921 读回来 1920」让人困惑

    const std::wstring dir = ProgramDataDir() + L"\\" + kSubDir;
    if (!CreateDirectoryW(dir.c_str(), nullptr)) {
        const DWORD err = GetLastError();
        if (err != ERROR_ALREADY_EXISTS) return HRESULT_FROM_WIN32(err);
    }

    char buf[kFileTextBytes] = {};
    const int n = _snprintf_s(
        buf, kFileTextBytes, _TRUNCATE,
        "# CamTransmitter 虚拟摄像头配置\n"
        "#\n"
        "# 改完要**重新打开相机**才生效 —— 媒体类型是源初始化的时候协商的。\n"
        "# 用 `vcamctl geometry <宽>x<高> [--fps N]` 改，别手改（手改也行，格式就是下面三行）。\n"
        "#\n"
        "# width / height  对外声明的分辨率。偶数，范围 %u~%u x %u~%u。\n"
        "# fps             对外声明的帧率。1~%u —— 已发布的相机 profile 只声明到 FRT<=%u，\n"
        "#                 报更大的值只会让消费端挑到一个拿不到帧的档。\n"
        "\n"
        "width=%u\n"
        "height=%u\n"
        "fps=%u\n",
        static_cast<unsigned>(kMinDimension), static_cast<unsigned>(kMaxWidth),
        static_cast<unsigned>(kMinDimension), static_cast<unsigned>(kMaxHeight),
        static_cast<unsigned>(kMaxFps), static_cast<unsigned>(kMaxFps),
        static_cast<unsigned>(g.width), static_cast<unsigned>(g.height),
        static_cast<unsigned>(g.fps));
    if (n <= 0) return E_FAIL;
    const size_t len = static_cast<size_t>(n);

    const std::wstring path = dir + L"\\" + kFileName;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());

    DWORD written = 0;
    const BOOL ok = WriteFile(h, buf, static_cast<DWORD>(len), &written, nullptr);
    const DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    CloseHandle(h);
    if (!ok || written != len) return HRESULT_FROM_WIN32(ok ? ERROR_WRITE_FAULT : err);
    return S_OK;
}

}  // namespace vcam
