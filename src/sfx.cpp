// 音效：全部用代码合成（不含任何外部音频），waveOut 小混音器播放。
//   败者食尘（没有素材时）：开关「咔哒」两声，接着低沉的轰鸣一路升调、变亮；倒带中是粗粝的持续音，共振在中频游移；
//             结束时咔哒 + 一声短促的爆炸
//   男人领域：上弦的棘轮声；表针每倒回一秒一声倒放的嘀嗒；结束时表冠按回的轻响 + 一记闷住的低音
// 玩家可以在 plugins\BitesTheDust\sounds\ 放同名 WAV 替换任一音效（见 LoadCustomSounds）
#include <windows.h>
#include <mmsystem.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

#include "btd_core.h"

namespace btd {
namespace {

constexpr int kRate = 44100;
constexpr float kTau = 6.2831853f;

struct Buf {
    float* d = nullptr;
    int n = 0;   // 帧数
    int ch = 1;  // 1 = 单声道，2 = 立体声交错
};
Buf g_btdStart, g_btdLoop, g_btdEnd, g_mdStart, g_mdTick, g_mdTock, g_mdEnd;
Buf g_matIntro, g_matRewind;  // 败者食尘的素材：开场视频自带的声音、倒带时的声音（clip.cpp 解码后交给这里）
int g_btdXfade = 0;  // 开始音效的尾巴和循环交叉淡化的长度（采样）；换成自定义 WAV 后为 0

// ---- 合成小工具 ----
std::uint32_t g_rng = 0x9E3779B9u;
float Noise() {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return static_cast<float>(g_rng) / 2147483648.0f - 1.0f;
}

Buf Alloc(float sec) {
    Buf b;
    b.n = static_cast<int>(sec * kRate);
    b.d = new float[b.n];
    std::memset(b.d, 0, sizeof(float) * b.n);
    return b;
}

// 二阶带通（RBJ）
struct Bp {
    float b0 = 0, b2 = 0, a1 = 0, a2 = 0, x1 = 0, x2 = 0, y1 = 0, y2 = 0;
    Bp(float f, float q) { Set(f, q); }
    void Set(float f, float q) {  // 只换系数，不清状态：中心频率可以逐样本移动
        const float w = kTau * f / kRate, al = std::sin(w) / (2.0f * q), a0 = 1.0f + al;
        b0 = al / a0;
        b2 = -al / a0;
        a1 = -2.0f * std::cos(w) / a0;
        a2 = (1.0f - al) / a0;
    }
    float operator()(float x) {
        const float y = b0 * x + b2 * x2 - a1 * y1 - a2 * y2;
        x2 = x1;
        x1 = x;
        y2 = y1;
        y1 = y;
        return y;
    }
};

// 一阶低通，截止频率可变
struct Lp {
    float y = 0;
    float operator()(float x, float f) {
        const float a = 1.0f - std::exp(-kTau * f / kRate);
        y += a * (x - y);
        return y;
    }
};

void Reverse(Buf& b) {
    for (int i = 0, j = b.n - 1; i < j; ++i, --j) {
        const float t = b.d[i];
        b.d[i] = b.d[j];
        b.d[j] = t;
    }
}

// 在 at 秒处叠一声开关的咔哒（高低两个共振 + 极短的噪声）
void Click(Buf& b, float at, float pitch, float gain) {
    Bp hi(pitch, 9.0f), lo(pitch * 0.48f, 6.0f);
    const int s = static_cast<int>(at * kRate);
    for (int i = 0; i < kRate / 20 && s + i < b.n; ++i) {
        const float t = static_cast<float>(i) / kRate;
        const float ex = Noise() * std::exp(-t / 0.0007f);
        const float v = hi(ex) * 3.2f * std::exp(-t / 0.010f) + lo(ex) * 2.0f * std::exp(-t / 0.016f) +
                        ex * 0.25f;
        b.d[s + i] += v * gain;
    }
}

// 正放的爆炸：低通噪声（截止频率从高往低扫）+ 下滑的低频
void Explosion(Buf& b, int start, int len, float decay, float gain) {
    Lp lp, lp2;
    float ph = 0.0f;
    for (int i = 0; i < len && start + i < b.n; ++i) {
        const float t = static_cast<float>(i) / kRate;
        const float env = std::exp(-t / decay) * (1.0f - std::exp(-t / 0.002f));
        const float cut = 250.0f + 3200.0f * std::exp(-t / (decay * 0.6f));
        const float n = lp2(lp(Noise(), cut), cut * 1.5f);
        const float f = 34.0f + 26.0f * std::exp(-t / 0.12f);
        ph += kTau * f / kRate;
        const float crackle = (Noise() > 0.985f ? Noise() * 0.6f : 0.0f) * std::exp(-t / (decay * 0.5f));
        b.d[start + i] += (n * 2.4f + std::sin(ph) * 0.8f * std::exp(-t / (decay * 1.3f)) + crackle) * env * gain;
    }
}

// 结尾 ms 毫秒淡出，免得最后一个采样不为零时咔一声
void FadeTail(Buf& b, float ms) {
    const int n = static_cast<int>(ms * kRate / 1000.0f);
    for (int i = 0; i < n && i < b.n; ++i) b.d[b.n - 1 - i] *= static_cast<float>(i) / n;
}

void Normalize(Buf& b, float peak) {
    float m = 0.0f;
    for (int i = 0; i < b.n; ++i) m = std::fmax(m, std::fabs(b.d[i]));
    if (m <= 0.0f) return;
    const float k = peak / m;
    for (int i = 0; i < b.n; ++i) b.d[i] *= k;
}

// 败者食尘回退声的音源：两个略微失谐的谐波音（锯齿状，亮度可调）+ 一个游移的中频共振 + 低频轰鸣
struct Roar {
    double ph1 = 0.0, ph2 = 0.0;
    Bp form{1000.0f, 1.8f};
    Lp lo1, lo2;
    // 谐波和：sin(kθ) 用递推算，每个采样只要一次 sin、一次 cos
    static float Harm(double ph, float bright) {
        const float s1 = static_cast<float>(std::sin(ph)), c2 = 2.0f * static_cast<float>(std::cos(ph));
        const float roll = 0.75f * (1.0f - bright);
        float prev = 0.0f, cur = s1, sum = 0.0f, amp = 1.0f;
        for (int k = 1; k <= 14; ++k) {
            sum += cur * amp / k;
            const float next = c2 * cur - prev;
            prev = cur;
            cur = next;
            amp *= std::exp(-roll);
        }
        return sum;
    }
    float operator()(float f0, float bright, float formant, float rumble) {
        ph1 += kTau * f0 / kRate;
        ph2 += kTau * f0 * 1.0073f / kRate;
        if (ph1 > 1e4) ph1 = std::fmod(ph1, static_cast<double>(kTau));
        if (ph2 > 1e4) ph2 = std::fmod(ph2, static_cast<double>(kTau));
        const float tone = (Harm(ph1, bright) + Harm(ph2, bright) * 0.7f) * 0.5f;
        form.Set(formant, 1.8f);
        const float mid = form(tone * 0.8f + Noise() * 0.35f);
        const float low = lo2(lo1(Noise(), 150.0f), 150.0f) * 6.0f;
        return tone * 0.45f + mid * 1.5f + low * rumble;
    }
};

void BuildBitesTheDust() {
    // 循环（4 秒）：基频约 218 Hz 的粗粝持续音，音高和共振都在缓慢起伏；所有起伏的周期都能整除 4 秒，
    // 多合成 0.25 秒，再把多出来的尾巴交叉淡化进开头，首尾无缝
    const int L = 4 * kRate, X = kRate / 4;
    Buf raw = Alloc(4.25f);
    Roar loop;
    for (int i = 0; i < raw.n; ++i) {
        const float t = static_cast<float>(i) / kRate;
        const float f0 = 218.0f * (1.0f + 0.02f * std::sin(kTau * 0.5f * t) + 0.01f * std::sin(kTau * 1.25f * t + 1.3f));
        const float fm = 1100.0f + 250.0f * std::sin(kTau * 0.25f * t) + 120.0f * std::sin(kTau * 0.75f * t + 0.5f);
        const float trem = 0.93f + 0.07f * std::sin(kTau * 1.0f * t);
        raw.d[i] = loop(f0, 0.85f, fm, 0.35f) * trem;
    }
    g_btdLoop = Alloc(4.0f);
    for (int i = 0; i < L; ++i) g_btdLoop.d[i] = raw.d[i];
    for (int i = 0; i < X; ++i) {
        const float a = static_cast<float>(i) / X;
        g_btdLoop.d[i] = raw.d[i] * a + raw.d[L + i] * (1.0f - a);
    }
    delete[] raw.d;
    float peak = 0.0f;
    for (int i = 0; i < g_btdLoop.n; ++i) peak = std::fmax(peak, std::fabs(g_btdLoop.d[i]));
    const float k = peak > 0.0f ? 0.42f / peak : 1.0f;  // 升调段用同一个系数，接上循环时音量不跳
    for (int i = 0; i < g_btdLoop.n; ++i) g_btdLoop.d[i] *= k;

    // 开始：咔、哒，接着低沉的轰鸣在 2.6 秒里升到循环的音高、亮度和音量；最后 0.2 秒和循环交叉淡化
    const float rise = 2.6f, t0 = 0.08f;
    g_btdStart = Alloc(t0 + rise + 0.2f);
    Buf clicks = Alloc(0.1f);
    Click(clicks, 0.000f, 1700.0f, 0.8f);
    Click(clicks, 0.038f, 3400.0f, 1.0f);
    Normalize(clicks, 0.85f);
    for (int i = 0; i < clicks.n; ++i) g_btdStart.d[i] += clicks.d[i];
    delete[] clicks.d;
    Roar up;
    const int s0 = static_cast<int>(t0 * kRate);
    for (int i = 0; s0 + i < g_btdStart.n; ++i) {
        const float t = static_cast<float>(i) / kRate;
        const float u = std::fmin(1.0f, t / rise);
        const float f0 = 78.0f * std::pow(218.0f / 78.0f, std::pow(u, 1.5f));
        const float fm = 300.0f + 860.0f * std::pow(u, 1.3f);
        const float env = (0.25f + 0.75f * std::pow(u, 1.2f)) * (1.0f - std::exp(-t / 0.12f));
        g_btdStart.d[s0 + i] += up(f0, 0.15f + 0.7f * u, fm, 1.0f - 0.65f * u) * env * k;
    }
    g_btdXfade = kRate / 5;
    FadeTail(g_btdStart, 200.0f);

    // 结束：咔哒 + 一声短促的正放爆炸
    g_btdEnd = Alloc(0.8f);
    Click(g_btdEnd, 0.0f, 3400.0f, 1.0f);
    Explosion(g_btdEnd, static_cast<int>(0.03f * kRate), static_cast<int>(0.7f * kRate), 0.09f, 1.1f);
    Normalize(g_btdEnd, 0.85f);
    FadeTail(g_btdEnd, 30.0f);
}

// 机芯的一下：共振的金属声 + 极短的噪声
void Tick(Buf& b, int at, float pitch, float gain, float decay) {
    Bp r1(pitch, 14.0f), r2(pitch * 2.37f, 10.0f), body(pitch * 0.35f, 4.0f);
    for (int i = 0; i < kRate / 10 && at + i < b.n; ++i) {
        const float t = static_cast<float>(i) / kRate;
        const float ex = Noise() * std::exp(-t / 0.0005f);
        b.d[at + i] += (r1(ex) * 3.0f * std::exp(-t / decay) + r2(ex) * 1.6f * std::exp(-t / (decay * 0.6f)) +
                        body(ex) * 1.2f * std::exp(-t / (decay * 0.8f))) * gain;
    }
}

void BuildMandom() {
    // 开始：上弦，九下棘轮，间隔略有起伏
    g_mdStart = Alloc(0.62f);
    float at = 0.0f;
    for (int i = 0; i < 9; ++i) {
        Tick(g_mdStart, static_cast<int>(at * kRate), 3900.0f + 260.0f * Noise(), 0.7f + 0.2f * (i % 2), 0.006f);
        at += 0.056f + 0.008f * Noise();
    }
    Normalize(g_mdStart, 0.7f);
    FadeTail(g_mdStart, 10.0f);

    // 倒放的嘀、嗒（高低两种，轮流用）
    g_mdTick = Alloc(0.14f);
    Tick(g_mdTick, 0, 2700.0f, 1.0f, 0.022f);
    Reverse(g_mdTick);
    Normalize(g_mdTick, 0.75f);
    FadeTail(g_mdTick, 0.6f);
    g_mdTock = Alloc(0.14f);
    Tick(g_mdTock, 0, 2150.0f, 1.0f, 0.026f);
    Reverse(g_mdTock);
    Normalize(g_mdTock, 0.75f);
    FadeTail(g_mdTock, 0.6f);

    // 结束：机芯锁住的两声「咔嗒」（宽的中频共振，不是会拖尾的「叮」）+ 一记带泛音的闷响，不留余音。
    // 闷响从 170 Hz 滑到 58 Hz，轻微饱和带出二、三次谐波：只有基频的话小音箱和耳机上几乎听不见
    g_mdEnd = Alloc(0.48f);
    auto clack = [](Buf& b, int at, float f, float gain) {
        Bp r1(f, 3.5f), r2(f * 2.1f, 3.0f), r3(f * 0.55f, 2.5f);
        for (int i = 0; i < kRate / 12 && at + i < b.n; ++i) {
            const float t = static_cast<float>(i) / kRate;
            const float ex = Noise() * std::exp(-t / 0.0012f);
            b.d[at + i] += (r1(ex) * 2.6f * std::exp(-t / 0.018f) + r2(ex) * 1.4f * std::exp(-t / 0.010f) +
                            r3(ex) * 1.8f * std::exp(-t / 0.024f) + ex * 0.35f) * gain;
        }
    };
    const int s = static_cast<int>(0.028f * kRate);
    clack(g_mdEnd, 0, 1150.0f, 0.7f);
    clack(g_mdEnd, s, 900.0f, 1.0f);
    Lp lp1, lp2;
    double ph = 0.0;
    for (int i = 0; s + i < g_mdEnd.n; ++i) {
        const float t = static_cast<float>(i) / kRate;
        const float atk = 1.0f - std::exp(-t / 0.0015f);
        ph += kTau * (58.0f + 112.0f * std::exp(-t / 0.03f)) / kRate;
        const float thump = std::tanh(2.2f * static_cast<float>(std::sin(ph))) * std::exp(-t / 0.11f);
        const float body = lp2(lp1(Noise(), 900.0f), 700.0f) * 5.0f * std::exp(-t / 0.035f);
        g_mdEnd.d[s + i] += (thump * 0.85f + body * 0.7f) * atk;
    }
    Normalize(g_mdEnd, 0.92f);
    FadeTail(g_mdEnd, 40.0f);
}

// ---- 自定义音效：plugins\BitesTheDust\sounds\<名字>.wav ----
// 支持 PCM 8/16/24/32 位和 32 位浮点，任意声道数和采样率（保留前两个声道、线性重采样到 44.1 kHz），最长 30 秒
// 交错的 float（任意声道数、采样率）→ 44.1 kHz 的单声道或立体声（多于两个声道时取前两个），线性插值
Buf Resample(const float* src, int frames, int ch, int rate) {
    Buf b;
    b.ch = ch >= 2 ? 2 : 1;
    b.n = static_cast<int>(static_cast<double>(frames) * kRate / rate);
    if (b.n < 1) b.n = 1;
    b.d = new float[static_cast<std::size_t>(b.n) * b.ch];
    for (int i = 0; i < b.n; ++i) {
        const double pos = static_cast<double>(i) * rate / kRate;
        const int a = static_cast<int>(pos);
        const float fr = static_cast<float>(pos - a);
        const int a0 = a < frames ? a : frames - 1, a1 = a + 1 < frames ? a + 1 : a0;
        for (int c = 0; c < b.ch; ++c) {
            const float x0 = src[static_cast<std::size_t>(a0) * ch + c], x1 = src[static_cast<std::size_t>(a1) * ch + c];
            b.d[static_cast<std::size_t>(i) * b.ch + c] = std::fmax(-1.0f, std::fmin(1.0f, x0 + (x1 - x0) * fr));
        }
    }
    return b;
}

std::uint32_t U32(const unsigned char* p) { return p[0] | p[1] << 8 | p[2] << 16 | static_cast<std::uint32_t>(p[3]) << 24; }
std::uint16_t U16(const unsigned char* p) { return static_cast<std::uint16_t>(p[0] | p[1] << 8); }

bool LoadWav(const wchar_t* path, Buf& out) {
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    bool ok = false;
    unsigned char* f = nullptr;
    DWORD got = 0;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart >= 44 && sz.QuadPart <= 64ll * 1024 * 1024) {
        f = new unsigned char[static_cast<std::size_t>(sz.QuadPart)];
        ok = ReadFile(h, f, static_cast<DWORD>(sz.QuadPart), &got, nullptr) && got == sz.QuadPart;
    }
    CloseHandle(h);
    if (!ok || std::memcmp(f, "RIFF", 4) || std::memcmp(f + 8, "WAVE", 4)) {
        delete[] f;
        return false;
    }
    const std::size_t n = got;
    int tag = 0, ch = 0, bits = 0;
    std::uint32_t rate = 0;
    const unsigned char* data = nullptr;
    std::size_t dataLen = 0;
    for (std::size_t p = 12; p + 8 <= n;) {
        const std::uint32_t len = U32(f + p + 4);
        const std::size_t body = p + 8, avail = n - body;
        if (!std::memcmp(f + p, "fmt ", 4) && len >= 16 && len <= avail) {
            tag = U16(f + body);
            ch = U16(f + body + 2);
            rate = U32(f + body + 4);
            bits = U16(f + body + 14);
            if (tag == 0xFFFE && len >= 26) tag = U16(f + body + 24);  // WAVE_FORMAT_EXTENSIBLE：子格式的前两字节
        } else if (!std::memcmp(f + p, "data", 4)) {
            data = f + body;
            dataLen = len < avail ? len : avail;
            break;
        }
        if (len > avail) break;
        p = body + len + (len & 1);
    }
    const int bps = bits / 8;
    const bool fmtOk = ((tag == 1 && (bits == 8 || bits == 16 || bits == 24 || bits == 32)) || (tag == 3 && bits == 32)) &&
                       ch >= 1 && ch <= 8 && rate >= 8000 && rate <= 192000 && data;
    if (!fmtOk) {
        delete[] f;
        return false;
    }
    const std::size_t frames = dataLen / (static_cast<std::size_t>(bps) * ch);
    if (frames < 16 || frames > static_cast<std::size_t>(rate) * 30) {
        delete[] f;
        return false;
    }
    float* pcm = new float[frames * ch];
    for (std::size_t i = 0; i < frames * ch; ++i) {
        const unsigned char* q = data + i * bps;
        float v = 0.0f;
        if (tag == 3) std::memcpy(&v, q, 4);
        else if (bits == 8) v = (q[0] - 128) / 128.0f;
        else if (bits == 16) v = static_cast<std::int16_t>(U16(q)) / 32768.0f;
        else if (bits == 24) v = static_cast<float>(static_cast<std::int32_t>(U32(q - 1) & 0xFFFFFF00u)) / 2147483648.0f;
        else v = static_cast<float>(static_cast<std::int32_t>(U32(q))) / 2147483648.0f;
        pcm[i] = std::isfinite(v) ? v : 0.0f;
    }
    delete[] f;
    out = Resample(pcm, static_cast<int>(frames), ch, static_cast<int>(rate));
    delete[] pcm;
    return true;
}

void LoadCustomSounds() {
    const struct {
        const wchar_t* name;
        Buf* b;
    } list[] = {{L"btd_start", &g_btdStart},       {L"btd_loop", &g_btdLoop},       {L"btd_end", &g_btdEnd},
                {L"mandom_start", &g_mdStart}, {L"mandom_tick", &g_mdTick}, {L"mandom_tock", &g_mdTock},
                {L"mandom_end", &g_mdEnd}};
    bool tick = false, tock = false;
    for (const auto& e : list) {
        wchar_t path[MAX_PATH];
        std::swprintf(path, MAX_PATH, L"%lsBitesTheDust\\sounds\\%ls.wav", PluginDir(), e.name);
        if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) continue;
        Buf b;
        if (!LoadWav(path, b)) {
            Log("[btd] sfx: %ls.wav is not a readable WAV (PCM or float, at most 30 s); using the built-in sound", e.name);
            continue;
        }
        delete[] e.b->d;
        *e.b = b;
        if (e.b == &g_btdStart) g_btdXfade = 0;
        if (e.b == &g_mdTick) tick = true;
        if (e.b == &g_mdTock) tock = true;
        Log("[btd] sfx: using custom %ls.wav (%.2f s)", e.name, static_cast<double>(b.n) / kRate);
    }
    if (tick && !tock) {  // 只换了「嘀」：「嗒」也用它，免得新旧两种声音轮流响
        delete[] g_mdTock.d;
        g_mdTock = g_mdTick;
        const std::size_t len = static_cast<std::size_t>(g_mdTick.n) * g_mdTick.ch;
        g_mdTock.d = new float[len];
        std::memcpy(g_mdTock.d, g_mdTick.d, sizeof(float) * len);
    }
}

