// 配置：nativePC\plugins\BitesTheDust.ini（UTF-8，不带 BOM，第一行是注释）
// 玩家手改保存后两秒内生效（标了重启生效的除外）。游戏里只会改写一处：按切换键时的 style= 那一行。
#include <windows.h>
#include <xinput.h>

#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <string>

#include "btd_core.h"

namespace btd {
namespace {

Config g_cfg;
wchar_t g_ini[MAX_PATH] = {};
FILETIME g_mtime{};

struct PadName {
    const wchar_t* name;
    std::uint32_t bit;
};
const PadName kPadNames[] = {
    {L"cross", XINPUT_GAMEPAD_A},       {L"a", XINPUT_GAMEPAD_A},
    {L"circle", XINPUT_GAMEPAD_B},      {L"b", XINPUT_GAMEPAD_B},
    {L"square", XINPUT_GAMEPAD_X},      {L"x", XINPUT_GAMEPAD_X},
    {L"triangle", XINPUT_GAMEPAD_Y},    {L"y", XINPUT_GAMEPAD_Y},
    {L"l1", XINPUT_GAMEPAD_LEFT_SHOULDER},  {L"lb", XINPUT_GAMEPAD_LEFT_SHOULDER},
    {L"r1", XINPUT_GAMEPAD_RIGHT_SHOULDER}, {L"rb", XINPUT_GAMEPAD_RIGHT_SHOULDER},
    {L"l2", kPadLT},                    {L"lt", kPadLT},
    {L"r2", kPadRT},                    {L"rt", kPadRT},
    {L"l3", XINPUT_GAMEPAD_LEFT_THUMB}, {L"ls", XINPUT_GAMEPAD_LEFT_THUMB},
    {L"r3", XINPUT_GAMEPAD_RIGHT_THUMB}, {L"rs", XINPUT_GAMEPAD_RIGHT_THUMB},
    {L"up", XINPUT_GAMEPAD_DPAD_UP},    {L"down", XINPUT_GAMEPAD_DPAD_DOWN},
    {L"left", XINPUT_GAMEPAD_DPAD_LEFT}, {L"right", XINPUT_GAMEPAD_DPAD_RIGHT},
    {L"share", XINPUT_GAMEPAD_BACK},    {L"back", XINPUT_GAMEPAD_BACK},  {L"view", XINPUT_GAMEPAD_BACK},
    {L"options", XINPUT_GAMEPAD_START}, {L"start", XINPUT_GAMEPAD_START}, {L"menu", XINPUT_GAMEPAD_START},
};
// 肩键、扳机、摇杆按下、两个功能键：组合键按齐时这些里面多按了别的就不算
constexpr std::uint32_t kPadModifiers = XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER | kPadLT | kPadRT |
                                        XINPUT_GAMEPAD_LEFT_THUMB | XINPUT_GAMEPAD_RIGHT_THUMB | XINPUT_GAMEPAD_BACK |
                                        XINPUT_GAMEPAD_START;

struct KeyName {
    const wchar_t* name;
    unsigned vk;
};
const KeyName kKeyNames[] = {
    {L"backspace", VK_BACK}, {L"tab", VK_TAB},       {L"enter", VK_RETURN},   {L"space", VK_SPACE},
    {L"insert", VK_INSERT},  {L"delete", VK_DELETE}, {L"home", VK_HOME},      {L"end", VK_END},
    {L"pageup", VK_PRIOR},   {L"pagedown", VK_NEXT}, {L"capslock", VK_CAPITAL}, {L"pause", VK_PAUSE},
    {L"mouse3", VK_MBUTTON}, {L"mouse4", VK_XBUTTON1}, {L"mouse5", VK_XBUTTON2},
    {L"shift", VK_SHIFT},    {L"ctrl", VK_CONTROL},  {L"alt", VK_MENU},       {L"`", VK_OEM_3},
};

void Trim(wchar_t* s) {
    wchar_t* p = s;
    while (*p == L' ' || *p == L'\t') ++p;
    if (p != s) std::memmove(s, p, (std::wcslen(p) + 1) * sizeof(wchar_t));
    size_t n = std::wcslen(s);
    while (n && (s[n - 1] == L' ' || s[n - 1] == L'\t' || s[n - 1] == L'\r')) s[--n] = 0;
}

// 行内注释（; 之后）去掉
void StripComment(wchar_t* s) {
    wchar_t* c = std::wcschr(s, L';');
    if (c) *c = 0;
    Trim(s);
}

bool IsNone(const wchar_t* s) { return !*s || _wcsicmp(s, L"none") == 0 || _wcsicmp(s, L"0") == 0; }

unsigned ParseKey(const wchar_t* s) {
    if (IsNone(s)) return 0;
    for (const KeyName& k : kKeyNames)
        if (_wcsicmp(s, k.name) == 0) return k.vk;
    if ((s[0] == L'F' || s[0] == L'f') && s[1] >= L'1' && s[1] <= L'9') {
        const int n = _wtoi(s + 1);
        if (n >= 1 && n <= 24) return VK_F1 + n - 1;
    }
    if (s[1] == 0) {
        const wchar_t c = static_cast<wchar_t>(std::towupper(s[0]));
        if ((c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9')) return c;
    }
    if (s[0] == L'0' && (s[1] == L'x' || s[1] == L'X')) return static_cast<unsigned>(std::wcstoul(s, nullptr, 16)) & 0xFF;
    return 0xFFFFFFFFu;
}

std::uint32_t ParsePad(const wchar_t* s) {
    if (IsNone(s)) return 0;
    std::uint32_t mask = 0;
    wchar_t tok[32];
    int n = 0;
    for (const wchar_t* p = s;; ++p) {
        if (*p == L'+' || *p == 0) {
            tok[n] = 0;
            Trim(tok);
            bool found = false;
            for (const PadName& k : kPadNames)
                if (_wcsicmp(tok, k.name) == 0) {
                    mask |= k.bit;
                    found = true;
                }
            if (!found) return 0xFFFFFFFFu;
            n = 0;
            if (*p == 0) break;
        } else if (n < 31) {
            tok[n++] = *p;
        }
    }
    return mask;
}

void Narrow(const wchar_t* w, char* out, size_t cap) {
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, static_cast<int>(cap), nullptr, nullptr)) out[0] = 0;
}

void ReadStr(const wchar_t* ini, const wchar_t* sec, const wchar_t* key, const wchar_t* def, wchar_t* out, int cap) {
    GetPrivateProfileStringW(sec, key, def, out, cap, ini);
    StripComment(out);
}

float ReadFloat(const wchar_t* ini, const wchar_t* sec, const wchar_t* key, float def, float lo, float hi) {
    wchar_t buf[48];
    ReadStr(ini, sec, key, L"", buf, 48);
    if (!buf[0]) return def;
    const float f = std::wcstof(buf, nullptr);
    return (f >= lo && f <= hi) ? f : def;
}

int ReadInt(const wchar_t* ini, const wchar_t* sec, const wchar_t* key, int def, int lo, int hi) {
    wchar_t buf[48];
    ReadStr(ini, sec, key, L"", buf, 48);
    if (!buf[0]) return def;
    const int v = _wtoi(buf);
    return (v >= lo && v <= hi) ? v : def;
}

Style ParseStyle(const wchar_t* s, Style def) {
    if (!_wcsicmp(s, L"horizon") || !_wcsicmp(s, L"default") || !_wcsicmp(s, L"0")) return Style::Horizon;
    if (!_wcsicmp(s, L"plain") || !_wcsicmp(s, L"original") || !_wcsicmp(s, L"1")) return Style::Plain;
    if (!_wcsicmp(s, L"bites_the_dust") || !_wcsicmp(s, L"btd") || !_wcsicmp(s, L"killer_queen") || !_wcsicmp(s, L"kq") ||
        !_wcsicmp(s, L"2"))
        return Style::BitesTheDust;
    if (!_wcsicmp(s, L"mandom") || !_wcsicmp(s, L"3")) return Style::Mandom;
    return def;
}
const char* StyleName(Style s) {
    switch (s) {
        case Style::Plain: return "plain";
        case Style::Mandom: return "mandom";
        case Style::BitesTheDust: return "bites_the_dust";
        default: return "horizon";
    }
}

// Better-IN-Q 的手柄组合键里包含我们这组的：多出来的那些键按着时不算我们的
std::uint32_t BlockFromBetterInq(std::uint32_t ours) {
    if (!ours) return 0;
    wchar_t path[MAX_PATH];
    std::swprintf(path, MAX_PATH, L"%lsBetterINQ\\BetterINQ.ini", PluginDir());
    static wchar_t sec[8192];
    const DWORD n = GetPrivateProfileSectionW(L"Hotkeys", sec, 8192, path);
    std::uint32_t block = 0;
    for (const wchar_t* p = sec; n && *p; p += std::wcslen(p) + 1) {
        const wchar_t* eq = std::wcschr(p, L'=');
        if (!eq) continue;
        wchar_t val[256];
        std::wcsncpy(val, eq + 1, 255);
        val[255] = 0;
        StripComment(val);
        // 「LB+RB+LT+RT | Insert」：逐个看
        for (wchar_t* part = val; part && *part;) {
            wchar_t* bar = std::wcschr(part, L'|');
            if (bar) *bar = 0;
            wchar_t one[128];
            std::wcsncpy(one, part, 127);
            one[127] = 0;
            Trim(one);
            const std::uint32_t m = ParsePad(one);
            if (m != 0xFFFFFFFFu && m && (m & ours) == ours && m != ours) block |= m & ~ours;
            part = bar ? bar + 1 : nullptr;
        }
    }
    return block;
}

const char kTemplate[] =
    "; Bites the Dust / 败者食尘\r\n"
    "; 改完保存即可，游戏里两秒内生效（[advanced] 要重启游戏）\r\n"
    "\r\n"
    "[general]\r\n"
    "; 1 = 开启，0 = 关闭\r\n"
    "enabled=%d\r\n"
    "; 倒带样式：horizon（默认）、plain（原画面）、bites_the_dust（败者食尘）、mandom（男人领域）\r\n"
    "style=%s\r\n"
    "; 切换样式的按键，按一下换下一种（会改写上面的 style）\r\n"
    "style_key=Delete\r\n"
    "; 界面语言：auto、zh、en、ja\r\n"
    "language=auto\r\n"
    "; 音效音量 0~100（只有 bites_the_dust 和 mandom 有音效）\r\n"
    "volume=80\r\n"
    "; 败者食尘开场视频（BitesTheDust\\bites_the_dust.mp4）自带的声音：1 = 播放，0 = 静音\r\n"
    "clip_audio=1\r\n"
    "\r\n"
    "[rewind]\r\n"
    "; 键盘：按住倒带，松开继续。Backspace、F1~F12、A~Z、0~9、Mouse4、Mouse5……或 none\r\n"
    "hotkey=%s\r\n"
    "; 手柄组合键：Cross Circle Square Triangle L1 R1 L2 R2 L3 R3 Up Down Left Right Share Options，或 none\r\n"
    "pad_hotkey=%s\r\n"
    "; 一次最多倒回的秒数\r\n"
    "max_seconds=%g\r\n"
    "; 倒放速度（倍）\r\n"
    "speed=%g\r\n"
    "\r\n"
    "[advanced]\r\n"
    "; 倒放画面的分辨率、每秒张数、显存上限（MB）\r\n"
    "capture_width=%d\r\n"
    "capture_height=%d\r\n"
    "capture_fps=%d\r\n"
    "vram_mb=%d\r\n"
    "; 回退点间隔（帧）：越小松手后回到的位置越准，但每个回退点会顿一下（约 35 毫秒）\r\n"
    "keyframe_interval=60\r\n"
    "; 内存上限（MB）：第一个回退点就要约 420 MB，最少 512\r\n"
    "memory_mb=768\r\n"
    "; 拍回退点时让工作线程停下的方式：1 = 那一帧临时单线程，0 = 不处理\r\n"
    "capture_thread_mode=1\r\n";

// 没有 BitesTheDust.ini：生成一份。旧版（mhw-rng 插件）的 btd.ini 里的设置搬过来
void CreateIni() {
    wchar_t old[MAX_PATH];
    std::swprintf(old, MAX_PATH, L"%lsmhw_rng\\btd.ini", PluginDir());
    const bool hasOld = GetFileAttributesW(old) != INVALID_FILE_ATTRIBUTES;
    wchar_t hk[64] = L"Backspace", pad[64] = L"R1+R2";
    float maxSec = 10.0f, speed = 1.75f;
    int cw = 640, ch = 360, cf = 20, vram = 192, enabled = 1;
    if (hasOld) {
        ReadStr(old, L"rewind", L"hotkey", hk, hk, 64);
        ReadStr(old, L"rewind", L"pad_hotkey", pad, pad, 64);
        maxSec = ReadFloat(old, L"rewind", L"max_seconds", maxSec, 1.0f, 30.0f);
        speed = ReadFloat(old, L"rewind", L"speed", speed, 0.25f, 8.0f);
        cw = ReadInt(old, L"rewind", L"capture_width", cw, 160, 1920);
        ch = ReadInt(old, L"rewind", L"capture_height", ch, 90, 1080);
        cf = ReadInt(old, L"rewind", L"capture_fps", cf, 5, 60);
        enabled = ReadInt(old, L"general", L"enabled", 1, 0, 1);
    }
    char hk8[64], pad8[64];
    Narrow(hk, hk8, sizeof hk8);
    Narrow(pad, pad8, sizeof pad8);
    char text[4096];
    const int n = std::snprintf(text, sizeof text, kTemplate, enabled, "horizon", hk8, pad8, maxSec, speed, cw, ch, cf,
                                vram);
    HANDLE h = CreateFileW(g_ini, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD w = 0;
    WriteFile(h, text, static_cast<DWORD>(n), &w, nullptr);
    CloseHandle(h);
    Log("[btd] config: created BitesTheDust.ini%s", hasOld ? " (settings carried over from mhw_rng\\btd.ini)" : "");
}

bool MTime(FILETIME& out) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExW(g_ini, GetFileExInfoStandard, &d)) return false;
    out = d.ftLastWriteTime;
    return true;
}

void Load(bool first) {
    Config c;
    const wchar_t* ini = g_ini;
    c.enabled = ReadInt(ini, L"general", L"enabled", 1, 0, 1) != 0;
    wchar_t buf[64];
    ReadStr(ini, L"general", L"style", L"horizon", buf, 64);
    c.style = ParseStyle(buf, Style::Horizon);
    ReadStr(ini, L"general", L"style_key", L"Delete", buf, 64);
    const unsigned sk = ParseKey(buf);
    if (sk == 0xFFFFFFFFu) {
        Log("[btd] config: unknown style_key, using Delete");
    } else {
        c.styleKey = sk;
        if (sk) Narrow(buf, c.styleKeyName, sizeof c.styleKeyName);
        else c.styleKeyName[0] = 0;
    }
    ReadStr(ini, L"general", L"language", L"auto", buf, 64);
    c.language = !_wcsicmp(buf, L"zh") ? 0 : !_wcsicmp(buf, L"en") ? 1 : !_wcsicmp(buf, L"ja") ? 2 : -1;
    c.volume = ReadInt(ini, L"general", L"volume", 80, 0, 100);
    c.clipAudio = ReadInt(ini, L"general", L"clip_audio", 1, 0, 1) != 0;

    ReadStr(ini, L"rewind", L"hotkey", L"Backspace", buf, 64);
    const unsigned vk = ParseKey(buf);
    if (vk == 0xFFFFFFFFu) {
        Log("[btd] config: unknown hotkey, using Backspace");
    } else {
        c.hotkey = vk;
        if (vk) Narrow(buf, c.hotkeyName, sizeof c.hotkeyName);
        else c.hotkeyName[0] = 0;
    }
    ReadStr(ini, L"rewind", L"pad_hotkey", L"R1+R2", buf, 64);
    const std::uint32_t pad = ParsePad(buf);
    if (pad == 0xFFFFFFFFu) {
        Log("[btd] config: unknown pad_hotkey, using R1+R2");
    } else {
        c.padMask = pad;
        if (pad) Narrow(buf, c.padName, sizeof c.padName);
        else c.padName[0] = 0;
    }
    c.padBlock = (kPadModifiers & ~c.padMask) | BlockFromBetterInq(c.padMask);
    c.maxRewindSec = ReadFloat(ini, L"rewind", L"max_seconds", c.maxRewindSec, 1.0f, 30.0f);
    c.reverseSpeed = ReadFloat(ini, L"rewind", L"speed", c.reverseSpeed, 0.25f, 8.0f);

    c.capWidth = ReadInt(ini, L"advanced", L"capture_width", c.capWidth, 160, 1920);
    c.capHeight = ReadInt(ini, L"advanced", L"capture_height", c.capHeight, 90, 1080);
    c.capHz = ReadInt(ini, L"advanced", L"capture_fps", c.capHz, 5, 60);
    c.vramMb = ReadInt(ini, L"advanced", L"vram_mb", c.vramMb, 32, 2048);
    c.keyIntervalF = ReadInt(ini, L"advanced", L"keyframe_interval", c.keyIntervalF, 5, 240);
    c.budgetMb = ReadInt(ini, L"advanced", L"memory_mb", c.budgetMb, 512, 4096);
    c.captureThreadMode = ReadInt(ini, L"advanced", L"capture_thread_mode", c.captureThreadMode, 0, 1);
    if (!first) {  // 显存、内存里的缓冲已经按旧值建好
        c.capWidth = g_cfg.capWidth;
        c.capHeight = g_cfg.capHeight;
        c.capHz = g_cfg.capHz;
        c.vramMb = g_cfg.vramMb;
        c.keyIntervalF = g_cfg.keyIntervalF;
        c.budgetMb = g_cfg.budgetMb;
        c.captureThreadMode = g_cfg.captureThreadMode;
    }
    g_cfg = c;
    char keys[96];
    HotkeyText(keys, sizeof keys);
    Log("[btd] config: %s, style %s (key %s), hotkey %s (block %05x), max %.1fs, speed %.2fx, volume %d, capture %dx%d@%d, "
        "keyframe %dF, memory %d MB, thread mode %d",
        c.enabled ? "on" : "off", StyleName(c.style), c.styleKey ? c.styleKeyName : "-", keys, c.padBlock, c.maxRewindSec, c.reverseSpeed, c.volume,
        c.capWidth, c.capHeight, c.capHz, c.keyIntervalF, c.budgetMb, c.captureThreadMode);
}

}  // namespace

