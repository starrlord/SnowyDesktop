#include "Settings.h"

#include <appmodel.h>
#include <shellapi.h>
#include <chrono>
#include <system_error>
#include <thread>

#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Foundation.h>

namespace {

constexpr wchar_t kKey[] = L"Software\\snowystarr";
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
// Our value under kRunKey. It keeps the original name (not the display name):
// the installer writes and removes the same one, and existing entries use it.
constexpr wchar_t kRunValue[] = L"snowystarr";
// The Microsoft Store (MSIX) build starts with Windows through this startup
// task (installer/msix/AppxManifest.xml) instead: a packaged app's registry
// writes are virtualized, so Windows would never see a Run value.
constexpr wchar_t kStartupTaskId[] = L"SnowyDesktopStartup";
// Where Task Manager / Settings > Apps > Startup record "disabled" (the Run
// value itself stays). First byte odd (03, 07) = disabled.
constexpr wchar_t kApprovedKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";

Language gUiLanguage = DefaultLanguage();

bool ReadDword(const wchar_t* name, DWORD& out) {
    DWORD value = 0, size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, kKey, name, RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS)
        return false;
    out = value;
    return true;
}

void WriteDword(HKEY key, const wchar_t* name, DWORD value) {
    RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
}

template <typename T>
void Read(const wchar_t* name, T& field) {
    DWORD v;
    if (ReadDword(name, v)) field = static_cast<T>(static_cast<int32_t>(v));
}

void ReadBool(const wchar_t* name, bool& field) {
    DWORD v;
    if (ReadDword(name, v)) field = v != 0;
}

// Runs `f` (returning bool) on a fresh MTA thread and waits for it: the
// startup task calls block, which C++/WinRT forbids on the STA UI thread.
template <typename F>
bool OnMtaThread(F f) {
    bool result = false;
    try {
        std::thread([&] {
            try {
                winrt::init_apartment(winrt::apartment_type::multi_threaded);
            } catch (...) {
                return;
            }
            try {
                result = f();
            } catch (...) {
                result = false;  // e.g. the task is missing from the manifest
            }
            winrt::uninit_apartment();
        }).join();
    } catch (const std::system_error&) {
        return false;  // no thread
    }
    return result;
}

// Waits for a startup task call, but not forever: the UI thread is waiting too.
template <typename Op, typename T>
bool Await(const Op& op, T& result) {
    if (op.wait_for(std::chrono::seconds(2)) != winrt::Windows::Foundation::AsyncStatus::Completed) {
        op.Cancel();
        return false;
    }
    result = op.GetResults();
    return true;
}

bool IsEnabled(winrt::Windows::ApplicationModel::StartupTaskState state) {
    using winrt::Windows::ApplicationModel::StartupTaskState;
    return state == StartupTaskState::Enabled || state == StartupTaskState::EnabledByPolicy;
}

// Strands are stored as one binary value: a header, then each strand's monitor
// id, hooks and slack. Version 1:
//   u32 magic, u32 count; per strand: u32 id chars, id (UTF-16, no terminator),
//   u32 hooks, hooks x (f32 u, f32 v), (hooks - 1) x f32 slack.
constexpr uint32_t kStrandsMagic = 0x314C4453;  // "SDL1"
constexpr DWORD kStrandsMaxBytes = 1u << 20;

void PutU32(std::vector<BYTE>& out, uint32_t v) {
    const BYTE* p = reinterpret_cast<const BYTE*>(&v);
    out.insert(out.end(), p, p + 4);
}
void PutF32(std::vector<BYTE>& out, float v) {
    const BYTE* p = reinterpret_cast<const BYTE*>(&v);
    out.insert(out.end(), p, p + 4);
}

std::vector<BYTE> PackStrands(const std::vector<LightStrand>& strands) {
    std::vector<BYTE> out;
    PutU32(out, kStrandsMagic);
    PutU32(out, static_cast<uint32_t>(strands.size()));
    for (const LightStrand& s : strands) {
        PutU32(out, static_cast<uint32_t>(s.monitor.size()));
        const BYTE* id = reinterpret_cast<const BYTE*>(s.monitor.data());
        out.insert(out.end(), id, id + s.monitor.size() * sizeof(wchar_t));
        PutU32(out, static_cast<uint32_t>(s.hooks.size()));
        for (const LightHook& h : s.hooks) {
            PutF32(out, h.u);
            PutF32(out, h.v);
        }
        for (size_t i = 0; i + 1 < s.hooks.size(); ++i) PutF32(out, i < s.slack.size() ? s.slack[i] : kDefaultSlack);
    }
    return out;
}

