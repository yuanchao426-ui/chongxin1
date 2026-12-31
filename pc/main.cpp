#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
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
#include <cstdint>
#include <cstdio>
#include <cstring>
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

struct AudioBuffer {
    std::mutex mtx;
    std::vector<int16_t> buf;
    bool priming = true;

    void reset() {
        std::lock_guard<std::mutex> g(mtx);
        buf.clear();
        priming = true;
    }

    void push(const int16_t* data, size_t count) {
        std::lock_guard<std::mutex> g(mtx);
        buf.insert(buf.end(), data, data + count);
        if (buf.size() > 7680) { // 超过 160ms 时丢掉旧包，保持低延迟
            buf.erase(buf.begin(), buf.end() - 2880);
        }
    }

    void pop(std::vector<int16_t>& out, size_t count) {
        std::lock_guard<std::mutex> g(mtx);
        size_t oldSize = out.size();
        out.resize(oldSize + count, 0);
        if (priming) {
            if (buf.size() < 2880) return; // 先攒够 60ms 起步防止断续
            priming = false;
        }
        if (buf.size() >= count) {
            memcpy(out.data() + oldSize, buf.data(), count * sizeof(int16_t));
            buf.erase(buf.begin(), buf.begin() + count);
        } else {
            if (!buf.empty()) memcpy(out.data() + oldSize, buf.data(), buf.size() * sizeof(int16_t));
            buf.clear();
            priming = true;
        }
    }
};

static std::mutex lock;
static std::vector<uint8_t> shown(1080 * 1920 * 3);
static std::atomic<HWND> window{nullptr};

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_PAINT) {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT r; GetClientRect(h, &r);
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), 1080, -1920, 1, 24, BI_RGB};
        SetStretchBltMode(dc, HALFTONE);
        std::lock_guard<std::mutex> g(lock);
        StretchDIBits(dc, 0, 0, r.right, r.bottom, 0, 0, 1080, 1920,
                      shown.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
        EndPaint(h, &ps);
        return 0;
    }
    if (m == WM_DESTROY) ExitProcess(0);
    return DefWindowProcW(h, m, w, l);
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
        std::string foundName;
        if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) {
            UINT n = 0; col->GetCount(&n);
            for (UINT i = 0; i < n && !dev; ++i) {
                IMMDevice* d = nullptr;
                if (FAILED(col->Item(i, &d))) continue;
                IPropertyStore* props = nullptr;
                if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &props))) {
                    PROPVARIANT pv{};
                    if (SUCCEEDED(props->GetValue(kFriendlyName, &pv)) &&
                        pv.vt == VT_LPWSTR && pv.pwszVal) {
                                                if (!warned) {
                            char name8[256]{};
                            WideCharToMultiByte(CP_UTF8, 0, pv.pwszVal, -1, name8, sizeof(name8), nullptr, nullptr);
                            std::printf("发现播放设备：%s\n", name8);
                        }
                        if (wcsstr(pv.pwszVal, L"CABLE Input") ||
                            (wcsstr(pv.pwszVal, L"VB-Audio Virtual Cable") && !wcsstr(pv.pwszVal, L"16"))) {
                            char u8[256]{};
                            WideCharToMultiByte(CP_UTF8, 0, pv.pwszVal, -1, u8, sizeof(u8), nullptr, nullptr);
                            foundName = u8;
                            dev = d; d->AddRef();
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
            if (!warned) {
                std::puts("[提示] 未检测到 VB-CABLE (CABLE Input)，当前仅传视频。如需传声音请安装 VB-CABLE。");
                warned = true;
            }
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
                 memcmp(&reinterpret_cast<WAVEFORMATEXTENSIBLE*>(fmt)->SubFormat, &kSubTypeFloat, sizeof(GUID)) == 0);

            std::printf("音频已连接：%s (%dHz %dch)\n", foundName.c_str(), outRate, outCh);
            double step = 48000.0 / outRate;
            double pos = 0.0;
            std::vector<int16_t> src(1, 0);
            UINT32 target = std::min<UINT32>(bufFrames, outRate / 25); // 最多向驱动预填 40ms

            for (;;) {
                Sleep(10);
                UINT32 pad = 0;
                if (FAILED(ac->GetCurrentPadding(&pad))) break;
                if (pad >= target) continue;
                UINT32 need = target - pad;
                BYTE* pData = nullptr;
                if (FAILED(rc->GetBuffer(need, &pData))) break;

                double endPos = pos + (need - 1) * step;
                size_t reqSrc = static_cast<size_t>(std::floor(endPos)) + 2;
                if (src.size() < reqSrc) ab->pop(src, reqSrc - src.size());

                for (UINT32 i = 0; i < need; ++i) {
                    size_t idx = static_cast<size_t>(pos);
                    double frac = pos - idx;
                    double v = src[idx] * (1.0 - frac) + src[idx + 1] * frac;
                    float f = static_cast<float>(v / 32768.0);
                    int32_t s32 = std::clamp(static_cast<int32_t>(std::lround(v)), -32768, 32767);
                    int copyCh = std::min(outCh, 2);

                    if (isFloat && outBits == 32) {
                        float* dst = reinterpret_cast<float*>(pData) + i * outCh;
                        for (int c = 0; c < outCh; ++c) dst[c] = c < copyCh ? f : 0.0f;
                    } else if (!isFloat && outBits == 16) {
                        int16_t* dst = reinterpret_cast<int16_t*>(pData) + i * outCh;
                        for (int c = 0; c < outCh; ++c) dst[c] = c < copyCh ? static_cast<int16_t>(s32) : 0;
                    } else if (!isFloat && outBits == 32) {
                        int32_t* dst = reinterpret_cast<int32_t*>(pData) + i * outCh;
                        for (int c = 0; c < outCh; ++c) dst[c] = c < copyCh ? (s32 << 16) : 0;
                    }
                    pos += step;
                }
                size_t used = static_cast<size_t>(pos);
                if (used > 0 && used < src.size()) {
                    src.erase(src.begin(), src.begin() + used);
                    pos -= used;
                }
                if (FAILED(rc->ReleaseBuffer(need, 0))) break;
            }
            ac->Stop();
        }
        if (rc) rc->Release();
        if (fmt) CoTaskMemFree(fmt);
        if (ac) ac->Release();
        dev->Release();
        Sleep(1000);
    }
}

