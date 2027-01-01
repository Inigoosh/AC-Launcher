#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <shlobj.h>
#include <wincodec.h>
#include <wininet.h>
#include <sstream>
#include <commdlg.h>
#pragma comment(lib, "comdlg32")
#include <atomic>
#include <thread>
#include "miniz.h"
#pragma comment(lib, "wininet")
#pragma comment(lib, "advapi32")
#pragma comment(lib, "user32")
#include <map>
#include <list>
#pragma comment(lib, "windowscodecs")
#include <algorithm>
#include <cstdio>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <set>
#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"
namespace fs = std::filesystem;
using List = std::vector<std::string>;
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

static ID3D11Device* dev; static ID3D11DeviceContext* ctx;
static IDXGISwapChain* swap; static ID3D11RenderTargetView* rtv;
static ID3D11Texture2D* lastFrame;  // copy of what is on screen
static fs::path root, exeDir;
static List cars, skins, tracks, layouts;
static bool isScreen = false;  // true in the child that draws the launcher
static std::string car, skin, track, layout, status;
static char driver[64] = "Driver";
static int hotlap = 0;

static List dirs(const fs::path& p) {
    List out; std::error_code ec;
    for (fs::directory_iterator it(p, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_directory(ec)) out.push_back(it->path().filename().u8string());
    std::sort(out.begin(), out.end());
    return out;
}
static std::string first(const List& l) { return l.empty() ? "" : l[0]; }
static void loadSkins() { skins = car.empty() ? List() : dirs(root / "content/cars" / fs::u8path(car) / "skins"); skin = first(skins); }
static void loadLayouts() {
    layouts.clear();
    fs::path ui = root / "content/tracks" / fs::u8path(track) / "ui";
    if (!track.empty()) for (auto& d : dirs(ui)) if (fs::exists(ui / fs::u8path(d) / "ui_track.json")) layouts.push_back(d);
    layout = first(layouts);
}
static void refresh() {
    cars = dirs(root / "content/cars"); car = first(cars); loadSkins();
    tracks = dirs(root / "content/tracks"); track = first(tracks); loadLayouts();
}
static float ui = 1;
static ImVec2 Z(float x, float y) { return ImVec2(x * ui, y * ui); }
// Gives the Windows/Wine file window a set size: 42% x 69% of the screen
struct SizedDialog {
    static HHOOK& hook() { static HHOOK h = nullptr; return h; }
    static bool& done() { static bool d = false; return d; }
    static LRESULT CALLBACK proc(int code, WPARAM w, LPARAM l) {
        wchar_t cls[16] = L"";
        if (code == HCBT_ACTIVATE && !done() && GetClassNameW((HWND)w, cls, 16) && !wcscmp(cls, L"#32770")) {
            done() = true;
            HWND owner = GetWindow((HWND)w, GW_OWNER); RECT r;
            if (!owner || !GetWindowRect(owner, &r)) SystemParametersInfoW(SPI_GETWORKAREA, 0, &r, 0);
            SetWindowPos((HWND)w, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return CallNextHookEx(hook(), code, w, l);
    }
    SizedDialog() { done() = false; hook() = SetWindowsHookExW(WH_CBT, proc, nullptr, GetCurrentThreadId()); }
    ~SizedDialog() { if (hook()) UnhookWindowsHookEx(hook()); hook() = nullptr; }
};
static void pickFolder(HWND hwnd) {
    SizedDialog sized;
    BROWSEINFOW bi = {}; bi.hwndOwner = hwnd; bi.lpszTitle = L"Folder that contains acs.exe";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE id = SHBrowseForFolderW(&bi);
    if (!id) return;
    wchar_t p[MAX_PATH];
    if (SHGetPathFromIDListW(id, p)) { root = p; std::ofstream(exeDir / "ac_path.txt") << root.u8string(); refresh(); }
    CoTaskMemFree(id);
}
static std::atomic<bool> busy{false};
static void wineOverride();
static bool keepOpen() { std::error_code ec; return fs::exists(exeDir / "keep_open.txt", ec); }
struct Find { DWORD pid; bool found; };
static BOOL CALLBACK findWindowOf(HWND h, LPARAM p) {
    Find* f = (Find*)p; DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == f->pid && IsWindowVisible(h)) f->found = true;
    return TRUE;
}
static void waitForGame(HANDLE game) {  // also ends a game that hangs after its window has closed
    bool seen = false; int gone = 0;
    while (WaitForSingleObject(game, 1000) == WAIT_TIMEOUT) {
        Find f{ GetProcessId(game), false };
        EnumWindows(findWindowOf, (LPARAM)&f);
        if (f.found) { seen = true; gone = 0; }
        else if (seen && ++gone >= 15) { TerminateProcess(game, 0); WaitForSingleObject(game, 5000); break; }
    }
}
static bool start(const fs::path& exe, const std::wstring& args, const fs::path& dir, HANDLE* process) {
    std::wstring cmd = L"\"" + exe.wstring() + L"\"" + args;
    STARTUPINFOW si = {}; si.cb = sizeof(si); PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi)) return false;
    CloseHandle(pi.hThread);
    if (process) *process = pi.hProcess; else CloseHandle(pi.hProcess);
    return true;
}
static int penalties = 1, hour = 12, ambient = 26, road = 32, grip = 95, opponents = 5, laps = 5;
static std::string weather = "3_clear";
static int sessionMin = 60;  // length of practice, hot lap and drift
static int spawn = 0;  // 0 pit, 1 start line, 2 hot lap start
static void saveChoices() {
    std::ofstream(exeDir / "last.txt") << driver << "\n" << car << "\n" << skin << "\n" << track << "\n" << layout << "\n" << hotlap << "\n"
        << penalties << " " << hour << " " << ambient << " " << road << " " << grip << " " << opponents << " " << laps << "\n" << weather << "\n" << spawn << "\n" << sessionMin << "\n";
}
static void loadChoices() {
    std::ifstream in(exeDir / "last.txt");
    std::string name, c, sk, t, l, mode;
    if (!std::getline(in, name)) return;
    std::snprintf(driver, sizeof(driver), "%s", name.c_str());
    std::getline(in, c); std::getline(in, sk); std::getline(in, t); std::getline(in, l); std::getline(in, mode);
    auto has = [](const List& list, const std::string& v) { return std::find(list.begin(), list.end(), v) != list.end(); };
    if (has(cars, c)) { car = c; loadSkins(); if (has(skins, sk)) skin = sk; }
    if (has(tracks, t)) { track = t; loadLayouts(); if (has(layouts, l)) layout = l; }
    hotlap = std::clamp(std::atoi(mode.c_str()), 0, 4);
    in >> penalties >> hour >> ambient >> road >> grip >> opponents >> laps >> std::ws;
    if (in) {
        std::getline(in, weather);
        std::string sp; if (std::getline(in, sp)) spawn = std::clamp(std::atoi(sp.c_str()), 0, 2);
    }
    else { penalties = 1; hour = 12; ambient = 26; road = 32; grip = 95; opponents = 5; laps = 5; }
    int mins = 0;
    if (in >> mins && mins >= 1 && mins <= 1440) sessionMin = mins;
}
static fs::path cfgDir();
static std::string repairControls(bool force);
static std::wstring wide(const char* s);
static void launch() {
    repairControls(false);
    saveChoices();
    std::error_code ec;
    if (!fs::exists(root / "acs.exe") || car.empty() || track.empty()) { status = "Pick the game folder, a car and a track."; return; }
    wchar_t docs[MAX_PATH];
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, 0, docs))) { status = "Documents folder not found."; return; }
    fs::path cfg = fs::path(docs) / "Assetto Corsa" / "cfg", ini = cfg / "race.ini";
    fs::create_directories(cfg, ec);
    fs::copy_file(ini, cfg / "race.ini.bak", fs::copy_options::overwrite_existing, ec);
    bool ok = true;
    auto put = [&](const wchar_t* s, const wchar_t* k, const std::string& v) {
        ok = WritePrivateProfileStringW(s, k, fs::u8path(v).wstring().c_str(), ini.c_str()) && ok;
    };
    for (int i = 1; i < 32; i++) WritePrivateProfileStringW((L"CAR_" + std::to_wstring(i)).c_str(), nullptr, nullptr, ini.c_str());
    for (int i = 1; i < 8; i++) WritePrivateProfileStringW((L"SESSION_" + std::to_wstring(i)).c_str(), nullptr, nullptr, ini.c_str());
    put(L"HEADER", L"VERSION", "2");
    put(L"REMOTE", L"ACTIVE", "0"); put(L"REPLAY", L"ACTIVE", "0"); put(L"BENCHMARK", L"ACTIVE", "0");
    put(L"RACE", L"MODEL", car); put(L"RACE", L"SKIN", skin); put(L"RACE", L"TRACK", track);
    put(L"RACE", L"CONFIG_TRACK", layout); 
    put(L"CAR_0", L"MODEL", "-"); put(L"CAR_0", L"SKIN", skin); put(L"CAR_0", L"DRIVER_NAME", driver);
    static const char* names[] = { "Practice", "Hot lap", "Quick Race", "Drift", "Drag" };
    static const char* types[] = { "1", "4", "3", "6", "7" };
    put(L"SESSION_0", L"NAME", names[hotlap]); put(L"SESSION_0", L"TYPE", types[hotlap]);
    put(L"SESSION_0", L"DURATION_MINUTES", hotlap == 2 || hotlap == 4 ? std::string("0") : std::to_string(sessionMin));
    static const char* spawns[] = { "PIT", "START", "HOTLAP_START" };
    put(L"SESSION_0", L"SPAWN_SET", hotlap == 2 || hotlap == 4 ? "START" : spawns[spawn]);  // races start on the grid
    int rivals = hotlap == 2 ? opponents : hotlap == 4 ? 1 : 0;
    put(L"RACE", L"CARS", std::to_string(rivals + 1));
    for (int i = 1; i <= rivals; i++) {
        std::wstring sec = L"CAR_" + std::to_wstring(i);
        put(sec.c_str(), L"MODEL", car); put(sec.c_str(), L"SKIN", skin);
        put(sec.c_str(), L"DRIVER_NAME", "AI " + std::to_string(i)); put(sec.c_str(), L"AI_LEVEL", "90");
    }
    if (hotlap == 2) {
        put(L"RACE", L"RACE_LAPS", std::to_string(laps)); put(L"SESSION_0", L"LAPS", std::to_string(laps));
        put(L"SESSION_0", L"STARTING_POSITION", std::to_string(rivals + 1));
    }
    if (hotlap == 4) put(L"SESSION_0", L"MATCHES", "3");
    put(L"RACE", L"PENALTIES", penalties ? "1" : "0");
    put(L"LIGHTING", L"SUN_ANGLE", std::to_string(-80 + (hour - 8) * 16));
    put(L"WEATHER", L"NAME", weather);
    put(L"TEMPERATURE", L"AMBIENT", std::to_string(ambient)); put(L"TEMPERATURE", L"ROAD", std::to_string(road));
    put(L"DYNAMIC_TRACK", L"SESSION_START", std::to_string(grip)); put(L"DYNAMIC_TRACK", L"RANDOMNESS", "0");
    put(L"DYNAMIC_TRACK", L"LAP_GAIN", "1"); put(L"DYNAMIC_TRACK", L"SESSION_TRANSFER", "100");
    if (!ok) { status = "Could not write race.ini."; return; }
    if (!fs::exists(root / "steam_appid.txt")) std::ofstream(root / "steam_appid.txt") << "244210";
    if (fs::exists(root / "dwrite.dll")) { wineOverride(); SetEnvironmentVariableW(L"WINEDLLOVERRIDES", L"dwrite=n,b"); }
    if (isScreen && !keepOpen() && !busy) TerminateProcess(GetCurrentProcess(), 42);  // 42 means "start the game"
    if (start(root / "acs.exe", L"", root, nullptr)) status = "Starting game...";
    else status = "Could not start acs.exe (error " + std::to_string(GetLastError()) + ").";
}
static bool column(const char* id, const List& items, std::string& sel, float w) {
    bool changed = false;
    ImGui::BeginChild(id, ImVec2(w, 0), ImGuiChildFlags_Borders);
    ImGui::TextDisabled("%s", id);
    ImGuiIO& io = ImGui::GetIO();
    if (ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) && ImGui::IsMouseDragging(0))
        ImGui::SetScrollY(ImGui::GetScrollY() - io.MouseDelta.y);
    for (auto& s : items)
        if (ImGui::Selectable(s.c_str(), s == sel, 0, Z(0, 34)) && io.MouseDragMaxDistanceSqr[0] < 100) { sel = s; changed = true; }
    ImGui::EndChild();
    return changed;
}
static ImVec4 RED(0.88f, 0.06f, 0.16f, 1);  // accent colour, changeable in Settings
static ImVec4 BACK(0.06f, 0.06f, 0.06f, 1), PANEL(0.12f, 0.13f, 0.17f, 1), INK(1, 1, 1, 1);
static int blurAmount = 0, glass = 0;  // wallpaper blur and see-through panels, in %
static ImU32 U(const ImVec4& c) { return ImGui::ColorConvertFloat4ToU32(c); }
static int page = 0, loaded = -1;
struct Set { int page; const char* label; const char* file; const char* sec; const char* key; int kind; float lo, hi; const char* def; std::string val; bool touched; };
// kind: 0 slider, 1 toggle, 2 choice (options in def, first is the default)
static std::vector<Set> sets = {
    {3, "Input method", "controls.ini", "HEADER", "INPUT_METHOD", 2, 0, 0, "KEYBOARD|X360|WHEEL"},
    {3, "Steering stick", "controls.ini", "X360", "STEER_THUMB", 2, 0, 0, "LEFT|RIGHT"},
    {3, "Steering gamma", "controls.ini", "X360", "STEER_GAMMA", 0, 1, 4, "2"},
    {3, "Steering filter", "controls.ini", "X360", "STEER_FILTER", 0, 0, 1, "0.6"},
    {3, "Speed sensitivity", "controls.ini", "X360", "SPEED_SENSITIVITY", 0, 0, 1, "0.5"},
    {3, "Deadzone", "controls.ini", "X360", "STEER_DEADZONE", 0, 0, 0.5f, "0.05"},
    {3, "Steering speed", "controls.ini", "X360", "STEER_SPEED", 0, 0, 1, "0.2"},
    {3, "Rumble", "controls.ini", "X360", "RUMBLE_INTENSITY", 0, 0, 1, "1"},
    {3, "Gas key", "controls.ini", "KEYBOARD", "GAS", 4, 0, 0, "0x26"},
    {3, "Brake key", "controls.ini", "KEYBOARD", "BRAKE", 4, 0, 0, "0x28"},
    {3, "Right key", "controls.ini", "KEYBOARD", "RIGHT", 4, 0, 0, "0x27"},
    {3, "Left key", "controls.ini", "KEYBOARD", "LEFT", 4, 0, 0, "0x25"},
    {3, "Minimum steering", "controls.ini", "KEYBOARD", "MINIMUM_STEERING", 0, 0, 1, "0"},
    {3, "Steering speed", "controls.ini", "KEYBOARD", "STEERING_SPEED", 0, 0, 5, "2.4"},
    {3, "Opposite direction speed", "controls.ini", "KEYBOARD", "STEERING_OPPOSITE_DIRECTION_SPEED", 0, 0, 5, "2.6"},
    {3, "Steering gain", "controls.ini", "KEYBOARD", "STEER_GAIN", 0, 0, 1, "0.18"},
    {3, "Return speed", "controls.ini", "KEYBOARD", "STEER_RESET_SPEED", 0, 0, 5, "0.4"},
    {3, "Lookahead points", "controls.ini", "KEYBOARD", "LOOKAHEAD_POINTS", 3, 0, 20, "6"},
    {3, "Mouse steering", "controls.ini", "KEYBOARD", "MOUSE_STEER", 1, 0, 0, "0"},
    {3, "Mouse gas and brake", "controls.ini", "KEYBOARD", "MOUSE_ACCELERATOR_BRAKE", 1, 0, 0, "0"},
    {3, "Mouse speed", "controls.ini", "KEYBOARD", "MOUSE_SPEED", 0, 0, 1, "0.1"},
    {4, "Width", "video.ini", "VIDEO", "WIDTH", 2, 0, 0, "1280|960|1600|1920"},
    {4, "Height", "video.ini", "VIDEO", "HEIGHT", 2, 0, 0, "720|540|900|1080"},
    {4, "Fullscreen", "video.ini", "VIDEO", "FULLSCREEN", 1, 0, 0, "1"},
    {4, "Vertical sync", "video.ini", "VIDEO", "VSYNC", 1, 0, 0, "0"},
    {4, "Anti-aliasing", "video.ini", "VIDEO", "AASAMPLES", 2, 0, 0, "2|1|4"},
    {4, "Anisotropic filtering", "video.ini", "VIDEO", "ANISOTROPIC", 2, 0, 0, "8|0|2|4|16"},
    {4, "Shadow size", "video.ini", "VIDEO", "SHADOW_MAP_SIZE", 2, 0, 0, "1024|-1|256|512|2048"},
    {4, "Refresh rate (Hz)", "video.ini", "VIDEO", "REFRESH", 2, 0, 0, "60|90|120|144"},
    {4, "World detail", "video.ini", "ASSETTOCORSA", "WORLD_DETAIL", 3, 0, 5, "3"},
    {4, "Smoke", "video.ini", "EFFECTS", "SMOKE", 3, 0, 5, "2"},
    {4, "Motion blur", "video.ini", "EFFECTS", "MOTION_BLUR", 3, 0, 12, "0"},
    {4, "Saturation", "video.ini", "SATURATION", "LEVEL", 3, 0, 200, "100"},
    {4, "Post-processing", "video.ini", "POST_PROCESS", "ENABLED", 1, 0, 0, "0"},
    {4, "PP quality", "video.ini", "POST_PROCESS", "QUALITY", 3, 0, 5, "2"},
    {4, "Glare", "video.ini", "POST_PROCESS", "GLARE", 3, 0, 5, "2"},
    {4, "Depth of field", "video.ini", "POST_PROCESS", "DOF", 3, 0, 5, "0"},
    {4, "FXAA", "video.ini", "POST_PROCESS", "FXAA", 1, 0, 0, "0"},
    {4, "Rays of God", "video.ini", "POST_PROCESS", "RAYS_OF_GOD", 1, 0, 0, "0"},
    {4, "Heat shimmer", "video.ini", "POST_PROCESS", "HEAT_SHIMMER", 1, 0, 0, "0"},
    {4, "PP filter", "video.ini", "POST_PROCESS", "FILTER", 2, 0, 0, "default"},
    {4, "HQ mirrors", "video.ini", "MIRROR", "HQ", 1, 0, 0, "0"},
    {4, "Mirror resolution", "video.ini", "MIRROR", "SIZE", 2, 0, 0, "512|0|256|1024"},
    {4, "Reflection resolution", "video.ini", "CUBEMAP", "SIZE", 5, 0, 0, "512"},
    {4, "Reflection faces per frame", "video.ini", "CUBEMAP", "FACES_PER_FRAME", 3, 0, 6, "1"},
    {4, "Reflection distance (m)", "video.ini", "CUBEMAP", "FARPLANE", 5, 0, 1000, "256"},
    {4, "Hide arms", "video.ini", "ASSETTOCORSA", "HIDE_ARMS", 1, 0, 0, "0"},
    {4, "Hide steering wheel", "video.ini", "ASSETTOCORSA", "HIDE_STEER", 1, 0, 0, "0"},
    {4, "Lock steering animation", "video.ini", "ASSETTOCORSA", "LOCK_STEER", 1, 0, 0, "0"},
    {9, "ABS (0 off, 1 factory, 2 on)", "assists.ini", "ASSISTS", "ABS", 2, 0, 0, "1|0|2"},
    {9, "Traction control (0 off, 1 factory, 2 on)", "assists.ini", "ASSISTS", "TRACTION_CONTROL", 2, 0, 0, "1|0|2"},
    {9, "Stability control", "assists.ini", "ASSISTS", "STABILITY_CONTROL", 3, 0, 100, "0"},
    {9, "Automatic shifting", "assists.ini", "ASSISTS", "AUTO_SHIFTER", 1, 0, 0, "0"},
    {9, "Automatic clutch", "assists.ini", "ASSISTS", "AUTO_CLUTCH", 1, 0, 0, "1"},
    {9, "Automatic throttle blip", "assists.ini", "ASSISTS", "AUTO_BLIP", 1, 0, 0, "1"},
    {9, "Automatic braking", "assists.ini", "ASSISTS", "AUTO_BRAKE", 1, 0, 0, "0"},
    {9, "Ideal racing line", "assists.ini", "ASSISTS", "IDEAL_LINE", 1, 0, 0, "0"},
    {9, "Visual damage", "assists.ini", "ASSISTS", "VISUALDAMAGE", 1, 0, 0, "1"},
    {9, "Mechanical damage (%)", "assists.ini", "ASSISTS", "DAMAGE", 3, 0, 100, "100"},
    {9, "Fuel consumption rate", "assists.ini", "ASSISTS", "FUEL_RATE", 0, 0, 5, "1"},
    {9, "Tyre wear rate", "assists.ini", "ASSISTS", "TYRE_WEAR", 0, 0, 5, "1"},
    {9, "Tyre blankets", "assists.ini", "ASSISTS", "TYRE_BLANKETS", 1, 0, 0, "0"},
    {9, "Slipstream effect", "assists.ini", "ASSISTS", "SLIPSTREAM", 0, 0, 5, "1"},
    {4, "Render distance (m)", "video.ini", "ASSETTOCORSA", "RENDER_DISTANCE", 5, 0, 0, ""},
    {5, "Master", "audio.ini", "LEVELS", "MASTER", 0, 0, 1, "1"},
    {5, "Engine", "audio.ini", "LEVELS", "ENGINE", 0, 0, 1, "1"},
    {5, "Tyres", "audio.ini", "LEVELS", "TYRES", 0, 0, 1, "1"},
    {5, "Surfaces", "audio.ini", "LEVELS", "SURFACES", 0, 0, 1, "1"},
    {5, "Wind", "audio.ini", "LEVELS", "WIND", 0, 0, 1, "1"},
    {4, "AA quality", "video.ini", "VIDEO", "AAQUALITY", 5, 0, 8, "0"},
    {4, "Frame cap (ms per frame, 0 = off)", "video.ini", "VIDEO", "FPS_CAP_MS", 0, 0.0f, 50.0f, "0.0"},
    {4, "Disable legacy HDR", "video.ini", "VIDEO", "DISABLE_LEGACY_HDR", 1, 0, 1, "0"},
    {4, "Smoke in mirrors", "video.ini", "EFFECTS", "RENDER_SMOKE_IN_MIRROR", 1, 0, 1, "0"},
    {5, "Opponents", "audio.ini", "LEVELS", "OPPONENTS", 0, 0.0f, 1.0f, "0.8"},
    {5, "Music", "audio.ini", "LEVELS", "MUSIC", 0, 0.0f, 1.0f, "0.5"},
    {5, "Menu sounds", "audio.ini", "LEVELS", "UISOUNDS", 0, 0.0f, 1.0f, "0.7"},
    {5, "Dirt under car", "audio.ini", "LEVELS", "DIRT_BOTTOM", 0, 0.0f, 1.0f, "1.0"},
    {5, "Skid sound entry point", "audio.ini", "SKIDS", "ENTRY_POINT", 5, 0, 200, "100"},
    {3, "Combine with keyboard (0/1)", "controls.ini", "ADVANCED", "COMBINE_WITH_KEYBOARD_CONTROL", 1, 0, 1, "0"},
    {3, "Steering lock (degrees)", "controls.ini", "STEER", "LOCK", 3, 40, 1440, "900"},
    {3, "Steering scale", "controls.ini", "STEER", "SCALE", 0, 0.1f, 2, "1"},
    {3, "Wheel steering gamma", "controls.ini", "STEER", "STEER_GAMMA", 0, 0.5f, 3, "1"},
    {3, "Wheel steering filter", "controls.ini", "STEER", "STEER_FILTER", 0, 0, 0.99f, "0"},
    {3, "Wheel speed sensitivity", "controls.ini", "STEER", "SPEED_SENSITIVITY", 0, 0, 1, "0"},
    {3, "Force feedback gain", "controls.ini", "STEER", "FF_GAIN", 0, 0, 2, "1"},
    {3, "Force feedback filter", "controls.ini", "STEER", "FILTER_FF", 0, 0, 0.99f, "0"},
    {3, "Force feedback damper", "controls.ini", "STEER", "FF_DAMPER", 0, 0, 1, "0"},
    {3, "Wheel device number", "controls.ini", "STEER", "JOY", 5, -1, 15, "-1"},
    {3, "Steering axis", "controls.ini", "STEER", "AXLE", 5, -1, 31, "-1"},
    {3, "Button debounce (ms)", "controls.ini", "STEER", "DEBOUNCING_MS", 5, 0, 500, "50"},
    {3, "Minimum force", "controls.ini", "FF_TWEAKS", "MIN_FF", 0, 0.0f, 0.5f, "0.05"},
    {3, "Centre boost gain", "controls.ini", "FF_TWEAKS", "CENTER_BOOST_GAIN", 0, 0.0f, 1.0f, "0.0"},
    {3, "Centre boost range", "controls.ini", "FF_TWEAKS", "CENTER_BOOST_RANGE", 0, 0.0f, 1.0f, "0.1"},
    {3, "Kerb effect", "controls.ini", "FF_ENHANCEMENT", "CURBS", 0, 0.0f, 2.0f, "0.4"},
    {3, "Road effect", "controls.ini", "FF_ENHANCEMENT", "ROAD", 0, 0.0f, 2.0f, "0.5"},
    {3, "Slip effect", "controls.ini", "FF_ENHANCEMENT", "SLIPS", 0, 0.0f, 2.0f, "0.0"},
    {3, "ABS effect", "controls.ini", "FF_ENHANCEMENT", "ABS", 0, 0.0f, 2.0f, "0.21"},
    {3, "Understeer effect (0/1)", "controls.ini", "FF_ENHANCEMENT_2", "UNDERSTEER", 1, 0, 1, "0"},
    {3, "Force feedback skip steps", "controls.ini", "FF_SKIP_STEPS", "VALUE", 5, 0, 8, "0"},
    {3, "Throttle device", "controls.ini", "THROTTLE", "JOY", 5, -1, 15, "-1"},
    {3, "Throttle axis", "controls.ini", "THROTTLE", "AXLE", 5, -1, 31, "-1"},
    {3, "Throttle axis min", "controls.ini", "THROTTLE", "MIN", 0, -1.0f, 1.0f, "-1.0"},
    {3, "Throttle axis max", "controls.ini", "THROTTLE", "MAX", 0, -1.0f, 1.0f, "1.0"},
    {3, "Brake device", "controls.ini", "BRAKES", "JOY", 5, -1, 15, "-1"},
    {3, "Brake axis", "controls.ini", "BRAKES", "AXLE", 5, -1, 31, "-1"},
    {3, "Brake axis min", "controls.ini", "BRAKES", "MIN", 0, -1.0f, 1.0f, "-1.0"},
    {3, "Brake axis max", "controls.ini", "BRAKES", "MAX", 0, -1.0f, 1.0f, "1.0"},
    {3, "Clutch device", "controls.ini", "CLUTCH", "JOY", 5, -1, 15, "-1"},
    {3, "Clutch axis", "controls.ini", "CLUTCH", "AXLE", 5, -1, 31, "-1"},
    {3, "Clutch axis min", "controls.ini", "CLUTCH", "MIN", 0, -1.0f, 1.0f, "-1.0"},
    {3, "Clutch axis max", "controls.ini", "CLUTCH", "MAX", 0, -1.0f, 1.0f, "1.0"},
    {3, "Handbrake device", "controls.ini", "HANDBRAKE", "JOY", 5, -1, 15, "-1"},
    {3, "Handbrake axis", "controls.ini", "HANDBRAKE", "AXLE", 5, -1, 31, "-1"},
    {3, "Handbrake axis min", "controls.ini", "HANDBRAKE", "MIN", 0, -1.0f, 1.0f, "-1.0"},
    {3, "Handbrake axis max", "controls.ini", "HANDBRAKE", "MAX", 0, -1.0f, 1.0f, "1.0"},
    {3, "Brake gamma", "controls.ini", "BRAKES", "GAMMA", 0, 1.0f, 4.0f, "2.4"},
    {3, "H-shifter on (0/1)", "controls.ini", "SHIFTER", "ACTIVE", 1, 0, 1, "0"},
    {3, "Shifter device", "controls.ini", "SHIFTER", "JOY", 5, -1, 15, "-1"},
    {3, "Gear 1 button", "controls.ini", "SHIFTER", "GEAR_1", 5, -1, 128, "-1"},
    {3, "Gear 2 button", "controls.ini", "SHIFTER", "GEAR_2", 5, -1, 128, "-1"},
    {3, "Gear 3 button", "controls.ini", "SHIFTER", "GEAR_3", 5, -1, 128, "-1"},
    {3, "Gear 4 button", "controls.ini", "SHIFTER", "GEAR_4", 5, -1, 128, "-1"},
    {3, "Gear 5 button", "controls.ini", "SHIFTER", "GEAR_5", 5, -1, 128, "-1"},
    {3, "Gear 6 button", "controls.ini", "SHIFTER", "GEAR_6", 5, -1, 128, "-1"},
    {3, "Gear 7 button", "controls.ini", "SHIFTER", "GEAR_7", 5, -1, 128, "-1"},
    {3, "Gear R button", "controls.ini", "SHIFTER", "GEAR_R", 5, -1, 128, "-1"},
    {3, "Gear up wheel device", "controls.ini", "GEARUP", "JOY", 5, -1, 15, "-1"},
    {3, "Gear up wheel button", "controls.ini", "GEARUP", "BUTTON", 5, -1, 128, "-1"},
    {3, "Gear down wheel device", "controls.ini", "GEARDN", "JOY", 5, -1, 15, "-1"},
    {3, "Gear down wheel button", "controls.ini", "GEARDN", "BUTTON", 5, -1, 128, "-1"},
    {3, "Handbrake wheel device", "controls.ini", "HANDBRAKE", "JOY", 5, -1, 15, "-1"},
    {3, "Handbrake wheel button", "controls.ini", "HANDBRAKE", "BUTTON", 5, -1, 128, "-1"},
    {3, "DRS wheel device", "controls.ini", "DRS", "JOY", 5, -1, 15, "-1"},
    {3, "DRS wheel button", "controls.ini", "DRS", "BUTTON", 5, -1, 128, "-1"},
    {3, "KERS wheel device", "controls.ini", "KERS", "JOY", 5, -1, 15, "-1"},
    {3, "KERS wheel button", "controls.ini", "KERS", "BUTTON", 5, -1, 128, "-1"},
    {3, "Brake bias forward wheel device", "controls.ini", "BALANCEUP", "JOY", 5, -1, 15, "-1"},
    {3, "Brake bias forward wheel button", "controls.ini", "BALANCEUP", "BUTTON", 5, -1, 128, "-1"},
    {3, "Brake bias back wheel device", "controls.ini", "BALANCEDN", "JOY", 5, -1, 15, "-1"},
    {3, "Brake bias back wheel button", "controls.ini", "BALANCEDN", "BUTTON", 5, -1, 128, "-1"},
    {3, "Starter wheel device", "controls.ini", "STARTER", "JOY", 5, -1, 15, "-1"},
    {3, "Starter wheel button", "controls.ini", "STARTER", "BUTTON", 5, -1, 128, "-1"},
    {3, "Headlights wheel device", "controls.ini", "ACTION_HEADLIGHTS", "JOY", 5, -1, 15, "-1"},
    {3, "Headlights wheel button", "controls.ini", "ACTION_HEADLIGHTS", "BUTTON", 5, -1, 128, "-1"},
    {3, "Horn wheel device", "controls.ini", "ACTION_HORN", "JOY", 5, -1, 15, "-1"},
    {3, "Horn wheel button", "controls.ini", "ACTION_HORN", "BUTTON", 5, -1, 128, "-1"},
    {3, "Camera wheel device", "controls.ini", "ACTION_CHANGE_CAMERA", "JOY", 5, -1, 15, "-1"},
    {3, "Camera wheel button", "controls.ini", "ACTION_CHANGE_CAMERA", "BUTTON", 5, -1, 128, "-1"},
    {3, "Look left wheel device", "controls.ini", "GLANCELEFT", "JOY", 5, -1, 15, "-1"},
    {3, "Look left wheel button", "controls.ini", "GLANCELEFT", "BUTTON", 5, -1, 128, "-1"},
    {3, "Look right wheel device", "controls.ini", "GLANCERIGHT", "JOY", 5, -1, 15, "-1"},
    {3, "Look right wheel button", "controls.ini", "GLANCERIGHT", "BUTTON", 5, -1, 128, "-1"},
    {3, "Look back wheel device", "controls.ini", "GLANCEBACK", "JOY", 5, -1, 15, "-1"},
    {3, "Look back wheel button", "controls.ini", "GLANCEBACK", "BUTTON", 5, -1, 128, "-1"},
    {3, "Celebrate wheel device", "controls.ini", "ACTION_CELEBRATE", "JOY", 5, -1, 15, "-1"},
    {3, "Celebrate wheel button", "controls.ini", "ACTION_CELEBRATE", "BUTTON", 5, -1, 128, "-1"},
    {3, "Claim wheel device", "controls.ini", "ACTION_CLAIM", "JOY", 5, -1, 15, "-1"},
    {3, "Claim wheel button", "controls.ini", "ACTION_CLAIM", "BUTTON", 5, -1, 128, "-1"},
    {3, "FFB post-processing (0/1)", "ff_post_process.ini", "HEADER", "ENABLED", 1, 0, 1, "0"},
    {3, "FFB gamma", "ff_post_process.ini", "GAMMA", "VALUE", 0, 0.1f, 2.0f, "0.5"},
    {4, "Camera mode", "video.ini", "CAMERA", "MODE", 2, 0, 0, "DEFAULT|TRIPLE"},
    {3, "FFB curve type", "ff_post_process.ini", "HEADER", "TYPE", 2, 0, 0, "GAMMA|LUT"},
    {3, "LUT file", "ff_post_process.ini", "LUT", "CURVE", 2, 0, 0, "crazy1.lut"},
};
static fs::path cfgDir() {
    wchar_t docs[MAX_PATH];
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, 0, docs))) return fs::path();
    return fs::path(docs) / "Assetto Corsa" / "cfg";
}
static std::wstring wide(const char* s) { return fs::u8path(s).wstring(); }
static Set* waiting = nullptr;  // key binding that is listening
static bool visible(const Set& s) {
    if (s.page != page) return false;
    if (page != 3 || std::string(s.file) != "controls.ini" || std::string(s.sec) == "HEADER") return true;
    const std::string part = s.sec, what = s.key;
    if (part != "KEYBOARD" && part != "X360" && what != "KEY" && what != "XBOXBUTTON") return sets[0].val == "WHEEL";
    if (std::string(s.key) == "XBOXBUTTON") return sets[0].val == "X360";
    if (s.kind == 4) return sets[0].val == "KEYBOARD";
    if (sets[0].val != s.sec) return false;  // sets[0] is the input method
    std::string key = s.key;
    if (key == "MOUSE_SPEED" || key == "MOUSE_ACCELERATOR_BRAKE") {
        for (auto& m : sets) if (std::string(m.key) == "MOUSE_STEER") return m.val == "1";
    }
    return true;
}
static void addActions() {  // key and gamepad bindings, plus any others already in controls.ini
    static bool done = false;
    static std::list<std::string> text;  // keeps the strings alive
    if (done) return;
    done = true;
    auto keep = [](const std::string& v) { text.push_back(v); return text.back().c_str(); };
    static const char* actions[][3] = {
        {"Gear up", "GEARUP", "-1"}, {"Gear down", "GEARDN", "-1"}, {"Handbrake", "HANDBRAKE", "-1"}, {"Headlights", "ACTION_HEADLIGHTS", "0x4C"},
        {"Flash headlights", "ACTION_HEADLIGHTS_FLASH", "-1"}, {"Horn", "ACTION_HORN", "0x48"}, {"Change camera", "ACTION_CHANGE_CAMERA", "0x43"},
        {"Look left", "GLANCELEFT", "-1"}, {"Look right", "GLANCERIGHT", "-1"}, {"Look back", "GLANCEBACK", "-1"}, {"Starter", "STARTER", "-1"},
        {"DRS", "DRS", "-1"}, {"KERS", "KERS", "-1"}, {"Brake balance forward", "BALANCEUP", "-1"}, {"Brake balance back", "BALANCEDN", "-1"},
        {"Celebrate", "ACTION_CELEBRATE", "-1"}, {"Hide damage", "HIDE_DAMAGE", "-1"}, {"ABS up", "ABSUP", "-1"}, {"ABS down", "ABSDN", "-1"}, {"Traction up", "TCUP", "-1"}, {"Traction down", "TCDN", "-1"}, {"Turbo up", "TURBOUP", "-1"}, {"Turbo down", "TURBODN", "-1"}, {"Engine brake up", "ENGINE_BRAKE_UP", "-1"}, {"Engine brake down", "ENGINE_BRAKE_DN", "-1"}, {"MGU-K delivery up", "MGUK_DELIVERY_UP", "-1"}, {"MGU-K delivery down", "MGUK_DELIVERY_DN", "-1"}, {"MGU-K recovery up", "MGUK_RECOVERY_UP", "-1"}, {"MGU-K recovery down", "MGUK_RECOVERY_DN", "-1"}, {"MGU-H mode", "MGUH_MODE", "-1"}, {"ABS", "ABS", "-1"}, {"Traction control", "TRACTION_CONTROL", "-1"}, {"Auto shifter", "AUTO_SHIFTER", "-1"}, {"Ideal line", "IDEAL_LINE", "-1"}, {"Toggle AI", "ACTIVATE_AI", "-1"}, {"Reset race", "RESET_RACE", "-1"}, {"Mouse steering", "MOUSE_STEERING", "-1"}, {"Hide apps", "HIDE_APPS", "-1"}, {"Show damage", "SHOW_DAMAGE", "-1"}, {"Driver names", "DRIVER_NAMES", "-1"}, {"Player car", "PLAYER_CAR", "-1"}, {"Next car", "NEXT_CAR", "-1"}, {"Previous car", "PREVIOUS_CAR", "-1"}, {"Start replay", "START_REPLAY", "-1"}, {"Pause replay", "PAUSE_REPLAY", "-1"}, {"Fast forward", "FFWD", "-1"}, {"Rewind", "REV", "-1"}, {"Slow motion", "SLOWMO", "-1"}, {"Next lap", "NEXT_LAP", "-1"}, {"Previous lap", "PREVIOUS_LAP", "-1"} };
    std::vector<std::string> have;
    for (auto& a : actions) {
        have.push_back(a[1]);
        sets.push_back({3, keep(std::string(a[0]) + " key"), "controls.ini", a[1], "KEY", 4, 0, 0, a[2]});
        sets.push_back({3, keep(std::string(a[0]) + " button"), "controls.ini", a[1], "XBOXBUTTON", 2, 0, 0,
            "-1|A|B|X|Y|LSHOULDER|RSHOULDER|DPAD_UP|DPAD_DOWN|DPAD_LEFT|DPAD_RIGHT|BACK"});
    }
    static wchar_t names[8192];
    fs::path ini = cfgDir() / "controls.ini";
    GetPrivateProfileSectionNamesW(names, 8192, ini.c_str());
    for (wchar_t* n = names; *n; n += wcslen(n) + 1) {
        std::string sec = fs::path(n).u8string();
        wchar_t v[32];
        GetPrivateProfileStringW(n, L"KEY", L"", v, 32, ini.c_str());
        if (!v[0] || std::find(have.begin(), have.end(), sec) != have.end()) continue;
        const char* kept = keep(sec);
        sets.push_back({3, kept, "controls.ini", kept, "KEY", 4, 0, 0, "-1"});
    }
}
static void loadSets() {
    if (page == 3) addActions();
    waiting = nullptr;
    for (auto& s : sets) if (s.page == page) {
        wchar_t buf[128];
        GetPrivateProfileStringW(wide(s.sec).c_str(), wide(s.key).c_str(), L"", buf, 128, (cfgDir() / s.file).c_str());
        std::string v = fs::path(buf).u8string();
        v = v.substr(0, v.find(';'));
        v.erase(v.find_last_not_of(" \t") + 1);
        std::string d = s.def;
        s.val = v.empty() ? d.substr(0, d.find('|')) : v;
        s.touched = false;
    }
    loaded = page;
}
static bool shadowBias(bool off) {  // false if there was nothing to change
    std::error_code ec;
    fs::path ini = root / "system/cfg/graphics.ini", bak = root / "system/cfg/graphics.ini.shadowbak";
    if (!off) {
        if (!fs::exists(bak, ec)) return true;
        fs::copy_file(bak, ini, fs::copy_options::overwrite_existing, ec);
        if (!ec) fs::remove(bak, ec);
        return !ec;
    }
    std::ifstream in(ini); std::string line, out; bool found = false;
    while (std::getline(in, line)) {
        if (line.rfind("SHADOW_MAP_BIAS", 0) == 0 && line.find('=') != std::string::npos) {
            line = line.substr(0, line.find('=')) + "=1.000000"; found = true;
        }
        out += line + "\n";
    }
    in.close();
    if (!found) return false;
    if (!fs::exists(bak, ec)) fs::copy_file(ini, bak, ec);
    if (ec) return false;
    std::ofstream o(ini); o << out;
    return o.good();
}
static void apply() {
    std::error_code ec;
    fs::path dir = cfgDir();
    if (dir.empty()) { status = "Documents folder not found."; return; }
    fs::create_directories(dir, ec);
    bool ok = true;
    for (auto& s : sets) if (s.page == page && s.touched) {
        fs::path f = dir / s.file, bak = f; bak += ".bak";
        if (!fs::exists(bak)) fs::copy_file(f, bak, ec);
        ok = WritePrivateProfileStringW(wide(s.sec).c_str(), wide(s.key).c_str(), wide(s.val.c_str()).c_str(), f.c_str()) && ok;
    }
    for (auto& s : sets) if (s.page == page && s.touched && std::string(s.key) == "REFRESH")
        ok = WritePrivateProfileStringW(L"REFRESH", L"VALUE", wide(s.val.c_str()).c_str(), (dir / s.file).c_str()) && ok;
    status = ok ? "Saved." : "Could not save.";
    if (ok && page == 4) for (auto& s : sets) if (std::string(s.key) == "SHADOW_MAP_SIZE" && !shadowBias(s.val == "-1"))
        status = "Saved, but graphics.ini could not be changed.";
    loaded = -1;
}
static void heading(const char* t) { ImGui::SetWindowFontScale(1.6f); ImGui::TextUnformatted(t); ImGui::SetWindowFontScale(1); }
static bool primary(const char* label, ImVec2 size) {
    ImGui::PushStyleColor(ImGuiCol_Button, RED);
    bool hit = ImGui::Button(label, size);
    ImGui::PopStyleColor();
    return hit;
}
static void combo(const char* label, const List& items, std::string& sel) {
    ImGui::TextDisabled("%s", label);
    ImGui::PushID(label); ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##c", sel.c_str())) {
        for (auto& s : items) if (ImGui::Selectable(s.c_str(), s == sel, 0, Z(0, 30))) sel = s;
        ImGui::EndCombo();
    }
    ImGui::PopID();
}
struct Tex { ID3D11ShaderResourceView* view = nullptr; UINT w = 0, h = 0; };
static void soften(std::vector<BYTE>& px, UINT& w, UINT& h, int amount) {  // shrink to a quarter, then box blur
    UINT nw = (std::max)(1u, w / 4), nh = (std::max)(1u, h / 4);
    std::vector<BYTE> a((size_t)nw * nh * 4), b;
    for (UINT y = 0; y < nh; y++) for (UINT x = 0; x < nw; x++)
        for (int c = 0; c < 4; c++) a[((size_t)y * nw + x) * 4 + c] = px[((size_t)(y * h / nh) * w + x * w / nw) * 4 + c];
    b = a;
    int r = (std::max)(1, amount / 3);
    for (int pass = 0; pass < 4; pass++) {  // across, down, across, down
        bool down = pass % 2 != 0;
        int lines = down ? nw : nh, len = down ? nh : nw;
        size_t step = down ? nw : 1, next = down ? 1 : nw;
        for (int l = 0; l < lines; l++) for (int c = 0; c < 4; c++) {
            auto at = [&](int i) { return (l * next + (size_t)(std::min)(len - 1, (std::max)(0, i)) * step) * 4 + c; };
            int sum = 0;
            for (int i = -r; i <= r; i++) sum += a[at(i)];
            for (int i = 0; i < len; i++) { b[at(i)] = (BYTE)(sum / (2 * r + 1)); sum += a[at(i + r + 1)] - a[at(i - r)]; }
        }
        a = b;
    }
    px = a; w = nw; h = nh;
}
static Tex texture(const fs::path& p, int blur = 0) {  // loads once, then cached
    static std::map<std::wstring, Tex> cache;
    const std::wstring key = p.wstring() + L"?" + std::to_wstring(blur);
    auto found = cache.find(key);
    if (found != cache.end()) return found->second;
    Tex t; IWICImagingFactory* f = nullptr; IWICBitmapDecoder* d = nullptr; IWICBitmapFrameDecode* fr = nullptr; IWICFormatConverter* c = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
        SUCCEEDED(f->CreateDecoderFromFilename(p.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &d)) &&
        SUCCEEDED(d->GetFrame(0, &fr)) && SUCCEEDED(f->CreateFormatConverter(&c)) &&
        SUCCEEDED(c->Initialize(fr, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) {
        c->GetSize(&t.w, &t.h);
        if (t.w && t.h && t.w <= 4096 && t.h <= 4096) {
            std::vector<BYTE> px((size_t)t.w * t.h * 4);
            if (SUCCEEDED(c->CopyPixels(nullptr, t.w * 4, (UINT)px.size(), px.data()))) {
                if (blur > 0) soften(px, t.w, t.h, blur);
                D3D11_TEXTURE2D_DESC td = {}; td.Width = t.w; td.Height = t.h; td.MipLevels = td.ArraySize = 1;
                td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                D3D11_SUBRESOURCE_DATA data = { px.data(), t.w * 4, 0 };
                ID3D11Texture2D* tex = nullptr;
                if (SUCCEEDED(dev->CreateTexture2D(&td, &data, &tex))) { dev->CreateShaderResourceView(tex, nullptr, &t.view); tex->Release(); }
            }
        }
    }
    if (c) c->Release(); if (fr) fr->Release(); if (d) d->Release(); if (f) f->Release();
    cache[key] = t;
    return t;
}
static void outline(ImVec2 size) {  // the chosen layout's map, shown whole
    ImVec2 a = ImGui::GetCursorScreenPos();
    fs::path ui = root / "content/tracks" / fs::u8path(track) / "ui", file = ui / fs::u8path(layout) / "outline.png";
    std::error_code ec;
    if (!fs::exists(file, ec)) file = ui / "outline.png";
    Tex t = texture(file);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, ImVec2(a.x + size.x, a.y + size.y), IM_COL32(20, 21, 28, 255), 10);
    if (t.view) {
        float k = (std::min)(size.x / t.w, size.y / t.h) * 0.92f, w = t.w * k, h = t.h * k;
        ImVec2 at(a.x + (size.x - w) / 2, a.y + (size.y - h) / 2);
        dl->AddImage((ImTextureID)t.view, at, ImVec2(at.x + w, at.y + h));
    }
    ImGui::Dummy(size);
}
static void picture(const fs::path& p, ImVec2 size) {  // cropped to fill the box
    ImVec2 a = ImGui::GetCursorScreenPos(), b(a.x + size.x, a.y + size.y), u0(0, 0), u1(1, 1);
    Tex t = texture(p);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (t.view) {
        float have = (float)t.w / t.h, want = size.x / size.y;
        if (have > want) { u0.x = (1 - want / have) / 2; u1.x = 1 - u0.x; }
        else { u0.y = (1 - have / want) / 2; u1.y = 1 - u0.y; }
        dl->AddImageRounded((ImTextureID)t.view, a, b, u0, u1, IM_COL32_WHITE, 10);
    } else dl->AddRectFilled(a, b, IM_COL32(30, 33, 42, 255), 10);
    ImGui::Dummy(size);
}
static fs::path carImage() { return root / "content/cars" / fs::u8path(car) / "skins" / fs::u8path(skin) / "preview.jpg"; }
static fs::path trackImage() {
    fs::path ui = root / "content/tracks" / fs::u8path(track) / "ui";
    return (layout.empty() ? ui : ui / fs::u8path(layout)) / "preview.png";
}
static bool toggle(const char* id, bool* v) {
    ImVec2 p = ImGui::GetCursorScreenPos();
    bool hit = ImGui::InvisibleButton(id, ImVec2(64, 34));
    if (hit) *v = !*v;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + 64, p.y + 34), *v ? U(RED) : IM_COL32(60, 63, 72, 255), 17);
    dl->AddCircleFilled(ImVec2(p.x + (*v ? 47 : 17), p.y + 17), 13, IM_COL32_WHITE);
    return hit;
}
static void autofill(int height) {  // height 0 means the full screen size
    DEVMODEW dm = {}; dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) || !dm.dmPelsHeight) { status = "Could not read the screen size."; return; }
    int w = dm.dmPelsWidth, h = dm.dmPelsHeight;
    if (height && height < h) { w = (w * height / h) & ~1; h = height; }
    for (auto& s : sets) if (s.page == 4) {
        std::string key = s.key;
        if (key == "WIDTH") s.val = std::to_string(w);
        else if (key == "HEIGHT") s.val = std::to_string(h);
        else if (key == "FULLSCREEN") s.val = "1";
        else if (key == "REFRESH" && dm.dmDisplayFrequency > 1) s.val = std::to_string(dm.dmDisplayFrequency);
        else continue;
        s.touched = true;
    }
    status = std::to_string(w) + "x" + std::to_string(h) + " filled in. Tap Apply.";
}
static std::string group(const Set& s) {  // which tab a setting belongs to; "" shows on every tab
    std::string sec = s.sec, key = s.key;
    if (s.page == 3) {
        if (sec == "HEADER") return "";
        if (s.kind == 4 || key == "XBOXBUTTON") {
            auto in = [&](const char* list) { return std::string(list).find(" " + sec + " ") != std::string::npos; };
            if (in(" ACTION_CHANGE_CAMERA GLANCELEFT GLANCERIGHT GLANCEBACK HIDE_APPS IDEAL_LINE DRIVER_NAMES SHOW_DAMAGE HIDE_DAMAGE ACTION_CELEBRATE ACTION_CLAIM ")) return "View & UI";
            if (in(" START_REPLAY PAUSE_REPLAY FFWD REV SLOWMO NEXT_LAP PREVIOUS_LAP PLAYER_CAR NEXT_CAR PREVIOUS_CAR ")) return "Replay";
            if (in(" KEYBOARD GEARUP GEARDN HANDBRAKE STARTER MOUSE_STEERING ACTIVATE_AI RESET_RACE ")) return "Driving";
            return "Car";
        }
        if (key.rfind("MOUSE", 0) == 0 || key == "RUMBLE_INTENSITY") return "Mouse and rumble";
        return "Steering";
    }
    if (s.page == 9) {
        if (key == "ABS" || key == "TRACTION_CONTROL" || key == "STABILITY_CONTROL" || key == "IDEAL_LINE") return "Driving aids";
        if (key.rfind("AUTO_", 0) == 0) return "Automation";
        return "Damage and wear";
    }
    if (s.page == 4) {
        if (sec == "POST_PROCESS" || sec == "SATURATION" || sec == "EFFECTS") return "Effects";
        if (sec == "MIRROR" || sec == "CUBEMAP") return "Mirrors";
        if (sec == "ASSETTOCORSA") return "View";
        return "Display";
    }
    return "";
}
static void settingsPage(const char* title) {
    if (loaded != page) loadSets();
    if (page == 3) {
        ImGui::SameLine();
        if (ImGui::Button("Restore default controls")) { status = repairControls(true); loaded = -1; }
    }
    static std::string tab[10];
    List tabs;
    for (auto& s : sets) if (visible(s)) {
        std::string g = group(s);
        if (!g.empty() && std::find(tabs.begin(), tabs.end(), g) == tabs.end()) tabs.push_back(g);
    }
    std::string& cur = tab[page];
    if (!tabs.empty() && std::find(tabs.begin(), tabs.end(), cur) == tabs.end()) cur = tabs[0];
    for (size_t i = 0; i < tabs.size(); i++) {
        if (i % 4) ImGui::SameLine();
        if (cur == tabs[i] ? primary(tabs[i].c_str(), Z(180, 40)) : ImGui::Button(tabs[i].c_str(), Z(180, 40))) { cur = tabs[i]; waiting = nullptr; }
    }
    auto shown = [&](const Set& s) { return visible(s) && (group(s).empty() || group(s) == cur); };
    int count = 0; for (auto& s : sets) if (shown(s)) count++;
    float w = (ImGui::GetContentRegionAvail().x - 10) / 2;
    int n = 0;
    ImGui::BeginChild("left", ImVec2(w, -70), ImGuiChildFlags_Borders);
    for (auto& s : sets) if (shown(s)) {
        if (n++ == (count + 1) / 2) { ImGui::EndChild(); ImGui::SameLine(); ImGui::BeginChild("right", ImVec2(w, -70), ImGuiChildFlags_Borders); }
        ImGui::PushID(&s);
        ImGui::TextUnformatted(s.label);
        ImGui::SetNextItemWidth(-1);
        if (s.page == 9 && (s.kind == 0 || s.kind == 3) && std::string(s.key) != "STABILITY_CONTROL") {  // Assists: - and + buttons instead of sliders
            float v = std::strtof(s.val.c_str(), nullptr);
            float step = s.kind == 0 ? 0.5f : (s.hi - s.lo >= 50 ? 5.0f : 1.0f);
            if (ImGui::InputFloat("##v", &v, step, step, s.kind == 0 ? "%.2f" : "%.0f")) {
                v = v < s.lo ? (float)s.lo : v > s.hi ? (float)s.hi : v;
                char b[16]; std::snprintf(b, sizeof(b), s.kind == 0 ? "%.2f" : "%.0f", v); s.val = b; s.touched = true;
            }
        } else if (s.kind == 0) {
            float scale = s.page == 5 ? 100.0f : 1.0f, v = std::strtof(s.val.c_str(), nullptr) * scale;
            if (ImGui::SliderFloat("##v", &v, s.lo * scale, s.hi * scale, scale > 1 ? "%.0f%%" : "%.2f")) {
                char b[16]; std::snprintf(b, sizeof(b), "%.2f", v / scale); s.val = b; s.touched = true;
            }
        } else if (s.kind == 4) {
            int code = (int)std::strtol(s.val.c_str(), nullptr, 16);
            wchar_t name[64] = L"";
            LONG scan = (LONG)MapVirtualKeyW(code, MAPVK_VK_TO_VSC) << 16;
            if (code >= 0x21 && code <= 0x2E) scan |= 1 << 24;  // arrows, Home, End and so on
            GetKeyNameTextW(scan, name, 64);
            std::string shown = waiting == &s ? "Press a key (Esc cancels)" : code < 0 ? "Not set" : (name[0] ? fs::path(name).u8string() : s.val);
            if (ImGui::Button(shown.c_str(), ImVec2(ImGui::GetContentRegionAvail().x - 110, 0))) waiting = &s;
            ImGui::SameLine();
            if (ImGui::Button("Default", Z(100, 0))) { s.val = s.def; s.touched = true; waiting = nullptr; }
        } else if (s.kind == 5) {
            char b[16]; std::snprintf(b, sizeof(b), "%s", s.val.c_str());
            if (ImGui::InputText("##v", b, sizeof(b), ImGuiInputTextFlags_CharsDecimal)) { s.val = b; s.touched = true; }
        } else if (s.kind == 3) {
            int v = std::atoi(s.val.c_str());
            if (ImGui::SliderInt("##v", &v, (int)s.lo, (int)s.hi, std::string(s.key) == "STABILITY_CONTROL" ? "%d%%" : "%d")) { s.val = std::to_string(v); s.touched = true; }
        } else if (s.kind == 1) {
            bool on = s.val == "1";
            if (toggle("##v", &on)) { s.val = on ? "1" : "0"; s.touched = true; }
        } else if (ImGui::BeginCombo("##v", std::string(s.key) == "SHADOW_MAP_SIZE" && s.val == "-1" ? "Off" : s.val.c_str())) {
            std::string all = s.def; size_t a = 0;
            if (std::string(s.key) == "FILTER") {  // list the filters installed in the game
                std::error_code ec;
                for (fs::directory_iterator it(root / "system/cfg/ppfilters", ec), end; !ec && it != end; it.increment(ec))
                    if (it->path().extension() == ".ini") all += "|" + it->path().stem().u8string();
            }
            while (a < all.size()) {
                size_t b = all.find('|', a); if (b == std::string::npos) b = all.size();
                std::string o = all.substr(a, b - a);
                if (ImGui::Selectable(std::string(s.key) == "SHADOW_MAP_SIZE" && o == "-1" ? "Off" : o.c_str(), o == s.val, 0, Z(0, 30))) { s.val = o; s.touched = true; }
                a = b + 1;
            }
            ImGui::EndCombo();
        }
        ImGui::PopID();
    }
    ImGui::EndChild();
    if (ImGui::Button("Reload", Z(200, 52))) loaded = -1;
    ImGui::SameLine();
    if (primary("Apply", Z(200, 52))) apply();
    if (page == 4) {
        ImGui::SameLine(); if (ImGui::Button("Autofill screen", Z(200, 52))) autofill(0);
    }
    ImGui::SameLine(); ImGui::TextUnformatted(status.c_str());
}
static std::atomic<int> cspState{0}, cspMB{0};  // state: 1 downloading, 2 extracting, 3 done, 4 failed
static const char* VERSIONS[] = { "0.2.11", "0.3.1", "0.3.0", "0.2.10", "0.2.9", "0.2.8", "0.2.7", "0.2.6", "0.2.5", "0.2.4",
    "0.2.3", "0.2.2", "0.2.1", "0.2.0", "0.1.79", "0.1.78", "0.1.77", "0.1.76", "0.1.75" };
