#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define PSAPI_VERSION 2
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <psapi.h>
#include <objbase.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <softcam/softcam.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#pragma comment(lib, "shell32.lib")
static const PROPERTYKEY kFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14
};
static const GUID kSubTypeFloat = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};
static std::atomic<int> gFrames{0}, gAudio{0}, gUnderrun{0}, gTrim{0};
static std::atomic<int> gBufferMs{0}, gSpeed{10000};
static std::atomic<int> gUiFrames{0}, gUiAudio{0};
static std::atomic<int> gDelay{100}, gGen{0};
static std::atomic<bool> gWant{false}, gAudioOk{false};
static std::mutex lock;                 // 保护画面
static std::vector<uint8_t> shown(1080 * 1920 * 3);
static std::mutex netLock;              // 保护连接信息
static std::string gIp, gCode;
static std::wstring gStatus = L"未连接";
static SOCKET gSock = INVALID_SOCKET;
static void logf(const char* fmt, ...) {
    static std::mutex m;
    char text[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    SYSTEMTIME t;
    GetLocalTime(&t);
    char date[32];
    snprintf(date, sizeof(date), "%04d-%02d-%02d %02d:%02d:%02d ",
             t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    std::lock_guard<std::mutex> g(m);
    std::ofstream f("wicam.log", std::ios::app);
    f << date << text << "\n";
}
static void setStatus(int gen, const wchar_t* text) {
    std::lock_guard<std::mutex> g(netLock);
    if (gen == gGen) gStatus = text;
}
struct AudioBuffer {
    static constexpr size_t kTarget = 9600;   // 200ms
    static constexpr size_t kMax = 28800;     // 600ms
    std::mutex mtx;
    std::vector<int16_t> buf;
    bool priming = true;
    double average = kTarget;
    void reset() {
        std::lock_guard<std::mutex> g(mtx);
        buf.clear();
        priming = true;
    }
    void push(const int16_t* data, size_t count) {
        std::lock_guard<std::mutex> g(mtx);
        buf.insert(buf.end(), data, data + count);
        if (buf.size() > kMax) {
            buf.erase(buf.begin(), buf.end() - kTarget);
            average = kTarget;
            ++gTrim;
        }
    }
    double speed() {
        std::lock_guard<std::mutex> g(mtx);
        if (priming) {
            average = kTarget;
            return 1.0;
        }
        average += (static_cast<double>(buf.size()) - average) * 0.01;
        double r = 1.0 + std::clamp((average - kTarget) / kTarget * 0.005, -0.005, 0.005);
        gBufferMs = static_cast<int>(average / 48);
        gSpeed = static_cast<int>(r * 10000);
        return r;
    }
    void pop(std::vector<int16_t>& out, size_t count) {
        std::lock_guard<std::mutex> g(mtx);
        size_t old = out.size();
        out.resize(old + count, 0);
        if (priming) {
            if (buf.size() < kTarget) return;
            priming = false;
        }
        size_t n = std::min(count, buf.size());
        if (n) memcpy(out.data() + old, buf.data(), n * sizeof(int16_t));
        buf.erase(buf.begin(), buf.begin() + n);
        if (n < count) {
            priming = true;
            ++gUnderrun;
        }
    }
};
static void audioWorker(AudioBuffer* ab) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool warned = false;
    for (;;) {
        gAudioOk = false;
        IMMDeviceEnumerator* en = nullptr;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                    __uuidof(IMMDeviceEnumerator), (void**)&en))) {
            Sleep(2000);
            continue;
        }
        IMMDeviceCollection* col = nullptr;
        IMMDevice* dev = nullptr;
        if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) {
            UINT n = 0;
            col->GetCount(&n);
            for (UINT i = 0; i < n && !dev; ++i) {
                IMMDevice* d = nullptr;
                if (FAILED(col->Item(i, &d))) continue;
                IPropertyStore* props = nullptr;
                if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &props))) {
                    PROPVARIANT pv{};
                    if (SUCCEEDED(props->GetValue(kFriendlyName, &pv)) &&
                        pv.vt == VT_LPWSTR && pv.pwszVal) {
                        if (wcsstr(pv.pwszVal, L"CABLE Input") ||
                            (wcsstr(pv.pwszVal, L"VB-Audio Virtual Cable") && !wcsstr(pv.pwszVal, L"16"))) {
                            dev = d;
                            d->AddRef();
                        }
                    }
                    PropVariantClear(&pv);
                    props->Release();
                }
                d->Release();
            }
            col->Release();
        }
        en->Release();
        if (!dev) {
            if (!warned) logf("未检测到 VB-CABLE，当前只传画面");
            warned = true;
            Sleep(3000);
            continue;
        }
        warned = false;
        IAudioClient* ac = nullptr;
        WAVEFORMATEX* fmt = nullptr;
        IAudioRenderClient* rc = nullptr;
        UINT32 bufFrames = 0;
        if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&ac)) &&
            SUCCEEDED(ac->GetMixFormat(&fmt)) &&
            SUCCEEDED(ac->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, fmt, nullptr)) &&
            SUCCEEDED(ac->GetBufferSize(&bufFrames)) &&
            SUCCEEDED(ac->GetService(__uuidof(IAudioRenderClient), (void**)&rc)) &&
            SUCCEEDED(ac->Start())) {
            int outRate = fmt->nSamplesPerSec;
            int outCh = fmt->nChannels;
            int outBits = fmt->wBitsPerSample;
            bool isFloat = (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) ||
                (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                 memcmp(&reinterpret_cast<WAVEFORMATEXTENSIBLE*>(fmt)->SubFormat,
                        &kSubTypeFloat, sizeof(GUID)) == 0);
            logf("音频已连接 (%dHz %dch)", outRate, outCh);
            gAudioOk = true;
            double pos = 0.0;
            std::vector<int16_t> src(1, 0);
            UINT32 target = std::min<UINT32>(bufFrames, outRate / 25);
            for (;;) {
                Sleep(10);
                UINT32 pad = 0;
                if (FAILED(ac->GetCurrentPadding(&pad))) break;
                if (pad >= target) continue;
                UINT32 need = target - pad;
                BYTE* pData = nullptr;
                if (FAILED(rc->GetBuffer(need, &pData))) break;
                double step = 48000.0 / outRate * ab->speed();
                double endPos = pos + (need - 1) * step;
                size_t required = static_cast<size_t>(std::floor(endPos)) + 2;
                if (src.size() < required) ab->pop(src, required - src.size());
                for (UINT32 i = 0; i < need; ++i) {
                    size_t idx = static_cast<size_t>(pos);
                    double frac = pos - idx;
                    double v = src[idx] * (1.0 - frac) + src[idx + 1] * frac;
                    float f = static_cast<float>(v / 32768.0);
                    int32_t s = std::clamp(static_cast<int32_t>(std::lround(v)), -32768, 32767);
                    for (int c = 0; c < outCh; ++c) {
                        bool on = c < 2;
                        size_t at = static_cast<size_t>(i) * outCh + c;
                        if (isFloat && outBits == 32)
                            reinterpret_cast<float*>(pData)[at] = on ? f : 0.0f;
                        else if (outBits == 16)
                            reinterpret_cast<int16_t*>(pData)[at] = on ? static_cast<int16_t>(s) : 0;
                        else if (outBits == 32)
                            reinterpret_cast<int32_t*>(pData)[at] = on ? s * 65536 : 0;
                    }
                    pos += step;
                }
                size_t used = std::min(static_cast<size_t>(pos), src.size() - 1);
                src.erase(src.begin(), src.begin() + used);
                pos -= used;
                if (FAILED(rc->ReleaseBuffer(need, 0))) break;
            }
            ac->Stop();
            logf("音频设备中断，重新连接");
        }
        if (rc) rc->Release();
        if (fmt) CoTaskMemFree(fmt);
        if (ac) ac->Release();
        dev->Release();
        Sleep(1000);
    }
}
static void cameraWorker(scCamera cam) {
    constexpr size_t N = 31;
    std::vector<std::vector<uint8_t>> ring(N);
    size_t head = 0, count = 0;
    for (;;) {
        size_t delayFrames = (gDelay * 30 + 500) / 1000;
        {
            std::lock_guard<std::mutex> g(lock);
            ring[head] = shown;
        }
        count = std::min(count + 1, N);
        size_t d = std::min(delayFrames, count - 1);
        scSendFrame(cam, ring[(head + N - d) % N].data());
        head = (head + 1) % N;
    }
}
static void statsWorker() {
    auto cpuTime = [] {
        FILETIME c, e, k, u;
        GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
        ULARGE_INTEGER a{{k.dwLowDateTime, k.dwHighDateTime}};
        ULARGE_INTEGER b{{u.dwLowDateTime, u.dwHighDateTime}};
        return a.QuadPart + b.QuadPart;
    };
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    auto lastCpu = cpuTime();
    ULONGLONG lastTick = GetTickCount64();
    for (;;) {
        Sleep(60000);
        auto cpu = cpuTime();
        ULONGLONG tick = GetTickCount64();
        double seconds = (tick - lastTick) / 1000.0;
        double percent = (cpu - lastCpu) / 1e7 / seconds / si.dwNumberOfProcessors * 100;
        PROCESS_MEMORY_COUNTERS pm{};
        GetProcessMemoryInfo(GetCurrentProcess(), &pm, sizeof(pm));
        logf("状态：帧率 %.1f，音频包 %d，断音 %d，丢弃积压 %d，缓冲 %dms，速度 %.4f，画面延迟 %dms，CPU %.0f%%，内存 %zuMB",
             gFrames.exchange(0) / seconds, gAudio.exchange(0), gUnderrun.exchange(0),
             gTrim.exchange(0), gBufferMs.load(), gSpeed.load() / 10000.0, gDelay.load(), percent,
             pm.WorkingSetSize / 1048576);
        lastCpu = cpu;
        lastTick = tick;
    }
}
static bool readAll(SOCKET s, void* p, int n) {
    char* c = static_cast<char*>(p);
    while (n > 0) {
        int got = recv(s, c, n, 0);
        if (got <= 0) {
            if (got == 0) logf("连接已关闭");
            else if (WSAGetLastError() == WSAETIMEDOUT) logf("超过 8 秒没收到数据");
            else logf("网络错误 %d", WSAGetLastError());
            return false;
        }
        c += got;
        n -= got;
    }
    return true;
}
static void session(SOCKET s, AudioBuffer* ab, int gen) {
    uint32_t v;
    if (!readAll(s, &v, 4)) {
        setStatus(gen, L"手机拒绝连接，请检查配对码");
        Sleep(1000);
        return;
    }
    int rotation = ntohl(v);
    logf("已连接手机，开始接收");
    setStatus(gen, L"已连接，正在接收");
    AVCodecContext* ctx = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_H264));
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx->thread_type = FF_THREAD_SLICE;
    if (avcodec_open2(ctx, nullptr, nullptr) < 0) {
        logf("解码器打开失败");
        avcodec_free_context(&ctx);
        return;
    }
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    SwsContext* sws = nullptr;
    std::vector<uint8_t> flat(1920 * 1080 * 3), upright(flat.size()), pcm;
    uint8_t hdr[13];
    while (gen == gGen && readAll(s, hdr, sizeof(hdr))) {
        uint8_t type = hdr[0];
        uint32_t size = (uint32_t(hdr[9]) << 24) | (uint32_t(hdr[10]) << 16) |
                        (uint32_t(hdr[11]) << 8) | uint32_t(hdr[12]);
        if (type == 1 && size > 0 && size <= 8000000) {
            if (av_new_packet(packet, size) < 0) break;
            if (!readAll(s, packet->data, size)) break;
            avcodec_send_packet(ctx, packet);
            av_packet_unref(packet);
            while (avcodec_receive_frame(ctx, frame) == 0) {
                if (!sws) {
                    sws = sws_getContext(frame->width, frame->height, (AVPixelFormat)frame->format,
                        1920, 1080, AV_PIX_FMT_BGR24, SWS_BILINEAR, nullptr, nullptr, nullptr);
                    sws_setColorspaceDetails(sws, sws_getCoefficients(SWS_CS_ITU709), 0,
                        sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
                }
                uint8_t* dst[1] = {flat.data()};
                int stride[1] = {1920 * 3};
                sws_scale(sws, frame->data, frame->linesize, 0, frame->height, dst, stride);
                for (int by = 0; by < 1920; by += 64)
                    for (int bx = 0; bx < 1080; bx += 64)
                        for (int y = by; y < std::min(by + 64, 1920); ++y)
                            for (int x = bx; x < std::min(bx + 64, 1080); ++x) {
                                int sx = rotation == 270 ? 1919 - y : y;
                                int sy = rotation == 270 ? x : 1079 - x;
                                memcpy(&upright[(y * 1080 + x) * 3], &flat[(sy * 1920 + sx) * 3], 3);
                            }
                {
                    std::lock_guard<std::mutex> g(lock);
                    shown.swap(upright);
                }
                ++gFrames;
                ++gUiFrames;
            }
        } else if (type == 2 && size > 0 && size <= 100000 && !(size & 1)) {
            pcm.resize(size);
            if (!readAll(s, pcm.data(), size)) break;
            ab->push(reinterpret_cast<const int16_t*>(pcm.data()), size / 2);
            ++gAudio;
            ++gUiAudio;
        } else {
            logf("收到异常数据，重新连接");
            break;
        }
    }
    ab->reset();
    sws_freeContext(sws);
    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&ctx);
}
// 最多等 3 秒，期间点“断开”会立即放弃
static bool connectPhone(SOCKET s, const sockaddr_in& a, int gen) {
    u_long nonblock = 1;
    ioctlsocket(s, FIONBIO, &nonblock);
    connect(s, (const sockaddr*)&a, sizeof(a));
    for (int i = 0; i < 30 && gen == gGen; ++i) {
        fd_set ok, bad;
        FD_ZERO(&ok); FD_SET(s, &ok);
        FD_ZERO(&bad); FD_SET(s, &bad);
        timeval tv{0, 100000};
        if (select(0, nullptr, &ok, &bad, &tv) > 0) {
            if (!FD_ISSET(s, &ok)) return false;
            nonblock = 0;
            ioctlsocket(s, FIONBIO, &nonblock);
            return true;
        }
    }
    return false;
}
static void netWorker(AudioBuffer* ab) {
    int failedGen = -1;
    for (;;) {
        if (!gWant) { Sleep(100); continue; }
        std::string ip, code;
        int gen;
        {
            std::lock_guard<std::mutex> g(netLock);
            ip = gIp; code = gCode; gen = gGen;
        }
        SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(8555);
        inet_pton(AF_INET, ip.c_str(), &a.sin_addr);
        if (connectPhone(s, a, gen)) {
            bool current;
            {
                std::lock_guard<std::mutex> g(netLock);
                current = gen == gGen;
                if (current) gSock = s;
            }
            if (current) {
                failedGen = -1;
                DWORD timeout = 8000;
                setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char*)&timeout, sizeof(timeout));
                send(s, code.data(), 4, 0);
                session(s, ab, gen);
            }
        } else if (gen == gGen) {
            setStatus(gen, L"连不上手机，正在重试…");
            if (failedGen != gen) logf("连不上手机 %s", ip.c_str());
            failedGen = gen;
        }
        {
            std::lock_guard<std::mutex> g(netLock);
            gSock = INVALID_SOCKET;
        }
        closesocket(s);
        for (int i = 0; i < 20 && gen == gGen; ++i) Sleep(100);
    }
}
// ───────── 界面 ─────────
enum { ID_IP = 101, ID_CODE, ID_CONNECT, ID_DELAY, ID_MINUS, ID_PLUS };
enum { ID_OPEN = 201, ID_EXIT };
static const UINT WM_TRAY = WM_APP + 1;     // 托盘图标消息
static const UINT WM_SHOWME = WM_APP + 2;   // 重复打开时，让已开的窗口弹出来
static const wchar_t* kClass = L"WiCamMainWindow";
static const RECT kPreview{12, 12, 350, 612};
static HWND hIp, hCode, hButton, hStatus, hFps, hAudio, hDelay;
static HFONT font;
static NOTIFYICONDATAW tray{};
static UINT taskbarCreated = 0;
// 画一个蓝底白圈的镜头图标
static HICON makeIcon() {
    static uint32_t px[32 * 32];
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 32; ++x) {
            int dx = 2 * x - 31, dy = 2 * y - 31, d = dx * dx + dy * dy;
            uint32_t c = 0;
            if (d <= 31 * 31) c = 0xFF1E6FE0;
            if (d <= 19 * 19) c = 0xFFFFFFFF;
            if (d <= 11 * 11) c = 0xFF1E6FE0;
            px[y * 32 + x] = c;
        }
    static const uint8_t zero[32 * 4] = {};
    ICONINFO info{};
    info.fIcon = TRUE;
    info.hbmColor = CreateBitmap(32, 32, 1, 32, px);
    info.hbmMask = CreateBitmap(32, 32, 1, 1, zero);
    HICON icon = CreateIconIndirect(&info);
    DeleteObject(info.hbmColor);
    DeleteObject(info.hbmMask);
    return icon;
}
static bool addTray() {
    tray.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    return Shell_NotifyIconW(NIM_ADD, &tray) != FALSE;
}
static void setTip(const std::wstring& text) {
    if (text == tray.szTip) return;
    lstrcpynW(tray.szTip, text.c_str(), ARRAYSIZE(tray.szTip));
    tray.uFlags = NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &tray);
}
static void showMain(HWND h) {
    ShowWindow(h, IsIconic(h) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(h);
    InvalidateRect(h, nullptr, TRUE);
}
static void hideToTray(HWND h) {
    // 图标放不上去时只做最小化，避免窗口找不回来
    tray.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    if (!Shell_NotifyIconW(NIM_MODIFY, &tray) && !addTray()) {
        ShowWindow(h, SW_MINIMIZE);
        return;
    }
    ShowWindow(h, SW_HIDE);
    static bool told = false;
    if (!told) {
        told = true;
        tray.uFlags = NIF_INFO;
        lstrcpynW(tray.szInfoTitle, L"WiCam 还在运行", ARRAYSIZE(tray.szInfoTitle));
        lstrcpynW(tray.szInfo, L"画面和声音照常传输。要彻底关闭，请右键图标选“退出”。",
                  ARRAYSIZE(tray.szInfo));
        tray.dwInfoFlags = NIIF_INFO;
        Shell_NotifyIconW(NIM_MODIFY, &tray);
    }
}
static void askExit(HWND h) {
    static bool asking = false;
    if (asking) return;
    asking = true;
    int answer = MessageBoxW(h, L"退出后直播伴侣将没有画面和声音，确定退出吗？", L"退出 WiCam",
                             MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_SETFOREGROUND | MB_TOPMOST);
    asking = false;
    if (answer == IDYES) DestroyWindow(h);
}
static void trayMenu(HWND h) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, ID_OPEN, L"打开 WiCam");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_EXIT, L"退出");
    POINT p;
    GetCursorPos(&p);
    SetForegroundWindow(h);
    int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                             p.x, p.y, 0, h, nullptr);
    PostMessageW(h, WM_NULL, 0, 0);
    DestroyMenu(menu);
    if (cmd == ID_OPEN) showMain(h);
    else if (cmd == ID_EXIT) askExit(h);
}
static HWND add(HWND parent, const wchar_t* cls, const wchar_t* text, DWORD style,
                int x, int y, int w, int h, int id = 0) {
    DWORD ex = wcscmp(cls, L"EDIT") == 0 ? WS_EX_CLIENTEDGE : 0;
    HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h,
                             parent, (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
    return c;
}
static void setText(HWND h, const std::wstring& text) {
    wchar_t old[256]{};
    GetWindowTextW(h, old, 256);
    if (text != old) SetWindowTextW(h, text.c_str());
}
static std::string getText(HWND h) {
    wchar_t w[64]{};
    GetWindowTextW(h, w, 64);
    std::string out;
    for (const wchar_t* p = w; *p; ++p)
        if (*p < 128 && *p != L' ') out += static_cast<char>(*p);
    return out;
}
static void updateButton() {
    SetWindowTextW(hButton, gWant ? L"断开" : L"连接");
    EnableWindow(hIp, !gWant);
    EnableWindow(hCode, !gWant);
}
static bool startConnect(HWND owner) {
    std::string ip = getText(hIp), code = getText(hCode);
    in_addr addr{};
    if (inet_pton(AF_INET, ip.c_str(), &addr) != 1 || code.size() != 4) {
        MessageBoxW(owner, L"请填写正确的手机 IP 和 4 位配对码", L"WiCam", MB_ICONWARNING);
        return false;
    }
    std::ofstream("wicam.txt") << ip << " " << code;
    {
        std::lock_guard<std::mutex> g(netLock);
        gIp = ip; gCode = code; ++gGen;
        gStatus = L"正在连接…";
    }
    gWant = true;
    updateButton();
    return true;
}
static void stopConnect() {
    gWant = false;
    {
        std::lock_guard<std::mutex> g(netLock);
        ++gGen;
        gStatus = L"未连接";
        if (gSock != INVALID_SOCKET) shutdown(gSock, SD_BOTH);
    }
    logf("手动断开");
    updateButton();
}
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    // 资源管理器重启后，把托盘图标补回来
    if (taskbarCreated && m == taskbarCreated) {
        addTray();
        return 0;
    }
    switch (m) {
    case WM_COMMAND: {
        int id = LOWORD(w);
        if (id == ID_CONNECT || id == IDOK) {
            if (gWant) { if (id == ID_CONNECT) stopConnect(); }
            else startConnect(h);
        } else if (id == ID_MINUS || id == ID_PLUS) {
            int v = std::clamp(gDelay + (id == ID_PLUS ? 50 : -50), 0, 1000);
            SetWindowTextW(hDelay, std::to_wstring(v).c_str());
        } else if (id == ID_DELAY && HIWORD(w) == EN_CHANGE) {
            std::string t = getText(hDelay);
            if (!t.empty()) {
                gDelay = std::clamp(atoi(t.c_str()), 0, 1000);
                std::ofstream("delay.txt") << gDelay.load();
            }
        }
        return 0;
    }
    case WM_TIMER:
        if (w == 1 && IsWindowVisible(h) && !IsIconic(h)) InvalidateRect(h, &kPreview, FALSE);
        if (w == 2) {
            int fps = gUiFrames.exchange(0), audio = gUiAudio.exchange(0);
            std::wstring status;
            {
                std::lock_guard<std::mutex> g(netLock);
                status = gStatus;
            }
            setText(hStatus, L"状态：" + status);
            setText(hFps, L"帧率：" + std::to_wstring(fps) + L" fps");
            setText(hAudio, !gAudioOk ? L"音频：未找到 VB-CABLE"
                           : audio > 0 ? L"音频：正常传输中" : L"音频：VB-CABLE 就绪，无声音数据");
            setTip(L"WiCam - " + status);
        }
        return 0;
    case WM_PAINT: {
        static std::vector<uint8_t> copy;
        {
            std::lock_guard<std::mutex> g(lock);
            copy = shown;
        }
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), 1080, -1920, 1, 24, BI_RGB};
        SetStretchBltMode(dc, COLORONCOLOR);
        StretchDIBits(dc, kPreview.left, kPreview.top, kPreview.right - kPreview.left,
                      kPreview.bottom - kPreview.top, 0, 0, 1080, 1920,
                      copy.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_TRAY:
        if (l == WM_LBUTTONUP || l == WM_LBUTTONDBLCLK) showMain(h);
        else if (l == WM_RBUTTONUP) trayMenu(h);
        return 0;
    case WM_SHOWME:
        showMain(h);
        return 0;
    case WM_CLOSE:
        hideToTray(h);
        return 0;
    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &tray);
        logf("用户确认退出");
        ExitProcess(0);
    }
    return DefWindowProcW(h, m, w, l);
}
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    // 只允许开一个
    CreateMutexW(nullptr, FALSE, L"Local\\WiCam_SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindowW(kClass, nullptr);
        if (other) {
            DWORD pid = 0;
            GetWindowThreadProcessId(other, &pid);
            AllowSetForegroundWindow(pid);
            PostMessageW(other, WM_SHOWME, 0, 0);
        }
        return 0;
    }
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (wchar_t* slash = wcsrchr(path, L'\\')) {
        *slash = 0;
        SetCurrentDirectoryW(path);
    }
    for (size_t i = 0; i < shown.size(); i += 3) {
        shown[i] = 120; shown[i + 1] = 60; shown[i + 2] = 20;
    }
    scCamera cam = scCreateCamera(1080, 1920, 30.0f);
    if (!cam) {
        MessageBoxW(nullptr, L"虚拟摄像头创建失败，请确认没有重复运行 WiCam", L"WiCam", MB_ICONERROR);
        return 1;
    }
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    {
        std::ifstream f("delay.txt");
        int ms = 100;
        if (f && !(f >> ms)) ms = 100;
        gDelay = std::clamp(ms, 0, 1000);
    }
    std::string ip, code;
    std::ifstream("wicam.txt") >> ip >> code;
    font = CreateFontW(-16, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                       CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    HICON icon = makeIcon();
    WNDCLASSW wc{};
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.lpszClassName = kClass;
    wc.hIcon = icon;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    RegisterClassW(&wc);
    RECT r{0, 0, 640, 624};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    AdjustWindowRect(&r, style, FALSE);
    HWND h = CreateWindowW(kClass, L"WiCam", style, CW_USEDEFAULT, 0,
                           r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    const int x = 366;
    add(h, L"STATIC", L"手机 IP", 0, x, 12, 260, 22);
    hIp = add(h, L"EDIT", std::wstring(ip.begin(), ip.end()).c_str(), WS_TABSTOP, x, 36, 260, 28, ID_IP);
    add(h, L"STATIC", L"配对码", 0, x, 74, 260, 22);
    hCode = add(h, L"EDIT", std::wstring(code.begin(), code.end()).c_str(), WS_TABSTOP | ES_NUMBER,
                x, 98, 260, 28, ID_CODE);
    SendMessageW(hCode, EM_SETLIMITTEXT, 4, 0);
    hButton = add(h, L"BUTTON", L"连接", WS_TABSTOP, x, 140, 260, 36, ID_CONNECT);
    hStatus = add(h, L"STATIC", L"状态：未连接", 0, x, 200, 260, 44);
    hFps = add(h, L"STATIC", L"帧率：0 fps", 0, x, 250, 260, 22);
    hAudio = add(h, L"STATIC", L"音频：检测中", 0, x, 278, 260, 44);
    add(h, L"STATIC", L"画面延迟（毫秒，0～1000）", 0, x, 346, 260, 22);
    add(h, L"BUTTON", L"-50", WS_TABSTOP, x, 374, 70, 30, ID_MINUS);
    hDelay = add(h, L"EDIT", std::to_wstring(gDelay.load()).c_str(), WS_TABSTOP | ES_NUMBER | ES_CENTER,
                 x + 80, 374, 100, 30, ID_DELAY);
    SendMessageW(hDelay, EM_SETLIMITTEXT, 4, 0);
    add(h, L"BUTTON", L"+50", WS_TABSTOP, x + 190, 374, 70, 30, ID_PLUS);
    add(h, L"STATIC", L"声音比画面慢就加大，声音比画面快就减小。以直播伴侣录像为准。", 0, x, 416, 260, 48);
    tray.cbSize = sizeof(tray);
    tray.hWnd = h;
    tray.uID = 1;
    tray.uCallbackMessage = WM_TRAY;
    tray.hIcon = icon;
    lstrcpynW(tray.szTip, L"WiCam", ARRAYSIZE(tray.szTip));
    taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    addTray();
    static AudioBuffer audio;
    std::thread(audioWorker, &audio).detach();
    std::thread(cameraWorker, cam).detach();
    std::thread(statsWorker).detach();
    std::thread(netWorker, &audio).detach();
    logf("WiCam 启动");
    ShowWindow(h, show);
    SetTimer(h, 1, 66, nullptr);
    SetTimer(h, 2, 1000, nullptr);
    if (!ip.empty() && code.size() == 4) startConnect(h);   // 打开后自动连接
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(h, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
