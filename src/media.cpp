// Media Foundation 解码：mfplat.dll / mfreadwrite.dll 运行时加载（Windows N 版没装媒体功能包时没有这两个 DLL，
// 静态导入会让整个插件加载失败）
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propidl.h>

#include <cstring>

#include "btd_core.h"
#include "media.h"

namespace btd {
namespace media {
namespace {

struct Api {
    bool tried = false, ok = false;
    HRESULT(WINAPI* startup)(ULONG, DWORD) = nullptr;
    HRESULT(WINAPI* createAttributes)(IMFAttributes**, UINT32) = nullptr;
    HRESULT(WINAPI* createMediaType)(IMFMediaType**) = nullptr;
    HRESULT(WINAPI* createReader)(LPCWSTR, IMFAttributes*, IMFSourceReader**) = nullptr;
};
Api g_api;
SRWLOCK g_apiLock = SRWLOCK_INIT;

template <class T>
void Rel(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

template <class F>
bool Proc(HMODULE m, const char* name, F& out) {
    out = m ? reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(m, name))) : nullptr;
    return out != nullptr;
}

bool Init() {
    AcquireSRWLockExclusive(&g_apiLock);
    if (!g_api.tried) {
        g_api.tried = true;
        HMODULE plat = LoadLibraryW(L"mfplat.dll"), rw = LoadLibraryW(L"mfreadwrite.dll");
        const bool procs = Proc(plat, "MFStartup", g_api.startup) && Proc(plat, "MFCreateAttributes", g_api.createAttributes) &&
                           Proc(plat, "MFCreateMediaType", g_api.createMediaType) &&
                           Proc(rw, "MFCreateSourceReaderFromURL", g_api.createReader);
        g_api.ok = procs && SUCCEEDED(g_api.startup(MF_VERSION, MFSTARTUP_LITE));
        if (!g_api.ok) Log("[btd] media: Media Foundation unavailable (Windows N without the Media Feature Pack?)");
    }
    const bool ok = g_api.ok;
    ReleaseSRWLockExclusive(&g_apiLock);
    return ok;
}

IMFSourceReader* OpenReader(const wchar_t* path) {
    if (!Init()) return nullptr;
    IMFAttributes* at = nullptr;
    if (SUCCEEDED(g_api.createAttributes(&at, 1))) at->SetUINT32(MF_SOURCE_READER_DISCONNECT_MEDIASOURCE_ON_SHUTDOWN, TRUE);
    IMFSourceReader* rd = nullptr;
    const HRESULT hr = g_api.createReader(path, at, &rd);
    Rel(at);
    if (FAILED(hr)) {
        Log("[btd] media: cannot open %ls (hr %08lx)", path, static_cast<unsigned long>(hr));
        return nullptr;
    }
    return rd;
}

bool SelectOnly(IMFSourceReader* rd, DWORD stream, const GUID& major, const GUID& sub) {
    rd->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    if (FAILED(rd->SetStreamSelection(stream, TRUE))) return false;
    IMFMediaType* mt = nullptr;
    if (FAILED(g_api.createMediaType(&mt))) return false;
    mt->SetGUID(MF_MT_MAJOR_TYPE, major);
    mt->SetGUID(MF_MT_SUBTYPE, sub);
    const HRESULT hr = rd->SetCurrentMediaType(stream, nullptr, mt);
    Rel(mt);
    return SUCCEEDED(hr);
}

}  // namespace

bool DecodeAudio(const wchar_t* path, float*& out, int& frames, int& ch, int& rate, int maxSec) {
    out = nullptr;
    frames = ch = rate = 0;
    IMFSourceReader* rd = OpenReader(path);
    if (!rd) return false;
    constexpr DWORD kStream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM);
    bool isFloat = SelectOnly(rd, kStream, MFMediaType_Audio, MFAudioFormat_Float);
    if (!isFloat && !SelectOnly(rd, kStream, MFMediaType_Audio, MFAudioFormat_PCM)) {
        Rel(rd);
        return false;  // 没有音轨，或解不了
    }
    IMFMediaType* cur = nullptr;
    UINT32 c = 0, r = 0, bits = 0;
    if (SUCCEEDED(rd->GetCurrentMediaType(kStream, &cur))) {
        cur->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &c);
        cur->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &r);
        cur->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bits);
        Rel(cur);
    }
    if (c < 1 || c > 8 || r < 8000 || r > 192000 || (isFloat ? bits != 32 : bits != 16)) {
        Rel(rd);
        return false;
    }
    const std::size_t cap = static_cast<std::size_t>(r) * c * maxSec;
    float* buf = new float[cap];
    std::size_t n = 0;
    bool ok = true;
    for (;;) {
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        IMFSample* s = nullptr;
        if (FAILED(rd->ReadSample(kStream, 0, &idx, &flags, &ts, &s))) {
            ok = false;
            break;
        }
        if (s) {
            IMFMediaBuffer* mb = nullptr;
            BYTE* p = nullptr;
            DWORD len = 0;
            if (SUCCEEDED(s->ConvertToContiguousBuffer(&mb)) && SUCCEEDED(mb->Lock(&p, nullptr, &len))) {
                const std::size_t count = isFloat ? len / 4 : len / 2;
                for (std::size_t i = 0; i < count && n < cap; ++i) {
                    float v;
                    if (isFloat) std::memcpy(&v, p + i * 4, 4);
                    else {
                        std::int16_t x;
                        std::memcpy(&x, p + i * 2, 2);
                        v = x / 32768.0f;
                    }
                    buf[n++] = (v == v) ? v : 0.0f;  // NaN 当静音
                }
                mb->Unlock();
            }
            Rel(mb);
            Rel(s);
        }
        if ((flags & MF_SOURCE_READERF_ENDOFSTREAM) || n >= cap) break;
    }
    Rel(rd);
    n -= n % c;
    if (!ok || n == 0) {
        delete[] buf;
        return false;
    }
    out = buf;
    frames = static_cast<int>(n / c);
    ch = static_cast<int>(c);
    rate = static_cast<int>(r);
    return true;
}

