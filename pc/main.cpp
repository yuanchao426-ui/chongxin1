#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define PSAPI_VERSION 2
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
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
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

static const PROPERTYKEY kFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14
};
static const GUID kSubTypeFloat = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};

static std::atomic<int> gFrames{0}, gAudio{0}, gUnderrun{0}, gTrim{0};
static std::atomic<int> gBufferMs{0}, gSpeed{10000};

static void logf(const char* fmt, ...) {
    static std::mutex m;
    char text[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::lock_guard<std::mutex> g(m);
    std::printf("%02d:%02d:%02d %s\n", t.wHour, t.wMinute, t.wSecond, text);
    std::ofstream f("wicam.log", std::ios::app);
    char date[32];
    snprintf(date, sizeof(date), "%04d-%02d-%02d %02d:%02d:%02d ",
             t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    f << date << text << "\n";
}

struct AudioBuffer {
    static constexpr size_t kTarget = 19200;  // 400ms
    static constexpr size_t kMax = 57600;     // 1200ms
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

    // 缓冲偏多就稍微放快，偏少就稍微放慢，最多调 0.5%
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

static std::mutex lock;
static std::vector<uint8_t> shown(1080 * 1920 * 3);

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_TIMER) {
        if (!IsIconic(h)) InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    if (m == WM_PAINT) {
        static std::vector<uint8_t> copy;
        {
            std::lock_guard<std::mutex> g(lock);
            copy = shown;
        }
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT r;
        GetClientRect(h, &r);
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), 1080, -1920, 1, 24, BI_RGB};
        SetStretchBltMode(dc, COLORONCOLOR);
        StretchDIBits(dc, 0, 0, r.right, r.bottom, 0, 0, 1080, 1920,
                      copy.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
        EndPaint(h, &ps);
        return 0;
    }
    if (m == WM_DESTROY) {
        logf("预览窗口关闭，程序退出");
        ExitProcess(0);
    }
    return DefWindowProcW(h, m, w, l);
}

static BOOL WINAPI onConsole(DWORD) {
    logf("控制台关闭，程序退出");
    return FALSE;
}

static void audioWorker(AudioBuffer* ab) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool warned = false;
    for (;;) {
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
    size_t head = 0, count = 0, delayFrames = 0;
    int lastMs = -1;
    for (int n = 0;; ++n) {
        if (n % 30 == 0) {
            int ms = 100;
            std::ifstream f("delay.txt");
            if (f && !(f >> ms)) ms = 100;
            ms = std::clamp(ms, 0, 1000);
            delayFrames = (ms * 30 + 500) / 1000;
            if (ms != lastMs) logf("画面延迟：%d 毫秒", ms);
            lastMs = ms;
        }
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
        logf("状态：帧率 %.1f，音频包 %d，断音 %d，丢弃积压 %d，缓冲 %dms，速度 %.4f，CPU %.0f%%，内存 %zuMB",
             gFrames.exchange(0) / seconds, gAudio.exchange(0), gUnderrun.exchange(0),
             gTrim.exchange(0), gBufferMs.load(), gSpeed.load() / 10000.0, percent,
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
            if (got == 0) logf("手机端关闭了连接");
            else if (WSAGetLastError() == WSAETIMEDOUT) logf("超过 8 秒没收到数据");
            else logf("网络错误 %d", WSAGetLastError());
            return false;
        }
        c += got;
        n -= got;
    }
    return true;
}

static void session(SOCKET s, AudioBuffer* ab) {
    uint32_t v;
    if (!readAll(s, &v, 4)) return;
    int rotation = ntohl(v);
    logf("已连接手机，开始接收");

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
    while (readAll(s, hdr, sizeof(hdr))) {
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
                // 分块旋转，内存访问更高效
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
            }
        } else if (type == 2 && size > 0 && size <= 100000 && !(size & 1)) {
            pcm.resize(size);
            if (!readAll(s, pcm.data(), size)) break;
            ab->push(reinterpret_cast<const int16_t*>(pcm.data()), size / 2);
            ++gAudio;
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

int main() {
    SetConsoleOutputCP(CP_UTF8);

    // 配置和日志固定放在程序所在文件夹
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (wchar_t* slash = wcsrchr(path, L'\\')) {
        *slash = 0;
        SetCurrentDirectoryW(path);
    }

    // 关闭快速编辑，避免点击黑框后程序暂停
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    if (GetConsoleMode(in, &mode))
        SetConsoleMode(in, (mode & ~ENABLE_QUICK_EDIT_MODE) | ENABLE_EXTENDED_FLAGS);
    SetConsoleCtrlHandler(onConsole, TRUE);
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);

    std::string ip, code;
    std::ifstream("wicam.txt") >> ip >> code;
    if (code.size() != 4) {
        std::cout << "手机 IP: "; std::cin >> ip;
        std::cout << "配对码: "; std::cin >> code;
        if (code.size() != 4) return 1;
        std::ofstream("wicam.txt") << ip << " " << code;
    }

    for (size_t i = 0; i < shown.size(); i += 3) {
        shown[i] = 120; shown[i + 1] = 60; shown[i + 2] = 20;
    }

    scCamera cam = scCreateCamera(1080, 1920, 30.0f);
    if (!cam) {
        std::puts("虚拟摄像头创建失败，请确认没有重复运行 WiCam");
        system("pause");
        return 1;
    }
    logf("WiCam 启动");

    AudioBuffer audio;
    std::thread(audioWorker, &audio).detach();
    std::thread(cameraWorker, cam).detach();
    std::thread(statsWorker).detach();

    std::thread([] {
        WNDCLASSW wc{};
        wc.lpfnWndProc = proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"WiCam";
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        RegisterClassW(&wc);
        RECT r{0, 0, 405, 720};
        DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
        AdjustWindowRect(&r, style, FALSE);
        HWND h = CreateWindowW(L"WiCam", L"WiCam 预览", style, CW_USEDEFAULT, CW_USEDEFAULT,
            r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
        SetTimer(h, 1, 66, nullptr);   // 预览约 15 帧，不影响直播画面
        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
    }).detach();

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    bool failing = false;
    for (;;) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(8555);
        inet_pton(AF_INET, ip.c_str(), &a.sin_addr);
        if (connect(s, (sockaddr*)&a, sizeof(a)) == 0) {
            failing = false;
            DWORD timeout = 8000;
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char*)&timeout, sizeof(timeout));
            send(s, code.data(), 4, 0);
            session(s, &audio);
        } else if (!failing) {
            logf("连不上手机 %s，持续重试中", ip.c_str());
            failing = true;
        }
        closesocket(s);
        Sleep(2000);
    }
}