// Reads what PackStrands wrote; anything malformed ends the list there.
std::vector<LightStrand> UnpackStrands(const BYTE* data, size_t size) {
    std::vector<LightStrand> out;
    size_t at = 0;
    auto u32 = [&](uint32_t& v) {
        if (size - at < 4) return false;
        memcpy(&v, data + at, 4);
        at += 4;
        return true;
    };
    auto f32 = [&](float& v) {
        if (size - at < 4) return false;
        memcpy(&v, data + at, 4);
        at += 4;
        return true;
    };
    uint32_t magic = 0, count = 0;
    if (!u32(magic) || magic != kStrandsMagic || !u32(count)) return out;
    for (uint32_t i = 0; i < count && i < static_cast<uint32_t>(kMaxStrands); ++i) {
        LightStrand s;
        uint32_t chars = 0, hooks = 0;
        if (!u32(chars) || chars > 1024 || size - at < chars * sizeof(wchar_t)) break;
        s.monitor.assign(reinterpret_cast<const wchar_t*>(data + at), chars);
        at += chars * sizeof(wchar_t);
        if (!u32(hooks) || hooks < 2 || hooks > static_cast<uint32_t>(kMaxHooks)) break;
        s.hooks.resize(hooks);
        bool ok = true;
        for (LightHook& h : s.hooks) ok = ok && f32(h.u) && f32(h.v);
        s.slack.resize(hooks - 1);
        for (float& k : s.slack) ok = ok && f32(k);
        if (!ok) break;
        out.push_back(std::move(s));
    }
    return out;
}

std::wstring ExePath() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        DWORD n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (n == 0) return {};
        if (n < path.size()) {
            path.resize(n);
            return path;
        }
        path.resize(path.size() * 2);
    }
}

}  // namespace

Language DefaultLanguage() {
    const LANGID lang = GetUserDefaultUILanguage();
    return PRIMARYLANGID(lang) == LANG_UKRAINIAN ? Language::Ukrainian : Language::English;
}

const wchar_t* LanguageName(Language lang) {
    switch (lang) {
    case Language::English: return L"English";
    case Language::Ukrainian: return L"Українська";
    default: return L"English";
    }
}

void SetUiLanguage(Language lang) {
    if (static_cast<int>(lang) < 0 || lang >= Language::Count) lang = Language::English;
    gUiLanguage = lang;
}

Language UiLanguage() { return gUiLanguage; }

const wchar_t* Tr(const wchar_t* en, const wchar_t* uk) {
    return gUiLanguage == Language::Ukrainian ? uk : en;
}

const wchar_t* FlakeKindName(FlakeKind k) {
    switch (k) {
    case FlakeKind::Dot: return Tr(L"Powder", L"Пороша");
    case FlakeKind::Soft: return Tr(L"Soft", L"М'який");
    case FlakeKind::Plus: return Tr(L"Cross", L"Хрестик");
    case FlakeKind::Asterisk: return Tr(L"Asterisk", L"Зірочка");
    case FlakeKind::Sparkle: return Tr(L"Sparkle", L"Іскорка");
    case FlakeKind::Dendrite: return Tr(L"Dendrite", L"Дендрит");
    case FlakeKind::Sectored: return Tr(L"Sectored plate", L"Секторна пластина");
    case FlakeKind::Fern: return Tr(L"Fern", L"Папороть");
    case FlakeKind::HexPlate: return Tr(L"Hex plate", L"Шестикутник");
    case FlakeKind::StellarPlate: return Tr(L"Stellar plate", L"Зірчаста пластина");
    case FlakeKind::Needle: return Tr(L"Needle star", L"Голчаста зірка");
    case FlakeKind::Twelve: return Tr(L"Twelve-branch", L"Дванадцятипроменева");
    case FlakeKind::Classic1: return Tr(L"Classic 1", L"Класична 1");
    case FlakeKind::Classic2: return Tr(L"Classic 2", L"Класична 2");
    case FlakeKind::Classic3: return Tr(L"Classic 3", L"Класична 3");
    case FlakeKind::Classic4: return Tr(L"Classic 4", L"Класична 4");
    case FlakeKind::Classic5: return Tr(L"Classic 5", L"Класична 5");
    case FlakeKind::Classic6: return Tr(L"Classic 6", L"Класична 6");
    case FlakeKind::Classic7: return Tr(L"Classic 7", L"Класична 7");
    case FlakeKind::Classic8: return Tr(L"Classic 8", L"Класична 8");
    default: return L"";
    }
}