bool Video::Open(const wchar_t* path) {
    Close();
    rd_ = OpenReader(path);
    if (!rd_) return false;
    // 解码器原生输出 NV12，不用 MF 的颜色转换（CPU 上转 RGB 很慢），着色器里转
    if (!SelectOnly(rd_, static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), MFMediaType_Video, MFVideoFormat_NV12) ||
        !UpdateType()) {
        Log("[btd] media: %ls has no H.264/HEVC video the system can decode to NV12", path);
        Close();
        return false;
    }
    PROPVARIANT pv;
    PropVariantInit(&pv);
    if (SUCCEEDED(rd_->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE), MF_PD_DURATION, &pv)) &&
        pv.vt == VT_UI8)
        durMs = static_cast<double>(pv.uhVal.QuadPart) / 10000.0;
    PropVariantClear(&pv);
    return true;
}

bool Video::UpdateType() {
    IMFMediaType* t = nullptr;
    if (FAILED(rd_->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &t))) return false;
    UINT32 fw = 0, fh = 0, num = 0, den = 0;
    MFGetAttributeSize(t, MF_MT_FRAME_SIZE, &fw, &fh);
    MFVideoArea area{};
    int cx = 0, cy = 0, dw = static_cast<int>(fw), dh = static_cast<int>(fh);
    if (SUCCEEDED(t->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof area, nullptr)) &&
        area.Area.cx > 0 && area.Area.cy > 0 && area.OffsetX.value >= 0 && area.OffsetY.value >= 0 &&
        area.OffsetX.value + area.Area.cx <= static_cast<LONG>(fw) && area.OffsetY.value + area.Area.cy <= static_cast<LONG>(fh)) {
        cx = area.OffsetX.value & ~1;
        cy = area.OffsetY.value & ~1;
        dw = static_cast<int>(area.Area.cx);
        dh = static_cast<int>(area.Area.cy);
    }
    UINT32 stride = 0;
    stride_ = SUCCEEDED(t->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride)) ? static_cast<INT32>(stride) : static_cast<int>(fw);
    UINT32 range = 0, matrix = 0;
    fullRange = SUCCEEDED(t->GetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, &range)) && range == MFNominalRange_0_255;
    if (SUCCEEDED(t->GetUINT32(MF_MT_YUV_MATRIX, &matrix)) && matrix != MFVideoTransferMatrix_Unknown)
        bt601 = matrix == MFVideoTransferMatrix_BT601;
    else bt601 = dh < 720;
    if (SUCCEEDED(MFGetAttributeRatio(t, MF_MT_FRAME_RATE, &num, &den)) && num && den)
        fps = static_cast<double>(num) / den;
    Rel(t);
    if (fw < 16 || fh < 16 || fw > 8192 || fh > 8192 || dw < 16 || dh < 16) return false;
    allocW_ = static_cast<int>(fw);
    allocH_ = static_cast<int>(fh);
    cropX_ = cx;
    cropY_ = cy;
    const int nw = dw & ~1, nh = dh & ~1;
    if (w && (nw != w || nh != h)) return false;  // 中途换分辨率：不支持
    w = nw;
    h = nh;
    return true;
}