// ---- 混音 ----
struct Voice {
    const Buf* buf = nullptr;
    int pos = 0;
    int played = 0;    // 已经播出的采样（淡入用，循环时不清零）
    int delay = 0;     // 还要等多少个采样才开始
    bool loop = false;
    float gain = 1.0f;
    int fadeIn = 0;    // 淡入长度（采样）
    int fadeLeft = -1; // 淡出剩余（-1 = 不在淡出）
    int fadeLen = 1;
};
constexpr int kVoices = 8;
constexpr int kBlock = 1024;
constexpr int kHeaders = 4;

CRITICAL_SECTION g_cs;
bool g_ready = false;
Voice g_voice[kVoices];
HWAVEOUT g_wo = nullptr;
WAVEHDR g_hdr[kHeaders];
short g_pcm[kHeaders][kBlock * 2];  // 立体声交错
HANDLE g_event = nullptr, g_thread = nullptr;
volatile bool g_quit = false;
bool g_openFailed = false;
bool g_tickAlt = false;

bool AnyVoice() {
    for (const Voice& v : g_voice)
        if (v.buf) return true;
    return false;
}

void Mix(short* out) {
    float acc[kBlock * 2] = {};
    for (Voice& v : g_voice) {
        if (!v.buf) continue;
        for (int i = 0; i < kBlock && v.buf; ++i) {
            if (v.delay > 0) {
                --v.delay;
                continue;
            }
            if (v.pos >= v.buf->n) {
                if (v.loop) v.pos = 0;
                else {
                    v.buf = nullptr;
                    break;
                }
            }
            float g = v.gain;
            if (v.fadeIn > 0 && v.played < v.fadeIn) g *= static_cast<float>(v.played) / v.fadeIn;
            if (v.fadeLeft >= 0) {
                g *= static_cast<float>(v.fadeLeft) / v.fadeLen;
                if (--v.fadeLeft <= 0) {
                    v.buf = nullptr;
                    break;
                }
            }
            const float* p = v.buf->d + static_cast<std::size_t>(v.pos) * v.buf->ch;
            acc[2 * i] += p[0] * g;
            acc[2 * i + 1] += (v.buf->ch == 2 ? p[1] : p[0]) * g;
            ++v.pos;
            ++v.played;
        }
    }
    const float vol = std::pow(Cfg().volume / 100.0f, 1.5f);
    for (int i = 0; i < kBlock * 2; ++i) {
        float x = acc[i] * vol;
        x = x / (1.0f + std::fabs(x) * 0.25f);  // 软限幅
        out[i] = static_cast<short>(std::fmax(-1.0f, std::fmin(1.0f, x)) * 32000.0f);
    }
}