const Config& Cfg() { return g_cfg; }

void ConfigInit() {
    std::swprintf(g_ini, MAX_PATH, L"%lsBitesTheDust.ini", PluginDir());
    if (GetFileAttributesW(g_ini) == INVALID_FILE_ATTRIBUTES) CreateIni();
    MTime(g_mtime);
    Load(true);
}

bool ConfigReloadIfChanged() {
    FILETIME t{};
    if (!MTime(t) || CompareFileTime(&t, &g_mtime) == 0) return false;
    g_mtime = t;
    Load(false);
    return true;
}

// 只改 [general] 里 style= 这一行的值，别的字节原样保留；没有这一行就补在 [general] 下面
void ConfigSetStyle(Style st) {
    g_cfg.style = st;
    const char* name = StyleName(st);
    HANDLE h = CreateFileW(g_ini, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    if (sz.QuadPart <= 0 || sz.QuadPart > (1 << 20)) {
        CloseHandle(h);
        return;
    }
    const DWORD n = static_cast<DWORD>(sz.QuadPart);
    char* src = new char[n + 1];
    DWORD rd = 0;
    const bool readOk = ReadFile(h, src, n, &rd, nullptr) && rd == n;
    CloseHandle(h);
    if (!readOk) {
        delete[] src;
        return;
    }
    src[n] = 0;
    // 找 [general] 段里的 style 键：valueBeg..valueEnd 是要替换的值（不含两边空白、行内注释和 \r\n）
    constexpr std::size_t kNone = static_cast<std::size_t>(-1);
    std::size_t afterHeader = kNone, valueBeg = 0, valueEnd = 0;
    bool inGeneral = false, found = false;
    for (std::size_t i = 0; i < n && !found;) {
        std::size_t e = i;
        while (e < n && src[e] != '\n') ++e;
        const std::size_t next = e < n ? e + 1 : n;
        std::size_t a = i;
        while (a < e && (src[a] == ' ' || src[a] == '\t')) ++a;
        if (a < e && src[a] == '[') {
            inGeneral = afterHeader == kNone && e - a >= 9 && _strnicmp(src + a, "[general]", 9) == 0;
            if (inGeneral) afterHeader = next;
        } else if (inGeneral && e - a > 5 && _strnicmp(src + a, "style", 5) == 0) {
            std::size_t k = a + 5;
            while (k < e && (src[k] == ' ' || src[k] == '\t')) ++k;
            if (k < e && src[k] == '=') {  // style_key 之类会在这里被排除
                ++k;
                while (k < e && (src[k] == ' ' || src[k] == '\t')) ++k;
                std::size_t v = k;
                while (v < e && src[v] != ';' && src[v] != '\r') ++v;
                while (v > k && (src[v - 1] == ' ' || src[v - 1] == '\t')) --v;
                valueBeg = k;
                valueEnd = v;
                found = true;
            }
        }
        i = next;
    }
    std::string out;
    if (found) {
        out.assign(src, valueBeg);
        out += name;
        out.append(src + valueEnd, n - valueEnd);
    } else if (afterHeader != kNone) {  // 紧跟在 [general] 那一行后面
        out.assign(src, afterHeader);
        if (!out.empty() && out.back() != '\n') out += "\r\n";
        out += "style=";
        out += name;
        out += "\r\n";
        out.append(src + afterHeader, n - afterHeader);
    } else {
        out.assign(src, n);
        if (!out.empty() && out.back() != '\n') out += "\r\n";
        out += "[general]\r\nstyle=";
        out += name;
        out += "\r\n";
    }
    delete[] src;
    wchar_t tmp[MAX_PATH];
    std::swprintf(tmp, MAX_PATH, L"%ls.tmp", g_ini);
    HANDLE w = CreateFileW(tmp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (w == INVALID_HANDLE_VALUE) return;
    DWORD wr = 0;
    const bool ok = WriteFile(w, out.data(), static_cast<DWORD>(out.size()), &wr, nullptr) && wr == out.size();
    CloseHandle(w);
    if (!ok || !MoveFileExW(tmp, g_ini, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp);
        Log("[btd] config: could not save style");
        return;
    }
    MTime(g_mtime);  // 自己写的，不用重读
    Log("[btd] style -> %s", name);
}

void HotkeyText(char* buf, std::size_t cap) {
    const bool key = g_cfg.hotkey != 0, pad = g_cfg.padMask != 0;
    if (key && pad) std::snprintf(buf, cap, "%s / %s", g_cfg.hotkeyName, g_cfg.padName);
    else if (key) std::snprintf(buf, cap, "%s", g_cfg.hotkeyName);
    else if (pad) std::snprintf(buf, cap, "%s", g_cfg.padName);
    else std::snprintf(buf, cap, "-");
}

}  // namespace btd
