#include "Log.h"

#include <cstdarg>

namespace vcam {

namespace {

CRITICAL_SECTION g_lock;
FILE* g_file = nullptr;

/// ★ 用 INIT_ONCE 而不是 `InterlockedCompareExchange` 那一套「谁抢到谁初始化」。
///
/// 原来那个版本有个真实的竞态：抢输的线程从初始化函数里**立刻返回**，然后
/// `Log()` 接着就去 `EnterCriticalSection(&g_lock)` —— 而此时赢家可能还没执行
/// 到 `InitializeCriticalSection`。那次读的是一块未初始化的内存。
///
/// 实践中它几乎不会触发的理由是「赢家在开文件之前就建好了锁，而输家会看到
/// g_file 还是 nullptr 而提前返回」—— 但这是靠时序侥幸，不是靠设计。
/// `InitOnceExecuteOnce` 直接给出保证：所有调用者都会阻塞到回调返回为止。
/// 这个 DLL 唯一的诊断渠道就是日志，它自己的初始化不该建立在侥幸上。
INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;

void OpenLocked() {
    wchar_t dir[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"ProgramData", dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        // session 0 里理论上一定有这个变量；真没有就认了。
        wcscpy_s(dir, L"C:\\ProgramData");
    }
    wcscat_s(dir, L"\\CamTransmitter");
    CreateDirectoryW(dir, nullptr);  // 已存在返回 ERROR_ALREADY_EXISTS，无所谓

    wchar_t path[MAX_PATH] = {};
    wcscpy_s(path, dir);
    wcscat_s(path, L"\\vcam.log");

    // ★ 判断「文件是不是空的」**必须查文件大小，不能用 ftell**。
    //
    //   原来的写法是打开之后 `ftell(g_file) == 0` 就认为该写 BOM。在 MSVC 的
    //   "ab" 模式下，第一次写之前位置指示器就是 0 —— 哪怕文件里已经有几百 KB。
    //   结果是**每一个新进程都会再追加一个 BOM**，日志里散落着看不见的 \ufeff，
    //   而且每次重跑都多一个。
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    const BOOL haveInfo = GetFileAttributesExW(path, GetFileExInfoStandard, &fad);
    const bool fileIsEmpty =
        !haveInfo || (fad.nFileSizeHigh == 0 && fad.nFileSizeLow == 0);

    // ★ "ab" —— 二进制追加。
    //
    // 这里原来是 `L"a, ccs=UTF-8"`，那是个陷阱：ccs=UTF-8 会让 UCRT 把窄输出
    // 先按当前 locale 转成宽字符再编码成 UTF-8，而默认 locale 是 "C"，
    // 碰见中文就转换失败，失败的处理方式是 _invalid_parameter -> fastfail，
    // 也就是**整个进程直接死**，退出码 0xC0000409，而且文件里只剩一个 BOM。
    // 二进制模式不做任何转换，源文件里的 UTF-8 字节原样写出去。
    //
    // ★ 用 `_wfsopen` 而**不是** `_wfopen_s`，是为了**分享**。
    //
    //   这不是防御性写法，是实测撞上的：`_wfopen_s` 打开的文件**不共享**
    //   （文档明说「fopen_s/_wfopen_s 打开的文件不可共享，要共享请用
    //   _fsopen/_wfsopen 配一个 sharing 常量」）。后果是
    //
    //       $ cp /c/ProgramData/CamTransmitter/vcam.log /tmp/x
    //       cp: Device or resource busy
    //
    //   ——而它恰好在**摄像头正跑着的时候**读不出来，也就是你最想看日志的那一刻。
    //   （排查时最先遇到的就是这个：`vcamctl start` 失败那几次能读，是因为
    //     那时 Frame Server 已经把我们卸载了、句柄已释放。）
    //
    //   `_SH_DENYNO` 让读和写都放行：多个 svchost 实例 + 一个读日志的人可以同时拿着。
    //   代价是极端情况下几行日志会交错，但一个读不出来的日志等于没有日志。
    g_file = _wfsopen(path, L"ab", _SH_DENYNO);
    if (g_file == nullptr) return;
    if (g_file == nullptr) return;

    // 二进制模式下没有谁替我们写 BOM 了，自己来 —— 没有它，记事本之类的东西
    // 会把这个 UTF-8 文件当成本地代码页读，中文全成乱码。
    if (fileIsEmpty) {
        static const unsigned char kBom[3] = {0xEF, 0xBB, 0xBF};
        fwrite(kBom, 1, 3, g_file);
    }
}

BOOL CALLBACK InitOnceCallback(PINIT_ONCE, PVOID, PVOID*) {
    // 顺序要紧：先建锁，再开文件。`Log()` 只可能在 InitOnceExecuteOnce 返回
    // 之后才走到 EnterCriticalSection，所以那时锁一定已经好了。
    InitializeCriticalSection(&g_lock);
    OpenLocked();
    return TRUE;
}

}  // namespace

void LogOpenOnce() {
    InitOnceExecuteOnce(&g_initOnce, InitOnceCallback, nullptr, nullptr);
}

std::string WideToUtf8(const wchar_t* s) {
    if (s == nullptr || *s == L'\0') return std::string();

    const int need = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    if (need <= 1) return std::string();

    // need 含结尾的 NUL，所以 -1 后再构造。
    std::string out(static_cast<size_t>(need - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, -1, &out[0], need, nullptr, nullptr);
    return out;
}

void Log(const char* fmt, ...) {
    LogOpenOnce();
    if (g_file == nullptr) return;

    EnterCriticalSection(&g_lock);

    SYSTEMTIME st;
    GetLocalTime(&st);
    // 进程 id 必须带上：Frame Server、相机监视器、消费应用可能同时写着同一个文件，
    // 没有 pid 的日志会变成一团没法归因的乱码。
    fprintf(g_file, "[%02d:%02d:%02d.%03d pid=%lu tid=%lu] ", st.wHour, st.wMinute, st.wSecond,
            st.wMilliseconds, (unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId());

    va_list args;
    va_start(args, fmt);
    vfprintf(g_file, fmt, args);
    va_end(args);

    fputc('\n', g_file);
    // 每行都 flush。崩溃和挂死正是最需要日志的时候，缓冲区里的日志等于没有 ——
    // 这一条不是理论：中文那次事故里，如果每行都 flush，我们能直接看到
    // 崩在哪一行，而不是对着一个 3 字节的文件猜。
    fflush(g_file);

    LeaveCriticalSection(&g_lock);
}

}  // namespace vcam