const wchar_t* WindowSnowModeName(WindowSnowMode m) {
    switch (m) {
    case WindowSnowMode::Off: return Tr(L"Off", L"Вимк.");
    case WindowSnowMode::Active: return Tr(L"Active window", L"Активне вікно");
    case WindowSnowMode::All: return Tr(L"All windows", L"Усі вікна");
    default: return L"";
    }
}

const wchar_t* BulbTypeName(BulbType t) {
    switch (t) {
    case BulbType::Mini: return Tr(L"Mini", L"Міні");
    case BulbType::MiniLed: return Tr(L"Mini LED", L"Міні LED");
    case BulbType::WideLed: return Tr(L"Wide-angle LED", L"Ширококутна LED");
    case BulbType::C5: return Tr(L"C5 twinkle", L"C5 мерехтлива");
    case BulbType::C6: return Tr(L"C6 strawberry", L"C6 шишка");
    case BulbType::C7: return L"C7";
    case BulbType::C9: return L"C9";
    case BulbType::Globe: return Tr(L"Globe", L"Кулька");
    case BulbType::Bubble: return Tr(L"Bubble light", L"Бульбашкова");
    case BulbType::Candle: return Tr(L"Candle flicker", L"Свічка");
    default: return L"";
    }
}

const wchar_t* LightAnimationName(LightAnimation a) {
    switch (a) {
    case LightAnimation::Steady: return Tr(L"Steady", L"Постійно");
    case LightAnimation::Twinkle: return Tr(L"Twinkle", L"Мерехтіння");
    case LightAnimation::Pulse: return Tr(L"Pulse", L"Пульсація");
    case LightAnimation::Chase: return Tr(L"Chase", L"Бігучі");
    case LightAnimation::Alternate: return Tr(L"Alternate", L"По черзі");
    case LightAnimation::Waves: return Tr(L"Waves", L"Хвилі");
    case LightAnimation::Combination: return Tr(L"Combination", L"Комбінація");
    default: return L"";
    }
}

const wchar_t* LightColorsName(LightColors c) {
    switch (c) {
    case LightColors::Multicolor: return Tr(L"Multicolor", L"Кольорові");
    case LightColors::WarmWhite: return Tr(L"Warm white", L"Теплі білі");
    case LightColors::CoolWhite: return Tr(L"Cool white", L"Холодні білі");
    case LightColors::RedGreen: return Tr(L"Red & green", L"Червоно-зелені");
    case LightColors::BlueWhite: return Tr(L"Blue & white", L"Синьо-білі");
    case LightColors::Custom: return Tr(L"Custom", L"Власний");
    default: return L"";
    }
}

const wchar_t* WireColorName(WireColor w) {
    switch (w) {
    case WireColor::Green: return Tr(L"Green", L"Зелений");
    case WireColor::White: return Tr(L"White", L"Білий");
    case WireColor::Black: return Tr(L"Black", L"Чорний");
    default: return L"";
    }
}