DWORD WINAPI MixThread(void*) {
    g_mixerTid.store(GetCurrentThreadId());
    while (!g_quit) {
        WaitForSingleObject(g_event, 100);
        EnterCriticalSection(&g_cs);
        for (int h = 0; h < kHeaders && g_wo; ++h) {
            if (g_hdr[h].dwFlags & WHDR_INQUEUE) continue;
            if (!AnyVoice()) break;  // 没声音就不送，设备自己停下
            Mix(g_pcm[h]);
            waveOutWrite(g_wo, &g_hdr[h], sizeof(WAVEHDR));
        }
        LeaveCriticalSection(&g_cs);
    }
    return 0;
}

bool EnsureDevice() {
    if (g_wo) return true;
    if (g_openFailed) return false;
    WAVEFORMATEX wf{};
    wf.wFormatTag = WAVE_FORMAT_PCM;
    wf.nChannels = 2;
    wf.nSamplesPerSec = kRate;
    wf.wBitsPerSample = 16;
    wf.nBlockAlign = 4;
    wf.nAvgBytesPerSec = kRate * 4;
    if (!g_event) g_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (waveOutOpen(&g_wo, WAVE_MAPPER, &wf, reinterpret_cast<DWORD_PTR>(g_event), 0, CALLBACK_EVENT) !=
        MMSYSERR_NOERROR) {
        g_wo = nullptr;
        g_openFailed = true;
        Log("[btd] sfx: cannot open the audio device");
        return false;
    }
    for (int h = 0; h < kHeaders; ++h) {
        std::memset(&g_hdr[h], 0, sizeof(WAVEHDR));
        g_hdr[h].lpData = reinterpret_cast<LPSTR>(g_pcm[h]);
        g_hdr[h].dwBufferLength = sizeof g_pcm[h];
        waveOutPrepareHeader(g_wo, &g_hdr[h], sizeof(WAVEHDR));
    }
    if (!g_thread) g_thread = CreateThread(nullptr, 0, MixThread, nullptr, 0, nullptr);
    return true;
}

