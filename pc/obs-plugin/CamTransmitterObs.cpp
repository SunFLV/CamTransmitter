#include <obs-module.h>
#include <graphics/graphics.h>
#include <util/platform.h>
#include <windows.h>
#include <shellapi.h>
#include <winhttp.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <string>
#include <vector>

/*
 * CamTransmitter OBS source.
 *
 * PC 端把「已经抠像/旋转/缩放好的 BGRA 帧」写进 Local\CamTransmitter.Obs.v1；
 * 这个插件只做三件事：打开共享内存、拷贝最新一帧、上传 OBS 纹理。
 * 没有 FLV/RTMP、没有 FFmpeg 解码、没有窗口采集，OBS 用核显也能跑。
 *
 * 共享内存布局（和 pc/src/CamTransmitter.App/ObsSharedMemoryWriter.cs 一致）：
 *   header 64 bytes + 3 个 slot，每个 slot 32 字节前缀 + width*height*4 BGRA。
 *   slot 前缀带 seqlock，读方只在偶数且两次一致时采用。
 */

#pragma pack(push, 1)
struct CtObsHeader {
    uint32_t magic;       // 'CTOB'
    uint32_t version;     // 1
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;      // 0 = BGRA
    uint32_t fps;
    uint32_t reserved0;
    volatile LONG64 frame_index;
    volatile LONG64 latest_slot;
    volatile LONG64 writer_alive_ms;
    uint8_t reserved[16];
};

struct CtObsSlot {
    volatile LONG64 seqlock;
    LONG64 frame_index;
    LONG64 pts_us;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t reserved;
};
#pragma pack(pop)

static constexpr uint32_t kMagic = 0x424F5443; // 'CTOB' little-endian
static constexpr uint32_t kVersion = 1;
static constexpr int kSlotCount = 3;
static constexpr size_t kHeaderSize = 72;
static constexpr size_t kSlotPrefix = 40;
static const wchar_t *kMapName = L"Local\\CamTransmitter.Obs.v1";

struct CtObsSource {
    obs_source_t *source = nullptr;
    HANDLE mapping = nullptr;
    uint8_t *view = nullptr;
    size_t view_size = 0;

    std::vector<uint8_t> frame;
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t stride = 1920 * 4;
    LONG64 last_frame = -1;
    bool dirty = false;

    gs_texture_t *texture = nullptr;
    uint32_t tex_w = 0;
    uint32_t tex_h = 0;

    std::chrono::steady_clock::time_point last_heartbeat =
        std::chrono::steady_clock::now() - std::chrono::seconds(1);
};

static void ct_http_post(const char *url, const char *path, const char *json);

static const char *ct_name(void *)
{
    return "CamTransmitter (Shared Memory, Low Latency)";
}

static void ct_close_mapping(CtObsSource *ctx)
{
    if (ctx->view) {
        UnmapViewOfFile(ctx->view);
        ctx->view = nullptr;
    }
    if (ctx->mapping) {
        CloseHandle(ctx->mapping);
        ctx->mapping = nullptr;
    }
    ctx->view_size = 0;
}

static bool ct_open_mapping(CtObsSource *ctx)
{
    if (ctx->view)
        return true;

    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, kMapName);
    if (!mapping)
        return false;

    void *view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    if (!view) {
        CloseHandle(mapping);
        return false;
    }

    auto *header = static_cast<CtObsHeader *>(view);
    if (header->magic != kMagic || header->version != kVersion) {
        UnmapViewOfFile(view);
        CloseHandle(mapping);
        return false;
    }

    ctx->mapping = mapping;
    ctx->view = static_cast<uint8_t *>(view);
    // MapViewOfFile 不告诉我们实际大小；按最大 4K 3 槽估算即可，读之前仍会校验 width/height。
    ctx->view_size = kHeaderSize + kSlotCount * (kSlotPrefix + 3840ull * 2160ull * 4ull);
    return true;
}

static void *ct_create(obs_data_t *, obs_source_t *source)
{
    auto *ctx = new CtObsSource();
    ctx->source = source;
    ct_open_mapping(ctx);
    return ctx;
}

static void ct_destroy(void *data)
{
    auto *ctx = static_cast<CtObsSource *>(data);
    if (ctx->texture) {
        obs_enter_graphics();
        gs_texture_destroy(ctx->texture);
        obs_leave_graphics();
    }
    ct_close_mapping(ctx);
    delete ctx;
}

static uint32_t ct_width(void *data)
{
    return static_cast<CtObsSource *>(data)->width;
}

static uint32_t ct_height(void *data)
{
    return static_cast<CtObsSource *>(data)->height;
}