void Settings::Sanitize() {
    flakeMask &= kAllFlakesMask;
    if (flakeMask == 0) flakeMask = kDefaultFlakeMask;
    amount = Clamp(amount, 0, 100);
    speed = Clamp(speed, 0, 100);
    wind = Clamp(wind, -100, 100);
    gusts = Clamp(gusts, 0, 100);
    size = Clamp(size, 0, 100);
    drift = Clamp(drift, 0, 200);
    if (static_cast<int>(windowSnow) < 0 || windowSnow >= WindowSnowMode::Count) windowSnow = WindowSnowMode::All;
    windowDrift = Clamp(windowDrift, 0, 100);
    windowShake = Clamp(windowShake, 0, 100);
    treeAmount = Clamp(treeAmount, 0, 100);
    snowmanAmount = Clamp(snowmanAmount, 0, 100);
    scenerySize = Clamp(scenerySize, 100, 300);
    if (static_cast<int>(color) < 0 || color >= SnowColor::Count) color = SnowColor::White;
    customColor &= 0x00FFFFFF;
    if (static_cast<int>(bulb) < 0 || bulb >= BulbType::Count) bulb = BulbType::C7;
    if (static_cast<int>(lightColors) < 0 || lightColors >= LightColors::Count) lightColors = LightColors::Multicolor;
    lightCustomColor &= 0x00FFFFFF;
    if (static_cast<int>(lightAnimation) < 0 || lightAnimation >= LightAnimation::Count)
        lightAnimation = LightAnimation::Twinkle;
    lightSpeed = Clamp(lightSpeed, 0, 100);
    lightSize = Clamp(lightSize, 0, 100);
    lightGlow = Clamp(lightGlow, 0, 100);
    if (static_cast<int>(wire) < 0 || wire >= WireColor::Count) wire = WireColor::Green;
    if (static_cast<int>(lightLayout) < 0 || lightLayout >= LightLayout::Count) lightLayout = LightLayout::AcrossTop;
    if (static_cast<int>(language) < 0 || language >= Language::Count) language = DefaultLanguage();
    // Strands: whole hooks on the screen, one slack per span, nothing degenerate.
    auto finite = [](float v) { return std::isfinite(v); };
    std::vector<LightStrand> kept;
    for (LightStrand& s : strands) {
        if (static_cast<int>(kept.size()) >= kMaxStrands) break;
        if (s.hooks.size() < 2 || s.monitor.empty()) continue;
        if (s.hooks.size() > static_cast<size_t>(kMaxHooks)) s.hooks.resize(kMaxHooks);
        for (LightHook& h : s.hooks) {
            h.u = finite(h.u) ? Saturate(h.u) : 0.5f;
            h.v = finite(h.v) ? Saturate(h.v) : 0.0f;
        }
        s.slack.resize(s.hooks.size() - 1, kDefaultSlack);
        for (float& k : s.slack) k = finite(k) ? Clamp(k, 0.0f, kMaxSlack) : kDefaultSlack;
        kept.push_back(std::move(s));
    }
    strands = std::move(kept);
    // Nothing hung (or nothing that survived): the drape across the top.
    if (strands.empty()) lightLayout = LightLayout::AcrossTop;
}

Settings LoadSettings() {
    Settings s;
    Read(L"FlakeMask", s.flakeMask);
    Read(L"Amount", s.amount);
    Read(L"Speed", s.speed);
    Read(L"Wind", s.wind);
    Read(L"Gusts", s.gusts);
    Read(L"Size", s.size);
    Read(L"Drift", s.drift);
    Read(L"WindowSnow", s.windowSnow);
    Read(L"WindowDrift", s.windowDrift);
    Read(L"WindowShake", s.windowShake);
    Read(L"Color", s.color);
    Read(L"CustomColor", s.customColor);
    ReadBool(L"Shadow", s.shadow);
    ReadBool(L"Mouse", s.mouse);
    ReadBool(L"PauseFullscreen", s.pauseFullscreen);
    ReadBool(L"AllMonitors", s.allMonitors);
    ReadBool(L"BehindWindows", s.behindWindows);
    ReadBool(L"Trees", s.trees);
    Read(L"TreeAmount", s.treeAmount);
    ReadBool(L"Snowmen", s.snowmen);
    Read(L"SnowmanAmount", s.snowmanAmount);
    Read(L"ScenerySize", s.scenerySize);
    ReadBool(L"Lights", s.lights);
    Read(L"LightBulb", s.bulb);
    Read(L"LightColors", s.lightColors);
    Read(L"LightCustomColor", s.lightCustomColor);
    Read(L"LightAnimation", s.lightAnimation);
    Read(L"LightSpeed", s.lightSpeed);
    Read(L"LightSize", s.lightSize);
    Read(L"LightGlow", s.lightGlow);
    Read(L"LightWire", s.wire);
    Read(L"LightLayout", s.lightLayout);
    DWORD bytes = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, kKey, L"LightStrands", RRF_RT_REG_BINARY, nullptr, nullptr, &bytes) ==
            ERROR_SUCCESS &&
        bytes > 0 && bytes <= kStrandsMaxBytes) {
        std::vector<BYTE> data(bytes);
        if (RegGetValueW(HKEY_CURRENT_USER, kKey, L"LightStrands", RRF_RT_REG_BINARY, nullptr, data.data(), &bytes) ==
            ERROR_SUCCESS)
            s.strands = UnpackStrands(data.data(), std::min<size_t>(bytes, data.size()));
    }
    ReadBool(L"Paused", s.paused);
    Read(L"Language", s.language);
    s.Sanitize();
    return s;
}