// 调用方已持锁
void Start(const Buf& b, bool loop, int delaySamples, int fadeIn, float gain) {
    if (!b.d) return;
    for (Voice& v : g_voice) {
        if (v.buf) continue;
        v = Voice{};
        v.buf = &b;
        v.loop = loop;
        v.delay = delaySamples;
        v.fadeIn = fadeIn;
        v.gain = gain;
        return;
    }
}

void FadeAll(int samples) {
    for (Voice& v : g_voice) {
        if (!v.buf) continue;
        if (v.delay > 0) {  // 还没开始的直接取消
            v.buf = nullptr;
            continue;
        }
        if (v.fadeLeft < 0) {
            v.fadeLen = samples;
            v.fadeLeft = samples;
        }
    }
}

template <class F>
void Locked(F&& f) {
    if (!g_ready || Cfg().volume <= 0) return;
    EnterCriticalSection(&g_cs);
    if (EnsureDevice()) f();
    LeaveCriticalSection(&g_cs);
    if (g_event) SetEvent(g_event);
}

}  // namespace

void SfxInit() {
    if (g_ready) return;
    InitializeCriticalSection(&g_cs);
    BuildBitesTheDust();
    BuildMandom();
    LoadCustomSounds();
    g_ready = true;
}

void SfxSetMaterial(SfxMaterial m, const float* data, int frames, int ch, int rate) {
    if (!g_ready || !data || frames < 1 || ch < 1 || rate < 8000) return;
    Buf b = Resample(data, frames, ch, rate);
    Buf& dst = m == SfxMaterial::BtdIntro ? g_matIntro : g_matRewind;
    EnterCriticalSection(&g_cs);
    for (Voice& v : g_voice)
        if (v.buf == &dst) v.buf = nullptr;  // 正在放旧的：停掉再换
    float* old = dst.d;
    dst = b;
    LeaveCriticalSection(&g_cs);
    delete[] old;
}