static bool ct_copy_latest(CtObsSource *ctx)
{
    if (!ctx->view && !ct_open_mapping(ctx))
        return false;

    auto *header = reinterpret_cast<CtObsHeader *>(ctx->view);
    if (header->magic != kMagic || header->version != kVersion)
        return false;

    const uint32_t w = header->width;
    const uint32_t h = header->height;
    const uint32_t stride = header->stride;
    if (w < 2 || h < 2 || stride < w * 4)
        return false;

    const LONG64 latest = header->latest_slot;
    if (latest < 0)
        return false;
    const int slot = static_cast<int>(latest % kSlotCount);
    const size_t slot_off = kHeaderSize + static_cast<size_t>(slot) * (kSlotPrefix + static_cast<size_t>(stride) * h);
    const auto *prefix = reinterpret_cast<const CtObsSlot *>(ctx->view + slot_off);

    if (prefix->seqlock & 1)
        return false;
    const LONG64 seq1 = prefix->seqlock;
    const LONG64 frame = prefix->frame_index;
    if (frame == ctx->last_frame)
        return false;
    if (prefix->width != w || prefix->height != h || prefix->stride != stride)
        return false;

    const size_t bytes = static_cast<size_t>(stride) * h;
    if (ctx->frame.size() != bytes)
        ctx->frame.resize(bytes);

    std::memcpy(ctx->frame.data(), ctx->view + slot_off + kSlotPrefix, bytes);
    const LONG64 seq2 = prefix->seqlock;
    if (seq1 != seq2 || (seq2 & 1))
        return false;

    ctx->width = w;
    ctx->height = h;
    ctx->stride = stride;
    ctx->last_frame = frame;
    ctx->dirty = true;
    return true;
}

static void ct_tick(void *data, float)
{
    auto *ctx = static_cast<CtObsSource *>(data);

    // 隐藏时不要做任何同步网络/帧拷贝 —— 一次挂起的心跳就能把 graphics thread
    // 卡住几百毫秒，表现为 OBS 只有 0.5fps。先 this 出去，连心跳都别发。
    if (!obs_source_showing(ctx->source))
        return;

    // 1s 一次心跳。宿主如果 10s 没收到就会自动退出；
    // 这也是「OBS 关了宿主不残留」的那半边。
    auto now = std::chrono::steady_clock::now();
    if (now - ctx->last_heartbeat >= std::chrono::seconds(1)) {
        ctx->last_heartbeat = now;
        obs_data_t *s = obs_source_get_settings(ctx->source);
        if (s) {
            ct_http_post(obs_data_get_string(s, "host"), "/heartbeat", "{}");
            obs_data_release(s);
        }
    }

    ct_copy_latest(ctx);
}

static void ct_render(void *data, gs_effect_t *)
{
    auto *ctx = static_cast<CtObsSource *>(data);
    if (!obs_source_showing(ctx->source))
        return;
    if (!ctx->dirty && !ctx->texture)
        return;
    if (!ctx->texture || ctx->tex_w != ctx->width || ctx->tex_h != ctx->height) {
        if (ctx->texture)
            gs_texture_destroy(ctx->texture);
        ctx->texture = gs_texture_create(ctx->width, ctx->height, GS_BGRA, 1, nullptr, GS_DYNAMIC);
        ctx->tex_w = ctx->width;
        ctx->tex_h = ctx->height;
        ctx->dirty = true;
    }
    if (!ctx->texture)
        return;

    if (ctx->dirty) {
        gs_texture_set_image(ctx->texture, ctx->frame.data(), ctx->stride, false);
        ctx->dirty = false;
    }
    obs_source_draw(ctx->texture, 0, 0, 0, 0, false);
}