void SaveSettings(const Settings& s) {
    HKEY key;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return;
    WriteDword(key, L"FlakeMask", s.flakeMask);
    WriteDword(key, L"Amount", static_cast<DWORD>(s.amount));
    WriteDword(key, L"Speed", static_cast<DWORD>(s.speed));
    WriteDword(key, L"Wind", static_cast<DWORD>(s.wind));
    WriteDword(key, L"Gusts", static_cast<DWORD>(s.gusts));
    WriteDword(key, L"Size", static_cast<DWORD>(s.size));
    WriteDword(key, L"Drift", static_cast<DWORD>(s.drift));
    WriteDword(key, L"WindowSnow", static_cast<DWORD>(s.windowSnow));
    WriteDword(key, L"WindowDrift", static_cast<DWORD>(s.windowDrift));
    WriteDword(key, L"WindowShake", static_cast<DWORD>(s.windowShake));
    WriteDword(key, L"Color", static_cast<DWORD>(s.color));
    WriteDword(key, L"CustomColor", s.customColor);
    WriteDword(key, L"Shadow", s.shadow);
    WriteDword(key, L"Mouse", s.mouse);
    WriteDword(key, L"PauseFullscreen", s.pauseFullscreen);
    WriteDword(key, L"AllMonitors", s.allMonitors);
    WriteDword(key, L"BehindWindows", s.behindWindows);
    WriteDword(key, L"Trees", s.trees);
    WriteDword(key, L"TreeAmount", static_cast<DWORD>(s.treeAmount));
    WriteDword(key, L"Snowmen", s.snowmen);
    WriteDword(key, L"SnowmanAmount", static_cast<DWORD>(s.snowmanAmount));
    WriteDword(key, L"ScenerySize", static_cast<DWORD>(s.scenerySize));
    WriteDword(key, L"Lights", s.lights);
    WriteDword(key, L"LightBulb", static_cast<DWORD>(s.bulb));
    WriteDword(key, L"LightColors", static_cast<DWORD>(s.lightColors));
    WriteDword(key, L"LightCustomColor", s.lightCustomColor);
    WriteDword(key, L"LightAnimation", static_cast<DWORD>(s.lightAnimation));
    WriteDword(key, L"LightSpeed", static_cast<DWORD>(s.lightSpeed));
    WriteDword(key, L"LightSize", static_cast<DWORD>(s.lightSize));
    WriteDword(key, L"LightGlow", static_cast<DWORD>(s.lightGlow));
    WriteDword(key, L"LightWire", static_cast<DWORD>(s.wire));
    WriteDword(key, L"LightLayout", static_cast<DWORD>(s.lightLayout));
    const std::vector<BYTE> strands = PackStrands(s.strands);
    RegSetValueExW(key, L"LightStrands", 0, REG_BINARY, strands.data(), static_cast<DWORD>(strands.size()));
    WriteDword(key, L"Paused", s.paused);
    WriteDword(key, L"Language", static_cast<DWORD>(s.language));
    RegCloseKey(key);
}

bool IsPackaged() {
    static const bool packaged = [] {
        UINT32 length = 0;
        const LONG rc = GetCurrentPackageFullName(&length, nullptr);
        return rc == ERROR_INSUFFICIENT_BUFFER || rc == ERROR_SUCCESS;
    }();
    return packaged;
}

bool IsStartWithWindows() {
    if (IsPackaged()) {
        return OnMtaThread([] {
            using winrt::Windows::ApplicationModel::StartupTask;
            StartupTask task{nullptr};
            return Await(StartupTask::GetAsync(kStartupTaskId), task) && IsEnabled(task.State());
        });
    }
    wchar_t buf[MAX_PATH * 2];
    DWORD size = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS)
        return false;
    // Only report "on" when the entry points at this executable...
    std::wstring want = L"\"" + ExePath() + L"\"";
    if (_wcsicmp(buf, want.c_str()) != 0) return false;
    // ...and Windows hasn't been told to skip it.
    BYTE approved[16];
    DWORD approvedSize = sizeof(approved);
    if (RegGetValueW(HKEY_CURRENT_USER, kApprovedKey, kRunValue, RRF_RT_REG_BINARY, nullptr, approved,
                     &approvedSize) == ERROR_SUCCESS &&
        approvedSize >= 1 && (approved[0] & 1))
        return false;
    return true;
}