static void wineOverride() {  // makes Wine load CSP's dwrite.dll instead of its own
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Wine\\DllOverrides", 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr)) return;
    const wchar_t v[] = L"native,builtin";
    RegSetValueExW(k, L"dwrite", 0, REG_SZ, (const BYTE*)v, sizeof(v));
    RegCloseKey(k);
}
static bool download(const std::string& url, const fs::path& to) {
    HINTERNET net = InternetOpenW(L"ACLauncher", INTERNET_OPEN_TYPE_PRECONFIG, nullptr, nullptr, 0);
    HINTERNET u = net ? InternetOpenUrlA(net, url.c_str(), nullptr, 0, INTERNET_FLAG_RELOAD | INTERNET_FLAG_SECURE, 0) : nullptr;
    DWORD code = 0, len = sizeof(code), got = 0; size_t total = 0;
    bool ok = u && HttpQueryInfoW(u, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &code, &len, nullptr) && code == 200;
    std::ofstream out(to, std::ios::binary);
    std::vector<char> buf(262144);
    while (ok) {
        ok = InternetReadFile(u, buf.data(), (DWORD)buf.size(), &got) != 0;
        if (!ok || !got) break;
        out.write(buf.data(), got); total += got; cspMB = (int)(total >> 20);
        ok = out.good();
    }
    if (u) InternetCloseHandle(u);
    if (net) InternetCloseHandle(net);
    return ok && total > 0;
}
static bool unzip(const fs::path& file, const fs::path& dest) {
    FILE* in = _wfopen(file.c_str(), L"rb");
    if (!in) return false;
    mz_zip_archive z = {};
    bool ok = mz_zip_reader_init_cfile(&z, in, 0, 0) != 0;
    if (ok) {
        ok = mz_zip_reader_locate_file(&z, "dwrite.dll", nullptr, 0) >= 0;  // must be a CSP package
        for (mz_uint i = 0; ok && i < mz_zip_reader_get_num_files(&z); i++) {
            mz_zip_archive_file_stat st;
            if (!mz_zip_reader_file_stat(&z, i, &st)) { ok = false; break; }
            std::string n = st.m_filename;
            if (n.empty() || n[0] == '/' || n[0] == '\\' || n.find("..") != std::string::npos || n.find(':') != std::string::npos) continue;
            fs::path to = dest / fs::u8path(n); std::error_code ec;
            if (mz_zip_reader_is_file_a_directory(&z, i)) { fs::create_directories(to, ec); continue; }
            fs::create_directories(to.parent_path(), ec);
            FILE* out = _wfopen(to.c_str(), L"wb");
            ok = out && mz_zip_reader_extract_to_cfile(&z, i, out, 0);
            if (out) fclose(out);
        }
        mz_zip_reader_end(&z);
    }
    fclose(in);
    return ok;
}
static void installCsp(std::string version, fs::path game) {
    std::error_code ec;
    fs::path tmp = fs::temp_directory_path(ec) / ("csp_" + version + ".zip");
    cspMB = 0; cspState = 1;
    bool ok = download("https://acstuff.club/patch/?get=" + version, tmp);
    if (ok) { cspState = 2; ok = unzip(tmp, game); }
    if (ok) { fs::remove(game / "dwrite.dll.disabled", ec); std::ofstream(game / "csp_version.txt") << version; wineOverride(); }
    fs::remove(tmp, ec);
    cspState = ok ? 3 : 4; busy = false;
}
#include "pdbfix.h"
static bool cspInstalled() {
    std::error_code ec;
    return !busy && (fs::exists(root / "dwrite.dll", ec) || fs::exists(root / "dwrite.dll.disabled", ec))
        && fs::exists(root / "extension/config", ec);
}
static std::string pretty(std::string s) {
    for (auto& ch : s) if (ch == '_') ch = ' ';
    for (size_t i = 1; i < s.size(); i++) s[i] = (char)std::tolower((unsigned char)s[i]);
    if (!s.empty()) s[0] = (char)std::toupper((unsigned char)s[0]);
    return s;
}
static std::wstring openFile(const wchar_t* filter);
struct Item { std::string key, val, label; float lo = 0, hi = 0, scale = 1; bool ranged = false, check = false; };
struct Section { std::string name; std::vector<Item> items; };
static bool cspReload = false;
static std::string cspVersion() {  // CSP's own manifest, else what this launcher installed
    wchar_t buf[64] = L"";
    GetPrivateProfileStringW(L"VERSION", L"SHADERS_PATCH", L"", buf, 64, (root / "extension/config/data_manifest.ini").c_str());
    std::string v = fs::path(buf).u8string();
    v = v.substr(0, v.find(';'));
    v.erase(v.find_last_not_of(" \t") + 1);
    if (v.empty()) { std::ifstream mark(root / "csp_version.txt"); std::getline(mark, v); }
    return v.empty() ? "unknown" : v;
}
static std::wstring presetDialog(bool save, const wchar_t* suggest = L"csp_settings.zip") {
    wchar_t file[MAX_PATH] = L"";
    wcsncpy_s(file, suggest, _TRUNCATE);
    if (!save) file[0] = 0;
    OPENFILENAMEW o = {}; o.lStructSize = sizeof(o); o.hwndOwner = GetActiveWindow();
    o.lpstrFilter = L"ZIP\0*.zip\0"; o.lpstrFile = file; o.nMaxFile = MAX_PATH; o.lpstrDefExt = L"zip";
    o.Flags = OFN_EXPLORER | OFN_ENABLESIZING | OFN_NOCHANGEDIR | (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
    SizedDialog sized;
    return (save ? GetSaveFileNameW(&o) : GetOpenFileNameW(&o)) ? file : L"";
}
static std::string exportCsp(std::wstring to = L"") {
    if (to.empty()) to = presetDialog(true);
    if (to.empty()) return "";
    mz_zip_archive z = {};
    if (!mz_zip_writer_init_heap(&z, 0, 0)) return "Export failed.";
    std::error_code ec; int count = 0; bool ok = true;
    for (fs::directory_iterator it(cfgDir() / "extension", ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != ".ini") continue;
        std::ifstream in(it->path(), std::ios::binary);
        std::string data((std::istreambuf_iterator<char>(in)), {});
        ok = mz_zip_writer_add_mem(&z, it->path().filename().u8string().c_str(), data.data(), data.size(), MZ_DEFAULT_COMPRESSION) && ok;
        count++;
    }
    void* mem = nullptr; size_t size = 0;
    ok = ok && count && mz_zip_writer_finalize_heap_archive(&z, &mem, &size);
    if (ok) { std::ofstream out(fs::path(to), std::ios::binary); out.write((const char*)mem, size); ok = out.good(); }
    mz_free(mem); mz_zip_writer_end(&z);
    if (!count) return "Nothing to export: you haven't changed any CSP setting.";
    return ok ? "Exported " + std::to_string(count) + " files." : "Export failed.";
}
static std::string importIni(const fs::path& from) {  // one .ini: write its settings into the right CSP module
    auto trim = [](std::string t) { size_t a = t.find_first_not_of(" \t\r"), b = t.find_last_not_of(" \t\r");
        return a == std::string::npos ? std::string() : t.substr(a, b - a + 1); };
    auto low = [](std::string t) { for (auto& c : t) c = (char)std::tolower((unsigned char)c); return t; };
    struct Row { std::string sec, key, val; };
    auto read = [&](const fs::path& p) {
        std::vector<Row> rows; std::ifstream f(p, std::ios::binary); std::string line, sec;
        std::string data((std::istreambuf_iterator<char>(f)), {});
        if (data.size() > 1 && data.compare(0, 2, "\xFF\xFE") == 0) {  // UTF-16, as some editors save it
            std::u16string u;
            for (size_t i = 2; i + 1 < data.size(); i += 2) u += char16_t((unsigned char)data[i] | ((unsigned char)data[i + 1] << 8));
            data = fs::path(u).u8string();
        }
        std::istringstream in(data);
        while (std::getline(in, line)) {
            if (line.compare(0, 3, "\xEF\xBB\xBF") == 0) line.erase(0, 3);
            line = trim(line.substr(0, line.find(';')));
            if (line.size() > 2 && line[0] == '[') { sec = line.substr(1, line.find(']') - 1); continue; }
            size_t eq = line.find('=');
            if (!sec.empty() && eq != std::string::npos) rows.push_back({ sec, trim(line.substr(0, eq)), trim(line.substr(eq + 1)) });
        }
        return rows;
    };
    std::map<std::string, std::set<std::string>> mods;  // module file -> its "section|key" names
    std::error_code ec;
    for (fs::directory_iterator it(root / "extension/config", ec), end; !ec && it != end; it.increment(ec))
        if (it->path().extension() == ".ini")
            for (auto& r : read(it->path())) mods[low(it->path().filename().u8string())].insert(low(r.sec + "|" + r.key));
    if (mods.empty()) return "Install CSP first.";
    std::vector<Row> rows = read(from);
    if (rows.empty()) return "No settings found in that file.";
    std::string own = low(from.filename().u8string());
    if (!mods.count(own)) {  // renamed file: pick the module that shares the most settings
        int best = 0, second = 0; own.clear();
        for (auto& m : mods) {
            int n = 0; for (auto& r : rows) if (low(r.sec) != "basic" && m.second.count(low(r.sec + "|" + r.key))) n++;
            if (n > best) { second = best; best = n; own = m.first; } else if (n > second) second = n;
        }
        if (best == second) own.clear();
    }
    fs::path dir = cfgDir() / "extension"; fs::create_directories(dir, ec);
    std::set<std::string> done; int count = 0, skipped = 0;
    for (auto& r : rows) {
        // a combined file may name the module in its section, like [car_instruments.ini/BASIC]
        std::string file = own, sec = r.sec, l = low(r.sec);
        size_t dot = l.find(".ini");
        if (dot != std::string::npos) {
            size_t a = l.find_last_of(" /\\:", dot), start = a == std::string::npos ? 0 : a + 1;
            file = l.substr(start, dot + 4 - start);
            sec = r.sec.size() > dot + 5 ? r.sec.substr(dot + 5) : "BASIC";
        }
        if (!mods.count(file)) { skipped++; continue; }
        fs::path to = dir / fs::u8path(file);
        if (done.insert(file).second) { fs::path bak = to; bak += ".bak"; fs::copy_file(to, bak, fs::copy_options::overwrite_existing, ec); }
        auto w = [](const std::string& t) { return fs::u8path(t).wstring(); };
        if (WritePrivateProfileStringW(w(sec).c_str(), w(r.key).c_str(), w(r.val).c_str(), to.c_str())) count++;
    }
    cspReload = count > 0;
    if (!count) return "Couldn't tell which CSP module that file belongs to.";
    return "Imported " + std::to_string(count) + " settings" + (skipped ? ", skipped " + std::to_string(skipped) + "." : ".");
}
static std::string importCsp(std::wstring from = L"", bool replace = false) {
    if (from.empty()) from = presetDialog(false);
    if (from.empty()) return "";
    if (!_wcsicmp(fs::path(from).extension().c_str(), L".ini")) return importIni(from);
    FILE* in = _wfopen(from.c_str(), L"rb");
    if (!in) return "Could not open the file.";
    mz_zip_archive z = {}; int count = 0;
    if (mz_zip_reader_init_cfile(&z, in, 0, 0)) {
        std::error_code ec; fs::path dir = cfgDir() / "extension";
        fs::create_directories(dir, ec);
        if (replace) {
            std::vector<fs::path> old;
            for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
                if (it->path().extension() == ".ini") old.push_back(it->path());
            for (auto& p : old) { fs::path bak = p; bak += ".bak"; fs::remove(bak, ec); fs::rename(p, bak, ec); }
        }
        for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&z); i++) {
            mz_zip_archive_file_stat st;
            if (!mz_zip_reader_file_stat(&z, i, &st)) continue;
            std::string n = st.m_filename, low = n;
            for (auto& c : low) c = c == '\\' ? '/' : (char)std::tolower((unsigned char)c);
            if (low.size() < 5 || low.compare(low.size() - 4, 4, ".ini")) continue;
            size_t slash = low.find_last_of('/');
            if (slash != std::string::npos) {  // inside folders: only names that are real CSP modules, not car or track configs
                if (low.find("cars/") != std::string::npos || low.find("tracks/") != std::string::npos) continue;
                n = n.substr(slash + 1);
                if (!fs::exists(root / "extension/config" / fs::u8path(n), ec)) continue;
            }
            if (n.find(':') != std::string::npos) continue;
            fs::path to = dir / fs::u8path(n), bak = to; bak += ".bak";
            size_t size = 0; char* mem = (char*)mz_zip_reader_extract_to_heap(&z, i, &size, 0);
            if (!mem) continue;
            size_t skip = size >= 3 && !memcmp(mem, "\xEF\xBB\xBF", 3) ? 3 : 0;
            fs::copy_file(to, bak, fs::copy_options::overwrite_existing, ec);
            std::ofstream out(to, std::ios::binary);
            if (out.write(mem + skip, size - skip)) count++;
            mz_free(mem);
        }
        mz_zip_reader_end(&z);
    }
    fclose(in);
    cspReload = true;
    return count ? "Imported " + std::to_string(count) + " files." : "No CSP settings found in that ZIP.";
}
static void cspSettings() {  // Content Manager style: module list, then every section in compact columns
    static std::string file, note;
    static std::vector<Section> secs;
    static fs::path loadedFrom;
    fs::path defs = root / "extension/config", mine = cfgDir() / "extension";
    std::error_code ec;
    static std::string keep;
    if (loadedFrom != defs || cspReload) { cspReload = false; loadedFrom = defs; keep = file; file.clear(); secs.clear(); }
    List files;
    for (fs::directory_iterator it(defs, ec), end; !ec && it != end; it.increment(ec))
        if (it->path().extension() == ".ini") files.push_back(it->path().filename().u8string());
    std::sort(files.begin(), files.end());
    auto title = [](const std::string& f) { std::string t = pretty(f.substr(0, f.size() - 4)); for (auto& c : t) c = (char)std::toupper((unsigned char)c); return t; };
    auto save = [&](const std::string& f, const std::string& sec, const std::string& key, const std::string& v) {
        fs::create_directories(mine, ec);
        WritePrivateProfileStringW(wide(sec.c_str()).c_str(), wide(key.c_str()).c_str(), wide(v.c_str()).c_str(), (mine / fs::u8path(f)).c_str());
    };
    std::string picked;
    ImGui::BeginChild("groups", Z(280, 0));
    ImGui::TextDisabled("Extensions");
    for (auto& f : files) {
        ImGui::PushID(f.c_str());
        wchar_t def[16], now[16];
        GetPrivateProfileStringW(L"BASIC", L"ENABLED", L"", def, 16, (defs / fs::u8path(f)).c_str());
        bool on = false, has = def[0] == L'0' || def[0] == L'1';
        if (has) {
            GetPrivateProfileStringW(L"BASIC", L"ENABLED", def, now, 16, (mine / fs::u8path(f)).c_str());
            on = now[0] == L'1';
        }
        if (ImGui::Selectable(title(f).c_str(), f == file, 0, ImVec2(ImGui::GetContentRegionAvail().x - 44, 30))) picked = f;
        if (has) {
            ImGui::SameLine();
            if (ImGui::Checkbox("##on", &on)) { save(f, "BASIC", "ENABLED", on ? "1" : "0"); if (f == file) picked = f; }
        }
        ImGui::PopID();
    }
    ImGui::EndChild();
    if (file.empty() && picked.empty() && !files.empty()) picked = std::find(files.begin(), files.end(), keep) != files.end() ? keep : files[0];
    if (!picked.empty()) {
        file = picked; secs.clear();
        std::ifstream in(defs / fs::u8path(file)); std::string line;
        while (std::getline(in, line)) {
            size_t semi = line.find(';');
            std::string note2 = semi == std::string::npos ? "" : line.substr(semi + 1);
            line = line.substr(0, semi);
            line.erase(line.find_last_not_of(" \t\r") + 1);
            if (line.compare(0, 3, "\xEF\xBB\xBF") == 0) line.erase(0, 3);
            line.erase(0, line.find_first_not_of(" \t"));
            if (line.size() > 2 && line[0] == '[') { secs.push_back({ line.substr(1, line.find(']') - 1), {} }); continue; }
            size_t eq = line.find('=');
            if (secs.empty() || eq == std::string::npos) continue;
            Item it;
            it.key = line.substr(0, eq);
            std::string def = line.substr(eq + 1);
            wchar_t buf[512];
            GetPrivateProfileStringW(wide(secs.back().name.c_str()).c_str(), wide(it.key.c_str()).c_str(), wide(def.c_str()).c_str(), buf, 512, (mine / fs::u8path(file)).c_str());
            it.val = fs::path(buf).u8string();
            it.val = it.val.substr(0, it.val.find(';'));
            // the comment reads like: Label; from 0 to 100%
            std::string label = note2.substr(0, note2.find(';'));
            label.erase(0, label.find_first_not_of(" \t"));
            label.erase(label.find_last_not_of(" \t\r") + 1);
            it.label = label.empty() ? pretty(it.key) : label;
            size_t a = note2.find("from "), b = a == std::string::npos ? a : note2.find(" to ", a);
            if (b != std::string::npos) {
                it.lo = std::strtof(note2.c_str() + a + 5, nullptr);
                char* stop = nullptr;
                it.hi = std::strtof(note2.c_str() + b + 4, &stop);
                if (stop && *stop == '%' && it.hi > 1.5f && std::fabs(std::strtof(def.c_str(), nullptr)) <= 1.5f) it.scale = 100;
                float v = std::strtof(it.val.c_str(), nullptr) * it.scale;
                it.ranged = it.hi > it.lo && v >= it.lo && v <= it.hi;  // anything odd stays a text box
            }
            it.check = !it.ranged && (it.val == "0" || it.val == "1");
            secs.back().items.push_back(it);
        }
        // hide the module's info block (name, preview, description, link, order): only settings are shown
        secs.erase(std::remove_if(secs.begin(), secs.end(), [](const Section& s) {
            for (auto& i : s.items) if (i.key.rfind("FULLNAME", 0) == 0) return true;
            return s.items.empty();
        }), secs.end());
    }
    ImGui::SameLine();
    ImGui::BeginChild("right");
    ImGui::BeginChild("body", Z(0, -84));
    if (!file.empty()) heading(title(file).c_str());
    ImGui::TextDisabled("CSP %s", cspVersion().c_str());
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, Z(8, 5));
    int columns = 1;
    for (size_t n = 0; n < secs.size(); n++) {
        Section& sec = secs[n];
        ImGui::Spacing(); ImGui::TextUnformatted((pretty(sec.name) + ":").c_str()); ImGui::Separator();
        ImGui::PushID((int)n);
        if (ImGui::BeginTable("t", columns, ImGuiTableFlags_SizingStretchSame)) {
            for (size_t i = 0; i < sec.items.size(); i++) {
                Item& it = sec.items[i];
                ImGui::TableNextColumn(); ImGui::PushID((int)i);
                bool changed = false;
                if (it.check) {
                    bool on = it.val == "1";
                    if (ImGui::Checkbox("##c", &on)) { it.val = on ? "1" : "0"; changed = true; }
                    ImGui::SameLine(); ImGui::TextWrapped("%s", it.label.c_str());
                } else {
                    float wide_ = ImGui::GetContentRegionAvail().x;
                    ImGui::TextWrapped("%s", it.label.c_str());
                    ImGui::SetNextItemWidth(wide_);
                    if (it.ranged) {
                        float v = std::strtof(it.val.c_str(), nullptr) * it.scale;
                        if (ImGui::SliderFloat("##v", &v, it.lo, it.hi, it.scale > 1 ? "%.0f%%" : "%g")) {
                            char b[32]; std::snprintf(b, sizeof(b), "%g", v / it.scale); it.val = b;
                        }
                        changed = ImGui::IsItemDeactivatedAfterEdit();
                    } else {
                        char* end = nullptr;
                        float v = std::strtof(it.val.c_str(), &end);
                        std::string low = it.label;
                        std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) { return (char)std::tolower(c); });
                        bool number = !it.val.empty() && end && !*end && it.val.compare(0, 2, "0x") != 0 && std::fabs(v) < 1e6f
                            && low.find("key") == std::string::npos && low.find("button") == std::string::npos;
                        if (number) {  // no stated range: guess one once, so it stays still while dragging
                            float* top = ImGui::GetStateStorage()->GetFloatRef(ImGui::GetID("top"), 0.0f);
                            bool* whole = ImGui::GetStateStorage()->GetBoolRef(ImGui::GetID("whole"), it.val.find('.') == std::string::npos);
                            if (*top <= 0) *top = (std::max)(std::fabs(v) * 2, *whole ? 10.0f : 1.0f);
                            ImGui::SetNextItemWidth(wide_ * 0.75f);
                            if (ImGui::SliderFloat("##s", &v, v < 0 ? -*top : 0.0f, *top, *whole ? "%.0f" : "%.2f")) {
                                char b[32]; std::snprintf(b, sizeof(b), *whole ? "%.0f" : "%.2f", v); it.val = b;
                            }
                            changed = ImGui::IsItemDeactivatedAfterEdit();
                            ImGui::SameLine(0, 4); ImGui::SetNextItemWidth(-1);
                        }
                        char b[256]; std::snprintf(b, sizeof(b), "%s", it.val.c_str());
                        if (ImGui::InputText("##v", b, sizeof(b))) it.val = b;
                        changed = changed || ImGui::IsItemDeactivatedAfterEdit();
                    }
                }
                if (changed) save(file, sec.name, it.key, it.val);
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        ImGui::PopID();
    }
    ImGui::PopStyleVar();
    ImGui::EndChild();
    static char preset[48] = "My preset";
    static std::string chosen;
    fs::path presets = exeDir / "presets";
    if (ImGui::Button("Import")) {
        std::wstring from = openFile(L"CSP settings (INI, ZIP)\0*.ini;*.zip\0");
        if (!from.empty()) {
            note = importCsp(from);
            if (note.rfind("Imported", 0) == 0) {  // applied: keep a copy as a preset
                std::string base = fs::path(from).stem().u8string();
                for (auto& c : base) if (strchr("/\\:*?\"<>|.", c)) c = ' ';
                base = base.substr(0, 40);
                std::string name = base;
                for (int i = 2; fs::exists(presets / fs::u8path(name + ".zip"), ec); i++) name = base + " (" + std::to_string(i) + ")";
                fs::create_directories(presets, ec);
                if (exportCsp((presets / fs::u8path(name + ".zip")).wstring()).rfind("Exported", 0) == 0) {
                    chosen = name; std::snprintf(preset, sizeof(preset), "%s", name.c_str());
                    note += " Saved as preset: " + name;
                } else note += " The preset could not be saved.";
            }
        }
    }
    ImGui::SameLine(); if (ImGui::Button("Export")) note = exportCsp();
    ImGui::SameLine(); ImGui::SetNextItemWidth(180 * ui); ImGui::InputText("##name", preset, sizeof(preset));
    ImGui::SameLine(); if (ImGui::Button("Save preset")) {
        std::string name = preset;
        if (name.empty() || name.find_first_of("/\\:*?\"<>|.") != std::string::npos) note = "Use a name without symbols.";
        else {
            fs::create_directories(presets, ec);
            note = exportCsp((presets / fs::u8path(name + ".zip")).wstring());
            chosen = name;
        }
    }
    ImGui::SameLine(); ImGui::SetNextItemWidth(180 * ui);
    if (ImGui::BeginCombo("##presets", chosen.empty() ? "Presets" : chosen.c_str())) {
        for (fs::directory_iterator it(presets, ec), end; !ec && it != end; it.increment(ec)) {
            if (it->path().extension() != ".zip") continue;
            std::string name = it->path().stem().u8string();
            if (ImGui::Selectable(name.c_str(), name == chosen, 0, Z(0, 30))) chosen = name;
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine(); if (ImGui::Button("Load") && !chosen.empty())
        note = importCsp((presets / fs::u8path(chosen + ".zip")).wstring(), true);
    ImGui::TextUnformatted(note.c_str());
    ImGui::EndChild();
}
static std::wstring openFile(const wchar_t* filter);
static std::string installFonts(const fs::path& game) {  // .ttf files from the person's own ZIP
    std::wstring from = openFile(L"Font ZIP\0*.zip\0");
    if (from.empty()) return "";
    FILE* in = _wfopen(from.c_str(), L"rb");
    if (!in) return "Could not open the file.";
    mz_zip_archive z = {}; int count = 0;
    if (mz_zip_reader_init_cfile(&z, in, 0, 0)) {
        std::error_code ec; fs::path dir = game / "content/fonts/system";
        fs::create_directories(dir, ec);
        for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&z); i++) {
            mz_zip_archive_file_stat st;
            if (!mz_zip_reader_file_stat(&z, i, &st)) continue;
            std::string n = st.m_filename;
            n = n.substr(n.find_last_of("/\\") + 1);  // file name only
            if (n.size() < 5 || n.find(':') != std::string::npos || _stricmp(n.c_str() + n.size() - 4, ".ttf")) continue;
            FILE* out = _wfopen((dir / fs::u8path(n)).c_str(), L"wb");
            if (out && mz_zip_reader_extract_to_cfile(&z, i, out, 0)) count++;
            if (out) fclose(out);
        }
        mz_zip_reader_end(&z);
    }
    fclose(in);
    return count ? "Installed " + std::to_string(count) + " fonts." : "No .ttf fonts found in that ZIP.";
}
static std::string uninstallCsp(const fs::path& game) {
    if (MessageBoxW(GetActiveWindow(), L"Uninstall CSP? Its extension folder, including anything mods added there, is moved to a backup folder.",
                    L"Uninstall CSP", MB_YESNO | MB_DEFBUTTON2) != IDYES) return "";
    removeFix(game);
    std::error_code ec;
    for (const char* n : { "dwrite.dll", "dwrite.dll.disabled", "csp_version.txt" }) {
        fs::remove(game / n, ec);
        if (ec) return "Close the game and try again.";
    }
    fs::path backup = game / "extension_backup";
    for (int i = 2; fs::exists(backup, ec); i++) backup = game / ("extension_backup" + std::to_string(i));
    if (fs::exists(game / "extension", ec)) fs::rename(game / "extension", backup, ec);
    return ec ? "Removed CSP, but the extension folder could not be moved." : "CSP uninstalled.";
}
// Fills in whatever controls.ini is missing; "force" starts again from the keyboard defaults.
static std::string repairControls(bool force) {
    static const char* full =
        "[HEADER]\nINPUT_METHOD=KEYBOARD\n"
        "[KEYBOARD]\nSTEERING_SPEED=1.75\nSTEERING_OPPOSITE_DIRECTION_SPEED=2.5\nSTEER_RESET_SPEED=1.8\nSTEER_GAIN=0.18\n"
        "LOOKAHEAD_POINTS=6\nMINIMUM_STEERING=0\nGAS=0x26\nBRAKE=0x28\nRIGHT=0x27\nLEFT=0x25\nGEAR_UP=0x20\nGEAR_DOWN=0xA2\n"
        "MOUSE_STEER=0\nMOUSE_ACCELERATOR_BRAKE=0\nMOUSE_SPEED=0.1\n"
        "[X360]\nSTEER_THUMB=LEFT\nSTEER_GAMMA=2\nSTEER_FILTER=0.7\nSPEED_SENSITIVITY=0.18\nSTEER_DEADZONE=0\nSTEER_SPEED=0.2\nRUMBLE_INTENSITY=1\n"
        "[STEER]\nJOY=-1\nAXLE=0\nSCALE=1\nLOCK=900\nFF_GAIN=1\nFILTER_FF=0\nMIN=-1\nMAX=1\n"
        "[THROTTLE]\nJOY=-1\nAXLE=-1\nMIN=-1\nMAX=1\n[BRAKES]\nJOY=-1\nAXLE=-1\nMIN=-1\nMAX=1\nGAMMA=2.4\n"
        "[CLUTCH]\nJOY=-1\nAXLE=-1\nMIN=-1\nMAX=1\n[GEARUP]\nJOY=-1\nBUTTON=-1\n[GEARDN]\nJOY=-1\nBUTTON=-1\n"
        "[HANDBRAKE]\nJOY=-1\nAXLE=-1\nBUTTON=-1\n[BALANCEUP]\nJOY=-1\nBUTTON=-1\n[BALANCEDN]\nJOY=-1\nBUTTON=-1\n"
        "[PADDLEUP]\nJOY=-1\nBUTTON=-1\n[PADDLEDN]\nJOY=-1\nBUTTON=-1\n[STARTER]\nJOY=-1\nBUTTON=-1\n"
        "[GLANCE]\nJOY=-1\nJOYLEFT=-1\nJOYRIGHT=-1\nBUTTONLEFT=-1\nBUTTONRIGHT=-1\n"
        "[SHIFTER]\nJOY=-1\nACTIVE=0\nGEAR_1=-1\nGEAR_2=-1\nGEAR_3=-1\nGEAR_4=-1\nGEAR_5=-1\nGEAR_6=-1\nGEAR_R=-1\n";
    fs::path ini = cfgDir() / "controls.ini";
    std::error_code ec;
    fs::create_directories(ini.parent_path(), ec);
    fs::path bak = ini.parent_path() / "controls.ini.before";
    for (int i = 2; force && fs::exists(bak, ec); i++) bak = ini.parent_path() / ("controls.ini.before" + std::to_string(i));
    fs::copy_file(ini, bak, fs::copy_options::skip_existing, ec);
    if (force) fs::remove(ini, ec);
    // a wheel setting with no wheel ever configured stops the race from starting
    wchar_t method[32], wheel[128];
    GetPrivateProfileStringW(L"HEADER", L"INPUT_METHOD", L"", method, 32, ini.c_str());
    GetPrivateProfileStringW(L"CONTROLLERS", L"CON0", L"", wheel, 128, ini.c_str());
    if (!method[0] || (!wcscmp(method, L"WHEEL") && !wheel[0])) WritePrivateProfileStringW(L"HEADER", L"INPUT_METHOD", L"KEYBOARD", ini.c_str());
    std::string all = full, sec;
    bool ok = true;
    for (size_t a = 0, b; (b = all.find('\n', a)) != std::string::npos; a = b + 1) {
        std::string line = all.substr(a, b - a);
        if (line[0] == '[') { sec = line.substr(1, line.size() - 2); continue; }
        size_t eq = line.find('=');
        std::wstring s = wide(sec.c_str()), k = wide(line.substr(0, eq).c_str());
        wchar_t now[16];
        GetPrivateProfileStringW(s.c_str(), k.c_str(), L"?", now, 16, ini.c_str());
        if (!wcscmp(now, L"?")) ok = WritePrivateProfileStringW(s.c_str(), k.c_str(), wide(line.substr(eq + 1).c_str()).c_str(), ini.c_str()) && ok;
    }
    return ok ? "Controls repaired." : "Could not write controls.ini.";
}
static void cspCard(const char* id, const char* title, const ImVec4& edge) {  // close with ImGui::EndChild
    ImVec4 fill(PANEL.x * 0.72f, PANEL.y * 0.72f, PANEL.z * 0.72f, 1 - glass / 100.0f);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, fill); ImGui::PushStyleColor(ImGuiCol_Border, edge);
    const float w = (std::min)(ImGui::GetContentRegionAvail().x, 640 * ui);
    ImGui::BeginChild(id, ImVec2(w, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    ImGui::PopStyleColor(2);
    ImGui::TextUnformatted(title); ImGui::Spacing();
}
static void cspPage() {
    static int pick = 0;
    static std::string extra;
    std::error_code ec;
    const ImVec4 plain(0.25f, 0.26f, 0.32f, 1);
    const fs::path on = root / "dwrite.dll", off = root / "dwrite.dll.disabled";
    bool active = fs::exists(on, ec);
    const bool installed = active || fs::exists(off, ec);

    cspCard("get", installed ? "Change version" : "Download CSP", plain);
    ImGui::BeginDisabled(busy);
    ImGui::SetNextItemWidth(-1);
    ImGui::Combo("##version", &pick, VERSIONS, IM_ARRAYSIZE(VERSIONS));
    if (primary("Download and install", ImVec2(-1, 48 * ui))) {
        if (!fs::exists(root / "acs.exe", ec)) status = "Pick the game folder first (Settings).";
        else { busy = true; status.clear(); extra.clear(); std::thread(installCsp, std::string(VERSIONS[pick]), root).detach(); }
    }
    ImGui::EndDisabled();
    if (cspState == 1) ImGui::Text("Downloading: %d MB", (int)cspMB);
    else if (cspState == 2) ImGui::TextUnformatted("Extracting...");
    else if (cspState == 3) ImGui::TextUnformatted("CSP installed.");
    else if (cspState == 4) ImGui::TextUnformatted("Download or install failed.");
    if (!status.empty()) ImGui::TextWrapped("%s", status.c_str());
    ImGui::EndChild();
    if (busy) return;

    if (!installed) { ImGui::TextDisabled("CSP is not installed. The game runs vanilla."); if (!extra.empty()) ImGui::TextWrapped("%s", extra.c_str()); return; }

    cspCard("have", ("Installed: CSP " + cspVersion()).c_str(), plain);
    if (toggle("##csp", &active)) {
        if (active) { fs::remove(on, ec); fs::rename(off, on, ec); }
        else { fs::remove(off, ec); fs::rename(on, off, ec); }
        status = ec ? "Close the game and try again." : "";
    }
    ImGui::SameLine(); ImGui::TextUnformatted(active ? "CSP is on" : "CSP is off (vanilla)");
    ImGui::EndChild();

    cspCard("remove", "Remove CSP", RED);
    ImGui::TextWrapped("Takes CSP out of the game and keeps a backup of its extension folder. To play without it for now, just switch it off above.");
    if (ImGui::Button("Uninstall CSP", ImVec2(-1, 44 * ui))) {  // asks first
        extra = uninstallCsp(root);
        if (!extra.empty()) { status.clear(); cspState = 0; }
    }
    if (!extra.empty()) ImGui::TextWrapped("%s", extra.c_str());
    ImGui::EndChild();
}
static std::atomic<int> modState{0}, modDone{0};  // state: 1 installing, 2 done, 3 failed, 4 not recognised
static bool unpack(const fs::path& archive, const fs::path& to) {  // RAR and 7z go through 7z.exe
    wchar_t self[MAX_PATH]; GetModuleFileNameW(nullptr, self, MAX_PATH);
    fs::path tool = fs::path(self).parent_path() / "7z.exe";
    std::wstring cmd = L"\"" + tool.wstring() + L"\" x -y -p- -o\"" + to.wstring() + L"\" \"" + archive.wstring() + L"\"";
    STARTUPINFOW si = {}; si.cb = sizeof(si); PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(tool.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return false;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return code == 0;
}
static void installMod(fs::path zip, fs::path game) {
    std::wstring type = zip.extension().wstring();
    for (auto& c : type) c = towlower(c);
    bool isZip = type == L".zip";
    fs::path temp = game / "_mod_temp";  // same drive as the game, so files can be moved quickly
    std::error_code tec;
    FILE* in = isZip ? _wfopen(zip.c_str(), L"rb") : nullptr;
    mz_zip_archive z = {};
    int result = 3;
    fs::remove_all(temp, tec);
    bool opened = isZip ? in && mz_zip_reader_init_cfile(&z, in, 0, 0) : unpack(zip, temp);
    if (opened) {
        std::vector<std::string> names;
        if (!isZip) for (fs::recursive_directory_iterator it(temp, tec), end; !tec && it != end; it.increment(tec))
            if (it->is_regular_file(tec)) names.push_back(it->path().lexically_relative(temp).generic_u8string());
        for (mz_uint i = 0; isZip && i < mz_zip_reader_get_num_files(&z); i++) {
            mz_zip_archive_file_stat st;
            std::string n = mz_zip_reader_file_stat(&z, i, &st) ? st.m_filename : "";
            std::replace(n.begin(), n.end(), '\\', '/');
            names.push_back(n);
        }
        // work out which folder inside the ZIP maps to where in the game
        std::string cut, add; bool known = false;
        auto top = [&](const char* folder) {  // the ZIP already has the game's folder structure
            for (auto& n : names) {
                size_t at = ("/" + n).find(folder);
                if (at != std::string::npos) { cut = n.substr(0, at); return true; }
            }
            return false;
        };
        known = top("/content/");
        // a bare car or track folder; checked before "extension", which many tracks carry inside them
        for (size_t i = 0; !known && i < names.size(); i++) {
            std::string p = "/" + names[i];
            for (auto& c : p) c = (char)std::tolower((unsigned char)c);
            size_t slash = p.rfind('/');
            std::string file = p.substr(slash + 1);
            size_t at = std::string::npos;
            const char* kind = nullptr;
            if (file == "ui_car.json") { at = p.find("/ui/"); kind = "content/cars/"; }
            else if (file == "ui_track.json") { at = p.find("/ui/"); kind = "content/tracks/"; }
            else if (file == "surfaces.ini") { at = p.rfind("/data/"); kind = "content/tracks/"; }
            if (at == std::string::npos) continue;
            std::string mod = names[i].substr(0, at ? at - 1 : 0);  // path of the mod folder inside the ZIP
            add = kind;
            if (mod.empty()) add += zip.stem().u8string() + "/";  // files sit at the top of the ZIP
            else { size_t up = mod.rfind('/'); cut = up == std::string::npos ? "" : mod.substr(0, up + 1); }
            known = true;
        }
        if (!known) known = top("/apps/") || top("/extension/") || top("/system/");
        for (auto& n : names) {
            if (known) break;
            size_t slash = n.rfind('/');
            std::string dir = slash == std::string::npos ? "" : n.substr(0, slash), file = n.substr(slash + 1);
            size_t up = dir.rfind('/');
            std::string folder = dir.substr(up + 1), parent = up == std::string::npos ? "" : dir.substr(0, up + 1);
            if (folder.empty()) continue;
            if (file == folder + ".py") { add = "apps/python/"; cut = parent; known = true; }
            else if (file == folder + ".lua") { add = "apps/lua/"; cut = parent; known = true; }
        }
        if (!known) result = 4;
        else {
            result = 2;
            for (mz_uint i = 0; i < names.size(); i++) {
                const std::string& n = names[i];
                if (n.size() <= cut.size() || n.compare(0, cut.size(), cut) || n.back() == '/') continue;
                std::string rel = add + n.substr(cut.size());
                if (rel[0] == '/' || rel.find("..") != std::string::npos || rel.find(':') != std::string::npos) continue;
                fs::path to = game / fs::u8path(rel); std::error_code ec;
                fs::create_directories(to.parent_path(), ec);
                if (isZip) {
                    FILE* out = _wfopen(to.c_str(), L"wb");
                    if (!out || !mz_zip_reader_extract_to_cfile(&z, i, out, 0)) result = 3;
                    if (out) fclose(out);
                } else {
                    fs::copy_file(temp / fs::u8path(n), to, fs::copy_options::overwrite_existing, ec);
                    if (ec) result = 3;
                    fs::remove(temp / fs::u8path(n), ec);  // frees space as it goes
                }
                modDone = (int)(100 * (i + 1) / names.size());
            }
        }
        if (isZip) mz_zip_reader_end(&z);
    }
    if (in) fclose(in);
    fs::remove_all(temp, tec);
    modState = result; busy = false;
}
static std::string fontFix(const fs::path& game) {  // uses fonts already in this Windows/Wine system
    wchar_t win[MAX_PATH]; GetWindowsDirectoryW(win, MAX_PATH);
    fs::path from = fs::path(win) / "Fonts", to = game / "content/fonts/system";
    std::error_code ec;
    if (!fs::exists(game / "acs.exe", ec)) return "Set the game folder first.";
    fs::create_directories(to, ec);
    int count = 0;
    for (const char* name : { "segoeui.ttf", "verdana.ttf", "verdanai.ttf" }) {
        if (fs::exists(to / name, ec)) { count++; continue; }  // never overwrite the game's own
        for (const char* source : { name, "tahoma.ttf", "arial.ttf" })
            if (fs::exists(from / source, ec) && fs::copy_file(from / source, to / name, ec)) { count++; break; }
    }
    return count == 3 ? "Fonts are in place." : "No usable font found in " + from.u8string();
}
static std::string checkGame(const fs::path& game) {
    std::string missing; std::error_code ec;
    for (const char* f : { "acs.exe", "content/cars", "content/tracks", "content/weather", "content/fonts", "system/cfg" })
        if (!fs::exists(game / f, ec)) missing += std::string("\nMissing: ") + f;
    return missing.empty() ? "Main game files found." : "Problems:" + missing;
}
static void installBar() {  // upper right corner of every page
    const char* text[] = { "", "Installing", "Installed.", "Install failed.", "This mod's folder layout wasn't recognised." };
    if (modState == 1) ImGui::Text("Installing: %d%%", (int)modDone); else ImGui::TextUnformatted(text[modState]);
    static int seen = 0;
    if (modState == 2 && seen != 2) { saveChoices(); refresh(); loadChoices(); }
    seen = modState;
    ImGui::SameLine(ImGui::GetWindowWidth() - 320 * ui);
    if (page == 13 ? primary("Fix", Z(100, 36)) : ImGui::Button("Fix", Z(100, 36))) { page = 13; loaded = -1; status.clear(); }
    ImGui::SameLine();
    ImGui::BeginDisabled(busy);
    if (primary("+ Import", Z(200, 36))) {
        wchar_t file[MAX_PATH] = L"";
        OPENFILENAMEW o = {}; o.lStructSize = sizeof(o); o.hwndOwner = GetActiveWindow();
        o.lpstrFilter = L"Mods (ZIP, RAR, 7z)\0*.zip;*.rar;*.7z\0"; o.lpstrFile = file; o.nMaxFile = MAX_PATH;
        o.Flags = OFN_EXPLORER | OFN_ENABLESIZING | OFN_NOCHANGEDIR | OFN_FILEMUSTEXIST;
        std::error_code ec;
        bool chosen = false;
        { SizedDialog sized; chosen = GetOpenFileNameW(&o) != 0; }
        if (chosen && fs::exists(root / "acs.exe", ec) &&
            MessageBoxW(o.hwndOwner, L"Install into the game folder? Files with the same name are replaced.", L"Import", MB_YESNO) == IDYES) {
            busy = true; modDone = 0; modState = 1;
            std::thread(installMod, fs::path(file), root).detach();
        }
    }
    ImGui::EndDisabled();
}
static void appsPage() {
    static int tab = 0;
    for (int i = 0; i < 2; i++) {
        if (i) ImGui::SameLine();
        const char* label = i ? "Python apps" : "Lua apps";
        if (tab == i ? primary(label, Z(180, 40)) : ImGui::Button(label, Z(180, 40))) tab = i;
    }
    std::error_code ec;
    ImGui::BeginChild("apps", ImVec2(0, 0), ImGuiChildFlags_Borders);
    if (tab == 0) {  // Lua apps: a disabled one is moved aside
        fs::path on = root / "apps/lua", off = root / "apps/lua_disabled";
        List enabled = dirs(on), all = enabled, disabled = dirs(off);
        all.insert(all.end(), disabled.begin(), disabled.end());
        std::sort(all.begin(), all.end());
        for (auto& a : all) {
            bool active = std::find(enabled.begin(), enabled.end(), a) != enabled.end();
            if (ImGui::Checkbox(a.c_str(), &active)) {
                fs::create_directories(active ? on : off, ec);
                fs::rename((active ? off : on) / fs::u8path(a), (active ? on : off) / fs::u8path(a), ec);
            }
        }
        if (all.empty()) ImGui::TextUnformatted("No Lua apps installed.");
    } else {  // Python apps: switched in python.ini
        fs::path ini = cfgDir() / "python.ini";
        List all = dirs(root / "apps/python");
        for (auto& a : all) {
            std::string sec = a;
            for (auto& c : sec) c = (char)std::toupper((unsigned char)c);
            bool active = GetPrivateProfileIntW(wide(sec.c_str()).c_str(), L"ACTIVE", 0, ini.c_str()) != 0;
            if (ImGui::Checkbox(a.c_str(), &active)) {
                fs::create_directories(ini.parent_path(), ec);
                WritePrivateProfileStringW(wide(sec.c_str()).c_str(), L"ACTIVE", active ? L"1" : L"0", ini.c_str());
            }
        }
        if (all.empty()) ImGui::TextUnformatted("No Python apps installed.");
    }
    ImGui::EndChild();
}
static std::wstring openFile(const wchar_t* filter) {
    wchar_t file[MAX_PATH] = L"";
    OPENFILENAMEW o = {}; o.lStructSize = sizeof(o); o.hwndOwner = GetActiveWindow();
    o.lpstrFilter = filter; o.lpstrFile = file; o.nMaxFile = MAX_PATH; o.Flags = OFN_EXPLORER | OFN_ENABLESIZING | OFN_NOCHANGEDIR | OFN_FILEMUSTEXIST;
    SizedDialog sized;
    return GetOpenFileNameW(&o) ? file : L"";
}
static bool tabs(const char* a, const char* b, int& tab) {
    int old = tab;
    if (tab == 0 ? primary(a, Z(180, 40)) : ImGui::Button(a, Z(180, 40))) tab = 0;
    ImGui::SameLine();
    if (tab == 1 ? primary(b, Z(180, 40)) : ImGui::Button(b, Z(180, 40))) tab = 1;
    return old != tab;
}
static List iniFiles(const fs::path& dir) {
    List out; std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        if (it->path().extension() == ".ini") out.push_back(it->path().filename().u8string());
    std::sort(out.begin(), out.end());
    return out;
}
static void garagePage() {
    static int tab = 0; static std::string chosen, note;
    heading("Garage"); tabs("Car setups", "Lap times", tab);
    std::error_code ec;
    fs::path docs = cfgDir().parent_path();
    if (tab == 0) {
        fs::path dir = docs / "setups" / fs::u8path(car) / fs::u8path(track);
        ImGui::Text("%s  at  %s", car.c_str(), track.c_str());
        if (ImGui::Button("Import setup") && !car.empty() && !track.empty()) {
            std::wstring from = openFile(L"Setup\0*.ini\0");
            if (!from.empty()) {
                fs::create_directories(dir, ec);
                fs::copy_file(from, dir / fs::path(from).filename(), fs::copy_options::overwrite_existing, ec);
                note = ec ? "Import failed." : "Imported. Load it in the pits, under Setup.";
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Export selected") && !chosen.empty()) {
            std::wstring to = presetDialog(true, L"car_setup.zip");  // saved as a ZIP
            mz_zip_archive z = {};
            std::ifstream in(dir / fs::u8path(chosen), std::ios::binary);
            std::string data((std::istreambuf_iterator<char>(in)), {});
            void* mem = nullptr; size_t size = 0;
            if (!to.empty() && !data.empty() && mz_zip_writer_init_heap(&z, 0, 0)) {
                if (mz_zip_writer_add_mem(&z, chosen.c_str(), data.data(), data.size(), MZ_DEFAULT_COMPRESSION) && mz_zip_writer_finalize_heap_archive(&z, &mem, &size)) {
                    std::ofstream(fs::path(to), std::ios::binary).write((const char*)mem, size); note = "Exported.";
                }
                mz_free(mem); mz_zip_writer_end(&z);
            }
        }
        ImGui::TextUnformatted(note.c_str());
        ImGui::BeginChild("list", ImVec2(0, 0), ImGuiChildFlags_Borders);
        List files = iniFiles(dir);
        for (auto& f : files) if (ImGui::Selectable(f.c_str(), f == chosen, 0, Z(0, 34))) chosen = f;
        if (files.empty()) ImGui::TextUnformatted("No setups for this car and track.");
        ImGui::EndChild();
    } else {
        ImGui::BeginChild("laps", ImVec2(0, 0), ImGuiChildFlags_Borders);
        fs::path ini = docs / "personalbest.ini";
        static wchar_t names[16384];
        GetPrivateProfileSectionNamesW(names, 16384, ini.c_str());
        int shown = 0;
        for (wchar_t* n = names; *n; n += wcslen(n) + 1) {
            int ms = GetPrivateProfileIntW(n, L"TIME", 0, ini.c_str());
            if (ms <= 0) continue;
            ImGui::Text("%d:%02d.%03d    %s", ms / 60000, ms / 1000 % 60, ms % 1000, fs::path(n).u8string().c_str()); shown++;
        }
        if (!shown) ImGui::TextUnformatted("No personal best times saved yet.");
        ImGui::EndChild();
    }
}
static void filtersPage() {
    static int tab = 0; static std::string note;
    heading("Filters and weather"); tabs("PP filters", "Weather", tab);
    std::error_code ec;
    if (tab == 0) {
        fs::path dir = root / "system/cfg/ppfilters", ini = cfgDir() / "video.ini";
        wchar_t now[128]; GetPrivateProfileStringW(L"POST_PROCESS", L"FILTER", L"default", now, 128, ini.c_str());
        std::string current = fs::path(now).u8string();
        if (ImGui::Button("Import filter (.ini)")) {
            std::wstring from = openFile(L"PP filter\0*.ini\0");
            if (!from.empty()) {
                fs::copy_file(from, dir / fs::path(from).filename(), fs::copy_options::overwrite_existing, ec);
                note = ec ? "Import failed." : "Imported.";
            }
        }
        ImGui::SameLine(); ImGui::TextUnformatted(note.empty() ? "For a ZIP, use + Import." : note.c_str());
        ImGui::BeginChild("list", ImVec2(0, 0), ImGuiChildFlags_Borders);
        for (auto& f : iniFiles(dir)) {
            std::string name = f.substr(0, f.size() - 4);
            if (ImGui::Selectable(name.c_str(), name == current, 0, Z(0, 34))) {
                WritePrivateProfileStringW(L"POST_PROCESS", L"FILTER", wide(name.c_str()).c_str(), ini.c_str());
                WritePrivateProfileStringW(L"POST_PROCESS", L"ENABLED", L"1", ini.c_str());
                note = "Selected " + name;
            }
        }
        ImGui::EndChild();
    } else {
        ImGui::BeginChild("list", Z(300, 0), ImGuiChildFlags_Borders);
        for (auto& w : dirs(root / "content/weather")) if (ImGui::Selectable(w.c_str(), w == weather, 0, Z(0, 34))) weather = w;
        ImGui::EndChild();
        ImGui::SameLine();
        float width = ImGui::GetContentRegionAvail().x;
        picture(root / "content/weather" / fs::u8path(weather) / "preview.png", ImVec2(width, width * 0.5f));
    }
}
static void icon(int i, ImVec2 c) {
    ImDrawList* d = ImGui::GetWindowDrawList(); ImU32 w = IM_COL32_WHITE; float x = c.x, y = c.y;
    auto box = [&](float a, float b, float e, float f) { d->AddRectFilled(ImVec2(x + a, y + b), ImVec2(x + e, y + f), w, 2); };
    if (i == 0) { d->AddTriangleFilled(ImVec2(x - 11, y - 1), ImVec2(x, y - 11), ImVec2(x + 11, y - 1), w); box(-7, -2, 7, 9); }
    else if (i == 1) { box(-11, -1, 11, 6); box(-6, -7, 6, 0); box(-9, 5, -4, 10); box(4, 5, 9, 10); }
    else if (i == 2) d->AddEllipse(c, Z(12, 7), w, -0.4f, 0, 3);
    else if (i == 3) { d->AddCircle(c, 10, w, 0, 3); box(-9, -1, 9, 2); box(-1, 0, 2, 9); }
    else if (i == 4) { d->AddRect(ImVec2(x - 11, y - 8), ImVec2(x + 11, y + 6), w, 2, 0, 2); box(-5, 7, 5, 10); }
    else if (i == 5) { box(-10, -4, -4, 4); d->AddTriangleFilled(ImVec2(x - 6, y), ImVec2(x + 3, y - 10), ImVec2(x + 3, y + 10), w); box(7, -6, 9, 6); }
    else if (i == 6) for (int k = -1; k <= 1; k++) box(-10.0f, k * 7.0f - 2, 10.0f, k * 7.0f + 2);
    else if (i == 11) { box(-10, -4, 10, 9); box(-4, -9, 4, -4); }
    else if (i == 12) { d->AddCircle(c, 10, w, 0, 3); d->AddCircleFilled(c, 4, w); }
    else if (i == 10) { box(-10, -10, -2, -2); box(2, -10, 10, -2); box(-10, 2, -2, 10); box(2, 2, 10, 10); }
    else if (i == 9) { d->AddCircle(c, 10, w, 0, 3); d->AddLine(ImVec2(x - 5, y), ImVec2(x - 1, y + 4), w, 3); d->AddLine(ImVec2(x - 1, y + 4), ImVec2(x + 6, y - 4), w, 3); }
    else { d->AddCircle(c, 7, w, 0, 4); d->AddCircleFilled(c, 2, w); }
}
static bool slant(const char* label, ImVec2 size, bool on, float scale = 1.0f) {  // slanted racing button
    ImVec2 p = ImGui::GetCursorScreenPos();
    bool hit = ImGui::InvisibleButton(label, size);
    ImDrawList* d = ImGui::GetWindowDrawList();
    float k = size.y * 0.3f;
    ImU32 col = on ? U(RED) : ImGui::IsItemHovered() ? IM_COL32(52, 56, 70, 255) : U(PANEL);
    d->AddQuadFilled(ImVec2(p.x + k, p.y), ImVec2(p.x + size.x, p.y), ImVec2(p.x + size.x - k, p.y + size.y), ImVec2(p.x, p.y + size.y), col);
    ImFont* font = ImGui::GetFont(); float fs = ImGui::GetFontSize() * scale;
    const char* end = strstr(label, "##"); if (!end) end = label + strlen(label);
    ImVec2 t = font->CalcTextSizeA(fs, FLT_MAX, 0, label, end);
    d->AddText(font, fs, ImVec2(p.x + (size.x - t.x) / 2, p.y + (size.y - t.y) / 2), IM_COL32_WHITE, label, end);
    return hit;
}
static void stripes(ImVec2 a, float w, float h) {  // diagonal red livery over the banner
    ImDrawList* d = ImGui::GetWindowDrawList();
    float x = a.x + w * 0.46f, k = h * 0.45f;
    d->AddQuadFilled(ImVec2(a.x, a.y), ImVec2(x + k, a.y), ImVec2(x, a.y + h), ImVec2(a.x, a.y + h), IM_COL32(10, 11, 15, 235));
    const float bars[][2] = { {0, 22}, {32, 9}, {50, 4} };
    for (auto& b : bars)
        d->AddQuadFilled(ImVec2(x + k + b[0], a.y), ImVec2(x + k + b[0] + b[1], a.y), ImVec2(x + b[0] + b[1], a.y + h), ImVec2(x + b[0], a.y + h), U(RED));
}
static void tick(bool ok, const std::string& text) {  // drawn mark, so no special font is needed
    ImVec2 p = ImGui::GetCursorScreenPos(); float h = ImGui::GetTextLineHeight();
    ImU32 c = ok ? IM_COL32(46, 204, 113, 255) : IM_COL32(240, 80, 80, 255);
    ImDrawList* d = ImGui::GetWindowDrawList();
    if (ok) { d->AddLine(ImVec2(p.x, p.y + h * 0.55f), ImVec2(p.x + h * 0.3f, p.y + h * 0.8f), c, 3);
              d->AddLine(ImVec2(p.x + h * 0.3f, p.y + h * 0.8f), ImVec2(p.x + h * 0.8f, p.y + h * 0.2f), c, 3); }
    else { d->AddLine(ImVec2(p.x, p.y + h * 0.2f), ImVec2(p.x + h * 0.6f, p.y + h * 0.8f), c, 3);
           d->AddLine(ImVec2(p.x, p.y + h * 0.8f), ImVec2(p.x + h * 0.6f, p.y + h * 0.2f), c, 3); }
    ImGui::Dummy(ImVec2(h, h)); ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, c); ImGui::TextUnformatted(text.c_str()); ImGui::PopStyleColor();
}
static void fixPage() {
    static std::string note[3];
    static std::vector<std::pair<std::string, bool>> checks;
    static bool proton = false, fonts = false;
    static double next = 0;
    std::error_code ec;
    if (ImGui::GetTime() >= next) {  // re-check once a second, not every frame
        next = ImGui::GetTime() + 1;
        checks.clear();
        auto add = [&](const std::string& n, bool ok) { checks.push_back({ n, ok }); };
        auto has = [&](const char* f) { std::error_code e; return fs::exists(root / f, e); };
        for (const char* f : { "acs.exe", "acs.pdb", "content/cars", "content/tracks", "content/fonts", "system/cfg" }) add(f, has(f));
        fonts = true;
        for (const char* f : { "content/fonts/system/segoeui.ttf", "content/fonts/system/verdana.ttf", "content/fonts/system/verdanai.ttf" }) { add(f, has(f)); fonts = fonts && has(f); }
        auto model = [&](const fs::path& dir) {
            std::error_code e;
            for (fs::directory_iterator it(dir, e), end; !e && it != end; it.increment(e)) if (it->path().extension() == ".kn5") return true;
            return false;
        };
        if (!car.empty()) {
            fs::path c = root / "content/cars" / fs::u8path(car);
            add(car + ": car data", fs::exists(c / "data.acd", ec) || fs::exists(c / "data", ec));
            add(car + ": model (.kn5)", model(c));
        }
        if (!track.empty()) add(track + ": model (.kn5)", model(root / "content/tracks" / fs::u8path(track)));
        add("controls.ini", fs::exists(cfgDir() / "controls.ini", ec));
        add("Proton fix file inside this app", FindResourceW(nullptr, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(10)) != nullptr);
        proton = fs::exists(root / "dbghelp_wine.dll", ec);
    }
    ImGui::TextDisabled("Proton, font and controls fixes.");
    const char* wine = nullptr;
    if (HMODULE nt = GetModuleHandleW(L"ntdll.dll"))
        if (auto get = (const char* (*)())(void*)GetProcAddress(nt, "wine_get_version")) wine = get();
    ImGui::BeginChild("ver", Z(0, 100), ImGuiChildFlags_Borders);
    ImGui::Text("Wine version: %s", wine ? wine : "Unable to detect");
    ImGui::TextWrapped("The launcher can't read your Proton version. Check it in the container settings.");
    ImGui::EndChild();
    float w = (ImGui::GetContentRegionAvail().x - 2 * ImGui::GetStyle().ItemSpacing.x) / 3;
    auto card = [&](const char* id, const char* title, bool ok, const char* state, const char* text) {
        ImGui::BeginChild(id, ImVec2(w, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
        ImGui::TextUnformatted(title); tick(ok, state);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
        ImGui::TextWrapped("%s", text); ImGui::PopStyleColor();
    };
    ImVec2 wide_(-1, 48 * ui);
    ImGui::BeginDisabled(busy);
    card("p", "Proton fix", proton, proton ? "Installed" : "Not installed", "For newer Proton, when CSP says it failed to patch. Undo it before changing Proton.");
    if (primary("Install", ImVec2(ImGui::GetContentRegionAvail().x, 48))) { note[0] = installFix(root); next = 0; }
    if (ImGui::Button("Undo", wide_)) { note[0] = removeFix(root); next = 0; }
    ImGui::TextWrapped("%s", note[0].c_str()); ImGui::EndChild(); ImGui::SameLine();
    card("f", "Font fix", fonts, fonts ? "Installed" : "Not installed", "For the missing segoeui.ttf message.");
    if (primary("Install##font", ImVec2(ImGui::GetContentRegionAvail().x, 48))) { note[1] = fontFix(root); next = 0; }
    ImGui::TextWrapped("%s", note[1].c_str()); ImGui::EndChild(); ImGui::SameLine();
    card("c", "Controls fix", true, "Ready", "For the message that controls are not configured correctly. Restores default controls.");
    if (primary("Repair controls.ini", ImVec2(ImGui::GetContentRegionAvail().x, 48))) { if (MessageBoxW(GetActiveWindow(), L"Replace your controls with the defaults? A backup is saved first.", L"Controls fix", MB_YESNO | MB_DEFBUTTON2) == IDYES) { note[2] = repairControls(true); next = 0; } }
    ImGui::TextWrapped("%s", note[2].c_str()); ImGui::EndChild();
    ImGui::EndDisabled();
    ImGui::BeginChild("files", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    ImGui::TextUnformatted("Game file check");
    if (ImGui::BeginTable("t", 2, ImGuiTableFlags_SizingStretchSame)) {
        for (auto& c : checks) { ImGui::TableNextColumn(); tick(c.second, c.first); }
        ImGui::EndTable();
    }
    ImGui::EndChild();
}
static int sizePick = 1, custom = 120, wall = 0, dark = 60;  // wall: none, red fade, carbon, picture
static std::string wallFile;
static bool relook = true;
static void saveLook() { std::ofstream(exeDir / "look.txt") << sizePick << ' ' << custom << ' ' << wall << ' ' << dark << '\n' << wallFile; }
static void loadLook() {
    std::ifstream in(exeDir / "look.txt"); int a, b, c, d;
    if (!(in >> a >> b >> c >> d)) return;
    sizePick = (std::min)(3, (std::max)(0, a)); custom = (std::min)(180, (std::max)(70, b));
    wall = (std::min)(3, (std::max)(0, c)); dark = (std::min)(90, (std::max)(0, d));
    in.ignore(); std::getline(in, wallFile);
}
static ImVec4* const COLORS[] = { &RED, &BACK, &PANEL, &INK };
static void applyColors() {
    ImVec4* c = ImGui::GetStyle().Colors;
    ImVec4 hover(PANEL.x + 0.08f, PANEL.y + 0.09f, PANEL.z + 0.10f, 1);
    c[ImGuiCol_Button] = c[ImGuiCol_FrameBg] = ImVec4(PANEL.x, PANEL.y, PANEL.z, 1 - glass / 100.0f);
    c[ImGuiCol_ButtonHovered] = c[ImGuiCol_FrameBgHovered] = hover;
    c[ImGuiCol_ButtonActive] = c[ImGuiCol_FrameBgActive] = RED;
    c[ImGuiCol_SliderGrab] = c[ImGuiCol_SliderGrabActive] = c[ImGuiCol_CheckMark] = RED;
    c[ImGuiCol_Header] = c[ImGuiCol_HeaderActive] = RED;
    c[ImGuiCol_HeaderHovered] = hover;
    c[ImGuiCol_PopupBg] = BACK;
    c[ImGuiCol_Text] = INK;
    c[ImGuiCol_TextDisabled] = ImVec4(INK.x, INK.y, INK.z, 0.55f);
}
static void saveColors() {
    std::ofstream o(exeDir / "colors.txt");
    for (ImVec4* c : COLORS) o << c->x << ' ' << c->y << ' ' << c->z << '\n';
    o << blurAmount << ' ' << glass << '\n';
}
static void loadColors() {
    std::ifstream in(exeDir / "colors.txt");
    for (ImVec4* c : COLORS) { float r, g, b; if (in >> r >> g >> b) *c = ImVec4(r, g, b, 1); }
    int b, g;
    if (in >> b >> g) { blurAmount = (std::min)(100, (std::max)(0, b)); glass = (std::min)(80, (std::max)(0, g)); }
}
static void colorSettings() {
    ImGui::Separator(); ImGui::TextUnformatted("UI colours");
    const char* names[] = { "Accent", "Background", "Buttons and panels", "Text" };
    static int sel = 0;
    for (int i = 0; i < 4; i++) {
        if (sel == i ? primary(names[i], Z(250, 40)) : ImGui::Button(names[i], Z(250, 40))) sel = i;
        if (i % 2 == 0) ImGui::SameLine();
    }
    ImVec4& col = *COLORS[sel];
    ImGui::SetNextItemWidth(320 * ui);
    if (ImGui::ColorPicker3("##wheel", &col.x, ImGuiColorEditFlags_PickerHueWheel | ImGuiColorEditFlags_NoSidePreview | ImGuiColorEditFlags_DisplayHex)) applyColors();
    if (ImGui::IsItemDeactivatedAfterEdit()) saveColors();
    float h, sat, v; ImGui::ColorConvertRGBtoHSV(col.x, col.y, col.z, h, sat, v);
    int bright = (int)(v * 100 + 0.5f);
    ImGui::SetNextItemWidth(320 * ui);
    if (ImGui::SliderInt("Brightness", &bright, 5, 100, "%d%%")) { ImGui::ColorConvertHSVtoRGB(h, sat, bright / 100.0f, col.x, col.y, col.z); applyColors(); }
    if (ImGui::IsItemDeactivatedAfterEdit()) saveColors();
    ImGui::SetNextItemWidth(320 * ui);
    if (ImGui::SliderInt("See-through", &glass, 0, 80, "%d%%")) applyColors();
    if (ImGui::IsItemDeactivatedAfterEdit()) saveColors();
    if (ImGui::Button("Reset colours", Z(360, 44))) {
        RED = ImVec4(0.88f, 0.06f, 0.16f, 1); BACK = ImVec4(0.06f, 0.06f, 0.06f, 1);
        PANEL = ImVec4(0.12f, 0.13f, 0.17f, 1); INK = ImVec4(1, 1, 1, 1); glass = 0;
        applyColors(); saveColors();
    }
}
static void applyLook() {  // between frames only: rebuilds the font so it stays sharp
    static const ImGuiStyle base = ImGui::GetStyle();
    const float sizes[] = { 0.85f, 1.0f, 1.2f };
    ui = sizePick == 3 ? custom / 100.0f : sizes[sizePick];
    ImGui::GetStyle() = base; ImGui::GetStyle().ScaleAllSizes(ui);
    ImGuiIO& io = ImGui::GetIO(); io.Fonts->Clear();
    std::error_code ec; bool found = false;
    for (const char* f : { "C:\\Windows\\Fonts\\segoeui.ttf", "C:\\Windows\\Fonts\\tahoma.ttf", "C:\\Windows\\Fonts\\arial.ttf" })
        if (fs::exists(f, ec)) { io.Fonts->AddFontFromFileTTF(f, 20.0f * ui); found = true; break; }
    if (!found) { io.Fonts->AddFontDefault(); io.FontGlobalScale = ui; }
    applyColors();
    ImGui_ImplDX11_InvalidateDeviceObjects();
}
static void wallpaper() {
    ImDrawList* dl = ImGui::GetBackgroundDrawList(); ImVec2 end = ImGui::GetIO().DisplaySize;
    if (wall == 1) dl->AddRectFilledMultiColor(ImVec2(0, 0), end, U(ImVec4(RED.x * 0.35f, RED.y * 0.35f, RED.z * 0.35f, 1)), U(BACK), U(BACK), U(BACK));
    if (wall == 2) for (float x = -end.y; x < end.x; x += 40) dl->AddLine(ImVec2(x, 0), ImVec2(x + end.y, end.y), IM_COL32(30, 31, 36, 255), 14);
    if (wall != 3) return;
    static int shown = -1;
    if (shown < 0 || !ImGui::IsMouseDown(0)) shown = blurAmount;  // re-blur once the slider is let go
    Tex t = texture(fs::u8path(wallFile), shown);
    if (!t.view) return;
    float k = (std::max)(end.x / t.w, end.y / t.h), u = (1 - end.x / (t.w * k)) / 2, v = (1 - end.y / (t.h * k)) / 2;
    dl->AddImage((ImTextureID)t.view, ImVec2(0, 0), end, ImVec2(u, v), ImVec2(1 - u, 1 - v));
    dl->AddRectFilled(ImVec2(0, 0), end, IM_COL32(0, 0, 0, dark * 255 / 100));
}
static void lookSettings() {
    ImGui::Separator(); ImGui::TextUnformatted("UI size");
    const char* names[] = { "Small", "Medium", "Large", "Custom" };
    for (int i = 0; i < 4; i++) {
        if (i) ImGui::SameLine();
        if (sizePick == i ? primary(names[i], Z(130, 44)) : ImGui::Button(names[i], Z(130, 44))) { sizePick = i; if (i < 3) { relook = true; saveLook(); } }
    }
    if (sizePick == 3) {
        ImGui::SetNextItemWidth(360 * ui); ImGui::SliderInt("Custom size", &custom, 70, 180, "%d%%");
        if (primary("Apply", Z(360, 44))) { relook = true; saveLook(); }
    }
    ImGui::Separator(); ImGui::TextUnformatted("Wallpaper");
    const char* walls[] = { "None", "Accent fade", "Carbon" };
    for (int i = 0; i < 3; i++) {
        if (i) ImGui::SameLine();
        if (wall == i ? primary(walls[i], Z(176, 70)) : ImGui::Button(walls[i], Z(176, 70))) { wall = i; saveLook(); }
    }
    static std::string note;
    if (ImGui::Button("Choose picture...", Z(548, 44))) {
        std::wstring from = openFile(L"Pictures (JPG, PNG, BMP)\0*.jpg;*.jpeg;*.png;*.bmp\0");
        if (!from.empty()) {
            if (texture(from).view) { wallFile = fs::path(from).u8string(); wall = 3; note.clear(); saveLook(); }
            else note = "Couldn't load that picture (4096 x 4096 at most).";
        }
    }
    if (!note.empty()) ImGui::TextWrapped("%s", note.c_str());
    if (wall == 3) {
        ImGui::SetNextItemWidth(360 * ui); ImGui::SliderInt("Blur", &blurAmount, 0, 100, "%d%%"); if (ImGui::IsItemDeactivatedAfterEdit()) saveColors();
        ImGui::SetNextItemWidth(360 * ui); ImGui::SliderInt("Darkness", &dark, 0, 90, "%d%%"); if (ImGui::IsItemDeactivatedAfterEdit()) saveLook(); }
}
// Home page paint: these only draw, so nothing on the page moves
static void homeFrame() {  // red keyline round the picture under the mouse, to show it can be clicked
    if (ImGui::IsItemHovered())
        ImGui::GetWindowDrawList()->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), U(RED), 10, 0, 3 * ui);
}
static void homeCell() {  // panel behind one column of the top row
    ImGui::TableSetBgColor(ImGuiTableBgTarget_CellBg, U(ImVec4(PANEL.x, PANEL.y, PANEL.z, 0.75f * (1 - glass / 100.0f))));
}
static void draw(HWND hwnd) {
    wallpaper();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
    ImGui::Begin("main", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground);
    const char* names[] = { "Home", "Contents", "Tracks", "Controls", "Graphics", "Audio", "CSP", "Settings", "CSP Settings", "Assists", "Apps", "Garage", "Filters" };
    bool hasCsp = cspInstalled();
    if (page == 8 && !hasCsp) page = 6;
    if (page == 2) page = 1;  // cars and tracks share one page
    heading("AC");
    for (int i : { 0, 1, 3, 9, 4, 5, 10, 6, 8, 7 }) {
        if (i == 8 && !hasCsp) continue;
        const float need = ImGui::CalcTextSize(names[i]).x + 24 * ui;
        ImGui::SameLine();
        if (ImGui::GetContentRegionAvail().x < need + 320 * ui) ImGui::NewLine();  // wrap before Fix and Import
        if (page == i ? primary(names[i], ImVec2(need, 36 * ui)) : ImGui::Button(names[i], ImVec2(need, 36 * ui))) { page = i; loaded = -1; status.clear(); }
    }
    ImGui::SameLine();
    installBar();
    ImGui::BeginChild("body");
    if (page != 0) heading(page == 13 ? "Fix" : page == 6 ? "Custom Shaders Patch" : names[page]);
    float half = (ImGui::GetContentRegionAvail().x - 10) / 2;
    if (page == 0) {
        // pictures give up height first, so Launch Game stays on screen
        const float line = ImGui::GetFrameHeightWithSpacing();
        const float rest = 2 * (ImGui::GetTextLineHeightWithSpacing() + line) + 5 * line + 128 * ui;
        float shot = (std::max)(60.0f * ui, (std::min)(ImGui::GetContentRegionAvail().y - rest, ImGui::GetIO().DisplaySize.y * 0.30f));
        auto slider = [](const char* label, const char* id, int* v, int lo, int hi, const char* fmt) {
            ImGui::TextDisabled("%s", label);
            ImGui::SetNextItemWidth(-1); ImGui::SliderInt(id, v, lo, hi, fmt);
        };
        const ImVec4 well(BACK.x, BACK.y, BACK.z, 0.85f), lit(RED.x, RED.y, RED.z, 0.35f);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3 * ui);
        ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, 2 * ui);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, well);
        ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, lit);
        ImGui::PushStyleColor(ImGuiCol_FrameBgActive, lit);
        ImGui::PushStyleColor(ImGuiCol_SliderGrab, RED);
        ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, RED);
        ImGui::PushStyleColor(ImGuiCol_CheckMark, RED);
        // top row: car, track, then the conditions
        float seam[4] = {}, topY = ImGui::GetCursorScreenPos().y;
        if (ImGui::BeginTable("top", 5, ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableNextColumn(); homeCell();
            picture(carImage(), ImVec2(ImGui::GetContentRegionAvail().x, shot));
            homeFrame();
            if (ImGui::IsItemClicked()) page = 1;
            { std::string was = car; combo("CAR", cars, car); if (car != was) loadSkins(); }
            combo("LIVERY", skins, skin);
            ImGui::TableNextColumn(); homeCell(); seam[0] = ImGui::GetCursorScreenPos().x;
            picture(trackImage(), ImVec2(ImGui::GetContentRegionAvail().x, shot));
            homeFrame();
            if (ImGui::IsItemClicked()) page = 1;
            { std::string was = track; combo("TRACK", tracks, track); if (track != was) loadLayouts(); }
            combo("LAYOUT", layouts, layout);
            ImGui::TableNextColumn(); homeCell(); seam[3] = ImGui::GetCursorScreenPos().x;
            outline(ImVec2(ImGui::GetContentRegionAvail().x, shot));
            ImGui::TextDisabled("LAYOUT MAP");
            ImGui::TableNextColumn(); homeCell(); seam[1] = ImGui::GetCursorScreenPos().x;
            slider("TIME", "##h", &hour, 8, 18, "%d:00");
            slider("AIR TEMPERATURE", "##a", &ambient, 0, 40, "%d C");
            slider("ROAD TEMPERATURE", "##r", &road, 0, 60, "%d C");
            ImGui::TableNextColumn(); homeCell(); seam[2] = ImGui::GetCursorScreenPos().x;
            combo("WEATHER", dirs(root / "content/weather"), weather);
            slider("TRACK GRIP", "##g", &grip, 80, 100, "%d%%");
            ImGui::EndTable();
            for (float x : seam)  // dark gaps that split the row into four panels
                ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(x - ImGui::GetStyle().CellPadding.x - 2 * ui, topY),
                    ImVec2(x - ImGui::GetStyle().CellPadding.x + 2 * ui, ImGui::GetItemRectMax().y), U(BACK));
        }
        ImGui::Separator();
        // session tabs, with that session's options underneath
        const char* modes[] = { "Practice", "Hot Lap", "Race", "Drift", "Drag" };
        for (int i = 0; i < 5; i++) {
            if (i) ImGui::SameLine();
            if (slant(modes[i], Z(124, 40), hotlap == i)) hotlap = i;
        }
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(PANEL.x, PANEL.y, PANEL.z, 0.55f * (1 - glass / 100.0f)));
        ImGui::BeginChild("session", Z(0, -60), ImGuiChildFlags_Borders);
        ImGui::PopStyleColor();
        {  // accent rule joining the panel to the session tabs
            ImVec2 a = ImGui::GetWindowPos();
            ImGui::GetWindowDrawList()->AddRectFilled(a, ImVec2(a.x + ImGui::GetWindowWidth(), a.y + 3 * ui), U(RED));
        }
        if (hotlap == 2 && ImGui::BeginTable("race", 2, ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableNextColumn(); slider("LAPS", "##l", &laps, 1, 30, "%d");
            ImGui::TableNextColumn(); slider("AI CARS", "##o", &opponents, 1, 15, "%d");
            ImGui::EndTable();
        }
        if (hotlap != 2 && hotlap != 4) {
            int h = sessionMin / 60, m = sessionMin % 60;
            ImGui::AlignTextToFramePadding(); ImGui::TextDisabled("SESSION TIME");
            ImGui::SameLine(); ImGui::SetNextItemWidth(150 * ui); bool edited = ImGui::InputInt("hours", &h);
            ImGui::SameLine(); ImGui::SetNextItemWidth(150 * ui); edited = ImGui::InputInt("minutes", &m, 5) || edited;
            if (edited) sessionMin = (std::min)(1440, (std::max)(1, h * 60 + m));
        }
        bool pen = penalties != 0;
        if (ImGui::Checkbox("Penalties", &pen)) penalties = pen;
        ImGui::AlignTextToFramePadding(); ImGui::TextDisabled("SPAWN");
        if (hotlap == 2 || hotlap == 4) { ImGui::SameLine(); ImGui::TextUnformatted("Starting grid"); }
        else {
            const char* places[] = { "Pit", "Start line", "Hot lap start" };
            for (int i = 0; i < 3; i++) {
                ImGui::SameLine();
                if (slant(places[i], Z(160, 36), spawn == i)) spawn = i;
            }
        }
        std::error_code wfx;
        fs::path def = root / "extension/config/weather_fx.ini";
        if (fs::exists(def, wfx)) {
            fs::path mine = cfgDir() / "extension/weather_fx.ini";
            wchar_t d[16], n[16];
            GetPrivateProfileStringW(L"BASIC", L"ENABLED", L"0", d, 16, def.c_str());
            GetPrivateProfileStringW(L"BASIC", L"ENABLED", d, n, 16, mine.c_str());
            bool on = n[0] == L'1';
            if (ImGui::Checkbox("CSP Weather FX (turn off if it stays night)", &on)) {
                fs::create_directories(mine.parent_path(), wfx);
                WritePrivateProfileStringW(L"BASIC", L"ENABLED", on ? L"1" : L"0", mine.c_str());
            }
        }
        ImGui::TextWrapped("%s", status.c_str());
        ImGui::EndChild();
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (std::max)(0.0f, ImGui::GetContentRegionAvail().x - 300));
        {  // livery stripes running into the launch button
            ImVec2 p = ImGui::GetCursorScreenPos(); float h = 48 * ui, k = h * 0.3f;
            const float bars[][2] = { {18, 14}, {34, 8}, {46, 4} };  // distance left of the button, width
            for (auto& b : bars) {
                float x = p.x - b[0] * ui, w = b[1] * ui;
                ImGui::GetWindowDrawList()->AddQuadFilled(ImVec2(x + k, p.y), ImVec2(x + k + w, p.y), ImVec2(x + w, p.y + h), ImVec2(x, p.y + h), U(RED));
            }
        }
        if (slant("Launch Game", Z(300, 48), true, 1.3f)) launch();
        ImGui::PopStyleColor(6); ImGui::PopStyleVar(2);
    } else if (page == 1) {
        ImGui::BeginChild("carside", ImVec2(half, 0));
        picture(carImage(), ImVec2(half, half * 0.4f));
        combo("LIVERY", skins, skin);
        ImGui::TextDisabled("DRIVER");
        ImGui::SetNextItemWidth(-1); ImGui::InputText("##driver", driver, sizeof(driver));
        if (ImGui::IsItemDeactivatedAfterEdit()) saveChoices();
        if (column("CARS", cars, car, 0)) loadSkins();
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("trackside", ImVec2(0, 0));
        picture(trackImage(), ImVec2(half, half * 0.4f));
        combo("LAYOUT", layouts, layout);
        if (column("TRACKS", tracks, track, 0)) loadLayouts();
        ImGui::EndChild();
    } else if (page == 6) {
        cspPage();
    } else if (page == 7) {
        ImGui::TextDisabled("GAME FOLDER"); ImGui::TextWrapped("%s", root.u8string().c_str());
        if (ImGui::Button("Browse", Z(220, 52))) pickFolder(hwnd);
        if (ImGui::Button("Rescan cars and tracks", Z(220, 52))) refresh();
        bool close = !keepOpen();
        if (toggle("##close", &close)) {
            std::error_code ec;
            if (close) fs::remove(exeDir / "keep_open.txt", ec); else std::ofstream(exeDir / "keep_open.txt") << 1;
        }
        ImGui::SameLine(); ImGui::TextUnformatted("Close launcher while playing (saves RAM)");
        lookSettings();
        colorSettings();
    } else if (page == 10) {
        appsPage();
    } else if (page == 11) {
        garagePage();
    } else if (page == 12) {
        filtersPage();
    } else if (page == 13) {
        fixPage();
    } else if (page == 8) {
        cspSettings();
    } else settingsPage(names[page]);
    ImGui::EndChild();
    ImGui::End();
}
static void target() {
    ID3D11Texture2D* back = nullptr;
    if (SUCCEEDED(swap->GetBuffer(0, IID_PPV_ARGS(&back)))) { dev->CreateRenderTargetView(back, nullptr, &rtv); back->Release(); }
}
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (waiting && (m == WM_KEYDOWN || m == WM_SYSKEYDOWN)) {
        if (w != VK_ESCAPE) {
            char b[8]; std::snprintf(b, sizeof(b), "0x%02X", (unsigned)w);
            waiting->val = b; waiting->touched = true;
        }
        waiting = nullptr;
        return 0;
    }
    if (ImGui_ImplWin32_WndProcHandler(h, m, w, l)) return 1;
    if (m == WM_SIZE && swap && w != SIZE_MINIMIZED) {
        if (rtv) { rtv->Release(); rtv = nullptr; }
        if (lastFrame) { lastFrame->Release(); lastFrame = nullptr; }
        swap->ResizeBuffers(0, LOWORD(l), HIWORD(l), DXGI_FORMAT_UNKNOWN, 0); target();
    }
    if (m == WM_PAINT && swap && lastFrame) {  // a file window runs its own loop, so repaint from the copy
        ID3D11Texture2D* back = nullptr;
        if (SUCCEEDED(swap->GetBuffer(0, IID_PPV_ARGS(&back)))) { ctx->CopyResource(back, lastFrame); back->Release(); swap->Present(0, 0); }
        ValidateRect(h, nullptr); return 0;
    }
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(h, m, w, l);
}
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR args, int) {
    CoInitialize(nullptr);
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    root = exeDir = fs::path(exe).parent_path();
    std::string saved; std::ifstream in(exeDir / "ac_path.txt");
    if (std::getline(in, saved) && !saved.empty()) root = fs::u8path(saved);

    isScreen = wcsstr(args, L"--ui") != nullptr;
    // The first process stays alive (the container shortcut watches it) and only waits.
    while (!isScreen) {
        HANDLE child = nullptr;
        if (!start(exe, L" --ui", exeDir, &child)) break;  // could not start a child: draw here instead
        SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
        WaitForSingleObject(child, INFINITE);
        DWORD code = 0; GetExitCodeProcess(child, &code); CloseHandle(child);
        if (code != 42) return 0;  // the launcher was closed
        std::ifstream again(exeDir / "ac_path.txt"); std::string folder;
        if (std::getline(again, folder) && !folder.empty()) root = fs::u8path(folder);
        std::error_code ec;
        if (fs::exists(root / "dwrite.dll", ec)) { wineOverride(); SetEnvironmentVariableW(L"WINEDLLOVERRIDES", L"dwrite=n,b"); }
        HANDLE game = nullptr;
        if (start(root / "acs.exe", L"", root, &game)) { waitForGame(game); CloseHandle(game); }
    }
    WNDCLASSW wc = {}; wc.lpfnWndProc = proc; wc.hInstance = inst; wc.lpszClassName = L"ACLauncher";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW); wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(100)); RegisterClassW(&wc);
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"ACLauncher", WS_OVERLAPPEDWINDOW, 50, 50, 1100, 600, nullptr, nullptr, inst, nullptr);
    DXGI_SWAP_CHAIN_DESC sd = {}; sd.BufferCount = 2; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.OutputWindow = hwnd; sd.SampleDesc.Count = 1; sd.Windowed = TRUE;
    if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &sd, &swap, &dev, nullptr, &ctx))) {
        MessageBoxW(hwnd, L"DirectX 11 is not available. Check DXVK in the container.", L"Error", MB_OK); return 1;
    }
    target(); ShowWindow(hwnd, SW_MAXIMIZE);
    ImGui::CreateContext(); ImGuiIO& io = ImGui::GetIO(); io.IniFilename = nullptr;
    ImGui::StyleColorsDark();
    ImGuiStyle& st = ImGui::GetStyle();
    st.Colors[ImGuiCol_Button] = st.Colors[ImGuiCol_FrameBg] = ImVec4(0.12f, 0.13f, 0.17f, 1);
    st.Colors[ImGuiCol_ButtonHovered] = st.Colors[ImGuiCol_FrameBgHovered] = ImVec4(0.20f, 0.22f, 0.27f, 1);
    st.Colors[ImGuiCol_SliderGrab] = st.Colors[ImGuiCol_SliderGrabActive] = st.Colors[ImGuiCol_CheckMark] = RED;
    st.GrabMinSize = 30;
    ImGuiStyle& s = ImGui::GetStyle();
    s.FrameRounding = s.ChildRounding = 10;
    s.Colors[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0); s.FramePadding = Z(12, 10); s.ItemSpacing = Z(10, 10); s.ScrollbarSize = 26;
    s.Colors[ImGuiCol_Header] = s.Colors[ImGuiCol_HeaderActive] = ImVec4(0.80f, 0.06f, 0.15f, 1);
    ImGui_ImplWin32_Init(hwnd); ImGui_ImplDX11_Init(dev, ctx);
    refresh();
    loadChoices();
    loadLook();
    loadColors();

    int frames = 3; MSG msg = {};
    while (msg.message != WM_QUIT) {
        if (frames <= 0) WaitMessage();  // idle: no drawing until something happens
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); frames = 3; }
        if (msg.message == WM_QUIT || !rtv) { frames = 0; continue; }
        if (relook) { relook = false; applyLook(); frames = 3; }
        ImGui_ImplDX11_NewFrame(); ImGui_ImplWin32_NewFrame(); ImGui::NewFrame();
        draw(hwnd);
        if (busy || modState == 1) frames = 2;  // keep progress moving
        ImGui::Render();
        const float bg[4] = { BACK.x, BACK.y, BACK.z, 1 };
        ctx->OMSetRenderTargets(1, &rtv, nullptr); ctx->ClearRenderTargetView(rtv, bg);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        ID3D11Texture2D* back = nullptr;
        if (SUCCEEDED(swap->GetBuffer(0, IID_PPV_ARGS(&back)))) {
            if (!lastFrame) { D3D11_TEXTURE2D_DESC d; back->GetDesc(&d); d.BindFlags = 0; dev->CreateTexture2D(&d, nullptr, &lastFrame); }
            if (lastFrame) ctx->CopyResource(lastFrame, back);
            back->Release();
        }
        swap->Present(1, 0); frames--;
    }
    saveChoices();
    ImGui_ImplDX11_Shutdown(); ImGui_ImplWin32_Shutdown(); ImGui::DestroyContext();
    return 0;
}
