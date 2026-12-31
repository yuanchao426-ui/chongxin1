#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <softcam/softcam.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

static std::mutex lock;
static std::vector<uint8_t> shown(1080 * 1920 * 3);
static HWND window;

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

static bool readAll(SOCKET s, void* p, int n) {
    char* c = static_cast<char*>(p);
    while (n > 0) {
        int got = recv(s, c, n, 0);
        if (got <= 0) return false;
        c += got; n -= got;
    }
    return true;
}

static void session(SOCKET s, scCamera cam) {
    uint32_t v;
    if (!readAll(s, &v, 4)) return;
    int rotation = ntohl(v);

    AVCodecContext* ctx = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_H264));
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx->thread_type = FF_THREAD_SLICE;
    if (avcodec_open2(ctx, nullptr, nullptr) < 0) return;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    SwsContext* sws = nullptr;
    std::vector<uint8_t> flat(1920 * 1080 * 3), upright(flat.size());

    while (readAll(s, &v, 4)) {
        int size = ntohl(v);
        if (size <= 0 || size > 8000000 || av_new_packet(packet, size) < 0) break;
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
            scSendFrame(cam, upright.data());
            { std::lock_guard<std::mutex> g(lock); shown = upright; }
            InvalidateRect(window, nullptr, FALSE);
        }
    }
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
    scCamera cam = scCreateCamera(1080, 1920, 0.0f);
    if (!cam) { std::puts("虚拟摄像头创建失败，请关闭 vcam_test"); system("pause"); return 1; }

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
            send(s, code.data(), 4, 0);
            session(s, cam);
            std::puts("连接已断开");
        }
        closesocket(s);
        Sleep(2000);
    }
}