bool SetStartWithWindows(bool enable) {
    if (IsPackaged()) {
        bool disabledByUser = false;
        const bool ok = OnMtaThread([enable, &disabledByUser] {
            using winrt::Windows::ApplicationModel::StartupTask;
            using winrt::Windows::ApplicationModel::StartupTaskState;
            StartupTask task{nullptr};
            if (!Await(StartupTask::GetAsync(kStartupTaskId), task)) return false;
            if (!enable) {
                if (task.State() == StartupTaskState::EnabledByPolicy) return false;  // an administrator's call
                task.Disable();
                return true;
            }
            StartupTaskState state{};
            if (!Await(task.RequestEnableAsync(), state)) return false;
            disabledByUser = state == StartupTaskState::DisabledByUser;
            return IsEnabled(state);
        });
        // Turned off in Settings > Apps > Startup or Task Manager: only the user
        // can turn it back on, there, so take them to that page.
        if (disabledByUser) ShellExecuteW(nullptr, L"open", L"ms-settings:startupapps", nullptr, nullptr, SW_SHOWNORMAL);
        return ok;
    }
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS) return false;
    LSTATUS st;
    if (enable) {
        std::wstring cmd = L"\"" + ExePath() + L"\"";
        st = RegSetValueExW(key, kRunValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(cmd.c_str()),
                            static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        st = RegDeleteValueW(key, kRunValue);
        if (st == ERROR_FILE_NOT_FOUND) st = ERROR_SUCCESS;
    }
    RegCloseKey(key);
    // Clear any "disabled" mark so turning it on here really turns it on.
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kApprovedKey, kRunValue);
    return st == ERROR_SUCCESS;
}

const Preset kAmountPresets[5] = {
    {L"Flurries", L"Пороша", 12}, {L"Light", L"Легкий", 30}, {L"Moderate", L"Помірний", 45},
    {L"Heavy", L"Рясний", 70},    {L"Blizzard", L"Завірюха", 100},
};
const Preset kSpeedPresets[3] = {
    {L"Slow", L"Повільно", 20}, {L"Normal", L"Нормально", 50}, {L"Fast", L"Швидко", 80},
};
const Preset kWindPresets[5] = {
    {L"Windy ←", L"Вітряно ←", -70}, {L"Breeze ←", L"Вітерець ←", -15}, {L"Calm", L"Штиль", 0},
    {L"Breeze →", L"Вітерець →", 15}, {L"Windy →", L"Вітряно →", 70},
};
const Preset kDriftPresets[5] = {
    {L"Off", L"Вимк.", 0}, {L"Dusting", L"Припорошено", 25}, {L"Drifts", L"Замети", 55},
    {L"Deep", L"Глибокі", 90}, {L"Snowbanks", L"Кучугури", 200},
};
const Preset kWindowDriftPresets[4] = {
    {L"Dusting", L"Трохи", 20}, {L"Moderate", L"Помірно", 50}, {L"Deep", L"Глибоко", 75}, {L"Heavy", L"Багато", 100},
};
const Preset kWindowShakePresets[4] = {
    {L"Sticks tight", L"Тримається", 15}, {L"Normal", L"Нормально", 55},
    {L"Loose", L"Легко", 80},             {L"Very loose", L"Дуже легко", 100},
};
const Preset kTreePresets[4] = {
    {L"A few trees", L"Кілька ялинок", 10}, {L"Some trees", L"Трохи ялинок", 35},
    {L"Lots of trees", L"Багато ялинок", 65}, {L"A forest", L"Цілий ліс", 100},
};
const Preset kSnowmanPresets[4] = {
    {L"One snowman", L"Один сніговик", 0}, {L"Some snowmen", L"Кілька сніговиків", 35},
    {L"Lots of snowmen", L"Багато сніговиків", 65}, {L"A crowd of snowmen", L"Цілий натовп", 100},
};
const Preset kLightSpeedPresets[3] = {
    {L"Slow", L"Повільно", 20}, {L"Normal", L"Нормально", 50}, {L"Fast", L"Швидко", 80},
};
const Preset kSceneryPresets[5] = {
    {L"Normal", L"Звичайний", 100}, {L"125%", L"125%", 125}, {L"150%", L"150%", 150},
    {L"200%", L"200%", 200},        {L"300%", L"300%", 300},
};