bool Video::Copy(IMFSample* s, std::uint8_t* nv12) {
    IMFMediaBuffer* mb = nullptr;
    if (FAILED(s->ConvertToContiguousBuffer(&mb))) return false;
    IMF2DBuffer2* b2 = nullptr;
    BYTE *scan0 = nullptr, *start = nullptr;
    LONG pitch = 0;
    DWORD len = 0;
    bool locked2d = false, locked = false;
    if (SUCCEEDED(mb->QueryInterface(__uuidof(IMF2DBuffer2), reinterpret_cast<void**>(&b2))) &&
        SUCCEEDED(b2->Lock2DSize(MF2DBuffer_LockFlags_Read, &scan0, &pitch, &start, &len))) {
        locked2d = true;
    } else if (SUCCEEDED(mb->Lock(&start, nullptr, &len))) {
        locked = true;
        scan0 = start;
        pitch = stride_ > 0 ? stride_ : allocW_;
    }
    bool ok = false;
    if (scan0 && pitch > 0 && pitch >= cropX_ + w) {
        // UV 平面在 pitch × 行数 之后；有的解码器只给显示行数，按缓冲长度认
        const std::size_t avail = static_cast<std::size_t>(start + len - scan0);
        std::size_t rows = static_cast<std::size_t>(allocH_);
        if (static_cast<std::size_t>(pitch) * rows * 3 / 2 > avail) rows = static_cast<std::size_t>(cropY_ + h);
        if (static_cast<std::size_t>(pitch) * rows * 3 / 2 <= avail && rows >= static_cast<std::size_t>(cropY_ + h)) {
            for (int r = 0; r < h; ++r)
                std::memcpy(nv12 + static_cast<std::size_t>(r) * w, scan0 + static_cast<std::size_t>(cropY_ + r) * pitch + cropX_, w);
            const BYTE* uv = scan0 + static_cast<std::size_t>(pitch) * rows;
            std::uint8_t* duv = nv12 + static_cast<std::size_t>(w) * h;
            for (int r = 0; r < h / 2; ++r)
                std::memcpy(duv + static_cast<std::size_t>(r) * w, uv + static_cast<std::size_t>(cropY_ / 2 + r) * pitch + cropX_, w);
            ok = true;
        }
    }
    if (locked2d) b2->Unlock2D();
    if (locked) mb->Unlock();
    Rel(b2);
    Rel(mb);
    return ok;
}

int Video::Read(std::uint8_t* nv12, double& ptsMs) {
    if (!rd_) return -1;
    for (int guard = 0; guard < 256; ++guard) {
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        IMFSample* s = nullptr;
        if (FAILED(rd_->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &idx, &flags, &ts, &s)))
            return -1;
        if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) && !UpdateType()) {
            Rel(s);
            return -1;
        }
        if (flags & (MF_SOURCE_READERF_ENDOFSTREAM | MF_SOURCE_READERF_ERROR)) {
            Rel(s);
            return (flags & MF_SOURCE_READERF_ERROR) ? -1 : 0;
        }
        if (!s) continue;  // 空隙
        const bool ok = Copy(s, nv12);
        Rel(s);
        if (!ok) return -1;
        if (firstTs_ < 0) firstTs_ = ts;
        ptsMs = static_cast<double>(ts - firstTs_) / 10000.0;
        if (ptsMs < 0.0) ptsMs = 0.0;
        return 1;
    }
    return -1;
}

bool Video::Rewind() {
    if (!rd_) return false;
    PROPVARIANT pv;
    PropVariantInit(&pv);
    pv.vt = VT_I8;
    pv.hVal.QuadPart = 0;
    const GUID timeFormat{};  // GUID_NULL：100 纳秒为单位
    return SUCCEEDED(rd_->SetCurrentPosition(timeFormat, pv));
}

void Video::Close() {
    Rel(rd_);
    w = h = 0;
    firstTs_ = -1;
}

}  // namespace media
}  // namespace btd