void SfxIntroStart() {
    Locked([&] {
        FadeAll(kRate / 50);
        if (Cfg().clipAudio) Start(g_matIntro, false, 0, kRate / 100, 1.0f);
    });
}

void SfxRewindStart(Style s) {
    Locked([&] {
        if (s == Style::BitesTheDust && g_matRewind.d) {
            // 素材：开场的声音收尾 0.15 秒，倒带声 0.25 秒淡入
            FadeAll(kRate * 3 / 20);
            Start(g_matRewind, false, 0, kRate / 4, 1.0f);
            return;
        }
        FadeAll(kRate / 50);
        if (s == Style::BitesTheDust) {
            Start(g_btdStart, false, 0, 0, 1.0f);
            const int xf = g_btdXfade > 0 ? g_btdXfade : kRate / 50;
            Start(g_btdLoop, true, g_btdStart.n > g_btdXfade ? g_btdStart.n - g_btdXfade : 0, xf, 1.0f);
        } else if (s == Style::Mandom) {
            Start(g_mdStart, false, 0, 0, 1.0f);
            g_tickAlt = false;
        }
    });
}

void SfxRewindEnd(Style s, bool restored) {
    (void)restored;
    Locked([&] {
        if (s == Style::BitesTheDust && g_matRewind.d) {  // 素材：倒带声 0.45 秒淡出，不加结束音
            FadeAll(kRate * 9 / 20);
            return;
        }
        FadeAll(kRate / 16);
        if (s == Style::BitesTheDust) Start(g_btdEnd, false, 0, 0, 1.0f);
        else if (s == Style::Mandom) Start(g_mdEnd, false, 0, 0, 1.25f);  // 游戏声音同时恢复，压过它一点
    });
}