static void ct_http_post(const char *url, const char *path, const char *json)
{
    if (!url || !*url) return;

    char host[256] = "127.0.0.1";
    int port = 27186;
    const char *p = url;
    if (strncmp(p, "http://", 7) == 0) p += 7;
    sscanf(p, "%255[^:/]:%d", host, &port);

    HINTERNET session = WinHttpOpen(L"CamTransmitterOBS/1.0",
                                    WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return;
    // 默认超时可能长达十几秒；心跳在 graphics thread 上同步发，
    // 一旦宿主不在，就会把 OBS 卡到 0.5fps。这里给一个非常短的预算。
    WinHttpSetTimeouts(session, 100, 100, 100, 100);
    HINTERNET connect = WinHttpConnect(session, std::wstring(host, host + strlen(host)).c_str(),
                                       (INTERNET_PORT)port, 0);
    if (!connect) { WinHttpCloseHandle(session); return; }

    HINTERNET request = WinHttpOpenRequest(connect, L"POST", std::wstring(path, path + strlen(path)).c_str(),
                                           nullptr, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    if (request) {
        const DWORD len = (DWORD)strlen(json);
        WinHttpSendRequest(request, L"Content-Type: application/json\r\n",
                           (DWORD)-1L, (LPVOID)json, len, len, 0);
        WinHttpReceiveResponse(request, nullptr);
        WinHttpCloseHandle(request);
    }
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
}

struct CtDevice {
    std::string serial;
    std::string state;
    std::string model;
};

static std::string ct_http_get(const char *url, const char *path)
{
    if (!url || !*url) return {};

    char host[256] = "127.0.0.1";
    int port = 27186;
    const char *p = url;
    if (strncmp(p, "http://", 7) == 0) p += 7;
    sscanf(p, "%255[^:/]:%d", host, &port);

    HINTERNET session = WinHttpOpen(L"CamTransmitterOBS/1.0",
                                    WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return {};
    HINTERNET connect = WinHttpConnect(session, std::wstring(host, host + strlen(host)).c_str(),
                                       (INTERNET_PORT)port, 0);
    if (!connect) { WinHttpCloseHandle(session); return {}; }

    HINTERNET request = WinHttpOpenRequest(connect, L"GET",
                                           std::wstring(path, path + strlen(path)).c_str(),
                                           nullptr, WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    std::string body;
    if (request && WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                      WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(request, nullptr)) {
        DWORD available = 0;
        while (WinHttpQueryDataAvailable(request, &available) && available > 0) {
            std::vector<char> buf(available);
            DWORD read = 0;
            if (!WinHttpReadData(request, buf.data(), available, &read) || read == 0) break;
            body.append(buf.data(), read);
        }
    }
    if (request) WinHttpCloseHandle(request);
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return body;
}

static std::vector<CtDevice> ct_fetch_devices(const char *url)
{
    // /devices.csv：
    //   serial|state|model
    //   selected|<serial>||        （第二行只用来带当前选择）
    //   <serial>|<state>|<model>
    auto body = ct_http_get(url, "/devices.csv");
    std::vector<CtDevice> devices;
    size_t start = 0;
    while (start < body.size()) {
        auto end = body.find('\n', start);
        auto line = body.substr(start, end == std::string::npos ? std::string::npos : end - start);
        start = end == std::string::npos ? body.size() : end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line == "serial|state|model" ||
            line.rfind("selected|", 0) == 0) continue;

        auto f1 = line.find('|');
        if (f1 == std::string::npos) continue;
        auto f2 = line.find('|', f1 + 1);
        if (f2 == std::string::npos) f2 = line.size();
        devices.push_back({ line.substr(0, f1), line.substr(f1 + 1, f2 - f1 - 1),
                            f2 + 1 <= line.size() ? line.substr(f2 + 1) : "" });
    }
    return devices;
}

static obs_properties_t *ct_properties(void *data)
{
    auto *ctx = static_cast<CtObsSource *>(data);
    obs_properties_t *p = obs_properties_create();
    obs_properties_add_text(p, "host", "控制口地址", OBS_TEXT_DEFAULT);
    obs_properties_add_text(p, "host_path", "无头宿主 exe（可选）", OBS_TEXT_DEFAULT);
    obs_properties_add_int(p, "width", "宽度", 320, 7680, 1);
    obs_properties_add_int(p, "height", "高度", 180, 4320, 1);
    obs_properties_add_int(p, "fps", "帧率", 1, 120, 1);
    obs_properties_add_int(p, "bitrate", "码率（bps）", 500000, 100000000, 500000);
    obs_properties_add_bool(p, "phoneMatting", "手机端抠像");
    obs_properties_add_bool(p, "pcMatting", "PC 端抠像");
    obs_property_t *rot = obs_properties_add_list(p, "rotation", "旋转",
                                                  OBS_COMBO_TYPE_LIST,
                                                  OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(rot, "0°", 0);
    obs_property_list_add_int(rot, "90°", 90);
    obs_property_list_add_int(rot, "180°", 180);
    obs_property_list_add_int(rot, "270°", 270);
    obs_properties_add_bool(p, "mirror", "水平翻转");
    obs_properties_add_button(p, "apply", "应用设置", [](obs_properties_t *, obs_property_t *, void *data) {
        auto *ctx = static_cast<CtObsSource *>(data);
        obs_data_t *s = obs_source_get_settings(ctx->source);
        const char *host = obs_data_get_string(s, "host");
        char json[512];
        snprintf(json, sizeof(json),
                 "{\"width\":%d,\"height\":%d,\"fps\":%d,\"bitrate\":%d,"
                 "\"phoneMatting\":%s,\"pcMatting\":%s,\"rotation\":%d,\"mirror\":%s}",
                 (int)obs_data_get_int(s, "width"), (int)obs_data_get_int(s, "height"),
                 (int)obs_data_get_int(s, "fps"), (int)obs_data_get_int(s, "bitrate"),
                 obs_data_get_bool(s, "phoneMatting") ? "true" : "false",
                 obs_data_get_bool(s, "pcMatting") ? "true" : "false",
                 (int)obs_data_get_int(s, "rotation"),
                 obs_data_get_bool(s, "mirror") ? "true" : "false");
        ct_http_post(host, "/apply", json);
        obs_data_release(s);
        return true;
    });
    obs_properties_add_button(p, "launch", "启动无头宿主", [](obs_properties_t *, obs_property_t *, void *data) {
        auto *ctx = static_cast<CtObsSource *>(data);
        obs_data_t *s = obs_source_get_settings(ctx->source);
        const char *path = obs_data_get_string(s, "host_path");
        if (path && *path) {
            std::wstring wpath(path, path + strlen(path));
            ShellExecuteW(nullptr, L"open", wpath.c_str(), L"--headless", nullptr, SW_SHOWNORMAL);
        }
        obs_data_release(s);
        return true;
    });

    obs_properties_add_button(p, "restart", "重启宿主", [](obs_properties_t *, obs_property_t *, void *data) {
        auto *ctx = static_cast<CtObsSource *>(data);
        obs_data_t *s = obs_source_get_settings(ctx->source);
        const char *host = obs_data_get_string(s, "host");
        const char *path = obs_data_get_string(s, "host_path");
        ct_http_post(host, "/shutdown", "{}");
        Sleep(400);
        if (path && *path) {
            std::wstring wpath(path, path + strlen(path));
            ShellExecuteW(nullptr, L"open", wpath.c_str(), L"--headless", nullptr, SW_SHOWNORMAL);
        }
        obs_data_release(s);
        return true;
    });

    // 设备列表按当前控制口拉一次；OBS 属性面板关闭再打开就会刷新。
    obs_property_t *dev = obs_properties_add_list(p, "device", "设备",
                                                  OBS_COMBO_TYPE_LIST,
                                                  OBS_COMBO_FORMAT_STRING);
    obs_property_list_add_string(dev, "自动（唯一可用设备）", "");
    {
        obs_data_t *s = obs_source_get_settings(ctx->source);
        const char *host = s ? obs_data_get_string(s, "host") : "";
        for (auto &d : ct_fetch_devices(host)) {
            auto label = d.serial + " · " + d.state;
            if (!d.model.empty()) label += " · " + d.model;
            obs_property_list_add_string(dev, label.c_str(), d.serial.c_str());
        }
        if (s) obs_data_release(s);
    }

    obs_properties_add_button(p, "applyDevice", "选择设备", [](obs_properties_t *, obs_property_t *, void *data) {
        auto *ctx = static_cast<CtObsSource *>(data);
        obs_data_t *s = obs_source_get_settings(ctx->source);
        const char *host = obs_data_get_string(s, "host");
        const char *serial = obs_data_get_string(s, "device");
        char json[512];
        snprintf(json, sizeof(json), "{\"serial\":\"%s\"}", serial ? serial : "");
        ct_http_post(host, "/select-device", json);
        obs_data_release(s);
        return true;
    });
    return p;
}

static void ct_defaults(obs_data_t *s)
{
    obs_data_set_default_string(s, "host", "http://127.0.0.1:27186");
    obs_data_set_default_string(s, "host_path", "");
    obs_data_set_default_string(s, "device", "");
    obs_data_set_default_int(s, "width", 1920);
    obs_data_set_default_int(s, "height", 1080);
    obs_data_set_default_int(s, "fps", 30);
    obs_data_set_default_int(s, "bitrate", 6000000);
    obs_data_set_default_bool(s, "phoneMatting", true);
    obs_data_set_default_bool(s, "pcMatting", false);
    obs_data_set_default_int(s, "rotation", 0);
    obs_data_set_default_bool(s, "mirror", false);
}

OBS_DECLARE_MODULE()

static obs_source_info ct_info = {};

bool obs_module_load(void)
{
    ct_info.id = "camtransmitter_shm";
    ct_info.type = OBS_SOURCE_TYPE_INPUT;
    // 不要 OBS_SOURCE_CUSTOM_DRAW：那会让 OBS 不绑定默认 effect，
    // obs_source_draw 就会报 “no active effect!” 并画不出东西。
    ct_info.output_flags = OBS_SOURCE_VIDEO;
    ct_info.get_name = ct_name;
    ct_info.create = ct_create;
    ct_info.destroy = ct_destroy;
    ct_info.get_width = ct_width;
    ct_info.get_height = ct_height;
    ct_info.get_properties = ct_properties;
    ct_info.get_defaults = ct_defaults;
    ct_info.video_tick = ct_tick;
    ct_info.video_render = ct_render;
    obs_register_source(&ct_info);
    blog(LOG_INFO, "[CamTransmitter] shared-memory source loaded");
    return true;
}