static bool readAll(SOCKET s, void* p, int n) {
    char* c = static_cast<char*>(p);
    while (n > 0) {
        int got = recv(s, c, n, 0);
        if (got <= 0) return false;
        c += got; n -= got;
    }
    return true;
}

static void session(SOCKET s, AudioBuffer* ab) {
    uint32_t v;
    if (!readAll(s, &v, 4)) return;
    int rotation = ntohl(v);

    AVCodecContext* ctx = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_H264));
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx->thread_type = FF_THREAD_SLICE;
    if (avcodec_open2(ctx, nullptr, nullptr) < 0) {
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

        if (type == 1) {
            if (size == 0 || size > 8000000 || av_new_packet(packet, size) < 0) break;
            if (!readAll(s, packet->data, size)) break;
            avcodec_send_packet(ctx, packet);
            av_packet_unref(packet);
            while (avcodec_receive_frame(ctx, frame) == 0) {
                if (!sws) {
                    sws = sws_getContext(frame->width, frame->height, (AVPixelFormat)frame->format,
                        1920, 1080, AV_PIX_FMT_BGR24, SWS_BICUBIC, nullptr, nullptr, nullptr);
                    sws_setColorspaceDetails(sws, sws_getCoefficients(SWS_CS_ITU709), 0,
                        sws_getCoefficients(SWS_CS_DEFAULT), 1, 0, 1 << 16, 1 << 16);
                }
                uint8_t* dst[1] = {flat.data()};
                int stride[1] = {1920 * 3};
                sws_scale(sws, frame->data, frame->linesize, 0, frame->height, dst, stride);
                for (int y = 0; y < 1920; ++y)
                    for (int x = 0; x < 1080; ++x) {
                        int sx = rotation == 270 ? 1919 - y : y;
                        int sy = rotation == 270 ? x : 1079 - x;
                        memcpy(&upright[(y * 1080 + x) * 3], &flat[(sy * 1920 + sx) * 3], 3);
                    }
                {
                    std::lock_guard<std::mutex> g(lock);
                    shown.swap(upright);
                }
                if (HWND w = window.load()) InvalidateRect(w, nullptr, FALSE);
            }
        } else if (type == 2) {
            if (size == 0 || size > 100000 || (size & 1)) break;
            pcm.resize(size);
            if (!readAll(s, pcm.data(), size)) break;
            ab->push(reinterpret_cast<const int16_t*>(pcm.data()), size / 2);
        } else {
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
    if (!cam) { std::puts("虚拟摄像头创建失败，请确认没有重复运行 WiCam"); system("pause"); return 1; }

    AudioBuffer audioBuf;
    std::thread(audioWorker, &audioBuf).detach();

    std::thread([cam] {
        std::vector<uint8_t> frame(1080 * 1920 * 3);
        for (;;) {
            {
                std::lock_guard<std::mutex> g(lock);
                memcpy(frame.data(), shown.data(), frame.size());
            }
            scSendFrame(cam, frame.data());
        }
    }).detach();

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
        window = CreateWindowW(L"WiCam", L"WiCam 预览", style, CW_USEDEFAULT, CW_USEDEFAULT,
            r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
    }).detach();

    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
    for (;;) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(8555);
        inet_pton(AF_INET, ip.c_str(), &a.sin_addr);
        std::puts("正在连接手机...");
        if (connect(s, (sockaddr*)&a, sizeof(a)) == 0) {
            DWORD timeout = 8000;
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char*)&timeout, sizeof(timeout));
            int nodelay = 1;
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (char*)&nodelay, sizeof(nodelay));
            send(s, code.data(), 4, 0);
            session(s, &audioBuf);
            std::puts("连接已断开");
        }
        closesocket(s);
        Sleep(2000);
    }
}