void SfxMandomTick() {
    Locked([&] {
        Start(g_tickAlt ? g_mdTock : g_mdTick, false, 0, 0, 0.9f);
        g_tickAlt = !g_tickAlt;
    });
}

void SfxStop() {
    Locked([&] { FadeAll(kRate / 20); });
}

#ifdef BTD_TEST
// 把合成好的音效写成 WAV，试听用
void SfxTestDump(const wchar_t* dir) {
    const struct {
        const wchar_t* name;
        const Buf* b;
    } list[] = {{L"btd_start", &g_btdStart}, {L"btd_loop", &g_btdLoop},   {L"btd_end", &g_btdEnd},
                {L"mandom_start", &g_mdStart}, {L"mandom_tick", &g_mdTick}, {L"mandom_tock", &g_mdTock},
                {L"mandom_end", &g_mdEnd}};
    for (const auto& e : list) {
        wchar_t path[MAX_PATH];
        swprintf(path, MAX_PATH, L"%ls%ls.wav", dir, e.name);
        HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        const WORD ch = static_cast<WORD>(e.b->ch);
        const DWORD bytes = static_cast<DWORD>(e.b->n) * 2 * ch;
        struct {
            char riff[4];
            DWORD size;
            char wave[4], fmt[4];
            DWORD fmtSize;
            WORD tag, ch;
            DWORD rate, avg;
            WORD align, bits;
            char data[4];
            DWORD dataSize;
        } hd = {{'R', 'I', 'F', 'F'}, 36 + bytes, {'W', 'A', 'V', 'E'}, {'f', 'm', 't', ' '}, 16, 1, ch, kRate,
                static_cast<DWORD>(kRate * 2 * ch), static_cast<WORD>(2 * ch), 16, {'d', 'a', 't', 'a'}, bytes};
        DWORD w = 0;
        WriteFile(h, &hd, sizeof hd, &w, nullptr);
        for (int i = 0; i < e.b->n * ch; ++i) {
            const short v = static_cast<short>(std::fmax(-1.0f, std::fmin(1.0f, e.b->d[i])) * 32000.0f);
            WriteFile(h, &v, 2, &w, nullptr);
        }
        CloseHandle(h);
    }
}
#endif

void SfxShutdown() {
    if (!g_ready) return;
    g_quit = true;
    if (g_event) SetEvent(g_event);
    if (g_thread) {
        WaitForSingleObject(g_thread, 500);
        CloseHandle(g_thread);
        g_thread = nullptr;
    }
    if (g_wo) {
        waveOutReset(g_wo);
        for (int h = 0; h < kHeaders; ++h) waveOutUnprepareHeader(g_wo, &g_hdr[h], sizeof(WAVEHDR));
        waveOutClose(g_wo);
        g_wo = nullptr;
    }
}

}  // namespace btd
