// 用 Windows 自带的 Media Foundation 解码音视频（mfplat / mfreadwrite 运行时加载，没有时整个功能不可用）
// 调用线程要先 CoInitializeEx
#pragma once

#include <cstdint>

struct IMFSourceReader;
struct IMFSample;

namespace btd {
namespace media {

// 解出整段音频（最长 maxSec 秒）：交错的 float，ch 声道，rate 采样率；out 由调用方 delete[]
bool DecodeAudio(const wchar_t* path, float*& out, int& frames, int& ch, int& rate, int maxSec);

// 视频逐帧读取，输出 NV12（Y 平面 w×h，后面紧跟 UV 交错平面 w×h/2，行宽都是 w）
struct Video {
    int w = 0, h = 0;      // 显示尺寸（偶数）
    double durMs = 0.0;    // 文件里记的时长
    double fps = 0.0;
    bool fullRange = false;  // 0~255 的 YUV（否则 16~235）
    bool bt601 = false;      // 色彩矩阵 BT.601（否则 BT.709）

    bool Open(const wchar_t* path);
    // 1 = 读到一帧（ptsMs 从第一帧算起），0 = 读完了，-1 = 出错
    int Read(std::uint8_t* nv12, double& ptsMs);
    bool Rewind();
    void Close();

   private:
    IMFSourceReader* rd_ = nullptr;
    int allocW_ = 0, allocH_ = 0, stride_ = 0, cropX_ = 0, cropY_ = 0;
    long long firstTs_ = -1;
    bool UpdateType();
    bool Copy(IMFSample* s, std::uint8_t* nv12);
};

}  // namespace media
}  // namespace btd
