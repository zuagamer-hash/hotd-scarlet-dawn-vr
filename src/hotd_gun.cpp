// ============================================================================
// HOTD Scarlet Dawn VR Gun - UEVR plugin
//
// Turns the VR controller into a light gun:
//   * every frame the controller's aim ray is turned into the exact screen
//     position the game would need to "see" to hit what you point at, and
//     that position is sent as an absolute mouse position (or a virtual
//     gamepad stick) to the arcade loader (JConfig / amdaemon).
//   * trigger = shoot, point off-screen + trigger = reload (arcade style),
//     extra buttons for reload / start / coin / sub-trigger.
//   * haptic kick on every shot.
//
// Settings: hotd_gun.ini next to this DLL (hot-reloaded while playing).
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <map>
#include <mutex>
#include <algorithm>
#include <cwctype>
#include <fstream>
#include <set>
#include <iterator>

#include "uevr/API.h"
#include "openvr/openvr.h"

// ----------------------------------------------------------------------------
// globals
// ----------------------------------------------------------------------------
static const UEVR_PluginInitializeParam* g_param = nullptr;
static const UEVR_VRData* g_vr = nullptr;
static HMODULE g_module = nullptr;
static std::wstring g_dir;          // folder of this DLL (profile/plugins)
static std::wstring g_ini_path;

#define LOGI(...) do { if (g_param) g_param->functions->log_info("[HOTDGun] " __VA_ARGS__); } while (0)
#define LOGW(...) do { if (g_param) g_param->functions->log_warn("[HOTDGun] " __VA_ARGS__); } while (0)

static double now_s() {
    static LARGE_INTEGER f{};
    if (f.QuadPart == 0) QueryPerformanceFrequency(&f);
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
}

// ----------------------------------------------------------------------------
// small math
// ----------------------------------------------------------------------------
struct V3 { double x, y, z; };
static V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
static V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
static V3 operator*(V3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
static double dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static double len(V3 a) { return std::sqrt(dot(a, a)); }
static V3 norm(V3 a) { double l = len(a); return l > 1e-12 ? a * (1.0 / l) : V3{1, 0, 0}; }
static V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }

struct Q { double w, x, y, z; };
static Q qmul(Q a, Q b) {
    return {a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
            a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w};
}
static Q qconj(Q a) { return {a.w, -a.x, -a.y, -a.z}; }
static Q qnorm(Q a) {
    double l = std::sqrt(a.w * a.w + a.x * a.x + a.y * a.y + a.z * a.z);
    if (l < 1e-9) return {1, 0, 0, 0};
    return {a.w / l, a.x / l, a.y / l, a.z / l};
}
static V3 qrot(Q q, V3 v) {
    Q p{0, v.x, v.y, v.z};
    Q r = qmul(qmul(q, p), qconj(q));
    return {r.x, r.y, r.z};
}
static Q qaxis(V3 axis, double deg) {
    double h = deg * 3.14159265358979323846 / 360.0;
    double s = std::sin(h);
    return {std::cos(h), axis.x * s, axis.y * s, axis.z * s};
}

// Unreal FRotator (degrees) -> axes (FRotationMatrix)
struct Basis { V3 fwd, right, up; };
static Basis rotator_basis(double pitch, double yaw, double roll) {
    const double d2r = 3.14159265358979323846 / 180.0;
    double SP = std::sin(pitch * d2r), CP = std::cos(pitch * d2r);
    double SY = std::sin(yaw * d2r), CY = std::cos(yaw * d2r);
    double SR = std::sin(roll * d2r), CR = std::cos(roll * d2r);
    Basis b;
    b.fwd = {CP * CY, CP * SY, SP};
    b.right = {SR * SP * CY - CR * SY, SR * SP * SY + CR * CY, -SR * CP};
    b.up = {-(CR * SP * CY + SR * SY), CY * SR - CR * SP * SY, CR * CP};
    return b;
}
static V3 basis_apply(const Basis& b, V3 local) { // local: X fwd, Y right, Z up
    return b.fwd * local.x + b.right * local.y + b.up * local.z;
}
// OpenVR / OpenXR space (x right, y up, -z forward) -> Unreal local (X fwd, Y right, Z up)
static V3 ovr_to_ue(V3 v) { return {-v.z, v.x, v.y}; }

// ----------------------------------------------------------------------------
// config
// ----------------------------------------------------------------------------
struct Config {
    // aiming
    std::string hand = "right";
    double aim_pitch = 0.0;        // deg, + raises the aim
    double aim_yaw = 0.0;          // deg, + moves aim right
    double converge_m = 6.0;       // distance where controller ray and game ray meet (when nothing is hit)
    bool aim_trace = true;         // aim at what the laser actually hits in the 3D world
    double aim_trace_max_m = 80.0;
    int aim_trace_channel = 0;     // 0 = Visibility, 1 = Camera
    bool hud_follow_depth = false; // move the HUD layer to the depth you aim at (off: it confuses the gun-select screen)
    bool startup_click = true;     // one click in the game window so the game starts reading the mouse
    bool menu_click = true;        // menus: the trigger also left-clicks (the menus are HUD hit boxes that need a click)
    bool input_hooks = false;       // watch the game's gun-input functions (log + player 2 aim)
    bool p2_hook_aim = true;       // answer the game's player-2 gun position with the off-hand aim
    bool arcade_hook = false;       // hook the game's arcade I/O reads (gun positions) - player 2 aim, player 1 without focus
    bool p1_arcade_aim = true;     // stages: also answer player 1's gun position from the controller (no mouse focus needed)
    bool menu_hover = true;        // menus: tiny thumb-button taps so the game's cursor follows the laser
    bool level_click = true;       // click once in the game window after every level change
    double hud_distance = 2.5;     // metres: where the in-game HUD (health, ammo) floats during stages
    double flash_size = 3.0;       // 3D muzzle flash size (1 = old size)
    bool hide_2d_flash = true;     // hide the flat 2D muzzle-flash widgets
    bool flash_3d = true;          // spawn the game's 3D muzzle flash at the gun instead
    bool flash_particle = true;   // also spawn the game's muzzle-flash particle where the shot lands
    bool frame_binding = true;     // install the native Steam Frame controller binding (VIEW / MENU buttons)
    std::string quality = "low"; // low | medium | high | off
    bool auto_focus = true;        // keep the game window in front so it gets the input
    bool unlock_fps = true;        // switch off the game's frame-rate smoothing cap
    double smoothing_ms = 0.0;     // 0 = raw (lowest latency)
    std::string projection = "camera"; // camera | engine
    double fov_override = 0.0;     // 0 = read from game
    double aspect = 16.0 / 9.0;
    double offset_x = 0.0, offset_y = 0.0; // normalized calibration nudges
    double scale_x = 1.0, scale_y = 1.0;
    double offscreen_margin = 0.0; // how far outside the screen counts as "off-screen"

    // output
    std::string gun_output = "mouse"; // mouse | pad | both
    bool only_when_focused = false;

    // actions
    std::string trigger_output = "key:z";
    std::string reload_output = "key:x+key:z";
    double reload_ms = 120.0;
    bool offscreen_reload = true;

    // dual wield: the off hand is player 2
    bool player2 = false;           // 0 = no player 2 (the game reads one aim only): both START buttons are player 1 START
    bool dual_wield = false;
    std::string p2_aim_output = "pad"; // pad | mouse
    std::string p2_trigger_output = "key:b";
    std::string p2_reload_output = "key:n+key:b";
    std::string p2_start_output = "key:3";
    bool auto_join_p2 = true;           // pressing player 2 START turns the off hand into player 2's gun

    // bindings: input name -> output spec
    std::map<std::string, std::string> bind;

    // VR view helpers
    bool ui_match_fov = true;
    bool force_decoupled_pitch_off = true;

    // haptics
    bool haptics = true;
    double haptic_amp = 0.8;
    double haptic_ms = 45.0;

    bool debug_log = false;

    // laser
    bool show_laser = true;
    double laser_length_m = 4.0;
    double laser_width_mm = 5.0;
    std::string laser_color = "ff2020";
    std::string laser2_color = "ff8a1e"; // player 2's laser
    double laser_alpha = 0.85;

    // play area frame
    bool play_box = false;
    std::string play_box_color = "ffffff";
    double shoot_fov = 150.0;      // stages: lock the game camera's field of view this wide so you can shoot almost anywhere (0 = game's own)
    double ui_fov = 70.0;          // size of the floating game screen while the FOV is locked
    double play_box_alpha = 0.22;
    double play_box_width_mm = 6.0;

    // 3D gun model on the gun hand
    bool gun_model = true;
    std::string gun_mesh;          // optional: full path of a game StaticMesh to use instead of the box pistol
    double gun_scale = 1.0;
    double gun_offset_x = -4.5, gun_offset_y = 0.0, gun_offset_z = 0.0; // cm, forward/right/up
    double gun_pitch = 0.0;        // deg, + = muzzle up
    double gun_yaw = 0.0, gun_roll = 0.0; // deg (only needed for a game gun model facing sideways)
    std::string gun_color = "2a2d33";
};

static Config g_cfg;
static bool g_p2_joined = false; // player 2 pressed START this session
static bool dual_active() { return g_cfg.player2 && (g_cfg.dual_wield || g_p2_joined); }
static std::mutex g_cfg_mtx;
static FILETIME g_ini_time{};

static std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}
static std::string lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}
static bool to_bool(const std::string& v) {
    std::string l = lower(v);
    return l == "1" || l == "true" || l == "yes" || l == "on";
}

static const char* DEFAULT_INI = R"INI(# ======================================================================
#  HOTD Scarlet Dawn VR Gun  -  settings
#  Saved changes apply while the game is running (about 1 second).
# ======================================================================

# ---------------- Aiming ----------------
# Which controller is the gun: right / left
hand=right
# Fine-tune the gun angle (degrees). aim_pitch + = aim higher.
aim_pitch=0
aim_yaw=0
# Distance (meters) where your controller ray and the game's shot meet.
# Most zombies are 3-10 m away; 6 is a good middle.
converge_m=6
# metres: where the in-game HUD (health, ammo) floats during stages
hud_distance=2.5
# 1 = aim at whatever the laser actually hits in the 3D world (most exact).
# converge_m is then only used when the laser hits nothing.
aim_trace=1
aim_trace_max_m=80
# collision channel for that: 0 = Visibility, 1 = Camera
aim_trace_channel=0
# 1 = move the flat HUD layer to the depth you aim at (0 recommended)
hud_follow_depth=0
# 1 = click once inside the game window when VR starts / the game regains
#     focus (the game only reads the mouse after a real click)
startup_click=1
# 1 = on menu screens (gun select, entry...) the trigger also clicks the left
#     mouse button: the game's menus only react to a real click
menu_click=1
# 1 = watch the game's own gun-input functions and give player 2 their own aim
#     from the left controller (learned from player 1, see "input hook" in the log)
input_hooks=0
p2_hook_aim=1
# 1 = read the gun positions where the game asks the arcade I/O board for them:
#     gives player 2 their own aim, and player 1 aims in stages even when the
#     game window is not focused (learned from the mouse in the first menus)
arcade_hook=0
p1_arcade_aim=0
# 1 = menus: tiny thumb-button taps so the game's cursor keeps following the laser
menu_hover=1
# 1 = click once in the game window after every level change (so it reads the aim)
level_click=1
# 1 = hide the game's flat 2D muzzle flashes ...
hide_2d_flash=1
# ... and flash a light (blue = player 1, orange = player 2) where each shot lands
flash_3d=1
# 1 = also show the game's muzzle-flash effect where each shot lands
#     (set 0 if the game starts crashing in stages)
flash_particle=1
# size of the 3D muzzle flash (1 = small, 3 = default)
flash_size=3
# 1 = install the Steam Frame controller binding (VIEW = P2 START, MENU = P1 START)
frame_binding=1
# Stages: lock the game camera's field of view this wide so you can shoot
# almost anywhere in front of you (0 = the game's own). ui_fov = size of the
# floating HUD screen meanwhile.
shoot_fov=150
ui_fov=70
# Graphics preset: low / medium / high / off (off = game's own settings)
#   low    = 70% resolution, no lamp shadows, bloom only, FXAA (fastest)
#   medium = 85% resolution, lamp shadows, some post effects, temporal AA
#   high   = full resolution, everything up, most detailed models kept longest
# In game: press the LEFT GRIP to cycle presets; the new preset shows as text
# in front of you. The UEVR log lists the GPU time per frame for each preset.
quality=low
# 1 = keep the game window in front, so it always gets the aim and buttons
auto_focus=1
# 1 = switch off the game's 60 fps frame smoothing cap
unlock_fps=1
# Smoothing in milliseconds (0 = raw, fastest). Try 8-15 if shaky.
smoothing_ms=0
# camera = use the game camera + FOV (recommended)
# engine = ask Unreal to project the point (try if aim is off vertically)
projection=camera
# 0 = read FOV from the game automatically
fov_override=0
# Nudge the crosshair if it is consistently off (0.01 = 1% of screen)
offset_x=0
offset_y=0
scale_x=1
scale_y=1

# ---------------- Output ----------------
# mouse = absolute mouse (what JConfig "Mouse Active" reads)
# pad   = virtual Xbox pad left stick   |  both = both
gun_output=mouse
# 1 = only move the Windows mouse while the game window is in front
# (0 is best in VR: the trigger also brings the game window to the front)
only_when_focused=0

# ---------------- Shooting / reloading ----------------
# These match the keys set in JConfig (AMDaemon\JConfigSCD.exe):
#   1 = START   2 = SERVICE/COIN   3 = P2 START   Z = TRIGGER   X = SCREEN IN
#   C = SELECT  V = SUBTRIGGER     arrow keys = UP/DOWN/LEFT/RIGHT
trigger_output=key:z
# Reload = fire while the gun counts as off-screen (held for reload_ms)
reload_output=key:x+key:z
reload_ms=120
# Point the gun away from the screen and pull the trigger = reload
offscreen_reload=1

# ---------------- Buttons ----------------
# gun_*  = the gun hand controller, off_* = the other hand
# inputs: trigger grip a b stick up down left right
#         (a/b = A/B on the right controller, X/Y on the left;
#          stick = thumbstick click; up/down/left/right = thumbstick pushes)
# outputs: trigger | reload | quality (next graphics preset) | p2trigger |
#          p2reload | p2start | lmb | rmb |
#          key:NAME | pad:BUTTON | none
#          combine with +  (e.g. key:x+key:z)
bind_gun_trigger=trigger
bind_gun_grip=reload
bind_gun_a=reload
bind_gun_b=key:v
bind_gun_stick=key:c
bind_gun_up=key:up
bind_gun_down=key:down
bind_gun_left=key:left
bind_gun_right=key:right
bind_off_trigger=key:1
bind_off_grip=quality
bind_off_a=key:1
bind_off_b=p2start
bind_off_stick=key:2
bind_off_up=key:up
bind_off_down=key:down
bind_off_left=key:left
bind_off_right=key:right
# menu buttons (Steam Frame: the button above the face buttons / d-pad)
bind_gun_menu=key:1
bind_off_menu=p2start

# ---------------- Two guns (dual wield = player 1 + player 2) ----------------
# 1 = the off hand is always PLAYER 2's gun. 0 = it becomes player 2's gun
#     as soon as player 2 START is pressed (auto_join_p2=1).
#     Player 2 keys in JConfig: 3 = P2 START, B = TRIGGER, N = SCREEN IN,
#     M = SELECT, comma = SUBTRIGGER, I/K/J/L = UP/DOWN/LEFT/RIGHT.
# 1 = allow player 2 (left hand as a second gun). Off: the game reads only one
#     aim, so player 2 would always shoot where player 1 points.
player2=0
dual_wield=0
# How player 2's AIM reaches the game (the game has one mouse):
#   pad   = virtual Xbox pad stick (needs ViGEmBus; JConfig joystick input)
#   mouse = the Windows mouse (then set gun_output=pad for player 1 and tick
#           "Mouse On Player2" in JConfig > Settings)
p2_aim_output=pad
p2_trigger_output=key:b
p2_reload_output=key:n+key:b
p2_start_output=key:3
auto_join_p2=1
# Buttons used while player 2 is in (same names as above, "dual_" in front)
bind_dual_gun_b=key:1
bind_dual_gun_a=key:v
bind_dual_gun_stick=key:c
bind_dual_off_trigger=p2trigger
bind_dual_off_grip=p2reload
bind_dual_off_a=key:0xbc
bind_dual_off_b=p2start
bind_dual_off_stick=key:m
bind_dual_off_up=key:i
bind_dual_off_down=key:k
bind_dual_off_left=key:j
bind_dual_off_right=key:l
bind_dual_gun_menu=key:1
bind_dual_off_menu=p2start

# ---------------- VR view ----------------
# Size the floating game HUD so the crosshair sits exactly over the 3D world
ui_match_fov=1
# Decoupled pitch shifts the 3D world against the HUD/crosshair: keep it off
force_decoupled_pitch_off=1

# ---------------- Haptics ----------------
haptics=1
haptic_amp=0.8
haptic_ms=45

# ---------------- Laser ----------------
# A laser beam from the gun hand (drawn by SteamVR, always on top)
show_laser=1
laser_length_m=4
laser_width_mm=5
# colour as RRGGBB hex
laser_color=ff2020
# player 2's laser colour
laser2_color=ff8a1e
laser_alpha=0.85

# ---------------- Play area frame ----------------
# A faint thin frame around the game screen: shots only count inside it
# (outside = reload). Hidden on flat menu screens.
# (the frame is off: shots are no longer limited to the screen area)
play_box=0
play_box_color=ffffff
play_box_alpha=0.22
play_box_width_mm=6

# ---------------- 3D gun ----------------
# A simple pistol held in the gun hand, lit by the game's own lights.
gun_model=1
# size multiplier
gun_scale=1.0
# move it in your hand (centimetres): + forward, + right, + up
gun_offset_x=-4.5
gun_offset_y=0
gun_offset_z=0
# tilt (degrees), + = muzzle up
gun_pitch=0
# turn (degrees) and roll, for a game gun model that faces sideways
gun_yaw=0
gun_roll=0
# colour as RRGGBB hex
gun_color=2a2d33
# Advanced: use a mesh from the game instead of the box pistol, e.g.
# gun_mesh=StaticMesh /Game/Path/SM_Gun.SM_Gun  (the UEVR log lists candidates)
gun_mesh=

# Write aiming info to the UEVR log (for troubleshooting)
debug_log=0
)INI";

static void write_default_ini() {
    FILE* f = _wfopen(g_ini_path.c_str(), L"wb");
    if (!f) return;
    fwrite(DEFAULT_INI, 1, strlen(DEFAULT_INI), f);
    fclose(f);
}

static void load_config() {
    FILE* f = _wfopen(g_ini_path.c_str(), L"rb");
    if (!f) {
        write_default_ini();
        f = _wfopen(g_ini_path.c_str(), L"rb");
        if (!f) return;
    }
    Config c;
    // defaults for bindings (in case lines are missing)
    const char* defs[][2] = {
        {"gun_trigger", "trigger"}, {"gun_grip", "reload"}, {"gun_a", "reload"}, {"gun_b", "key:v"}, {"gun_stick", "key:c"},
        {"gun_up", "key:up"}, {"gun_down", "key:down"}, {"gun_left", "key:left"}, {"gun_right", "key:right"},
        {"off_trigger", "key:1"}, {"off_grip", "quality"}, {"off_a", "key:1"}, {"off_b", "p2start"}, {"off_stick", "key:2"},
        {"gun_menu", "key:1"}, {"off_menu", "p2start"}, {"dual_gun_menu", "key:1"}, {"dual_off_menu", "p2start"},
        {"off_up", "key:up"}, {"off_down", "key:down"}, {"off_left", "key:left"}, {"off_right", "key:right"},
        {"dual_gun_b", "key:1"}, {"dual_gun_a", "key:v"}, {"dual_gun_stick", "key:c"},
        {"dual_off_trigger", "p2trigger"}, {"dual_off_grip", "p2reload"}, {"dual_off_a", "key:0xbc"}, {"dual_off_b", "p2start"},
        {"dual_off_stick", "key:m"}, {"dual_off_up", "key:i"}, {"dual_off_down", "key:k"}, {"dual_off_left", "key:j"}, {"dual_off_right", "key:l"}};
    for (auto& d : defs) c.bind[d[0]] = d[1];

    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        std::string s = trim(line);
        if (s.empty() || s[0] == '#' || s[0] == ';' || s[0] == '[') continue;
        size_t eq = s.find('=');
        if (eq == std::string::npos) continue;
        std::string k = lower(trim(s.substr(0, eq)));
        std::string v = trim(s.substr(eq + 1));
        size_t hash = v.find(" #");
        if (hash != std::string::npos) v = trim(v.substr(0, hash));
        auto num = [&](double& out) { out = atof(v.c_str()); };
        if (k.rfind("bind_", 0) == 0) { c.bind[k.substr(5)] = lower(v); continue; }
        if (k == "hand") c.hand = lower(v);
        else if (k == "aim_pitch") num(c.aim_pitch);
        else if (k == "aim_yaw") num(c.aim_yaw);
        else if (k == "converge_m") num(c.converge_m);
        else if (k == "aim_trace") c.aim_trace = to_bool(v);
        else if (k == "aim_trace_max_m") num(c.aim_trace_max_m);
        else if (k == "aim_trace_channel") { double d = 0; num(d); c.aim_trace_channel = (int)d; }
        else if (k == "hud_follow_depth") c.hud_follow_depth = to_bool(v);
        else if (k == "auto_focus") c.auto_focus = to_bool(v);
        else if (k == "unlock_fps") c.unlock_fps = to_bool(v);
        else if (k == "startup_click") c.startup_click = to_bool(v);
        else if (k == "menu_click") c.menu_click = to_bool(v);
        else if (k == "input_hooks") c.input_hooks = to_bool(v);
        else if (k == "p2_hook_aim") c.p2_hook_aim = to_bool(v);
        else if (k == "arcade_hook") c.arcade_hook = to_bool(v);
        else if (k == "p1_arcade_aim") c.p1_arcade_aim = to_bool(v);
        else if (k == "menu_hover") c.menu_hover = to_bool(v);
        else if (k == "level_click") c.level_click = to_bool(v);
        else if (k == "hud_distance") num(c.hud_distance);
        else if (k == "flash_size") num(c.flash_size);
        else if (k == "hide_2d_flash") c.hide_2d_flash = to_bool(v);
        else if (k == "flash_3d") c.flash_3d = to_bool(v);
        else if (k == "flash_particle") c.flash_particle = to_bool(v);
        else if (k == "frame_binding") c.frame_binding = to_bool(v);
        else if (k == "quality") c.quality = lower(v);
        if (c.quality == "lowest") c.quality = "low";
        else if (k == "smoothing_ms") num(c.smoothing_ms);
        else if (k == "projection") c.projection = lower(v);
        else if (k == "fov_override") num(c.fov_override);
        else if (k == "aspect") num(c.aspect);
        else if (k == "offset_x") num(c.offset_x);
        else if (k == "offset_y") num(c.offset_y);
        else if (k == "scale_x") num(c.scale_x);
        else if (k == "scale_y") num(c.scale_y);
        else if (k == "offscreen_margin") num(c.offscreen_margin);
        else if (k == "gun_output") c.gun_output = lower(v);
        else if (k == "only_when_focused") c.only_when_focused = to_bool(v);
        else if (k == "trigger_output") c.trigger_output = lower(v);
        else if (k == "reload_output") c.reload_output = lower(v);
        else if (k == "reload_ms") num(c.reload_ms);
        else if (k == "offscreen_reload") c.offscreen_reload = to_bool(v);
        else if (k == "dual_wield") c.dual_wield = to_bool(v);
        else if (k == "player2") c.player2 = to_bool(v);
        else if (k == "p2_aim_output") c.p2_aim_output = lower(v);
        else if (k == "p2_trigger_output") c.p2_trigger_output = lower(v);
        else if (k == "p2_reload_output") c.p2_reload_output = lower(v);
        else if (k == "p2_start_output") c.p2_start_output = lower(v);
        else if (k == "auto_join_p2") c.auto_join_p2 = to_bool(v);
        else if (k == "ui_match_fov") c.ui_match_fov = to_bool(v);
        else if (k == "force_decoupled_pitch_off") c.force_decoupled_pitch_off = to_bool(v);
        else if (k == "haptics") c.haptics = to_bool(v);
        else if (k == "haptic_amp") num(c.haptic_amp);
        else if (k == "haptic_ms") num(c.haptic_ms);
        else if (k == "debug_log") c.debug_log = to_bool(v);
        else if (k == "show_laser") c.show_laser = to_bool(v);
        else if (k == "laser_length_m") num(c.laser_length_m);
        else if (k == "laser_width_mm") num(c.laser_width_mm);
        else if (k == "laser_color") c.laser_color = lower(v);
        else if (k == "laser2_color") c.laser2_color = lower(v);
        else if (k == "laser_alpha") num(c.laser_alpha);
        else if (k == "play_box") c.play_box = to_bool(v);
        else if (k == "shoot_fov") num(c.shoot_fov);
        else if (k == "ui_fov") num(c.ui_fov);
        else if (k == "play_box_color") c.play_box_color = lower(v);
        else if (k == "play_box_alpha") num(c.play_box_alpha);
        else if (k == "play_box_width_mm") num(c.play_box_width_mm);
        else if (k == "gun_model") c.gun_model = to_bool(v);
        else if (k == "gun_mesh") c.gun_mesh = v;
        else if (k == "gun_scale") num(c.gun_scale);
        else if (k == "gun_offset_x") num(c.gun_offset_x);
        else if (k == "gun_offset_y") num(c.gun_offset_y);
        else if (k == "gun_offset_z") num(c.gun_offset_z);
        else if (k == "gun_pitch") num(c.gun_pitch);
        else if (k == "gun_yaw") num(c.gun_yaw);
        else if (k == "gun_roll") num(c.gun_roll);
        else if (k == "gun_color") c.gun_color = lower(v);
    }
    fclose(f);
    if (c.converge_m < 0.5) c.converge_m = 0.5;
    if (c.aspect < 0.5) c.aspect = 16.0 / 9.0;
    if (c.scale_x == 0) c.scale_x = 1;
    if (c.scale_y == 0) c.scale_y = 1;
    std::lock_guard<std::mutex> lk(g_cfg_mtx);
    g_cfg = c;
}

static void check_reload_config() {
    static double last = 0;
    double t = now_s();
    if (t - last < 1.0) return;
    last = t;
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(g_ini_path.c_str(), GetFileExInfoStandard, &fa)) {
        load_config();
        return;
    }
    if (CompareFileTime(&fa.ftLastWriteTime, &g_ini_time) != 0) {
        g_ini_time = fa.ftLastWriteTime;
        load_config();
        LOGI("settings loaded");
    }
}

// ----------------------------------------------------------------------------
// ViGEm virtual Xbox 360 pad (loaded dynamically, optional)
// ----------------------------------------------------------------------------
struct XUSB_REPORT_ { USHORT wButtons; BYTE bLeftTrigger; BYTE bRightTrigger; SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY; };
typedef void* (*vigem_alloc_t)();
typedef int (*vigem_connect_t)(void*);
typedef void* (*vigem_target_x360_alloc_t)();
typedef int (*vigem_target_add_t)(void*, void*);
typedef int (*vigem_target_x360_update_t)(void*, void*, XUSB_REPORT_);
typedef int (*vigem_target_remove_t)(void*, void*);
typedef void (*vigem_disconnect_t)(void*);

static struct {
    HMODULE lib = nullptr;
    void* client = nullptr;
    void* target = nullptr;
    vigem_target_x360_update_t update = nullptr;
    vigem_target_remove_t remove = nullptr;
    vigem_disconnect_t disconnect = nullptr;
    volatile LONG state = 0; // 0 none, 1 starting, 2 ready, 3 failed
    XUSB_REPORT_ last{};
    bool sent_once = false;
} g_pad;

static DWORD WINAPI pad_thread(LPVOID) {
    std::wstring p = g_dir + L"\\ViGEmClient.dll";
    g_pad.lib = LoadLibraryW(p.c_str());
    if (!g_pad.lib) { LOGW("ViGEmClient.dll not found next to plugin - pad outputs disabled"); InterlockedExchange(&g_pad.state, 3); return 0; }
    auto a = (vigem_alloc_t)GetProcAddress(g_pad.lib, "vigem_alloc");
    auto c = (vigem_connect_t)GetProcAddress(g_pad.lib, "vigem_connect");
    auto ta = (vigem_target_x360_alloc_t)GetProcAddress(g_pad.lib, "vigem_target_x360_alloc");
    auto add = (vigem_target_add_t)GetProcAddress(g_pad.lib, "vigem_target_add");
    g_pad.update = (vigem_target_x360_update_t)GetProcAddress(g_pad.lib, "vigem_target_x360_update");
    g_pad.remove = (vigem_target_remove_t)GetProcAddress(g_pad.lib, "vigem_target_remove");
    g_pad.disconnect = (vigem_disconnect_t)GetProcAddress(g_pad.lib, "vigem_disconnect");
    if (!a || !c || !ta || !add || !g_pad.update) { InterlockedExchange(&g_pad.state, 3); return 0; }
    g_pad.client = a();
    if (!g_pad.client || c(g_pad.client) != 0x20000000) { LOGW("ViGEmBus not available - pad outputs disabled"); InterlockedExchange(&g_pad.state, 3); return 0; }
    g_pad.target = ta();
    if (!g_pad.target || add(g_pad.client, g_pad.target) != 0x20000000) { LOGW("could not add virtual pad"); InterlockedExchange(&g_pad.state, 3); return 0; }
    LOGI("virtual Xbox pad connected");
    InterlockedExchange(&g_pad.state, 2);
    return 0;
}
static void pad_ensure() {
    if (InterlockedCompareExchange(&g_pad.state, 1, 0) == 0) {
        HANDLE h = CreateThread(nullptr, 0, pad_thread, nullptr, 0, nullptr);
        if (h) CloseHandle(h);
    }
}
static void pad_send(const XUSB_REPORT_& r) {
    if (g_pad.state != 2) return;
    if (g_pad.sent_once && memcmp(&r, &g_pad.last, sizeof(r)) == 0) return;
    g_pad.last = r;
    g_pad.sent_once = true;
    g_pad.update(g_pad.client, g_pad.target, r);
}

// ----------------------------------------------------------------------------
// outputs (reference counted so several inputs can share one output)
// ----------------------------------------------------------------------------
enum OutKind { OUT_NONE, OUT_MOUSE, OUT_KEY, OUT_PAD };
struct OutAtom { OutKind kind = OUT_NONE; int code = 0; };

static std::map<int, int> g_refcount; // key: kind<<16 | code

static int vk_from_name(const std::string& n) {
    std::string u = n;
    for (auto& c : u) c = (char)toupper((unsigned char)c);
    if (u.size() == 1) {
        char ch = u[0];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) return ch;
    }
    if (u.rfind("0X", 0) == 0) return (int)strtol(u.c_str() + 2, nullptr, 16);
    static const std::map<std::string, int> m = {
        {"SPACE", VK_SPACE}, {"ENTER", VK_RETURN}, {"RETURN", VK_RETURN}, {"ESC", VK_ESCAPE}, {"ESCAPE", VK_ESCAPE},
        {"TAB", VK_TAB}, {"SHIFT", VK_SHIFT}, {"CTRL", VK_CONTROL}, {"ALT", VK_MENU},
        {"UP", VK_UP}, {"DOWN", VK_DOWN}, {"LEFT", VK_LEFT}, {"RIGHT", VK_RIGHT},
        {"F1", VK_F1}, {"F2", VK_F2}, {"F3", VK_F3}, {"F4", VK_F4}, {"F5", VK_F5}, {"F6", VK_F6},
        {"F7", VK_F7}, {"F8", VK_F8}, {"F9", VK_F9}, {"F10", VK_F10}, {"F11", VK_F11}, {"F12", VK_F12},
        {"BACKSPACE", VK_BACK}, {"INSERT", VK_INSERT}, {"DELETE", VK_DELETE}, {"HOME", VK_HOME}, {"END", VK_END},
    };
    auto it = m.find(u);
    return it == m.end() ? 0 : it->second;
}

static const std::map<std::string, int> PAD_BTN = {
    {"up", 0x0001}, {"down", 0x0002}, {"left", 0x0004}, {"right", 0x0008},
    {"start", 0x0010}, {"back", 0x0020}, {"l3", 0x0040}, {"r3", 0x0080},
    {"lb", 0x0100}, {"rb", 0x0200}, {"a", 0x1000}, {"b", 0x2000}, {"x", 0x4000}, {"y", 0x8000},
    {"lt", 0x10000}, {"rt", 0x20000},
};

static std::vector<OutAtom> parse_atoms(const std::string& spec) {
    std::vector<OutAtom> out;
    size_t start = 0;
    while (start <= spec.size()) {
        size_t plus = spec.find('+', start);
        std::string t = trim(spec.substr(start, plus == std::string::npos ? std::string::npos : plus - start));
        start = plus == std::string::npos ? spec.size() + 1 : plus + 1;
        if (t.empty() || t == "none") continue;
        OutAtom a;
        if (t == "lmb") a = {OUT_MOUSE, 1};
        else if (t == "rmb") a = {OUT_MOUSE, 2};
        else if (t == "mmb") a = {OUT_MOUSE, 3};
        else if (t == "x1") a = {OUT_MOUSE, 4};
        else if (t == "x2") a = {OUT_MOUSE, 5};
        else if (t.rfind("key:", 0) == 0) { int vk = vk_from_name(t.substr(4)); if (vk) a = {OUT_KEY, vk}; }
        else if (t.rfind("pad:", 0) == 0) { auto it = PAD_BTN.find(t.substr(4)); if (it != PAD_BTN.end()) a = {OUT_PAD, it->second}; }
        if (a.kind != OUT_NONE) out.push_back(a);
    }
    return out;
}

static HWND g_game_hwnd = nullptr;
static bool game_focused() {
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

static void send_mouse_button(int code, bool down) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    switch (code) {
    case 1: in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP; break;
    case 2: in.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP; break;
    case 3: in.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP; break;
    case 4: in.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP; in.mi.mouseData = XBUTTON1; break;
    case 5: in.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP; in.mi.mouseData = XBUTTON2; break;
    default: return;
    }
    SendInput(1, &in, sizeof(INPUT));
}
static void send_key(int vk, bool down) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = (WORD)vk;
    in.ki.wScan = (WORD)MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    in.ki.dwFlags = (down ? 0 : KEYEVENTF_KEYUP) | KEYEVENTF_SCANCODE;
    if (vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT || vk == VK_INSERT || vk == VK_DELETE || vk == VK_HOME || vk == VK_END)
        in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    SendInput(1, &in, sizeof(INPUT));
}

static int g_pad_buttons = 0; // current pad button mask (incl. lt/rt bits)

static void atom_set(const OutAtom& a, bool down) {
    int key = (a.kind << 20) | a.code;
    int& rc = g_refcount[key];
    int before = rc;
    rc += down ? 1 : -1;
    if (rc < 0) rc = 0;
    bool was = before > 0, is = rc > 0;
    if (was == is) return;
    switch (a.kind) {
    case OUT_MOUSE: send_mouse_button(a.code, is); break;
    case OUT_KEY: send_key(a.code, is); break;
    case OUT_PAD: pad_ensure(); if (is) g_pad_buttons |= a.code; else g_pad_buttons &= ~a.code; break;
    default: break;
    }
}
static void atoms_set(const std::vector<OutAtom>& v, bool down) {
    for (auto& a : v) atom_set(a, down);
}
static void release_all_outputs() {
    for (auto& kv : g_refcount) {
        if (kv.second > 0) {
            OutAtom a{(OutKind)(kv.first >> 20), kv.first & 0xFFFFF};
            kv.second = 1;
            atom_set(a, false);
        }
    }
    g_pad_buttons = 0;
}

// ----------------------------------------------------------------------------
// camera / view data captured from UEVR stereo callbacks
// ----------------------------------------------------------------------------
struct ViewData {
    bool have_game = false;  // the game's own camera (before VR offsets)
    V3 game_pos{}; double g_pitch = 0, g_yaw = 0, g_roll = 0;
    bool have_eye[2] = {false, false};
    V3 eye_pos[2]{}; double e_pitch = 0, e_yaw = 0, e_roll = 0;
    double world_to_meters = 100.0;
    bool early_seen = false;
};
static ViewData g_view;
static std::mutex g_view_mtx;

static void read_view(UEVR_Vector3f* position, UEVR_Rotatorf* rotation, bool is_double, V3& p, double& pi, double& ya, double& ro) {
    if (is_double) {
        auto pd = (UEVR_Vector3d*)position; auto rd = (UEVR_Rotatord*)rotation;
        p = {pd->x, pd->y, pd->z}; pi = rd->pitch; ya = rd->yaw; ro = rd->roll;
    } else {
        p = {position->x, position->y, position->z}; pi = rotation->pitch; ya = rotation->yaw; ro = rotation->roll;
    }
}

// callback counters for the status line (older engines number the eyes 1/2 instead of 0/1)
static volatile long g_cb_early = 0, g_cb_pre = 0, g_cb_post = 0;
static volatile long g_cb_last_index = -99;

static volatile DWORD g_game_thread = 0;
static long g_follow_n = 0, g_follow_other = 0; // gun placements done / skipped (not on the game thread)
static void gun_follow_hook();
static void on_early_view(UEVR_StereoRenderingDeviceHandle, int view_index, float wtm, UEVR_Vector3f* position, UEVR_Rotatorf* rotation, bool is_double) {
    InterlockedIncrement(&g_cb_early);
    g_cb_last_index = view_index;
    std::lock_guard<std::mutex> lk(g_view_mtx);
    read_view(position, rotation, is_double, g_view.game_pos, g_view.g_pitch, g_view.g_yaw, g_view.g_roll);
    g_view.have_game = true;
    g_view.early_seen = true;
    g_view.world_to_meters = wtm > 0 ? wtm : 100.0;
}
static void on_pre_view(UEVR_StereoRenderingDeviceHandle, int view_index, float wtm, UEVR_Vector3f* position, UEVR_Rotatorf* rotation, bool is_double) {
    InterlockedIncrement(&g_cb_pre);
    g_cb_last_index = view_index;
    std::lock_guard<std::mutex> lk(g_view_mtx);
    if (g_view.early_seen) return; // early callback is the more reliable source
    read_view(position, rotation, is_double, g_view.game_pos, g_view.g_pitch, g_view.g_yaw, g_view.g_roll);
    g_view.have_game = true;
    g_view.world_to_meters = wtm > 0 ? wtm : 100.0;
}
static void on_post_view(UEVR_StereoRenderingDeviceHandle, int view_index, float wtm, UEVR_Vector3f* position, UEVR_Rotatorf* rotation, bool is_double) {
    InterlockedIncrement(&g_cb_post);
    g_cb_last_index = view_index;
    if (view_index < 0) return;
    const int slot = view_index % 2; // 0/1 on new engines, 1/2 on old ones (both eyes are averaged anyway)
    {
        std::lock_guard<std::mutex> lk(g_view_mtx);
        V3 p; double pi, ya, ro;
        read_view(position, rotation, is_double, p, pi, ya, ro);
        g_view.eye_pos[slot] = p;
        g_view.have_eye[slot] = true;
        g_view.e_pitch = pi; g_view.e_yaw = ya; g_view.e_roll = ro;
        g_view.world_to_meters = wtm > 0 ? wtm : 100.0;
    }
    // once both eyes of this frame are known: move the 3D guns to the controllers
    static bool fresh[2] = {false, false};
    fresh[slot] = true;
    if (fresh[0] && fresh[1]) {
        fresh[0] = fresh[1] = false;
        if (GetCurrentThreadId() == g_game_thread) { gun_follow_hook(); ++g_follow_n; } else ++g_follow_other;
    }
}

// ----------------------------------------------------------------------------
// game object helpers (reflection)
// ----------------------------------------------------------------------------
static UEVR_UObjectHandle get_pc() {
    return g_param->sdk->functions->get_player_controller(0);
}

static double g_game_fov = 0.0;
static void refresh_game_fov() {
    // every frame: the game zooms its camera during play and the HUD layer has to follow
    UEVR_UObjectHandle pc = get_pc();
    if (!pc) return;
    auto pcm_ptr = (UEVR_UObjectHandle*)g_param->sdk->uobject->get_property_data(pc, L"PlayerCameraManager");
    if (!pcm_ptr || !*pcm_ptr) return;
    static UEVR_UObjectHandle fn_owner = nullptr;
    static UEVR_UFunctionHandle fn = nullptr;
    if (fn_owner != *pcm_ptr) {
        fn_owner = *pcm_ptr;
        fn = nullptr;
        for (auto s = (UEVR_UStructHandle)g_param->sdk->uobject->get_class(fn_owner); s && !fn; s = g_param->sdk->ustruct->get_super_struct(s))
            fn = g_param->sdk->ustruct->find_function(s, L"GetFOVAngle");
    }
    if (!fn) return;
    struct { float ret; float pad[3]; } params{0.0f, {}};
    g_param->sdk->uobject->process_event(*pcm_ptr, fn, &params);
    if (params.ret > 5.0f && params.ret < 170.0f) g_game_fov = params.ret;
}

// Unreal-side projection (projection=engine)
static bool engine_project(V3 world, double& nx, double& ny) {
    UEVR_UObjectHandle pc = get_pc();
    if (!pc) return false;
    struct { int32_t x, y; } vs{0, 0};
    g_param->sdk->uobject->call_function(pc, L"GetViewportSize", &vs);
    if (vs.x <= 0 || vs.y <= 0) return false;
    struct {
        float wx, wy, wz;     // FVector WorldLocation
        float sx, sy;         // FVector2D ScreenLocation (out)
        bool relative;        // bPlayerViewportRelative
        bool ret;             // ReturnValue
        uint8_t pad[2];
    } p{};
    p.wx = (float)world.x; p.wy = (float)world.y; p.wz = (float)world.z;
    p.relative = false;
    g_param->sdk->uobject->call_function(pc, L"ProjectWorldLocationToScreen", &p);
    if (!p.ret) return false;
    nx = p.sx / vs.x;
    ny = p.sy / vs.y;
    return true;
}

// ----------------------------------------------------------------------------
// VR input
// ----------------------------------------------------------------------------
struct Actions {
    bool ready = false;
    UEVR_ActionHandle trigger{}, grip{}, a_r{}, b_r{}, a_l{}, b_l{}, stick{};
    UEVR_ActionHandle system{}; // menu / view buttons (whatever SteamVR maps to SystemButton)
    // other actions, only watched and logged (to find where the Steam Frame menu buttons land)
    UEVR_ActionHandle probe[7]{};
} g_act;

static void init_actions() {
    if (g_act.ready) return;
    if (!g_vr->is_runtime_ready()) return;
    g_act.trigger = g_vr->get_action_handle("/actions/default/in/Trigger");
    g_act.grip = g_vr->get_action_handle("/actions/default/in/Grip");
    g_act.a_r = g_vr->get_action_handle("/actions/default/in/AButtonRight");
    g_act.b_r = g_vr->get_action_handle("/actions/default/in/BButtonRight");
    g_act.a_l = g_vr->get_action_handle("/actions/default/in/AButtonLeft");
    g_act.b_l = g_vr->get_action_handle("/actions/default/in/BButtonLeft");
    g_act.stick = g_vr->get_action_handle("/actions/default/in/JoystickClick");
    g_act.system = g_vr->get_action_handle("/actions/default/in/SystemButton");
    {
        static const char* names[7] = {"/actions/default/in/DPad_Up", "/actions/default/in/DPad_Down", "/actions/default/in/DPad_Left",
                                       "/actions/default/in/DPad_Right", "/actions/default/in/TouchpadClick", "/actions/default/in/Teleport",
                                       "/actions/default/in/Squeeze"};
        for (int i = 0; i < 7; ++i) g_act.probe[i] = g_vr->get_action_handle(names[i]);
    }
    g_act.ready = true;
    LOGI("VR actions ready");
}

// ----------------------------------------------------------------------------
// the gun
// ----------------------------------------------------------------------------
#define NUM_INPUTS 20
static const char* INPUT_NAMES[NUM_INPUTS] = {
    "gun_trigger", "gun_grip", "gun_a", "gun_b", "gun_stick",
    "off_trigger", "off_grip", "off_a", "off_b", "off_stick",
    "gun_up", "gun_down", "gun_left", "gun_right",
    "off_up", "off_down", "off_left", "off_right",
    "gun_menu", "off_menu"};
static bool input_is_gun(int i) { return i < 5 || (i >= 10 && i < 14) || i == 18; }

struct Binding {
    enum Type { NONE, TRIGGER, RELOAD, ATOMS, P2TRIGGER, P2RELOAD, P2START, QUALITY } type = NONE;
    std::vector<OutAtom> atoms;
};

static struct {
    bool prev[NUM_INPUTS] = {};
    Binding active[NUM_INPUTS];          // what each input pressed (so release matches press)
    bool trigger_atoms_down[NUM_INPUTS] = {};
    double nx = 0.5, ny = 0.5;   // smoothed aim
    bool have_aim = false;
    bool offscreen = false;
    // reload pulse
    bool reloading = false;
    double reload_end = 0;
    std::vector<OutAtom> reload_atoms;
    // mouse
    int last_mx = -1, last_my = -1;
    double last_debug = 0;
    bool applied_view_settings = false;
    double applied_fov = 0;
} g_gun;

static Binding parse_binding(const std::string& spec) {
    Binding b;
    std::string s = trim(spec);
    if (s.empty() || s == "none") return b;
    if (s == "trigger" || s == "shoot") { b.type = Binding::TRIGGER; return b; }
    if (s == "reload") { b.type = Binding::RELOAD; return b; }
    if (s == "quality") { b.type = Binding::QUALITY; return b; }
    if (s == "p2trigger" || s == "p2shoot") { b.type = Binding::P2TRIGGER; return b; }
    if (s == "p2reload") { b.type = Binding::P2RELOAD; return b; }
    if (s == "p2start" && !g_cfg.player2) s = "key:1"; // no player 2: player 1 START
    if (s == "p2start") { b.type = Binding::P2START; b.atoms = parse_atoms(g_cfg.p2_start_output); return b; }
    b.atoms = parse_atoms(s);
    if (!b.atoms.empty()) b.type = Binding::ATOMS;
    return b;
}

static void haptic(UEVR_InputSourceHandle src, double ms, double amp) {
    if (!g_cfg.haptics || !src) return;
    g_vr->trigger_haptic_vibration(0.0f, (float)(ms / 1000.0), 160.0f, (float)amp, src);
}

static void start_reload(UEVR_InputSourceHandle src) {
    if (g_gun.reloading) return;
    g_gun.reload_atoms = parse_atoms(g_cfg.reload_output);
    if (g_gun.reload_atoms.empty()) return;
    // press in order (so e.g. rmb+lmb presses rmb first)
    atoms_set(g_gun.reload_atoms, true);
    g_gun.reloading = true;
    g_gun.reload_end = now_s() + std::max(30.0, g_cfg.reload_ms) / 1000.0;
    haptic(src, 25, g_cfg.haptic_amp * 0.5);
}
static void update_reload() {
    if (g_gun.reloading && now_s() >= g_gun.reload_end) {
        // release in reverse order
        for (auto it = g_gun.reload_atoms.rbegin(); it != g_gun.reload_atoms.rend(); ++it) atom_set(*it, false);
        g_gun.reloading = false;
    }
}

static HWND find_game_window() {
    struct Ctx { DWORD pid; HWND best; LONG area; } ctx{GetCurrentProcessId(), nullptr, 0};
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto c = (Ctx*)lp;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid != c->pid || !IsWindowVisible(h)) return TRUE;
        RECT r; GetClientRect(h, &r);
        LONG a = (r.right - r.left) * (r.bottom - r.top);
        if (a > c->area) { c->area = a; c->best = h; }
        return TRUE;
    }, (LPARAM)&ctx);
    return ctx.best;
}

// status for the periodic diagnostic log line
static struct {
    double start = 0.0, last = 0.0;
    bool aim_ok = false;
    const char* aim_fail = "not run";
    const char* aim_mode = "";
    double nx = 0, ny = 0;
    int sent_x = -1, sent_y = -1;
    UINT si_ret = 1; DWORD si_err = 0;
    const char* mouse_skip = "";
    const char* gun_state = "not run";
} g_diag;

static void refresh_game_hwnd() {
    static double last_find = 0;
    double t = now_s();
    if (!g_game_hwnd || !IsWindow(g_game_hwnd) || t - last_find > 3.0) {
        g_game_hwnd = find_game_window();
        last_find = t;
    }
}

// bring the game window to the front (so JConfig/the game get the input)
static void focus_game() {
    refresh_game_hwnd();
    if (!g_game_hwnd || game_focused()) return;
    // Windows only lets the process that made the last input take the foreground:
    // a harmless Alt tap makes that us.
    INPUT in[2]{};
    in[0].type = INPUT_KEYBOARD; in[0].ki.wVk = VK_MENU;
    in[1].type = INPUT_KEYBOARD; in[1].ki.wVk = VK_MENU; in[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, in, sizeof(INPUT));
    SetForegroundWindow(g_game_hwnd);
    LOGI("brought the game window to the front (%s)", game_focused() ? "ok" : "refused by Windows");
}

// the cursor position last sent (normalized in the game window), and since when it has been roughly still
static volatile double g_mouse_nx = -1, g_mouse_ny = -1, g_mouse_still_since = 0;
static volatile long g_level_seq = 0; // bumped on every level change

static void move_mouse(double nx, double ny) {
    refresh_game_hwnd();
    if (!g_game_hwnd) { g_diag.mouse_skip = "no game window"; return; }
    if (g_cfg.only_when_focused && !game_focused()) { g_diag.mouse_skip = "game not in front"; return; }
    g_diag.mouse_skip = "";
    RECT r;
    if (!GetClientRect(g_game_hwnd, &r)) return;
    POINT tl{r.left, r.top}, br{r.right, r.bottom};
    ClientToScreen(g_game_hwnd, &tl);
    ClientToScreen(g_game_hwnd, &br);
    int w = br.x - tl.x, h = br.y - tl.y;
    if (w <= 1 || h <= 1) return;
    nx = std::clamp(nx, 0.0, 1.0);
    ny = std::clamp(ny, 0.0, 1.0);
    {
        static double ax = -1, ay = -1;
        if (std::fabs(nx - ax) > 0.004 || std::fabs(ny - ay) > 0.004) { ax = nx; ay = ny; g_mouse_still_since = now_s(); }
        g_mouse_nx = nx; g_mouse_ny = ny;
    }
    int px = tl.x + (int)std::lround(nx * (w - 1));
    int py = tl.y + (int)std::lround(ny * (h - 1));
    if (px == g_gun.last_mx && py == g_gun.last_my) return;
    g_gun.last_mx = px; g_gun.last_my = py;
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 1 || vh <= 1) return;
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = (LONG)std::lround((px - vx) * 65535.0 / (vw - 1));
    in.mi.dy = (LONG)std::lround((py - vy) * 65535.0 / (vh - 1));
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    g_diag.si_ret = SendInput(1, &in, sizeof(INPUT));
    g_diag.si_err = g_diag.si_ret ? 0 : GetLastError();
    if (!g_diag.si_ret) SetCursorPos(px, py); // blocked (e.g. by a higher-privilege window in front): place it directly
    g_diag.sent_x = px; g_diag.sent_y = py;
}

// ----------------------------------------------------------------------------
// laser beam (SteamVR overlays, attached relative to the headset)
// ----------------------------------------------------------------------------
// gun muzzle in controller space (cm; X forward, Y right, Z up). The aim ray and the laser start here.
static V3 g_muzzle_ctl{3, 0, 0};
static V3 ue_to_ovr(V3 v) { return {v.y, v.z, -v.x}; }
// beam [0] = player 1 gun hand, [1] = off hand (player 2's gun once player 2 joins)
struct LaserRel { Q q{1, 0, 0, 0}; V3 p{0, 0, 0}; int hmd = 0; bool valid = false; };
static LaserRel g_laser_rel[2];

static struct {
    vr::IVROverlay* ov = nullptr;
    bool tried = false;
    vr::VROverlayHandle_t h[4] = {vr::k_ulOverlayHandleInvalid, vr::k_ulOverlayHandleInvalid, vr::k_ulOverlayHandleInvalid, vr::k_ulOverlayHandleInvalid};
    bool shown[2] = {false, false};
    std::string tex_key;   // settings the textures were built with
} g_laser;

static vr::IVROverlay* get_overlay() {
    if (g_laser.ov || g_laser.tried) return g_laser.ov;
    if (!g_vr->is_openvr()) { g_laser.tried = true; return nullptr; }
    HMODULE m = GetModuleHandleW(L"openvr_api.dll");
    if (!m) return nullptr; // not loaded yet, try again later
    g_laser.tried = true;
    typedef void* (__cdecl *GetIface_t)(const char*, vr::EVRInitError*);
    auto get = (GetIface_t)GetProcAddress(m, "VR_GetGenericInterface");
    if (!get) return nullptr;
    vr::EVRInitError e = vr::VRInitError_None;
    g_laser.ov = (vr::IVROverlay*)get(vr::IVROverlay_Version, &e);
    if (!g_laser.ov) LOGW("SteamVR overlay interface not available (%d) - no laser", (int)e);
    return g_laser.ov;
}

static void laser_hide_beam(int b) {
    if (!g_laser.ov || !g_laser.shown[b]) return;
    for (int i = b * 2; i < b * 2 + 2; ++i) if (g_laser.h[i] != vr::k_ulOverlayHandleInvalid) g_laser.ov->HideOverlay(g_laser.h[i]);
    g_laser.shown[b] = false;
}
static void laser_hide() { laser_hide_beam(0); laser_hide_beam(1); }

static std::vector<uint8_t> laser_texture(const std::string& color, int W, int H) {
    unsigned col = (unsigned)strtoul(color.c_str(), nullptr, 16);
    uint8_t R = (col >> 16) & 255, G = (col >> 8) & 255, B = col & 255;
    std::vector<uint8_t> px((size_t)W * H * 4);
    for (int y = 0; y < H; ++y) {
        double t = (double)y / (H - 1);            // 0 = far end (top), 1 = hand
        double along = std::pow(t, 0.6);           // fade out toward the far end
        for (int x = 0; x < W; ++x) {
            double c = 1.0 - std::fabs((x + 0.5) / W * 2.0 - 1.0); // bright core
            double a = std::clamp(g_cfg.laser_alpha, 0.0, 1.0) * along * (0.35 + 0.65 * c);
            uint8_t* p = &px[((size_t)y * W + x) * 4];
            p[0] = (uint8_t)std::min(255.0, R + (255 - R) * c * 0.5);
            p[1] = (uint8_t)std::min(255.0, G + (255 - G) * c * 0.5);
            p[2] = (uint8_t)std::min(255.0, B + (255 - B) * c * 0.5);
            p[3] = (uint8_t)std::lround(a * 255.0);
        }
    }
    return px;
}

static bool laser_build() {
    auto ov = get_overlay();
    if (!ov) return false;
    char key[160];
    snprintf(key, sizeof(key), "%s|%s|%.2f|%.2f|%.2f", g_cfg.laser_color.c_str(), g_cfg.laser2_color.c_str(), g_cfg.laser_length_m, g_cfg.laser_width_mm, g_cfg.laser_alpha);
    if (g_laser.tex_key == key && g_laser.h[3] != vr::k_ulOverlayHandleInvalid) return true;
    for (int i = 0; i < 4; ++i) {
        if (g_laser.h[i] == vr::k_ulOverlayHandleInvalid) {
            char k[64], n[64];
            snprintf(k, sizeof(k), "hotdgun.laser.%d.%lu", i, GetCurrentProcessId());
            snprintf(n, sizeof(n), "HOTD Gun Laser %d", i);
            if (ov->CreateOverlay(k, n, &g_laser.h[i]) != vr::VROverlayError_None) {
                LOGW("could not create laser overlay");
                g_laser.h[i] = vr::k_ulOverlayHandleInvalid;
                return false;
            }
        }
    }
    double width_m = std::clamp(g_cfg.laser_width_mm, 1.0, 50.0) / 1000.0;
    double len_m = std::clamp(g_cfg.laser_length_m, 0.2, 20.0);
    const int W = 4; // SteamVR rejects textures taller than 4096
    int H = (int)std::clamp(std::lround(W * len_m / width_m), 16L, 4096L);
    len_m = width_m * H / W;
    for (int b = 0; b < 2; ++b) {
        auto px = laser_texture(b == 0 ? g_cfg.laser_color : g_cfg.laser2_color, W, H);
        for (int i = b * 2; i < b * 2 + 2; ++i) {
            auto re = ov->SetOverlayRaw(g_laser.h[i], px.data(), W, H, 4);
            if (re != vr::VROverlayError_None) LOGW("laser texture rejected by SteamVR (%d)", (int)re);
            ov->SetOverlayWidthInMeters(g_laser.h[i], (float)width_m);
        }
    }
    g_laser.tex_key = key;
    LOGI("lasers ready (%.1f m)", len_m);
    return true;
}

static void laser_update() {
    if (!g_cfg.show_laser || g_param->functions->is_drawing_ui()) { laser_hide(); return; }
    if (!laser_build()) return;
    auto ov = g_laser.ov;
    double width_m = std::clamp(g_cfg.laser_width_mm, 1.0, 50.0) / 1000.0;
    double len_m = std::min(std::clamp(g_cfg.laser_length_m, 0.2, 20.0), width_m * 1024.0); // must match the texture
    for (int b = 0; b < 2; ++b) {
        const LaserRel& L = g_laser_rel[b];
        if (!L.valid || (b == 1 && !dual_active())) { laser_hide_beam(b); continue; }
        // aim frame axes in HMD space; the beam starts at the muzzle of the 3D gun
        V3 ax = qrot(L.q, {1, 0, 0}), ay = qrot(L.q, {0, 1, 0}), az = qrot(L.q, {0, 0, 1});
        V3 fwd = az * -1.0;
        V3 center = L.p + fwd * (len_m * 0.5);
        // two crossed quads (flat + upright) so the beam is visible from any angle
        V3 xs[2] = {ax, ay};
        for (int i = 0; i < 2; ++i) {
            V3 X = xs[i], Y = fwd;
            V3 Z{X.y * Y.z - X.z * Y.y, X.z * Y.x - X.x * Y.z, X.x * Y.y - X.y * Y.x};
            vr::HmdMatrix34_t m{};
            double cols[4][3] = {{X.x, X.y, X.z}, {Y.x, Y.y, Y.z}, {Z.x, Z.y, Z.z}, {center.x, center.y, center.z}};
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 4; ++c) m.m[r][c] = (float)cols[c][r];
            ov->SetOverlayTransformTrackedDeviceRelative(g_laser.h[b * 2 + i], (vr::TrackedDeviceIndex_t)L.hmd, &m);
        }
        if (!g_laser.shown[b]) {
            ov->ShowOverlay(g_laser.h[b * 2]);
            ov->ShowOverlay(g_laser.h[b * 2 + 1]);
            g_laser.shown[b] = true;
        }
    }
}

static void laser_destroy() {
    if (!g_laser.ov) return;
    for (auto& h : g_laser.h) {
        if (h != vr::k_ulOverlayHandleInvalid) g_laser.ov->DestroyOverlay(h);
        h = vr::k_ulOverlayHandleInvalid;
    }
}

// Compute where the gun points, in normalized screen coords (0..1, may be outside).
// depth (m, along the game camera) of what the gun points at; 0 = unknown. Drives the HUD layer depth.
static double g_aim_depth_m = 0.0;
static bool g_screen_2d = false;       // a flat menu screen is up (gun select, entry, ...): aim at the flat screen
static double g_ui_distance_m = 6.0;  // where the flat game screen floats (UI_Distance)
// gun ray in the game world (uevr-view mode only), for the 3D muzzle flash
// [0] = player 1 gun hand, [1] = off hand (player 2 when dual wielding)
static V3 g_aim_origin_w[2] = {{0, 0, 0}, {0, 0, 0}}, g_aim_dir_w[2] = {{1, 0, 0}, {1, 0, 0}};
static bool g_aim_world_valid[2] = {false, false};
static V3 g_aim_target_w[2] = {{0, 0, 0}, {0, 0, 0}};   // where the shot lands (trace hit, else the converge distance)
static bool g_aim_target_hit[2] = {false, false};
// the gun hand's controller pose in the game world (aim pose, before the aim tweaks); set by compute_aim in 3D
static Basis g_ctl_basis_w{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
static V3 g_ctl_pos_w{0, 0, 0};
static bool g_ctl_w_valid = false;
static double g_aim_wtm = 100.0;
static bool trace_aim(V3 from, V3 to, double& hit_dist);

static bool compute_aim(double& out_nx, double& out_ny, int who = 0) {
    const bool main = who == 0;
    const bool left = (g_cfg.hand == "left") != !main;
    UEVR_TrackedDeviceIndex hmd_i = g_vr->get_hmd_index();
    UEVR_TrackedDeviceIndex ctl_i = left ? g_vr->get_left_controller_index() : g_vr->get_right_controller_index();
    if (ctl_i < 0 || hmd_i < 0) { g_diag.aim_fail = "no controller/headset index"; return false; }

    UEVR_Vector3f hp{}, cp{};
    UEVR_Quaternionf hq{}, cq{};
    g_vr->get_pose(hmd_i, &hp, &hq);
    g_vr->get_aim_pose(ctl_i, &cp, &cq);
    Q H = qnorm({hq.w, hq.x, hq.y, hq.z});
    Q C = qnorm({cq.w, cq.x, cq.y, cq.z});
    const Q C0 = C;
    if (C.w == 1 && C.x == 0 && C.y == 0 && C.z == 0 && cp.x == 0 && cp.y == 0 && cp.z == 0) { g_diag.aim_fail = "controller not tracked"; return false; }

    // the ray starts at the muzzle of the gun model in the hand (not the controller's own aim point)
    V3 muzzle = V3{cp.x, cp.y, cp.z} + qrot(C, ue_to_ovr(g_muzzle_ctl) * 0.01);

    // user angle tweaks in controller space
    C = qmul(C, qaxis({0, 1, 0}, -g_cfg.aim_yaw));
    C = qmul(C, qaxis({1, 0, 0}, g_cfg.aim_pitch));

    // controller ray in HMD-local space, then Unreal local axes
    Q Hi = qconj(H);
    {
        LaserRel& L = g_laser_rel[main ? 0 : 1];
        L.q = qmul(Hi, C);
        L.p = qrot(Hi, muzzle - V3{hp.x, hp.y, hp.z});
        L.hmd = hmd_i;
        L.valid = true;
    }
    V3 dir_l = ovr_to_ue(qrot(Hi, qrot(C, {0, 0, -1})));
    V3 off_l = ovr_to_ue(qrot(Hi, muzzle - V3{hp.x, hp.y, hp.z}));

    ViewData v;
    {
        std::lock_guard<std::mutex> lk(g_view_mtx);
        v = g_view;
    }
    if (g_screen_2d || (!v.have_eye[0] && !v.have_eye[1]) || !v.have_game) {
        // Flat 2D screens (menus, gun select), or no camera updates from UEVR:
        // aim at the floating flat game screen itself. UEVR places that screen in the
        // "recentered" space  rotation offset * (pose - standing origin), at UI_Distance,
        // sized to the game's field of view - so where the ray meets that plane is the
        // spot on the screen.
        UEVR_Vector3f so{};
        UEVR_Quaternionf ro{1, 0, 0, 0};
        if (g_vr->get_standing_origin) g_vr->get_standing_origin(&so);
        if (g_vr->get_rotation_offset) g_vr->get_rotation_offset(&ro);
        Q R = qnorm({ro.w, ro.x, ro.y, ro.z});
        if (R.w == 0 && R.x == 0 && R.y == 0 && R.z == 0) R = {1, 0, 0, 0};
        V3 cdir = ovr_to_ue(qrot(R, qrot(C, {0, 0, -1})));
        V3 cpos = ovr_to_ue(qrot(R, muzzle - V3{so.x, so.y, so.z}));
        const double d = g_ui_distance_m;
        if (main) g_aim_depth_m = d;
        g_aim_world_valid[who] = false;
        if (main) g_ctl_w_valid = false;
        if (main) g_diag.aim_mode = g_screen_2d ? "2d-screen" : "camera-space";
        g_diag.aim_fail = "";
        double fov = g_cfg.fov_override > 1 ? g_cfg.fov_override : (g_game_fov > 1 ? g_game_fov : 90.0);
        double th = std::tan(fov * 3.14159265358979323846 / 360.0);
        double t = cdir.x > 1e-3 ? (d - cpos.x) / cdir.x : -1.0;
        if (t <= 0.0) { // pointing away from the screen: off-screen
            out_nx = cdir.y >= 0 ? 2.0 : -1.0;
            out_ny = cdir.z >= 0 ? -1.0 : 2.0;
            return true;
        }
        V3 p = cpos + cdir * t;
        double nx = 0.5 + 0.5 * (p.y / d) / th;
        double ny = 0.5 - 0.5 * (p.z / d) / th * g_cfg.aspect;
        out_nx = 0.5 + (nx - 0.5) * g_cfg.scale_x + g_cfg.offset_x;
        out_ny = 0.5 + (ny - 0.5) * g_cfg.scale_y + g_cfg.offset_y;
        return true;
    }
    if (main) g_diag.aim_mode = g_screen_2d ? "2d-screen (camera)" : "uevr-view";
    V3 eye = (v.have_eye[0] && v.have_eye[1]) ? (v.eye_pos[0] + v.eye_pos[1]) * 0.5 : (v.have_eye[0] ? v.eye_pos[0] : v.eye_pos[1]);
    Basis eb = rotator_basis(v.e_pitch, v.e_yaw, v.e_roll);
    double wtm = v.world_to_meters;

    V3 origin = eye + basis_apply(eb, off_l * wtm);
    V3 dir = basis_apply(eb, dir_l);
    g_aim_origin_w[who] = origin; g_aim_dir_w[who] = dir; g_aim_world_valid[who] = true; g_aim_wtm = wtm;
    if (main) {
        auto to_w = [&](V3 ovr_axis) { return basis_apply(eb, ovr_to_ue(qrot(Hi, qrot(C0, ovr_axis)))); };
        g_ctl_basis_w = {to_w({0, 0, -1}), to_w({1, 0, 0}), to_w({0, 1, 0})};
        g_ctl_pos_w = eye + basis_apply(eb, ovr_to_ue(qrot(Hi, V3{cp.x, cp.y, cp.z} - V3{hp.x, hp.y, hp.z})) * wtm);
        g_ctl_w_valid = true;
    }
    // aim at what the ray really hits (so near and far targets both line up), else a fixed distance
    // (flat menu screens: aim at the screen itself, which floats at UI distance - no trace)
    V3 target = origin + dir * ((g_screen_2d ? g_ui_distance_m : g_cfg.converge_m) * wtm);
    double hit = 0;
    if (!g_screen_2d && g_cfg.aim_trace && trace_aim(origin + dir * (0.05 * wtm), origin + dir * (g_cfg.aim_trace_max_m * wtm), hit))
        target = origin + dir * (0.05 * wtm + hit);
    g_aim_target_w[who] = target;
    g_aim_target_hit[who] = !g_screen_2d && hit > 0;

    g_diag.aim_fail = "";
    double nx, ny;
    bool ok = false;
    if (g_cfg.projection == "engine") ok = engine_project(target, nx, ny);
    if (!ok) {
        Basis gb = rotator_basis(v.g_pitch, v.g_yaw, v.g_roll);
        V3 rel = target - v.game_pos;
        double f = dot(rel, gb.fwd), r = dot(rel, gb.right), u = dot(rel, gb.up);
        double fov = g_cfg.fov_override > 1 ? g_cfg.fov_override : (g_game_fov > 1 ? g_game_fov : 90.0);
        double th = std::tan(fov * 3.14159265358979323846 / 360.0);
        if (main) g_aim_depth_m = f > 1e-3 ? f / wtm : 0.0;
        if (f <= 1e-3) { // behind the camera: definitely off-screen
            out_nx = r >= 0 ? 2.0 : -1.0;
            out_ny = u >= 0 ? -1.0 : 2.0;
            return true;
        }
        nx = 0.5 + 0.5 * (r / f) / th;
        ny = 0.5 - 0.5 * (u / f) / th * g_cfg.aspect;
    }
    nx = 0.5 + (nx - 0.5) * g_cfg.scale_x + g_cfg.offset_x;
    ny = 0.5 + (ny - 0.5) * g_cfg.scale_y + g_cfg.offset_y;
    out_nx = nx; out_ny = ny;

    if (main && g_cfg.debug_log && now_s() - g_gun.last_debug > 1.0) {
        g_gun.last_debug = now_s();
        LOGI("aim nx=%.3f ny=%.3f fov=%.1f cam(p=%.1f y=%.1f) eye(p=%.1f y=%.1f) wtm=%.0f",
             nx, ny, g_game_fov, v.g_pitch, v.g_yaw, v.e_pitch, v.e_yaw, wtm);
    }
    return true;
}

// Shoot anywhere: the game decides hits by projecting the aim through its own camera, so
// only what is inside that camera's view can be hit. In the stages the camera's field of
// view is locked very wide (the engine's own "fov" command), so almost everything in front
// of you is shootable. (UEVR renders the headset view with the headset's own lenses, so
// this does not change what you see; the floating HUD keeps its normal size.)
static bool g_fov_locked = false;
static void fov_set(float f) {
    auto pc = get_pc();
    if (!pc) return;
    UEVR_UFunctionHandle fn = nullptr;
    for (auto s = (UEVR_UStructHandle)g_param->sdk->uobject->get_class(pc); s && !fn; s = g_param->sdk->ustruct->get_super_struct(s))
        fn = g_param->sdk->ustruct->find_function(s, L"FOV");
    if (fn) { float buf[16] = {f}; g_param->sdk->uobject->process_event(pc, fn, buf); }
    else { wchar_t cmd[32]; swprintf(cmd, 32, L"fov %.0f", f); g_param->sdk->functions->execute_command(cmd); }
}
static void fov_tick() {
    static double next = 0;
    double t = now_s();
    if (t < next) return;
    next = t + 0.5;
    const bool want = g_cfg.shoot_fov > 1 && !g_screen_2d;
    if (want) {
        const double f = std::clamp(g_cfg.shoot_fov, 30.0, 170.0);
        if (std::fabs(g_game_fov - f) > 0.5) {
            fov_set((float)f);
            static UEVR_UObjectHandle logged_pc = nullptr;
            if (logged_pc != get_pc()) { logged_pc = get_pc(); LOGI("shoot anywhere: game camera field of view locked to %.0f (was %.1f)", f, g_game_fov); }
        }
        g_fov_locked = true;
    } else if (g_fov_locked) {
        fov_set(0.0f); // unlock: back to the game's own camera zoom
        g_fov_locked = false;
        LOGI("shoot anywhere: game camera field of view unlocked (menus)");
    }
}

static void apply_view_settings() {
    if (g_cfg.force_decoupled_pitch_off && g_vr->is_decoupled_pitch_enabled()) {
        g_vr->set_decoupled_pitch_enabled(false);
        LOGI("decoupled pitch turned off (keeps HUD crosshair aligned with the 3D world)");
    }
    if (g_cfg.ui_match_fov) {
        double fov = g_cfg.fov_override > 1 ? g_cfg.fov_override : (g_fov_locked ? g_cfg.ui_fov : g_game_fov);
        static double applied_dist = -1, last_log = 0, smooth_dist = -1, last_t = 0;
        // HUD depth: what you aim at (smoothed), else the fixed converge distance
        double want = (g_cfg.hud_follow_depth && g_aim_depth_m > 0) ? std::clamp(g_aim_depth_m, 1.0, 60.0) : (g_screen_2d ? std::clamp(g_cfg.converge_m, 1.5, 10.0) : std::clamp(g_cfg.hud_distance, 1.0, 10.0));
        double t = now_s(), dt = std::clamp(t - last_t, 0.0, 0.1);
        last_t = t;
        if (smooth_dist < 0) smooth_dist = want;
        else smooth_dist += (want - smooth_dist) * (1.0 - std::exp(-dt / 0.06));
        double dist = smooth_dist;
        g_ui_distance_m = dist;
        bool dist_changed = applied_dist < 0 || std::fabs(dist - applied_dist) > applied_dist * 0.004;
        if (fov > 1 && (std::fabs(fov - g_gun.applied_fov) > 0.05 || dist_changed)) {
            static bool fixed_set = false;
            double width = 2.0 * dist * std::tan(fov * 3.14159265358979323846 / 360.0);
            char b[64];
            if (!fixed_set) {
                g_vr->set_mod_value("UI_FollowView", "false");
                g_vr->set_mod_value("UI_X_Offset", "0.000000");
                g_vr->set_mod_value("UI_Y_Offset", "0.000000");
                fixed_set = true;
            }
            if (dist_changed) {
                snprintf(b, sizeof(b), "%f", dist);
                g_vr->set_mod_value("UI_Distance", b);
                applied_dist = dist;
            }
            snprintf(b, sizeof(b), "%f", width);
            g_vr->set_mod_value("UI_Size", b);
            g_gun.applied_fov = fov;
            if (now_s() - last_log > 5.0) {
                last_log = now_s();
                LOGI("HUD follows game zoom: FOV %.1f, distance %.2f m, width %.2f m", fov, dist, width);
            }
        }
    }
}

// ----------------------------------------------------------------------------
// 3D gun model: a few lit boxes (engine cube) spawned as StaticMeshActors in
// the game world and pinned to the gun hand with UEVR's motion-controller
// attachment, so the game's own lights and fog shade them.
// ----------------------------------------------------------------------------
static std::wstring fname_str(UEVR_FNameHandle h) {
    if (!h) return L"";
    wchar_t b[256]{};
    unsigned n = g_param->sdk->fname->to_string(h, b, 255);
    return std::wstring(b, std::min(n, 255u));
}

static UEVR_UObjectHandle find_obj(const wchar_t* name) {
    return g_param->sdk->uobject_array->find_uobject(name);
}

static std::wstring obj_path(UEVR_UObjectHandle o) {
    std::wstring s;
    for (UEVR_UObjectHandle cur = o; cur; cur = g_param->sdk->uobject->get_outer(cur)) {
        std::wstring n = fname_str(g_param->sdk->uobject->get_fname(cur));
        s = s.empty() ? n : n + L"." + s;
    }
    return s;
}

// Calls a UFunction with parameters filled in by name (offsets come from the
// game's reflection data, so the layout always matches this engine version).
struct UCall {
    UEVR_UObjectHandle obj = nullptr;
    UEVR_UFunctionHandle fn = nullptr;
    std::vector<uint8_t> buf;
    UCall(UEVR_UObjectHandle o, const wchar_t* name) : obj(o) {
        if (!o) return;
        auto s = (UEVR_UStructHandle)g_param->sdk->uobject->get_class(o);
        for (; s && !fn; s = g_param->sdk->ustruct->get_super_struct(s))
            fn = g_param->sdk->ustruct->find_function(s, name);
        if (fn) buf.assign((size_t)std::max(g_param->sdk->ustruct->get_properties_size((UEVR_UStructHandle)fn), 0) + 64, 0);
    }
    explicit operator bool() const { return fn != nullptr; }
    int off(const wchar_t* pname) const {
        if (!fn) return -1;
        for (auto f = g_param->sdk->ustruct->get_child_properties((UEVR_UStructHandle)fn); f; f = g_param->sdk->ffield->get_next(f))
            if (fname_str(g_param->sdk->ffield->get_fname(f)) == pname)
                return g_param->sdk->fproperty->get_offset((UEVR_FPropertyHandle)f);
        return -1;
    }
    bool set_raw(const wchar_t* pname, const void* v, size_t n) {
        int o = off(pname);
        if (o < 0 || (size_t)o + n > buf.size()) return false;
        memcpy(buf.data() + o, v, n);
        return true;
    }
    template <typename T> bool set(const wchar_t* pname, const T& v) { return set_raw(pname, &v, sizeof(T)); }
    template <typename T> T get(const wchar_t* pname) const {
        T v{};
        int o = off(pname);
        if (o >= 0 && (size_t)o + sizeof(T) <= buf.size()) memcpy(&v, buf.data() + o, sizeof(T));
        return v;
    }
    bool call() {
        if (!fn) return false;
        g_param->sdk->uobject->process_event(obj, fn, buf.data());
        return true;
    }
};

struct alignas(16) FTransform_ { float rot[4]; float loc[4]; float scale[4]; };
struct FString_ { const wchar_t* data; int32_t num; int32_t max; };

struct GunPart { float x, y, z, sx, sy, sz; }; // centre + size in cm, controller space (X fwd, Y right, Z up)
static const GunPart GUN_PARTS[] = {
    { 4.5f, 0.0f,  1.0f, 19.0f, 2.8f, 3.4f},  // slide
    {14.6f, 0.0f,  0.6f,  1.4f, 1.6f, 1.6f},  // muzzle
    { 6.0f, 0.0f, -1.1f,  14.0f, 2.4f, 1.0f}, // frame rail under the slide
    {-2.0f, 0.0f, -5.2f,  3.8f, 2.6f, 9.0f},  // grip
    { 2.6f, 0.0f, -2.7f,  4.6f, 1.0f, 0.8f},  // trigger guard (bottom)
    { 4.8f, 0.0f, -1.9f,  0.8f, 1.0f, 2.0f},  // trigger guard (front)
    { 1.4f, 0.0f, -2.0f,  0.6f, 0.6f, 1.6f},  // trigger
    {-4.4f, 0.0f,  3.0f,  1.0f, 1.8f, 0.8f},  // rear sight
    {13.0f, 0.0f,  3.0f,  0.8f, 0.5f, 0.8f},  // front sight
};
static const int NUM_GUN_PARTS = (int)(sizeof(GUN_PARTS) / sizeof(GUN_PARTS[0]));

static struct {
    std::vector<UEVR_UObjectHandle> actors, comps;
    std::vector<int> part_index;      // -1 = custom single mesh
    std::vector<int> part_hand;       // 0 = gun hand, 1 = off hand (dual wield)
    std::vector<UEVR_UObjectHandle> holder_actors, holders; // per hand: invisible holder UEVR moves with the controller
    bool known_smg = false;           // the game's SubMachineGun_01 (shape measured from its vertices)
    UEVR_UObjectHandle mid = nullptr; // material instance (colour)
    std::string applied_key;          // settings the current parts were placed with
    double next_check = 0.0;
    int failures = 0;
    // the mesh the parts are made of (searched once per level, never every second)
    UEVR_UObjectHandle mesh = nullptr;
    bool mesh_custom = false, mesh_basic = false, mesh_skeletal = false;
    double auto_yaw = 0.0, auto_roll = 0.0;           // turn applied when a game model faces sideways / upside down
    UEVR_UObjectHandle analyzed_mesh = nullptr;       // mesh the hand/muzzle points were worked out for
    V3 hand_pt{0, 0, 0}, muzzle_pt{15, 0, 1};          // mesh-local (cm): where the hand holds it, where the barrel ends
    V3 mesh_origin{0, 0, 0}, mesh_extent{50, 50, 50}; // local bounds (cm)
    UEVR_UObjectHandle searched_for_pc = nullptr;     // level (player controller) the last search ran in
    UEVR_UObjectHandle plain_mat = nullptr;
} g_model;

// classes / default objects never go away, so look each one up by name only once
static UEVR_UObjectHandle cached_obj(const wchar_t* name) {
    static std::map<std::wstring, UEVR_UObjectHandle> cache;
    auto it = cache.find(name);
    if (it != cache.end() && it->second) return it->second;
    UEVR_UObjectHandle o = find_obj(name);
    cache[name] = o;
    return o;
}


static bool obj_alive(UEVR_UObjectHandle o) { return o && g_param->sdk->uobject_hook->exists(o); }

static void model_forget() {
    for (auto c : g_model.comps)
        if (obj_alive(c)) g_param->sdk->uobject_hook->remove_motion_controller_state(c);
    for (auto h : g_model.holders)
        if (obj_alive(h)) g_param->sdk->uobject_hook->remove_motion_controller_state(h);
    g_model.holder_actors.clear(); g_model.holders.clear();
    g_model.actors.clear(); g_model.comps.clear(); g_model.part_index.clear(); g_model.part_hand.clear();
    g_model.mid = nullptr; g_model.applied_key.clear();
    g_muzzle_ctl = {3, 0, 0};
}

static void model_destroy() {
    for (auto a : g_model.actors)
        if (obj_alive(a)) { UCall d(a, L"K2_DestroyActor"); d.call(); }
    for (auto a : g_model.holder_actors)
        if (obj_alive(a)) { UCall d(a, L"K2_DestroyActor"); d.call(); }
    model_forget();
}

static bool mesh_bounds(UEVR_UObjectHandle mesh, V3& origin, V3& extent) {
    UCall b(mesh, L"GetBounds");
    if (!b) return false;
    b.call();
    float f[7]{};
    int o = b.off(L"ReturnValue");
    if (o < 0 || (size_t)o + sizeof(f) > b.buf.size()) return false;
    memcpy(f, b.buf.data() + o, sizeof(f)); // FBoxSphereBounds: Origin, BoxExtent, SphereRadius
    origin = {f[0], f[1], f[2]};
    extent = {f[3], f[4], f[5]};
    return extent.x > 0.01 && extent.y > 0.01 && extent.z > 0.01;
}

// Find something box-shaped to build the pistol from. Runs once per level.
static void find_gun_mesh(UEVR_UObjectHandle pc) {
    g_model.searched_for_pc = pc;
    g_model.mesh = nullptr;
    g_model.mesh_custom = g_model.mesh_basic = g_model.mesh_skeletal = false;
    g_model.auto_yaw = g_model.auto_roll = 0.0;
    g_model.known_smg = false;
    g_model.analyzed_mesh = nullptr;

    if (!g_cfg.gun_mesh.empty()) {
        std::wstring w(g_cfg.gun_mesh.begin(), g_cfg.gun_mesh.end());
        if (auto m = find_obj(w.c_str())) {
            g_model.mesh = m;
            g_model.mesh_custom = true;
            g_model.mesh_skeletal = g_cfg.gun_mesh.rfind("SkeletalMesh", 0) == 0;
            if (!mesh_bounds(m, g_model.mesh_origin, g_model.mesh_extent)) { g_model.mesh_origin = {0, 0, 0}; g_model.mesh_extent = {10, 3, 6}; }
            LOGI("3D gun: using gun_mesh from the settings");
            return;
        }
        LOGI("3D gun: gun_mesh not found in this level");
    }

    // the game's own gun model (the submachine gun the characters carry), when this level has it loaded
    if (auto m = find_obj(L"SkeletalMesh /Game/HodZero_v1/Characters/NPC/Common/Meshes/SubMachineGun_01.SubMachineGun_01")) {
        g_model.mesh = m;
        g_model.mesh_custom = g_model.mesh_skeletal = true;
        g_model.known_smg = true;
        if (!mesh_bounds(m, g_model.mesh_origin, g_model.mesh_extent)) { g_model.mesh_origin = {0, 0, 0}; g_model.mesh_extent = {30, 4, 12}; }
        LOGI("3D gun: using the game's submachine gun model (%.0fx%.0fx%.0f cm)", g_model.mesh_extent.x * 2, g_model.mesh_extent.y * 2, g_model.mesh_extent.z * 2);
        return;
    }

    static bool tried_names = false;
    if (!tried_names) {
        tried_names = true;
        static const wchar_t* names[] = {
            L"StaticMesh /Engine/BasicShapes/Cube.Cube",
            L"StaticMesh /Engine/EngineMeshes/Cube.Cube",
        };
        for (auto n : names) {
            if (auto m = find_obj(n)) {
                g_model.mesh = m;
                g_model.mesh_basic = true;
                if (!mesh_bounds(m, g_model.mesh_origin, g_model.mesh_extent)) { g_model.mesh_origin = {0, 0, 0}; g_model.mesh_extent = {50, 50, 50}; }
                LOGI("3D gun: using the engine cube");
                return;
            }
        }
    }

    // scan the game's loaded meshes for a box
    auto cls = (UEVR_UClassHandle)cached_obj(L"Class /Script/Engine.StaticMesh");
    if (!cls) return;
    int n = g_param->sdk->uobject_hook->get_objects_by_class(cls, nullptr, 0, false);
    if (n <= 0) return;
    std::vector<UEVR_UObjectHandle> v((size_t)n);
    n = g_param->sdk->uobject_hook->get_objects_by_class(cls, v.data(), (unsigned)n, false);
    double best_score = 1e9;
    std::wstring best_name;
    int checked = 0;
    for (int i = 0; i < n; ++i) {
        std::wstring name = fname_str(g_param->sdk->uobject->get_fname(v[i]));
        std::wstring l = name;
        for (auto& ch : l) ch = (wchar_t)towlower(ch);
        if (l.find(L"cube") == std::wstring::npos && l.find(L"box") == std::wstring::npos) continue;
        if (l.find(L"sky") != std::wstring::npos) continue;
        if (++checked > 400) break;
        V3 o, e;
        if (!mesh_bounds(v[i], o, e)) continue;
        double mx = std::max({e.x, e.y, e.z}), mn = std::min({e.x, e.y, e.z});
        if (mn < 0.5) continue;               // flat: no good for a box
        double ratio = mx / mn;
        if (ratio > 2.5) continue;
        double score = ratio + (l.find(L"cube") != std::wstring::npos ? 0.0 : 0.3);
        if (score < best_score) {
            best_score = score;
            g_model.mesh = v[i];
            g_model.mesh_origin = o;
            g_model.mesh_extent = e;
            best_name = name;
        }
    }
    if (g_model.mesh) {
        char b[400];
        snprintf(b, sizeof(b), "[HOTDGun] 3D gun: built from game mesh %ls (%.0fx%.0fx%.0f cm)", best_name.c_str(),
                 g_model.mesh_extent.x * 2, g_model.mesh_extent.y * 2, g_model.mesh_extent.z * 2);
        g_param->functions->log_info("%s", b);
    }
}

static const wchar_t* mesh_comp_prop(bool skeletal) { return skeletal ? L"SkeletalMeshComponent" : L"StaticMeshComponent"; }

static UEVR_UObjectHandle spawn_mesh_actor(UEVR_UObjectHandle pc, UEVR_UObjectHandle mesh, V3 at, bool skeletal = false) {
    auto gs = cached_obj(L"GameplayStatics /Script/Engine.Default__GameplayStatics");
    auto sma = cached_obj(skeletal ? L"Class /Script/Engine.SkeletalMeshActor" : L"Class /Script/Engine.StaticMeshActor");
    if (!gs || !sma) return nullptr;
    FTransform_ t{{0, 0, 0, 1}, {(float)at.x, (float)at.y, (float)at.z, 0}, {1, 1, 1, 0}};
    UCall b(gs, L"BeginDeferredActorSpawnFromClass");
    if (!b) return nullptr;
    b.set(L"WorldContextObject", pc);
    b.set(L"ActorClass", sma);
    b.set(L"SpawnTransform", t);
    b.set(L"CollisionHandlingOverride", (uint8_t)1); // always spawn
    b.call();
    auto actor = b.get<UEVR_UObjectHandle>(L"ReturnValue");
    if (!actor) return nullptr;
    UCall f(gs, L"FinishSpawningActor");
    f.set(L"Actor", actor);
    f.set(L"SpawnTransform", t);
    f.call();
    { UCall c(actor, L"SetActorEnableCollision"); c.set(L"bNewActorEnableCollision", false); c.call(); }
    auto pcomp = (UEVR_UObjectHandle*)g_param->sdk->uobject->get_property_data(actor, mesh_comp_prop(skeletal));
    UEVR_UObjectHandle comp = pcomp ? *pcomp : nullptr;
    if (!comp) return actor;
    { UCall c(comp, L"SetMobility"); c.set(L"NewMobility", (uint8_t)2); c.call(); }          // movable
    if (skeletal) { UCall c(comp, L"SetSkeletalMesh"); c.set(L"NewMesh", mesh); c.set(L"bReinitPose", true); c.call(); }
    else if (mesh) { UCall c(comp, L"SetStaticMesh"); c.set(L"NewMesh", mesh); c.call(); }
    { UCall c(comp, L"SetCollisionEnabled"); c.set(L"NewType", (uint8_t)0); c.call(); }      // no collision
    { UCall c(comp, L"SetCastShadow"); c.set(L"NewCastShadow", false); c.call(); }
    return actor;
}

static void model_apply_color() {
    if (g_model.comps.empty() || g_model.mesh_custom) return;
    auto pc = get_pc();
    if (!g_model.mid) {
        // engine cube: tint its own material. Any other mesh: a plain lit engine material
        // (so it doesn't keep e.g. a crate texture).
        UEVR_UObjectHandle parent = nullptr;
        if (g_model.mesh_basic) {
            UCall gm(g_model.comps[0], L"GetMaterial");
            gm.set(L"ElementIndex", (int32_t)0);
            gm.call();
            parent = gm.get<UEVR_UObjectHandle>(L"ReturnValue");
        } else {
            if (!g_model.plain_mat) g_model.plain_mat = cached_obj(L"Material /Engine/EngineMaterials/DefaultMaterial.DefaultMaterial");
            parent = g_model.plain_mat;
        }
        auto kml = cached_obj(L"KismetMaterialLibrary /Script/Engine.Default__KismetMaterialLibrary");
        if (!parent || !kml) return;
        UCall cd(kml, L"CreateDynamicMaterialInstance");
        cd.set(L"WorldContextObject", pc);
        cd.set(L"Parent", parent);
        cd.call();
        g_model.mid = cd.get<UEVR_UObjectHandle>(L"ReturnValue");
        UEVR_UObjectHandle use = g_model.mid ? g_model.mid : parent;
        for (auto c : g_model.comps) {
            UCall nm(c, L"GetNumMaterials");
            nm.call();
            int count = std::clamp(nm.get<int32_t>(L"ReturnValue"), 1, 8);
            for (int s = 0; s < count; ++s) {
                UCall sm(c, L"SetMaterial");
                sm.set(L"ElementIndex", (int32_t)s);
                sm.set(L"Material", use);
                sm.call();
            }
        }
        if (!g_model.mid) return;
    }
    auto ksl = cached_obj(L"KismetStringLibrary /Script/Engine.Default__KismetStringLibrary");
    if (!ksl) return;
    UCall cn(ksl, L"Conv_StringToName");
    static const wchar_t color_name[] = L"Color";
    FString_ fs{color_name, 6, 6};
    cn.set(L"InString", fs);
    cn.call();
    uint64_t fname = cn.get<uint64_t>(L"ReturnValue");
    unsigned rgb = (unsigned)strtoul(g_cfg.gun_color.c_str(), nullptr, 16);
    auto lin = [](unsigned c) { double v = c / 255.0; return (float)(v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4)); };
    float col[4] = {lin((rgb >> 16) & 255), lin((rgb >> 8) & 255), lin(rgb & 255), 1.0f};
    UCall sv(g_model.mid, L"SetVectorParameterValue");
    sv.set(L"ParameterName", fname);
    sv.set_raw(L"Value", col, sizeof(col));
    sv.call();
}

// Work out how a game gun model sits: which way its barrel points, where the hand
// holds it and where the barrel ends. Reads the model's own bones/sockets
// (e.g. "Muzzle", "Grip"); falls back to its bounding box.
static double v3_axis(V3 v, int a) { return a == 0 ? v.x : (a == 1 ? v.y : v.z); }

static void model_analyze(UEVR_UObjectHandle comp) {
    if (g_model.analyzed_mesh == g_model.mesh) return;
    g_model.analyzed_mesh = g_model.mesh;
    g_model.applied_key.clear();
    if (g_model.known_smg) {
        // Measured from the model's own vertices (16111 of them, read out of the game's pak):
        //   X -2.8..2.3 (width), Y -20..21.8 (length), Z -11.4..11.1 (height)
        //   +Y end: thin barrel (2.5 cm wide, centred at Z 3.6), muzzle tip at Y 21.8
        //   -Y end: tall stock;  sights on top (+Z);  three parts hang down (-Z):
        //   the pistol grip Y -8..-1.5 (11 cm long; the Trigger bone sits at its front edge,
        //   Y -1), and the magazine Y +10..+15.
        // So: barrel = +Y, up = +Z; the hand holds the grip at (0, -4.8, -5).
        g_model.auto_yaw = -90.0; // turns +Y (muzzle) to forward
        g_model.auto_roll = 0.0;
        g_model.hand_pt = {0.0, -4.8, -5.0};
        g_model.muzzle_pt = {0.0, 21.8, 3.6};
        LOGI("3D gun model: game SMG - barrel along +Y, held at the pistol grip (0,-4.8,-5), muzzle at (0,21.8,3.6) [measured shape]");
        return;
    }
    const V3 c = g_model.mesh_origin, e = g_model.mesh_extent;

    // ---- every named point (sockets + bones) in the model's own space ----
    struct Pt { std::wstring name, low; V3 p; };
    std::vector<Pt> pts;
    auto add_point = [&](const uint8_t* fname_bytes) {
        std::wstring n = fname_str((UEVR_FNameHandle)fname_bytes);
        if (n.empty() || n == L"None") return;
        for (auto& q : pts) if (q.name == n) return;
        UCall st(comp, L"GetSocketTransform");
        if (!st) return;
        st.set_raw(L"InSocketName", fname_bytes, 8);
        st.set(L"TransformSpace", (uint8_t)2); // RTS_Component
        st.call();
        FTransform_ t = st.get<FTransform_>(L"ReturnValue");
        std::wstring l = n;
        for (auto& ch : l) ch = (wchar_t)towlower(ch);
        pts.push_back({n, l, {t.loc[0], t.loc[1], t.loc[2]}});
    };
    {
        UCall sn(comp, L"GetAllSocketNames");
        if (sn) {
            sn.call();
            struct { uint8_t* data; int32_t num, max; } arr{};
            int o = sn.off(L"ReturnValue");
            if (o >= 0) memcpy(&arr, sn.buf.data() + o, sizeof(arr));
            for (int i = 0; arr.data && i < std::min(arr.num, 200); ++i) add_point(arr.data + (size_t)i * 8);
        }
        UCall nb(comp, L"GetNumBones");
        if (nb) {
            nb.call();
            int bones = std::min(nb.get<int32_t>(L"ReturnValue"), 200);
            for (int i = 0; i < bones; ++i) {
                UCall bn(comp, L"GetBoneName");
                bn.set(L"BoneIndex", (int32_t)i);
                bn.call();
                int o = bn.off(L"ReturnValue");
                if (o >= 0) add_point(bn.buf.data() + o);
            }
        }
    }
    {
        std::string list;
        for (auto& q : pts) {
            char b[160];
            snprintf(b, sizeof(b), " %ls(%.0f,%.0f,%.0f)", q.name.c_str(), q.p.x, q.p.y, q.p.z);
            if (list.size() < 1800) list += b;
        }
        LOGI("3D gun model: bounds centre (%.0f,%.0f,%.0f) size %.0fx%.0fx%.0f cm; points:%s", c.x, c.y, c.z, e.x * 2, e.y * 2, e.z * 2,
             list.empty() ? " none" : list.c_str());
    }
    auto find = [&](std::initializer_list<const wchar_t*> keys) -> const Pt* {
        for (auto k : keys)
            for (auto& q : pts)
                if (q.low.find(k) != std::wstring::npos) return &q;
        return nullptr;
    };
    const Pt* muz = find({L"muzzle", L"flash", L"barrel_end", L"fire", L"shot", L"tip", L"barrel"});
    const Pt* grip = find({L"grip", L"handle", L"r_hand", L"hand_r", L"righthand", L"hand"});

    // ---- barrel direction: one of the model's axes ----
    int long_ax = 0;
    if (v3_axis(e, 1) > v3_axis(e, long_ax)) long_ax = 1;
    if (v3_axis(e, 2) > v3_axis(e, long_ax)) long_ax = 2;
    int ax = long_ax;
    double sign = 0;
    const char* how = "";
    if (muz) {
        V3 from = grip ? grip->p : c;
        V3 d = muz->p - from;
        ax = 0;
        if (std::fabs(d.y) > std::fabs(v3_axis(d, ax))) ax = 1;
        if (std::fabs(d.z) > std::fabs(v3_axis(d, ax))) ax = 2;
        sign = v3_axis(d, ax) >= 0 ? 1 : -1;
        how = "muzzle point";
    } else {
        // the pivot is usually at the grip, so the bulk of the model (the barrel) is in front of it
        double cc = v3_axis(c, ax), ext = v3_axis(e, ax);
        if (std::fabs(cc) > ext * 0.08) { sign = cc > 0 ? 1 : -1; how = "model shape"; }
        else { sign = -1; how = "guess"; }
    }
    if (ax == 2) { ax = long_ax == 2 ? 0 : long_ax; } // never point the barrel up/down
    // yaw that turns the barrel axis to +X (forward)
    V3 f{ax == 0 ? sign : 0.0, ax == 1 ? sign : 0.0, 0.0};
    g_model.auto_yaw = -std::atan2(f.y, f.x) * 180.0 / 3.14159265358979323846;

    // ---- where the hand holds it, where the barrel ends ----
    const double L = v3_axis(e, ax) * 2.0;
    if (grip) g_model.hand_pt = grip->p;
    else {
        // a third of the way from the back, centred sideways, a little below the middle
        double back = v3_axis(c, ax) - sign * v3_axis(e, ax);
        double along = back + sign * L * 0.33;
        g_model.hand_pt = {ax == 0 ? along : c.x, ax == 1 ? along : c.y, c.z - e.z * 0.3};
    }
    if (muz) g_model.muzzle_pt = muz->p;
    else {
        double front = v3_axis(c, ax) + sign * v3_axis(e, ax);
        g_model.muzzle_pt = {ax == 0 ? front : c.x, ax == 1 ? front : c.y, c.z + e.z * 0.2};
    }
    // upside down? (the grip should be below the barrel)
    g_model.auto_roll = (g_model.hand_pt.z > g_model.muzzle_pt.z + 1.0) ? 180.0 : 0.0;
    LOGI("3D gun model: barrel along %s%c (from %s)%s, held at (%.0f,%.0f,%.0f), muzzle at (%.0f,%.0f,%.0f)", sign > 0 ? "+" : "-",
         "XYZ"[ax], how, g_model.auto_roll != 0 ? ", turned upright" : "", g_model.hand_pt.x, g_model.hand_pt.y, g_model.hand_pt.z,
         g_model.muzzle_pt.x, g_model.muzzle_pt.y, g_model.muzzle_pt.z);
}

static bool model_analyze_safe(UEVR_UObjectHandle comp) {
    __try { model_analyze(comp); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// rotation (as a basis) -> quaternion (Unreal axes, same convention as FQuat)
static Q quat_from_basis(const Basis& b) {
    double m00 = b.fwd.x, m01 = b.right.x, m02 = b.up.x, m10 = b.fwd.y, m11 = b.right.y, m12 = b.up.y, m20 = b.fwd.z, m21 = b.right.z, m22 = b.up.z;
    double t = m00 + m11 + m22;
    Q q;
    if (t > 0) { double s = 0.5 / std::sqrt(t + 1); q = {0.25 / s, (m21 - m12) * s, (m02 - m20) * s, (m10 - m01) * s}; }
    else if (m00 > m11 && m00 > m22) { double s = 2 * std::sqrt(1 + m00 - m11 - m22); q = {(m21 - m12) / s, 0.25 * s, (m01 + m10) / s, (m02 + m20) / s}; }
    else if (m11 > m22) { double s = 2 * std::sqrt(1 + m11 - m00 - m22); q = {(m02 - m20) / s, (m01 + m10) / s, 0.25 * s, (m12 + m21) / s}; }
    else { double s = 2 * std::sqrt(1 + m22 - m00 - m11); q = {(m10 - m01) / s, (m02 + m20) / s, (m12 + m21) / s, 0.25 * s}; }
    return qnorm(q);
}
static Basis basis_mul(const Basis& a, const Basis& b) { return {basis_apply(a, b.fwd), basis_apply(a, b.right), basis_apply(a, b.up)}; }

// the gun sits in the hand like this (controller space, cm): the grip centre goes here
static const V3 GAME_GUN_HOLD{-4.0, 0.0, -4.0};

// Each part's pose in its hand (controller space: X fwd, Y right, Z up, cm), worked out
// by model_place; gun_follow puts the parts there every frame from the controller pose.
struct PartPose { Basis rot{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}; V3 off{0, 0, 0}; V3 scale{1, 1, 1}; int hand = 0; };
static std::vector<PartPose> g_part_pose;
static std::mutex g_part_mtx;

static void model_place() {
    char key[300];
    snprintf(key, sizeof(key), "%s|%.3f|%.2f|%.2f|%.2f|%.2f|%.2f|%.2f|%s|%zu", g_cfg.hand.c_str(), g_cfg.gun_scale, g_cfg.gun_offset_x,
             g_cfg.gun_offset_y, g_cfg.gun_offset_z, g_cfg.gun_pitch, g_cfg.gun_yaw, g_cfg.gun_roll, g_cfg.gun_color.c_str(), g_model.comps.size());
    if (g_model.applied_key == key) return;
    const double sc = std::clamp(g_cfg.gun_scale, 0.1, 5.0);
    const double yaw_deg = g_cfg.gun_yaw + g_model.auto_yaw;
    const double roll_deg = g_cfg.gun_roll + g_model.auto_roll;
    Basis tilt = rotator_basis(g_cfg.gun_pitch, yaw_deg, roll_deg);
    const V3 me = g_model.mesh_extent, mo = g_model.mesh_origin;
    const V3 user_off{g_cfg.gun_offset_x, g_cfg.gun_offset_y, g_cfg.gun_offset_z};
    const V3 hold = g_model.mesh_custom ? GAME_GUN_HOLD : V3{0, 0, 0};
    std::vector<PartPose> poses;
    for (size_t i = 0; i < g_model.comps.size(); ++i) {
        int pi = g_model.part_index[i];
        PartPose pp;
        V3 local{0, 0, 0};
        pp.scale = {sc, sc, sc};
        if (pi >= 0) {
            // stretch the mesh's bounding box to the part size, centred on the part
            const GunPart& p = GUN_PARTS[pi];
            pp.scale = {p.sx * sc / (2 * me.x), p.sy * sc / (2 * me.y), p.sz * sc / (2 * me.z)};
            local = V3{p.x * sc, p.y * sc, p.z * sc} - V3{mo.x * pp.scale.x, mo.y * pp.scale.y, mo.z * pp.scale.z};
        } else {
            local = g_model.hand_pt * -sc; // game model: the point where it is held goes on the hand
        }
        pp.rot = tilt;
        pp.off = basis_apply(tilt, local) + hold + user_off;
        pp.hand = (i < g_model.part_hand.size()) ? g_model.part_hand[i] : 0;
        poses.push_back(pp);
    }
    { std::lock_guard<std::mutex> lk(g_part_mtx); g_part_pose = poses; }
    // the aim ray and the laser start at the muzzle
    if (g_model.mesh_custom) g_muzzle_ctl = basis_apply(tilt, (g_model.muzzle_pt - g_model.hand_pt) * sc) + hold + user_off;
    else g_muzzle_ctl = basis_apply(tilt, V3{15.3 * sc, 0, 0.6 * sc}) + user_off;
    model_apply_color();
    g_model.applied_key = key;
}

// Every frame, right after UEVR has worked out the eye views: put each gun part at its
// controller, with the same controller pose the aim and the laser use. (No UEVR attachment:
// its offset conventions are undocumented and turned the gun the wrong way.)
static UEVR_UFunctionHandle g_fn_set_world = nullptr;
static int g_off_set_world_tf = -1, g_off_set_world_tp = -1;
static void gun_follow() {
    if (!g_cfg.gun_model) return;
    std::vector<UEVR_UObjectHandle> comps;
    std::vector<PartPose> poses;
    {
        std::lock_guard<std::mutex> lk(g_part_mtx);
        poses = g_part_pose;
    }
    comps = g_model.comps; // written on this same (game) thread
    if (comps.empty() || poses.size() != comps.size()) return;
    ViewData v;
    { std::lock_guard<std::mutex> lk(g_view_mtx); v = g_view; }
    if (!v.have_eye[0] && !v.have_eye[1]) return;
    if (!g_fn_set_world) {
        auto s = (UEVR_UStructHandle)g_param->sdk->uobject->get_class(comps[0]);
        for (; s && !g_fn_set_world; s = g_param->sdk->ustruct->get_super_struct(s))
            g_fn_set_world = g_param->sdk->ustruct->find_function(s, L"K2_SetWorldTransform");
        if (!g_fn_set_world) return;
        UCall probe(comps[0], L"K2_SetWorldTransform");
        g_off_set_world_tf = probe.off(L"NewTransform");
        g_off_set_world_tp = probe.off(L"bTeleport");
        if (g_off_set_world_tf < 0) { g_fn_set_world = nullptr; return; }
    }
    const int psize = std::max(g_param->sdk->ustruct->get_properties_size((UEVR_UStructHandle)g_fn_set_world), 0) + 64;
    UEVR_TrackedDeviceIndex hmd_i = g_vr->get_hmd_index();
    if (hmd_i < 0) return;
    UEVR_Vector3f hp{};
    UEVR_Quaternionf hq{};
    g_vr->get_pose(hmd_i, &hp, &hq);
    const Q Hi = qconj(qnorm({hq.w, hq.x, hq.y, hq.z}));
    const V3 eye = (v.have_eye[0] && v.have_eye[1]) ? (v.eye_pos[0] + v.eye_pos[1]) * 0.5 : (v.have_eye[0] ? v.eye_pos[0] : v.eye_pos[1]);
    const Basis eb = rotator_basis(v.e_pitch, v.e_yaw, v.e_roll);
    const double wtm = v.world_to_meters;
    // controller world pose per hand: [0] gun hand, [1] off hand
    Basis cb[2];
    V3 cpw[2];
    bool ok[2] = {false, false};
    const bool gun_left = g_cfg.hand == "left";
    for (int h = 0; h < 2; ++h) {
        const bool left = (h == 0) ? gun_left : !gun_left;
        UEVR_TrackedDeviceIndex ci = left ? g_vr->get_left_controller_index() : g_vr->get_right_controller_index();
        if (ci < 0) continue;
        UEVR_Vector3f cp{};
        UEVR_Quaternionf cq{};
        g_vr->get_aim_pose(ci, &cp, &cq);
        Q C = qnorm({cq.w, cq.x, cq.y, cq.z});
        if (C.w == 1 && C.x == 0 && C.y == 0 && C.z == 0 && cp.x == 0 && cp.y == 0 && cp.z == 0) continue;
        auto to_w = [&](V3 a) { return basis_apply(eb, ovr_to_ue(qrot(Hi, qrot(C, a)))); };
        cb[h] = {to_w({0, 0, -1}), to_w({1, 0, 0}), to_w({0, 1, 0})};
        cpw[h] = eye + basis_apply(eb, ovr_to_ue(qrot(Hi, V3{cp.x, cp.y, cp.z} - V3{hp.x, hp.y, hp.z})) * wtm);
        ok[h] = true;
    }
    std::vector<uint8_t> buf((size_t)psize);
    for (size_t i = 0; i < comps.size(); ++i) {
        const PartPose& pp = poses[i];
        const int h = pp.hand ? 1 : 0;
        if (!ok[h]) continue;
        const Basis wr = basis_mul(cb[h], pp.rot);
        const Q q = quat_from_basis(wr);
        const V3 wp = cpw[h] + basis_apply(cb[h], pp.off * (wtm / 100.0));
        FTransform_ t{{(float)q.x, (float)q.y, (float)q.z, (float)q.w}, {(float)wp.x, (float)wp.y, (float)wp.z, 0},
                      {(float)pp.scale.x, (float)pp.scale.y, (float)pp.scale.z, 0}};
        std::fill(buf.begin(), buf.end(), 0);
        memcpy(buf.data() + g_off_set_world_tf, &t, sizeof(t));
        if (g_off_set_world_tp >= 0) buf[(size_t)g_off_set_world_tp] = 1;
        g_param->sdk->uobject->process_event(comps[i], g_fn_set_world, buf.data());
    }
}
static void gun_follow_safe() {
    __try { gun_follow(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
static void gun_follow_hook() { gun_follow_safe(); }

static void model_tick() {
    double t = now_s();
    if (t < g_model.next_check) return;
    g_model.next_check = t + 1.0;

    if (!g_cfg.gun_model || g_model.failures >= 3) {
        g_diag.gun_state = g_cfg.gun_model ? "gave up after 3 failures" : "turned off (gun_model=0)";
        if (!g_model.actors.empty()) model_destroy();
        return;
    }
    // level change / actors destroyed by the game -> forget and respawn
    bool alive = !g_model.actors.empty();
    for (size_t i = 0; i < g_model.comps.size() && alive; ++i)
        if (!obj_alive(g_model.actors[i]) || !obj_alive(g_model.comps[i])) alive = false;
    for (size_t i = 0; i < g_model.holders.size() && alive; ++i)
        if (!obj_alive(g_model.holder_actors[i]) || !obj_alive(g_model.holders[i])) alive = false;
    if (!alive && !g_model.actors.empty()) model_forget();
    // dual wield switched on/off: respawn with one gun per hand
    const int hands = dual_active() ? 2 : 1;
    if (!g_model.actors.empty() && (g_model.part_hand.empty() ? 1 : g_model.part_hand.back() + 1) != hands) model_destroy();

    if (g_model.actors.empty()) {
        auto pc = get_pc();
        if (!pc) { g_diag.gun_state = "waiting: no player controller"; return; }
        // search at most once per level (a new level brings a new player controller)
        if (!obj_alive(g_model.mesh)) {
            if (g_model.searched_for_pc == pc) return;
            find_gun_mesh(pc);
            if (!g_model.mesh) {
                LOGI("3D gun: nothing box-shaped loaded in this level, no gun model here");
                g_diag.gun_state = "no usable mesh in this level";
                return;
            }
        }
        ViewData v;
        { std::lock_guard<std::mutex> lk(g_view_mtx); v = g_view; }
        g_param->sdk->uobject_hook->activate();
        const int per_hand = g_model.mesh_custom ? 1 : NUM_GUN_PARTS;
        const int count = per_hand * hands;
        for (int i = 0; i < count; ++i) {
            auto a = spawn_mesh_actor(pc, g_model.mesh, v.game_pos, g_model.mesh_skeletal);
            if (!a) break;
            auto pcomp = (UEVR_UObjectHandle*)g_param->sdk->uobject->get_property_data(a, mesh_comp_prop(g_model.mesh_skeletal));
            if (!pcomp || !*pcomp) { UCall d(a, L"K2_DestroyActor"); d.call(); break; }
            g_model.actors.push_back(a);
            g_model.comps.push_back(*pcomp);
            g_model.part_index.push_back(g_model.mesh_custom ? -1 : i % per_hand);
            g_model.part_hand.push_back(i / per_hand);
        }
        for (size_t i = 0; i < g_model.comps.size(); ++i) {
            auto c = g_model.comps[i];
            if (g_model.mesh_skeletal) { UCall s(c, L"SetComponentTickEnabled"); s.set(L"bEnabled", false); s.call(); } // ref pose only, no animation work
        }
        if ((int)g_model.actors.size() != count) {
            model_destroy();
            ++g_model.failures;
            LOGI("3D gun: spawning failed (%d)", g_model.failures);
            return;
        }
        LOGI("3D gun: %d parts spawned", count);
        g_diag.gun_state = "spawned";
    }
    if (g_model.mesh_custom && !g_model.comps.empty() && !model_analyze_safe(g_model.comps[0])) LOGW("3D gun model: could not read its bones");
    model_place();
}

// ----------------------------------------------------------------------------
// flat 2D screens vs. 3D play: on menu maps, or while one of the game's menu
// screens (gun select, player entry, mode select, name entry, continue) is up,
// the aim goes to the floating flat screen instead of into the 3D world.
// ----------------------------------------------------------------------------
static struct {
    UEVR_UObjectHandle pc = nullptr;
    bool stage_map = true;
    std::wstring level;
    UEVR_UObjectHandle cls[6] = {};
    std::vector<UEVR_UObjectHandle> inst[6];
    int next_scan = 0;
    double next_tick = 0;
} g_screen;

static void screen_tick() {
    double t = now_s();
    if (t < g_screen.next_tick) return;
    g_screen.next_tick = t + 0.4;
    auto pc = get_pc();
    if (!pc) return;
    static const wchar_t* classes[6] = {
        L"WidgetBlueprintGeneratedClass /Game/HodZero_v1/UI/Equip/WBP_Equip_Stage.WBP_Equip_Stage_C",
        L"WidgetBlueprintGeneratedClass /Game/HodZero_v1/UI/PlayerEntry/WBP_PlayerEntry_Stage.WBP_PlayerEntry_Stage_C",
        L"WidgetBlueprintGeneratedClass /Game/HodZero_v1/UI/ModeSelect/Blueprints/WBP_ModeSelect_Stage_EXP.WBP_ModeSelect_Stage_EXP_C",
        L"WidgetBlueprintGeneratedClass /Game/HodZero_v1/UI/NameEntry/Blueprints/WBP_NameEntry_Stage.WBP_NameEntry_Stage_C",
        L"WidgetBlueprintGeneratedClass /Game/HodZero_v1/UI/Continue/WBP_Continue_01.WBP_Continue_01_C",
        L"WidgetBlueprintGeneratedClass /Game/HodZero_v1/UI/Aime/Blueprints/WBP_Aime_Stage.WBP_Aime_Stage_C"};
    if (pc != g_screen.pc) {
        g_screen.pc = pc;
        // which map: the stages are PL_Stage*, everything else is menus / attract / results
        auto gs = cached_obj(L"GameplayStatics /Script/Engine.Default__GameplayStatics");
        UCall ln(gs, L"GetCurrentLevelName");
        g_screen.level.clear();
        if (ln) {
            ln.set(L"WorldContextObject", pc);
            ln.set(L"bRemovePrefixString", true);
            ln.call();
            FString_ s = ln.get<FString_>(L"ReturnValue");
            if (s.data && s.num > 1 && s.num < 256) g_screen.level.assign(s.data, (size_t)s.num - 1);
        }
        g_screen.stage_map = g_screen.level.empty() || g_screen.level.find(L"Stage") != std::wstring::npos;
        if (g_screen.level.find(L"StageSelect") != std::wstring::npos) g_screen.stage_map = false;
        g_screen.next_scan = 0;
        char b[300];
        snprintf(b, sizeof(b), "[HOTDGun] level: %ls (%s)", g_screen.level.c_str(), g_screen.stage_map ? "3D stage" : "menu screens");
        g_param->functions->log_info("%s", b);
    }
    // (no widget scanning here: walking every object in the game a few times a second made it stutter)
    bool flat = !g_screen.stage_map;
    if (flat != g_screen_2d) {
        LOGI("aim mode: %s", flat ? "flat 2D screen (menus)" : "3D world");
        g_screen_2d = flat;
        ++g_level_seq;
    }
}

static bool screen_tick_safe() {
    __try { screen_tick(); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// ----------------------------------------------------------------------------
// play area: a faint thin frame around the game screen (where shots count),
// drawn with SteamVR overlays in the same place as UEVR's floating game screen
// ----------------------------------------------------------------------------
static struct {
    vr::VROverlayHandle_t h[4] = {vr::k_ulOverlayHandleInvalid, vr::k_ulOverlayHandleInvalid, vr::k_ulOverlayHandleInvalid, vr::k_ulOverlayHandleInvalid};
    bool shown = false, failed = false;
    std::string key;
} g_box;

static void box_hide() {
    if (!g_laser.ov || !g_box.shown) return;
    for (auto h : g_box.h) if (h != vr::k_ulOverlayHandleInvalid) g_laser.ov->HideOverlay(h);
    g_box.shown = false;
}

static void box_update() {
    if (!g_cfg.play_box || g_box.failed || g_screen_2d || g_param->functions->is_drawing_ui()) { box_hide(); return; }
    auto ov = get_overlay();
    if (!ov) return;
    double fov = g_cfg.fov_override > 1 ? g_cfg.fov_override : g_game_fov;
    if (fov < 1) { box_hide(); return; }
    const double d = g_ui_distance_m;
    const double hw = d * std::tan(fov * 3.14159265358979323846 / 360.0), hh = hw / g_cfg.aspect;
    const double thick = std::clamp(g_cfg.play_box_width_mm, 1.0, 50.0) / 1000.0 * (d / 6.0);

    // textures: a horizontal and a vertical bar, sized so one pixel row = the line thickness
    char key[160];
    snprintf(key, sizeof(key), "%.3f|%.3f|%.4f|%s|%.2f", hw, hh, thick, g_cfg.play_box_color.c_str(), g_cfg.play_box_alpha);
    if (g_box.key != key) {
        unsigned col = (unsigned)strtoul(g_cfg.play_box_color.c_str(), nullptr, 16);
        for (int i = 0; i < 4; ++i) {
            if (g_box.h[i] == vr::k_ulOverlayHandleInvalid) {
                char k[64], n[64];
                snprintf(k, sizeof(k), "hotdgun.box.%d.%lu", i, GetCurrentProcessId());
                snprintf(n, sizeof(n), "HOTD Gun play area %d", i);
                if (ov->CreateOverlay(k, n, &g_box.h[i]) != vr::VROverlayError_None) { g_box.failed = true; LOGW("could not create play-area overlay"); return; }
            }
            double len = (i < 2 ? 2 * hw : 2 * hh) + thick;
            int W = (int)std::clamp(std::lround(len / thick), 2L, 4096L);
            std::vector<uint8_t> px((size_t)W * 4);
            for (int x = 0; x < W; ++x) {
                // a little brighter toward the corners, so the edges read as a frame
                double u = std::fabs((x + 0.5) / W * 2.0 - 1.0);
                double a = std::clamp(g_cfg.play_box_alpha, 0.0, 1.0) * (0.55 + 0.45 * std::pow(u, 6.0));
                px[x * 4 + 0] = (uint8_t)((col >> 16) & 255);
                px[x * 4 + 1] = (uint8_t)((col >> 8) & 255);
                px[x * 4 + 2] = (uint8_t)(col & 255);
                px[x * 4 + 3] = (uint8_t)std::lround(a * 255.0);
            }
            ov->SetOverlayRaw(g_box.h[i], px.data(), W, 1, 4);
            ov->SetOverlayWidthInMeters(g_box.h[i], (float)len);
        }
        g_box.key = key;
    }

    // place the four bars relative to the headset (same space math as the flat-screen aim)
    UEVR_TrackedDeviceIndex hmd_i = g_vr->get_hmd_index();
    if (hmd_i < 0) return;
    UEVR_Vector3f hp{}, so{};
    UEVR_Quaternionf hq{}, ro{1, 0, 0, 0};
    g_vr->get_pose(hmd_i, &hp, &hq);
    if (g_vr->get_standing_origin) g_vr->get_standing_origin(&so);
    if (g_vr->get_rotation_offset) g_vr->get_rotation_offset(&ro);
    Q R = qnorm({ro.w, ro.x, ro.y, ro.z});
    if (R.w == 0 && R.x == 0 && R.y == 0 && R.z == 0) R = {1, 0, 0, 0};
    Q Ri = qconj(R), Hi = qconj(qnorm({hq.w, hq.x, hq.y, hq.z}));
    auto pt = [&](V3 rec) { return qrot(Hi, (V3{so.x, so.y, so.z} + qrot(Ri, rec)) - V3{hp.x, hp.y, hp.z}); };
    auto dirv = [&](V3 rec) { return qrot(Hi, qrot(Ri, rec)); };
    // recentered space, OpenVR axes: x right, y up, -z forward
    V3 right = dirv({1, 0, 0}), up = dirv({0, 1, 0}), back = dirv({0, 0, 1});
    struct Bar { V3 c, X, Y; } bars[4] = {
        {pt({0, hh, -d}), right, up}, {pt({0, -hh, -d}), right, up},
        {pt({-hw, 0, -d}), up, right * -1.0}, {pt({hw, 0, -d}), up, right * -1.0}};
    for (int i = 0; i < 4; ++i) {
        const Bar& b = bars[i];
        vr::HmdMatrix34_t m{};
        double cols[4][3] = {{b.X.x, b.X.y, b.X.z}, {b.Y.x, b.Y.y, b.Y.z}, {back.x, back.y, back.z}, {b.c.x, b.c.y, b.c.z}};
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 4; ++c) m.m[r][c] = (float)cols[c][r];
        ov->SetOverlayTransformTrackedDeviceRelative(g_box.h[i], (vr::TrackedDeviceIndex_t)hmd_i, &m);
    }
    if (!g_box.shown) {
        for (auto h : g_box.h) ov->ShowOverlay(h);
        g_box.shown = true;
    }
}

// ----------------------------------------------------------------------------
// world line trace along the gun ray (KismetSystemLibrary::LineTraceSingle)
// ----------------------------------------------------------------------------
static int struct_field_off(const wchar_t* struct_name, const wchar_t* field) {
    auto s = (UEVR_UStructHandle)cached_obj(struct_name);
    if (!s) return -1;
    for (auto f = g_param->sdk->ustruct->get_child_properties(s); f; f = g_param->sdk->ffield->get_next(f))
        if (fname_str(g_param->sdk->ffield->get_fname(f)) == field)
            return g_param->sdk->fproperty->get_offset((UEVR_FPropertyHandle)f);
    return -1;
}

static bool trace_aim_inner(V3 from, V3 to, double& hit_dist) {
    static bool init = false, usable = false;
    static UCall* proto = nullptr;
    static int o_wco, o_start, o_end, o_chan, o_complex, o_ignore, o_debug, o_hit, o_self, o_ret, o_dist;
    if (!init) {
        init = true;
        auto ksl = cached_obj(L"KismetSystemLibrary /Script/Engine.Default__KismetSystemLibrary");
        proto = new UCall(ksl, L"LineTraceSingle");
        if (!*proto) { LOGI("aim trace: LineTraceSingle not found, using fixed distance"); return false; }
        o_wco = proto->off(L"WorldContextObject"); o_start = proto->off(L"Start"); o_end = proto->off(L"End");
        o_chan = proto->off(L"TraceChannel"); o_complex = proto->off(L"bTraceComplex"); o_ignore = proto->off(L"ActorsToIgnore");
        o_debug = proto->off(L"DrawDebugType"); o_hit = proto->off(L"OutHit"); o_self = proto->off(L"bIgnoreSelf");
        o_ret = proto->off(L"ReturnValue");
        o_dist = struct_field_off(L"ScriptStruct /Script/Engine.HitResult", L"Distance");
        usable = o_wco >= 0 && o_start >= 0 && o_end >= 0 && o_chan >= 0 && o_hit >= 0 && o_ret >= 0 && o_dist >= 0;
        LOGI("aim trace: %s", usable ? "ready" : "unavailable in this game, using fixed distance");
    }
    if (!usable) return false;
    auto pc = get_pc();
    if (!pc) return false;
    std::vector<uint8_t>& buf = proto->buf;
    std::fill(buf.begin(), buf.end(), 0);
    auto put = [&](int o, const void* p, size_t n) { if (o >= 0 && (size_t)o + n <= buf.size()) memcpy(buf.data() + o, p, n); };
    float s[3] = {(float)from.x, (float)from.y, (float)from.z}, e[3] = {(float)to.x, (float)to.y, (float)to.z};
    put(o_wco, &pc, sizeof(pc));
    put(o_start, s, sizeof(s));
    put(o_end, e, sizeof(e));
    uint8_t ch = (uint8_t)std::clamp(g_cfg.aim_trace_channel, 0, 31), yes = 1, no = 0;
    put(o_chan, &ch, 1);
    put(o_complex, &no, 1);
    put(o_debug, &no, 1);
    put(o_self, &yes, 1);
    // ignore the player's own pawn (the trace starts inside its body)
    static UEVR_UObjectHandle ignore_list[1];
    ignore_list[0] = g_param->sdk->functions->get_local_pawn(0);
    struct { void* data; int32_t num, max; } arr{ignore_list, ignore_list[0] ? 1 : 0, 1};
    put(o_ignore, &arr, sizeof(arr));
    proto->call();
    if (!buf[o_ret]) return false;
    float d = 0;
    memcpy(&d, buf.data() + o_hit + o_dist, sizeof(d));
    if (!(d > 30.0f)) return false; // ignore hits right at the gun (< 30 cm)
    hit_dist = d;
    return true;
}

static bool trace_aim(V3 from, V3 to, double& hit_dist) {
    __try {
        return trace_aim_inner(from, to, hit_dist);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_cfg.aim_trace = false; // never crash the game over it: fall back to the fixed distance
        return false;
    }
}

// ----------------------------------------------------------------------------
// frame rate: the arcade build smooths/caps frames at 60, which a 72/90 Hz
// headset turns into a half-rate 36/45. Report the engine's settings and lift
// the smoothing cap (not a fixed-step cap, which would speed the game up).
// ----------------------------------------------------------------------------
static void fps_setup() {
    static int done = 0;
    if (done >= 2) return;
    auto eng = (UEVR_UObjectHandle)g_param->sdk->functions->get_uengine();
    if (!eng) return;
    bool smooth = g_param->sdk->uobject->get_bool_property(eng, L"bSmoothFrameRate");
    bool fixed = g_param->sdk->uobject->get_bool_property(eng, L"bUseFixedFrameRate");
    auto pfixed = (float*)g_param->sdk->uobject->get_property_data(eng, L"FixedFrameRate");
    auto prange = (float*)g_param->sdk->uobject->get_property_data(eng, L"SmoothedFrameRateRange");
    if (done == 0) {
        // FFloatRange: {LowerBound{type,value}, UpperBound{type,value}}
        LOGI("frame rate: smoothing=%d (range %.0f-%.0f) fixed=%d (%.0f fps)", smooth ? 1 : 0,
             prange ? prange[1] : -1.0f, prange ? prange[3] : -1.0f, fixed ? 1 : 0, pfixed ? *pfixed : -1.0f);
        done = 1;
    }
    if (g_cfg.unlock_fps && smooth) {
        g_param->sdk->uobject->set_bool_property(eng, L"bSmoothFrameRate", false);
        LOGI("frame rate: game's frame smoothing cap switched off");
    }
    if (g_cfg.unlock_fps && !fixed) g_param->sdk->functions->execute_command(L"t.MaxFPS 0");
    if (fixed) LOGI("frame rate: the game uses a fixed frame rate; left alone (changing it would change the game speed)");
    done = 2;
}

static bool fps_setup_safe() {
    __try { fps_setup(); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// ----------------------------------------------------------------------------
// graphics presets (console variables; re-applied on every level, since the
// game may reset its scalability settings when a stage loads)
// ----------------------------------------------------------------------------
static const char* QUALITY_NAMES[] = {"low", "medium", "high"};
static std::string g_quality_applied;
static UEVR_UObjectHandle g_quality_pc = nullptr;

// ----------------------------------------------------------------------------
// short text message floating in front of you (SteamVR overlay), e.g. "Graphics: LOW"
// ----------------------------------------------------------------------------
static struct { vr::VROverlayHandle_t h = vr::k_ulOverlayHandleInvalid; double until = 0; bool shown = false; } g_toast;

static void toast(const std::string& text, double seconds = 2.5) {
    auto ov = get_overlay();
    if (!ov) return;
    if (g_toast.h == vr::k_ulOverlayHandleInvalid) {
        if (ov->CreateOverlay("hotd_gun.toast", "HOTD message", &g_toast.h) != vr::VROverlayError_None) { g_toast.h = vr::k_ulOverlayHandleInvalid; return; }
        ov->SetOverlayWidthInMeters(g_toast.h, 0.55f);
        ov->SetOverlaySortOrder(g_toast.h, 10);
    }
    const int W = 640, H = 120;
    HDC dc = CreateCompatibleDC(nullptr);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp || !bits) { if (bmp) DeleteObject(bmp); DeleteDC(dc); return; }
    HGDIOBJ old_bmp = SelectObject(dc, bmp);
    memset(bits, 0, (size_t)W * H * 4);
    HFONT font = CreateFontA(64, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, "Segoe UI");
    HGDIOBJ old_font = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    RECT rc{0, 0, W, H};
    DrawTextA(dc, text.c_str(), -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    GdiFlush();
    // white text on a dark rounded-looking panel: text brightness becomes the text, the rest a translucent backdrop
    std::vector<uint8_t> px((size_t)W * H * 4);
    const uint8_t* src = (const uint8_t*)bits;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            size_t i = ((size_t)y * W + x) * 4;
            int lum = std::max({src[i], src[i + 1], src[i + 2]});
            int edge = std::min({x, y, W - 1 - x, H - 1 - y});
            int bg = edge < 6 ? edge * 30 : 170;          // soft edge
            px[i] = px[i + 1] = px[i + 2] = (uint8_t)lum;
            px[i + 3] = (uint8_t)std::max(lum, bg);
            if (lum < 40) { px[i] = 18; px[i + 1] = 18; px[i + 2] = 24; }
        }
    SelectObject(dc, old_font); DeleteObject(font);
    SelectObject(dc, old_bmp); DeleteObject(bmp); DeleteDC(dc);
    ov->SetOverlayRaw(g_toast.h, px.data(), W, H, 4);
    // 1.2 m in front of the headset, a little below eye level
    vr::HmdMatrix34_t m{};
    m.m[0][0] = m.m[1][1] = m.m[2][2] = 1.0f;
    m.m[1][3] = -0.18f; m.m[2][3] = -1.2f;
    ov->SetOverlayTransformTrackedDeviceRelative(g_toast.h, vr::k_unTrackedDeviceIndex_Hmd, &m);
    ov->ShowOverlay(g_toast.h);
    g_toast.shown = true;
    g_toast.until = now_s() + seconds;
}
static void toast_tick() {
    if (g_toast.shown && now_s() > g_toast.until && g_laser.ov) { g_laser.ov->HideOverlay(g_toast.h); g_toast.shown = false; }
}

static void quality_apply(const std::string& q) {
    // always: things that look wrong or cost a lot in VR
    static const wchar_t* common[] = {
        L"r.MotionBlurQuality 0", L"r.DepthOfFieldQuality 0", L"r.SceneColorFringeQuality 0",
        L"r.LensFlareQuality 0", L"r.Tonemapper.GrainQuantization 0", L"r.BloomQuality 5"};
    // one row per setting: low, medium, high (the sg.* groups first, then the fine settings over them)
    struct Row { const wchar_t* cvar; const wchar_t* v[3]; };
    static const Row rows[] = {
        {L"sg.ShadowQuality",                 {L"1", L"2", L"3"}},
        {L"sg.PostProcessQuality",            {L"0", L"2", L"3"}},
        {L"sg.EffectsQuality",                {L"0", L"2", L"3"}},
        {L"sg.TextureQuality",                {L"2", L"3", L"3"}},
        {L"sg.ViewDistanceQuality",           {L"2", L"3", L"3"}},
        {L"sg.FoliageQuality",                {L"1", L"2", L"3"}},
        {L"r.ScreenPercentage",               {L"70", L"85", L"100"}},
        // shadows
        {L"r.AllowPointLightCubemapShadows",  {L"0", L"1", L"1"}},   // low: lamps and flashes cast no shadows
        {L"r.Shadow.MaxResolution",           {L"512", L"1536", L"2048"}},
        {L"r.Shadow.MaxCSMResolution",        {L"512", L"2048", L"2048"}},
        {L"r.Shadow.CSM.MaxCascades",         {L"1", L"2", L"3"}},
        {L"r.Shadow.DistanceScale",           {L"0.5", L"0.85", L"1"}},
        {L"r.Shadow.RadiusThreshold",         {L"0.08", L"0.04", L"0.03"}}, // skip shadows of small things
        // detail / LOD: normal on low and medium, high keeps the most detailed models longest
        {L"r.ViewDistanceScale",              {L"0.8", L"1.0", L"1.25"}},
        {L"r.StaticMeshLODDistanceScale",     {L"1.0", L"0.85", L"0.6"}},
        {L"r.SkeletalMeshLODBias",            {L"0", L"0", L"0"}},
        // post effects (bloom is always on, best quality: its extra pass is tiny)
        {L"r.SSR.Quality",                    {L"0", L"1", L"2"}},
        {L"r.AmbientOcclusionLevels",         {L"0", L"1", L"2"}},
        {L"r.VolumetricFog",                  {L"0", L"0", L"1"}},
        {L"r.LightShaftQuality",              {L"0", L"1", L"1"}},
        {L"r.RefractionQuality",              {L"0", L"2", L"2"}},
        {L"r.SeparateTranslucency",           {L"0", L"1", L"1"}},
        // FXAA on low: sharper in VR than temporal AA and cheaper
        {L"r.PostProcessAAQuality",           {L"2", L"4", L"4"}},
    };
    if (q == "off") return;
    int i = 1;
    if (q == "low" || q == "lowest") i = 0; else if (q == "high") i = 2;
    for (auto c : common) g_param->sdk->functions->execute_command(c);
    for (auto& r : rows) {
        std::wstring cmd = std::wstring(r.cvar) + L" " + r.v[i];
        g_param->sdk->functions->execute_command(cmd.c_str());
    }
    LOGI("graphics preset: %s", q.c_str());
}

static void quality_tick() {
    auto pc = get_pc();
    if (!pc) return;
    if (g_quality_applied == g_cfg.quality && g_quality_pc == pc) return;
    // wait a moment after a level change so the game's own settings are in first
    static double pc_seen = 0;
    if (g_quality_pc != pc) {
        if (pc_seen == 0) { pc_seen = now_s(); return; }
        if (now_s() - pc_seen < 2.0) return;
    }
    pc_seen = 0;
    g_quality_pc = pc;
    g_quality_applied = g_cfg.quality;
    quality_apply(g_cfg.quality);
}

// write quality=... into the settings file (so the choice is kept)
static void quality_save(const std::string& q) {
    FILE* f = _wfopen(g_ini_path.c_str(), L"rb");
    if (!f) return;
    std::string all;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) all.append(buf, n);
    fclose(f);
    size_t p = all.find("\nquality=");
    if (p == std::string::npos) all += "\r\nquality=" + q + "\r\n";
    else {
        size_t e = all.find_first_of("\r\n", p + 1);
        all.replace(p + 1, (e == std::string::npos ? all.size() : e) - (p + 1), "quality=" + q);
    }
    f = _wfopen(g_ini_path.c_str(), L"wb");
    if (!f) return;
    fwrite(all.data(), 1, all.size(), f);
    fclose(f);
}

// ----------------------------------------------------------------------------
// muzzle flash: hide the game's flat 2D flash sprites and flash in the 3D world
// at the gun instead (the game's own muzzle-flash particle + a short light)
// ----------------------------------------------------------------------------
static struct {
    UEVR_UObjectHandle pc = nullptr;
    UEVR_UObjectHandle particle = nullptr;
    UEVR_UObjectHandle light_actor[2] = {}, light_comp[2] = {};
    double fire_t[2] = {-1, -1};
    bool lit[2] = {};
    double next_widget_scan = 0, level_start = 0;
    int hidden_count = -1;
} g_flash;

static void flash_level_setup(UEVR_UObjectHandle pc) {
    g_flash.pc = pc;
    g_flash.level_start = now_s();
    g_flash.next_widget_scan = now_s() + 1.0;
    g_flash.particle = find_obj(L"ParticleSystem /Game/HodZero_v1/Effects/Particles/BattleEffects/P_MuzzleFlash_01.P_MuzzleFlash_01");
    if (!g_flash.particle)
        g_flash.particle = find_obj(L"ParticleSystem /Game/HodZero_v1/Effects/Particles/BattleEffects/P_MuzzleFlash_02.P_MuzzleFlash_02");
    for (int i = 0; i < 2; ++i) { g_flash.light_actor[i] = g_flash.light_comp[i] = nullptr; g_flash.lit[i] = false; g_flash.fire_t[i] = -1; }
    if (!g_cfg.flash_3d) return;
    // one movable, shadowless point light per gun (dark until a shot)
    auto gs = cached_obj(L"GameplayStatics /Script/Engine.Default__GameplayStatics");
    auto cls = cached_obj(L"Class /Script/Engine.PointLight");
    for (int i = 0; i < 2 && gs && cls; ++i) {
        FTransform_ t{{0, 0, 0, 1}, {0, 0, -100000, 0}, {1, 1, 1, 0}};
        UCall b(gs, L"BeginDeferredActorSpawnFromClass");
        b.set(L"WorldContextObject", pc);
        b.set(L"ActorClass", cls);
        b.set(L"SpawnTransform", t);
        b.set(L"CollisionHandlingOverride", (uint8_t)1);
        b.call();
        auto a = b.get<UEVR_UObjectHandle>(L"ReturnValue");
        if (!a) break;
        UCall f(gs, L"FinishSpawningActor");
        f.set(L"Actor", a);
        f.set(L"SpawnTransform", t);
        f.call();
        auto pcomp = (UEVR_UObjectHandle*)g_param->sdk->uobject->get_property_data(a, L"PointLightComponent");
        if (!pcomp || !*pcomp) pcomp = (UEVR_UObjectHandle*)g_param->sdk->uobject->get_property_data(a, L"LightComponent");
        if (!pcomp || !*pcomp) { UCall d(a, L"K2_DestroyActor"); d.call(); break; }
        auto c = *pcomp;
        { UCall s(c, L"SetMobility"); s.set(L"NewMobility", (uint8_t)2); s.call(); }
        { UCall s(c, L"SetCastShadows"); s.set(L"bNewValue", false); s.call(); }
        { UCall s(c, L"SetAttenuationRadius"); s.set(L"NewRadius", (float)(450.0 * std::clamp(g_cfg.flash_size, 0.2, 10.0))); s.call(); }
        { UCall s(c, L"SetIntensity"); s.set(L"NewIntensity", 0.0f); s.call(); }
        // player colours like the game's flashes: P1 cool white-blue, P2 warm orange
        float col[4] = {i == 0 ? 0.75f : 1.0f, i == 0 ? 0.85f : 0.62f, i == 0 ? 1.0f : 0.3f, 1.0f};
        { UCall s(c, L"SetLightColor"); s.set_raw(L"NewLightColor", col, sizeof(col)); s.set(L"bSRGB", true); s.call(); }
        g_flash.light_actor[i] = a;
        g_flash.light_comp[i] = c;
    }
    LOGI("3D muzzle flash: particle %s, lights %s", g_flash.particle ? "found" : "not in this level (light only)",
         g_flash.light_comp[0] ? "ready" : "unavailable");
}

// hide the game's 2D muzzle-flash widgets. The class defaults get opacity 0 (so new
// ones start invisible); existing instances are hidden once each. The game makes a new
// widget per shot, so only unseen ones are touched, and the (costly) object scan is rare.
static std::set<UEVR_UObjectHandle> g_flash_seen;
static int flash_hide_widgets() {
    static const wchar_t* classes[] = {
        L"WidgetBlueprintGeneratedClass /Game/HodZero_v1/UI/MuzzleFlash/WBP_MuzzleFlash.WBP_MuzzleFlash_C",
        L"WidgetBlueprintGeneratedClass /Game/HodZero_v1/UI/MuzzleFlash/WBP_MuzzleFlashControl.WBP_MuzzleFlashControl_C"};
    int fresh = 0;
    for (auto name : classes) {
        auto cls = (UEVR_UClassHandle)find_obj(name);
        if (!cls) continue;
        if (auto cdo = g_param->sdk->uclass->get_class_default_object(cls)) {
            if (auto op = (float*)g_param->sdk->uobject->get_property_data(cdo, L"RenderOpacity")) *op = 0.0f;
        }
        int n = g_param->sdk->uobject_hook->get_objects_by_class(cls, nullptr, 0, false);
        if (n <= 0) continue;
        std::vector<UEVR_UObjectHandle> v((size_t)n);
        n = g_param->sdk->uobject_hook->get_objects_by_class(cls, v.data(), (unsigned)n, false);
        for (int i = 0; i < n; ++i) {
            if (!g_flash_seen.insert(v[i]).second) continue;
            { UCall s(v[i], L"SetRenderOpacity"); s.set(L"InOpacity", 0.0f); s.call(); }
            { UCall s(v[i], L"SetVisibility"); s.set(L"InVisibility", (uint8_t)2); s.call(); } // Hidden
            ++fresh;
        }
    }
    if (g_flash_seen.size() > 20000) g_flash_seen.clear();
    return fresh;
}

static void flash_tick() {
    auto pc = get_pc();
    if (!pc) return;
    if (pc != g_flash.pc) flash_level_setup(pc);
    double t = now_s();
    if (g_cfg.hide_2d_flash && t >= g_flash.next_widget_scan) {
        // often right after a level loads (widgets get created then), rarely afterwards
        { double since = t - g_flash.level_start; g_flash.next_widget_scan = t + (since < 5.0 ? 4.0 : since < 20.0 ? 12.0 : 90.0); }
        int n = flash_hide_widgets();
        if (n > 0) LOGI("2D muzzle flash: %d new widget(s) hidden", n);
    }
    // fade the flash lights out (about 70 ms)
    for (int i = 0; i < 2; ++i) {
        if (!g_flash.lit[i]) continue;
        double k = 1.0 - (t - g_flash.fire_t[i]) / 0.07;
        if (!obj_alive(g_flash.light_comp[i])) { g_flash.lit[i] = false; continue; }
        UCall s(g_flash.light_comp[i], L"SetIntensity");
        s.set(L"NewIntensity", (float)(k > 0 ? 9000.0 * k : 0.0));
        s.call();
        if (k <= 0) g_flash.lit[i] = false;
    }
}

static void flash_fire(int who) {
    if (!g_cfg.flash_3d || !g_aim_world_valid[who] || !g_flash.pc) return;
    V3 dir = g_aim_dir_w[who];
    // at the spot the shot lands, pulled 25 cm back toward you so it is not buried in the target
    V3 at = g_aim_target_w[who] - dir * (0.25 * g_aim_wtm);
    const double r2d = 180.0 / 3.14159265358979323846;
    float rot[3] = {(float)(std::asin(std::clamp(dir.z, -1.0, 1.0)) * r2d), (float)(std::atan2(dir.y, dir.x) * r2d), 0.0f};
    float loc[3] = {(float)at.x, (float)at.y, (float)at.z};
    if (g_cfg.flash_particle && g_flash.particle && obj_alive(g_flash.particle)) {
        auto gs = cached_obj(L"GameplayStatics /Script/Engine.Default__GameplayStatics");
        UCall s(gs, L"SpawnEmitterAtLocation");
        if (s) {
            float fs = (float)(0.35 * std::clamp(g_cfg.flash_size, 0.2, 10.0)); float one[3] = {fs, fs, fs};
            s.set(L"WorldContextObject", g_flash.pc);
            s.set(L"EmitterTemplate", g_flash.particle);
            s.set_raw(L"Location", loc, sizeof(loc));
            s.set_raw(L"Rotation", rot, sizeof(rot));
            s.set_raw(L"Scale", one, sizeof(one));
            s.set(L"bAutoDestroy", true);
            s.call();
        }
    }
    if (obj_alive(g_flash.light_actor[who]) && obj_alive(g_flash.light_comp[who])) {
        { UCall m(g_flash.light_actor[who], L"K2_SetActorLocation"); m.set_raw(L"NewLocation", loc, sizeof(loc)); m.set(L"bTeleport", true); m.call(); }
        { UCall s(g_flash.light_comp[who], L"SetIntensity"); s.set(L"NewIntensity", (float)(9000.0 * std::sqrt(std::clamp(g_cfg.flash_size, 0.2, 10.0)))); s.call(); }
        g_flash.fire_t[who] = now_s();
        g_flash.lit[who] = true;
    }
}

static bool flash_tick_safe() {
    __try { flash_tick(); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static bool flash_fire_safe(int who) {
    __try { flash_fire(who); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static bool quality_tick_safe() {
    __try { quality_tick(); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// player 2 (off hand while dual wielding)
static struct {
    double nx = 0.5, ny = 0.5;
    bool have_aim = false, offscreen = false;
    bool reloading = false;
    double reload_end = 0;
    std::vector<OutAtom> reload_atoms;
} g_p2;

static void p2_start_reload(UEVR_InputSourceHandle src) {
    if (g_p2.reloading) return;
    g_p2.reload_atoms = parse_atoms(g_cfg.p2_reload_output);
    if (g_p2.reload_atoms.empty()) return;
    atoms_set(g_p2.reload_atoms, true);
    g_p2.reloading = true;
    g_p2.reload_end = now_s() + std::max(30.0, g_cfg.reload_ms) / 1000.0;
    haptic(src, 25, g_cfg.haptic_amp * 0.5);
}
static void p2_update_reload() {
    if (g_p2.reloading && now_s() >= g_p2.reload_end) {
        for (auto it = g_p2.reload_atoms.rbegin(); it != g_p2.reload_atoms.rend(); ++it) atom_set(*it, false);
        g_p2.reloading = false;
    }
}

static bool model_tick_safe() {
    __try {
        model_tick();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ----------------------------------------------------------------------------
// Deep input hook (player 2's own aim, no second mouse).
// The game asks its player controller for each gun's position through native
// functions with an EAppInputAnalog argument (P1GunPosX/Y, P2GunPosX/Y). We hook
// those calls (UEVR UFunction hooks), read which axis each call wants from the
// caller's bytecode, learn how the values map to the screen from player 1 (whose
// gun drives the mouse, so its screen spot is known), and answer player 2's calls
// with player 2's controller aim. Everything is logged ("input hook: ...").
// ----------------------------------------------------------------------------
struct HookFn {
    UEVR_UFunctionHandle fn = nullptr;
    std::wstring owner, name;
    std::vector<int> param_off;     // params in order (no return value)
    std::vector<std::wstring> param_type;
    int enum_param = -1;            // index of the first byte/enum param
    std::wstring ret_type;
    int ret_off = -1;
    long calls = 0, parsed = 0;
    long by_val[16] = {};
    float last[16] = {};
    // fit per screen axis (0 = x, 1 = y): value = a * screen + b, learned from player 1
    struct Fit { double sx = 0, sy = 0, sxx = 0, sxy = 0, syy = 0; int n = 0; double a = 0, b = 0, r2 = 0; bool ok = false; double mn = 1e9, mx = -1e9; } fit[2];
    long overridden = 0;
};
static std::vector<HookFn> g_hooks;
static int g_axis_val[4] = {0, 1, 2, 3}; // EAppInputAnalog values of P1GunPosX, P1GunPosY, P2GunPosX, P2GunPosY
static bool g_hooks_installed = false;
static thread_local int t_hook_idx = -1, t_hook_val = -1;

static int hook_index(UEVR_UFunctionHandle fn) {
    for (size_t i = 0; i < g_hooks.size(); ++i) if (g_hooks[i].fn == fn) return (int)i;
    return -1;
}

// read one bytecode expression; returns its length (0 = can't), value = its byte/int value when known
static int bc_expr(const uint8_t* c, const uint8_t* locals, UEVR_UObjectHandle obj, int& value) {
    value = -1;
    switch (c[0]) {
    case 0x24: case 0x2C: value = c[1]; return 2;                    // EX_ByteConst, EX_IntConstByte
    case 0x1D: value = *(const int32_t*)(c + 1); return 5;            // EX_IntConst
    case 0x1E: return 5;                                             // EX_FloatConst
    case 0x25: value = 0; return 1;                                  // EX_IntZero
    case 0x26: value = 1; return 1;                                  // EX_IntOne
    case 0x27: value = 1; return 1;                                  // EX_True
    case 0x28: value = 0; return 1;                                  // EX_False
    case 0x17: case 0x2A: case 0x2D: return 1;                       // EX_Self, EX_NoObject, EX_NoInterface
    case 0x20: return 9;                                             // EX_ObjectConst
    case 0x00: case 0x01: case 0x48: {                               // EX_LocalVariable, EX_InstanceVariable, EX_LocalOutVariable
        auto prop = *(UEVR_FPropertyHandle const*)(c + 1);
        if (prop) {
            int off = g_param->sdk->fproperty->get_offset(prop);
            const uint8_t* base = c[0] == 0x01 ? (const uint8_t*)obj : locals;
            if (base && off >= 0 && off < 0x10000) value = base[off];
        }
        return 9;
    }
    default: return 0;
    }
}

static bool hook_pre_impl(UEVR_UFunctionHandle fn, UEVR_UObjectHandle obj, void* frame, void*) {
    int idx = hook_index(fn);
    t_hook_idx = idx; t_hook_val = -1;
    if (idx < 0) return true;
    HookFn& h = g_hooks[(size_t)idx];
    ++h.calls;
    if (h.enum_param < 0 || !frame) return true;
    // FFrame (UE4.17): vtable, 2 bools | Node @16 | Object @24 | Code @32 | Locals @40
    auto fr = (uint8_t*)frame;
    auto node = *(UEVR_UFunctionHandle*)(fr + 16);
    auto fobj = *(UEVR_UObjectHandle*)(fr + 24);
    auto code = *(const uint8_t**)(fr + 32);
    auto locals = *(const uint8_t**)(fr + 40);
    int val = -1;
    if (node == fn || !code) {
        // called through ProcessEvent: the params are in Locals
        if (locals) val = locals[h.param_off[(size_t)h.enum_param]];
    } else {
        // called from Blueprint code: the params are the next bytecode expressions
        const uint8_t* c = code;
        for (int j = 0; j <= h.enum_param; ++j) {
            int v = -1;
            int n = bc_expr(c, locals, fobj, v);
            if (n <= 0) { val = -1; break; }
            if (j == h.enum_param) val = v;
            c += n;
        }
    }
    if (val >= 0 && val < 16) { t_hook_val = val; ++h.parsed; ++h.by_val[val]; }
    return true;
}
static void fit_add(HookFn::Fit& f, double x, double y) {
    // keep the last ~400 samples' worth (decay old ones)
    if (f.n >= 400) { double k = 0.5; f.sx *= k; f.sy *= k; f.sxx *= k; f.sxy *= k; f.syy *= k; f.n = 200; }
    f.sx += x; f.sy += y; f.sxx += x * x; f.sxy += x * y; f.syy += y * y; ++f.n;
    f.mn = std::min(f.mn, x); f.mx = std::max(f.mx, x);
    double n = f.n, vx = f.sxx - f.sx * f.sx / n, vy = f.syy - f.sy * f.sy / n, cxy = f.sxy - f.sx * f.sy / n;
    if (f.n < 60 || vx < 1e-9 || vy < 1e-12) return;
    f.a = cxy / vx; f.b = (f.sy - f.a * f.sx) / n; f.r2 = cxy * cxy / (vx * vy);
    bool ok = f.r2 > 0.97 && (f.mx - f.mn) > 0.35 && std::fabs(f.a) > 1e-6;
    if (ok != f.ok) { f.ok = ok; LOGI("input hook: screen mapping %s (value = %.4g * screen + %.4g, r2 %.3f)", ok ? "learned" : "lost", f.a, f.b, f.r2); }
}
static void hook_post_impl(UEVR_UFunctionHandle fn, UEVR_UObjectHandle, void*, void* ret) {
    int idx = t_hook_idx, val = t_hook_val;
    t_hook_idx = t_hook_val = -1;
    if (idx < 0 || idx >= (int)g_hooks.size() || g_hooks[(size_t)idx].fn != fn || !ret) return;
    HookFn& h = g_hooks[(size_t)idx];
    if (h.ret_type != L"FloatProperty" || val < 0 || val >= 16) {
        if (val >= 0 && val < 16 && h.ret_type == L"BoolProperty") h.last[val] = *(uint8_t*)ret ? 1.f : 0.f;
        return;
    }
    float* r = (float*)ret;
    h.last[val] = *r;
    // learn from player 1 (its gun moves the mouse, so its screen spot is known)
    if (g_gun.have_aim && !g_gun.offscreen && !g_screen_2d) {
        if (val == g_axis_val[0]) fit_add(h.fit[0], g_gun.nx, *r);
        else if (val == g_axis_val[1]) fit_add(h.fit[1], g_gun.ny, *r);
    }
    // answer player 2 with player 2's own aim
    if (g_cfg.p2_hook_aim && g_p2.have_aim && dual_active()) {
        if (val == g_axis_val[2] && h.fit[0].ok) { *r = (float)(h.fit[0].a * g_p2.nx + h.fit[0].b); ++h.overridden; }
        else if (val == g_axis_val[3] && h.fit[1].ok) { *r = (float)(h.fit[1].a * g_p2.ny + h.fit[1].b); ++h.overridden; }
    }
}
static bool hook_pre(UEVR_UFunctionHandle fn, UEVR_UObjectHandle obj, void* frame, void* ret) {
    __try { return hook_pre_impl(fn, obj, frame, ret); } __except (EXCEPTION_EXECUTE_HANDLER) { t_hook_idx = -1; return true; }
}
static bool hook_post(UEVR_UFunctionHandle fn, UEVR_UObjectHandle obj, void* frame, void* ret) {
    __try { hook_post_impl(fn, obj, frame, ret); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return true;
}

static void read_axis_enum() {
    auto en = find_obj(L"Enum /Script/Hodzero.EAppInputAnalog");
    if (!en) { LOGI("input hook: EAppInputAnalog enum not found, assuming P1X=0 P1Y=1 P2X=2 P2Y=3"); return; }
    static const wchar_t* want[4] = {L"P1GunPosX", L"P1GunPosY", L"P2GunPosX", L"P2GunPosY"};
    for (int off = 0x30; off <= 0x70; off += 8) {
        struct { uint8_t* data; int32_t num, max; } arr{};
        memcpy(&arr, (uint8_t*)en + off, sizeof(arr));
        if (!arr.data || arr.num < 4 || arr.num > 64 || arr.max < arr.num) continue;
        int found = 0, vals[4] = {-1, -1, -1, -1};
        std::wstring all;
        for (int i = 0; i < arr.num; ++i) {
            std::wstring n = fname_str((UEVR_FNameHandle)(arr.data + (size_t)i * 16));
            long long v = *(long long*)(arr.data + (size_t)i * 16 + 8);
            if (all.size() < 400) { all += L" "; all += n; all += L"=" + std::to_wstring(v); }
            for (int k = 0; k < 4; ++k) if (n.find(want[k]) != std::wstring::npos && vals[k] < 0) { vals[k] = (int)v; ++found; }
        }
        if (found == 4) {
            for (int k = 0; k < 4; ++k) g_axis_val[k] = vals[k];
            LOGI("input hook: EAppInputAnalog =%ls", all.c_str());
            return;
        }
    }
    LOGI("input hook: could not read EAppInputAnalog, assuming P1X=0 P1Y=1 P2X=2 P2Y=3");
}

static void hooks_install() {
    if (g_hooks_installed) return;
    g_hooks_installed = true;
    if (!g_cfg.input_hooks) return;
    auto cls_fn = (UEVR_UClassHandle)find_obj(L"Class /Script/CoreUObject.Function");
    static const wchar_t* classes[] = {L"Class /Script/Hodzero.AppPlayerController", L"Class /Script/Hodzero.AppLibrary",
                                       L"Class /Script/Hodzero.GunSensorComponent"};
    read_axis_enum();
    for (auto cn : classes) {
        auto cls = (UEVR_UStructHandle)find_obj(cn);
        if (!cls) { LOGI("input hook: %ls not found", cn); continue; }
        std::wstring list;
        for (auto f = g_param->sdk->ustruct->get_children(cls); f; f = g_param->sdk->ufield->get_next(f)) {
            auto o = (UEVR_UObjectHandle)f;
            if (cls_fn && !g_param->sdk->uobject->is_a(o, cls_fn)) continue;
            auto fn = (UEVR_UFunctionHandle)f;
            HookFn h;
            h.fn = fn;
            h.owner = cn;
            h.name = fname_str(g_param->sdk->uobject->get_fname(o));
            std::wstring sig = h.name + L"(";
            for (auto p = g_param->sdk->ustruct->get_child_properties((UEVR_UStructHandle)fn); p; p = g_param->sdk->ffield->get_next(p)) {
                auto fp = (UEVR_FPropertyHandle)p;
                std::wstring pn = fname_str(g_param->sdk->ffield->get_fname(p));
                std::wstring pt = fname_str(g_param->sdk->ffield_class->get_fname(g_param->sdk->ffield->get_class(p)));
                int off = g_param->sdk->fproperty->get_offset(fp);
                if (g_param->sdk->fproperty->is_return_param(fp)) { h.ret_type = pt; h.ret_off = off; continue; }
                if (h.enum_param < 0 && (pt == L"ByteProperty" || pt == L"EnumProperty")) h.enum_param = (int)h.param_off.size();
                h.param_off.push_back(off);
                h.param_type.push_back(pt);
                sig += pt + L" " + pn + L"@" + std::to_wstring(off) + L", ";
            }
            sig += L") -> " + (h.ret_type.empty() ? std::wstring(L"void") : h.ret_type);
            const unsigned flags = g_param->sdk->ufunction->get_function_flags(fn);
            const bool native = (flags & 0x400) != 0;
            const std::wstring& n = h.name;
            const bool interesting = n.find(L"Input") != std::wstring::npos || n.find(L"Analog") != std::wstring::npos ||
                                     n.find(L"Gun") != std::wstring::npos || n.find(L"Button") != std::wstring::npos ||
                                     n.find(L"Trigger") != std::wstring::npos || n.find(L"Screen") != std::wstring::npos ||
                                     n.find(L"Pos") != std::wstring::npos || n.find(L"Cursor") != std::wstring::npos;
            if (list.size() < 3000) { list += L"\n    "; list += sig; list += native ? L" [native]" : L""; }
            if (native && interesting && g_hooks.size() < 48) {
                g_hooks.push_back(h);
                if (!g_param->sdk->ufunction->hook_ptr(fn, &hook_pre, &hook_post)) { g_hooks.pop_back(); LOGI("input hook: could not hook %ls", n.c_str()); }
            }
        }
        LOGI("input hook: %ls functions:%ls", cn, list.c_str());
    }
    std::wstring hooked;
    for (auto& h : g_hooks) { hooked += L" "; hooked += h.name; }
    LOGI("input hook: watching%ls", hooked.empty() ? L" nothing" : hooked.c_str());
}

static void hooks_report() {
    static double next = 0;
    double t = now_s();
    if (t < next || g_hooks.empty()) return;
    next = t + 10.0;
    std::string s;
    for (auto& h : g_hooks) {
        if (h.calls == 0) continue;
        char b[400];
        int n = snprintf(b, sizeof(b), " | %ls: %ld calls, %ld read", h.name.c_str(), h.calls, h.parsed);
        for (int v = 0; v < 16 && n < 360; ++v)
            if (h.by_val[v]) n += snprintf(b + n, sizeof(b) - n, " [%d]x%ld=%.3g", v, h.by_val[v], h.last[v]);
        if (h.fit[0].ok || h.fit[1].ok) n += snprintf(b + n, sizeof(b) - n, " fit x:%d y:%d, p2 answered %ld", h.fit[0].ok, h.fit[1].ok, h.overridden);
        s += b;
        if (s.size() > 1500) break;
    }
    LOGI("input hook calls:%s", s.empty() ? " none yet" : s.c_str());
}

// ----------------------------------------------------------------------------
// Arcade input hook: the gun positions (see the notes inside).
// ----------------------------------------------------------------------------
namespace arcade {
// The game's input update (AAppPlayerController) reads the four gun axes through
//   float ReadAnalog(device, uint8 index)      exe+0x1E2C00
// index 0/1 = player 1 X/Y, 2/3 = player 2 X/Y, values 0..1 (then *1024 -> 10-bit,
// then the cabinet's gun calibration). JConfig feeds all of them from the one mouse.
// We hook it: learn from player 1 how the value follows the mouse, then answer
// player 2 with the off-hand aim, and in stages player 1 with the gun-hand aim.
struct LinFit {
    double sx = 0, sy = 0, sxx = 0, sxy = 0, syy = 0, mn = 1e9, mx = -1e9;
    int n = 0;
    double a = 0, b = 0, r2 = 0;
    void add(double x, double y) {
        if (n >= 800) { const double k = 0.5; sx *= k; sy *= k; sxx *= k; sxy *= k; syy *= k; n = 400; }
        sx += x; sy += y; sxx += x * x; sxy += x * y; syy += y * y; ++n;
        mn = std::min(mn, x); mx = std::max(mx, x);
        double N = n, vx = sxx - sx * sx / N, vy = syy - sy * sy / N, c = sxy - sx * sy / N;
        if (n < 40 || vx < 1e-9 || vy < 1e-12) { r2 = 0; return; }
        a = c / vx; b = (sy - a * sx) / N; r2 = c * c / (vx * vy);
    }
    bool good() const { return n >= 80 && r2 > 0.95 && mx - mn > 0.3 && std::fabs(a) > 0.05; }
};
constexpr uintptr_t READ_RVA = 0x1E2C00;
static void* g_orig = nullptr;
static int g_hook_id = -1;
static volatile long g_calls = 0, g_idx_calls[8] = {};
static volatile float g_idx_last[8] = {};
static LinFit g_fx, g_fy;                 // index 0 vs mouse x, index 1 vs mouse y
struct Map { double ax = 1, bx = 0, ay = 1, by = 0; int state = 0; }; // 0 = assumed (value = screen), 1 = last run, 2 = learned
static Map g_map;
static SRWLOCK g_lock = SRWLOCK_INIT;
static volatile long g_answered_p1 = 0, g_answered_p2 = 0;
static bool g_installed = false;

static float to_value(double a, double b, double n) { return (float)std::clamp(a * std::clamp(n, 0.0, 1.0) + b, 0.0, 1.0); }

static float filter(uint8_t idx, float v) {
    InterlockedIncrement(&g_calls);
    if (idx >= 8) return v;
    InterlockedIncrement(&g_idx_calls[idx]);
    g_idx_last[idx] = v;
    if (idx <= 1 && g_mouse_nx >= 0 && now_s() - g_mouse_still_since > 0.08 && TryAcquireSRWLockExclusive(&g_lock)) {
        if (idx == 0) g_fx.add(g_mouse_nx, v); else g_fy.add(g_mouse_ny, v);
        ReleaseSRWLockExclusive(&g_lock);
    }
    const Map m = g_map;
    if (idx >= 2 && idx <= 3 && g_cfg.p2_hook_aim && dual_active() && g_p2.have_aim) {
        if (idx == 2) { InterlockedIncrement(&g_answered_p2); return to_value(m.ax, m.bx, g_p2.nx); }
        return to_value(m.ay, m.by, g_p2.ny);
    }
    if (idx <= 1 && g_cfg.p1_arcade_aim && m.state > 0 && !g_screen_2d && g_gun.have_aim) {
        if (idx == 0) { InterlockedIncrement(&g_answered_p1); return to_value(m.ax, m.bx, g_gun.nx); }
        return to_value(m.ay, m.by, g_gun.ny);
    }
    return v;
}

static float __fastcall hook_read(void* dev, uint8_t idx) {
    float v = ((float(__fastcall*)(void*, uint8_t))g_orig)(dev, idx);
    __try { return filter(idx, v); } __except (EXCEPTION_EXECUTE_HANDLER) { return v; }
}

static std::wstring map_path() { return g_dir + L"\\hotd_gun_arcade.txt"; }
static void load_map() {
    FILE* f = _wfopen(map_path().c_str(), L"r");
    if (!f) return;
    Map m;
    int ver = 0;
    if (fscanf(f, "v%d %lf %lf %lf %lf", &ver, &m.ax, &m.bx, &m.ay, &m.by) == 5 && ver == 2 && std::fabs(m.ax) > 0.05 && std::fabs(m.ay) > 0.05) {
        m.state = 1;
        g_map = m;
        LOGI("arcade input: gun mapping from the last run (x: %.3f*s%+.3f, y: %.3f*s%+.3f)", m.ax, m.bx, m.ay, m.by);
    }
    fclose(f);
}
static void save_map(const Map& m) {
    FILE* f = _wfopen(map_path().c_str(), L"w");
    if (!f) return;
    fprintf(f, "v2 %.6f %.6f %.6f %.6f\n# game gun axis value = a * screen + b (x then y), learned from player 1's mouse\n# by the HOTD gun plugin; delete this file to learn again\n",
            m.ax, m.bx, m.ay, m.by);
    fclose(f);
}

static void install() {
    if (g_installed) return;
    g_installed = true;
    if (!g_cfg.arcade_hook) { LOGI("arcade input hook: off (arcade_hook=0)"); return; }
    load_map();
    auto p = (uint8_t*)GetModuleHandleW(nullptr) + READ_RVA;
    static const uint8_t expect[15] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x50, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF};
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) { LOGW("arcade input hook: gun read function not found"); return; }
    char hex[64] = "";
    for (int i = 0; i < 16; ++i) snprintf(hex + i * 3, 4, "%02X ", p[i]);
    const bool prehooked = p[0] == 0xE9 || (p[0] == 0xFF && p[1] == 0x25);
    if (memcmp(p, expect, sizeof(expect)) != 0 && !prehooked) { LOGW("arcade input hook: gun read function looks different (%s), not hooked", hex); return; }
    g_hook_id = g_param->functions->register_inline_hook(p, (void*)&hook_read, &g_orig);
    if (!g_orig) g_hook_id = -1;
    LOGI("arcade input hook: gun read at exe+%llX %s (%s%s)", (unsigned long long)READ_RVA, g_hook_id >= 0 ? "hooked" : "hook FAILED", hex,
         prehooked ? ", already hooked by another tool" : "");
}

static void tick() {
    if (!g_installed || g_hook_id < 0) return;
    static double next_eval = 0, next_log = 0;
    const double t = now_s();
    if (t >= next_eval) {
        next_eval = t + 1.0;
        AcquireSRWLockExclusive(&g_lock);
        if (g_fx.good() && g_fy.good()) {
            Map m;
            m.ax = g_fx.a; m.bx = g_fx.b; m.ay = g_fy.a; m.by = g_fy.b; m.state = 2;
            const Map old = g_map;
            bool changed = old.state != 2 || std::fabs(old.ax - m.ax) > 0.02 || std::fabs(old.bx - m.bx) > 0.01 ||
                           std::fabs(old.ay - m.ay) > 0.02 || std::fabs(old.by - m.by) > 0.01;
            if (changed) {
                g_map = m;
                LOGI("arcade input: learned the gun mapping from player 1 (x: %.3f*s%+.3f r2 %.3f, y: %.3f*s%+.3f r2 %.3f)", m.ax, m.bx, g_fx.r2, m.ay, m.by, g_fy.r2);
                if (g_fx.r2 > 0.98 && g_fy.r2 > 0.98 && g_fx.n >= 150 && g_fy.n >= 150) save_map(m);
            }
        }
        ReleaseSRWLockExclusive(&g_lock);
    }
    if (t >= next_log) {
        next_log = t + (t < 180 ? 10.0 : 60.0);
        LOGI("arcade input: %ld reads (P1 %.3f,%.3f  P2 %.3f,%.3f), mapping %s, fit x %.2f/%d y %.2f/%d, answered P1 %ld P2 %ld", g_calls,
             g_idx_last[0], g_idx_last[1], g_idx_last[2], g_idx_last[3],
             g_map.state == 2 ? "learned" : g_map.state == 1 ? "from last run" : "assumed (value = screen)",
             g_fx.r2, g_fx.n, g_fy.r2, g_fy.n, g_answered_p1, g_answered_p2);
    }
}
} // namespace arcade

static void arcade_install_safe() { __try { arcade::install(); } __except (EXCEPTION_EXECUTE_HANDLER) { LOGW("arcade I/O hook: error while installing"); } }
static void arcade_tick_safe() { __try { arcade::tick(); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
static void hooks_install_safe() { __try { hooks_install(); } __except (EXCEPTION_EXECUTE_HANDLER) { LOGW("input hook: error while installing"); } }

// ----------------------------------------------------------------------------
// frame timing from SteamVR: real GPU time per frame, logged per graphics preset
// ----------------------------------------------------------------------------
static struct {
    vr::IVRCompositor* c = nullptr;
    bool tried = false;
    uint32_t last_frame = 0;
    double gpu_sum = 0, gpu_max = 0, int_sum = 0, next_log = 0;
    int n = 0, slow = 0;
    uint32_t dropped = 0;
    std::string preset;
} g_ft;

static void frametime_tick() {
    if (!g_ft.c) {
        if (g_ft.tried) return;
        if (!g_vr->is_openvr()) { g_ft.tried = true; return; }
        HMODULE m = GetModuleHandleW(L"openvr_api.dll");
        if (!m) return;
        g_ft.tried = true;
        typedef void* (__cdecl *GetIface_t)(const char*, vr::EVRInitError*);
        auto get = (GetIface_t)GetProcAddress(m, "VR_GetGenericInterface");
        vr::EVRInitError e = vr::VRInitError_None;
        if (get) g_ft.c = (vr::IVRCompositor*)get(vr::IVRCompositor_Version, &e);
        if (!g_ft.c) { LOGI("frame timing: SteamVR compositor not available (%d)", (int)e); return; }
    }
    if (g_ft.preset != g_quality_applied) { // new preset: start a fresh average
        g_ft.preset = g_quality_applied;
        g_ft.gpu_sum = g_ft.gpu_max = g_ft.int_sum = 0; g_ft.n = g_ft.slow = 0; g_ft.dropped = 0;
        g_ft.next_log = now_s() + 10.0;
    }
    vr::Compositor_FrameTiming t{};
    t.m_nSize = sizeof(t);
    if (!g_ft.c->GetFrameTiming(&t, 0) || t.m_nFrameIndex == g_ft.last_frame) return;
    g_ft.last_frame = t.m_nFrameIndex;
    const double gpu = t.m_flPreSubmitGpuMs + t.m_flPostSubmitGpuMs;
    if (gpu <= 0 || gpu > 200) return;
    g_ft.gpu_sum += gpu; g_ft.gpu_max = std::max(g_ft.gpu_max, gpu); g_ft.int_sum += t.m_flClientFrameIntervalMs;
    g_ft.dropped += t.m_nNumDroppedFrames;
    if (t.m_flClientFrameIntervalMs > 1000.0 / 72.0 * 1.2) ++g_ft.slow;
    ++g_ft.n;
    if (now_s() >= g_ft.next_log && g_ft.n > 0) {
        g_ft.next_log = now_s() + 15.0;
        const double iv = g_ft.int_sum / g_ft.n;
        LOGI("frame timing [%s, %s]: game GPU %.1f ms avg, %.1f ms worst | frame every %.1f ms (%.0f fps) | slow frames %d%% | dropped %u",
             g_ft.preset.c_str(), g_screen_2d ? "menus" : "stage", g_ft.gpu_sum / g_ft.n, g_ft.gpu_max, iv, iv > 0 ? 1000.0 / iv : 0.0,
             g_ft.slow * 100 / g_ft.n, g_ft.dropped);
        g_ft.gpu_sum = g_ft.gpu_max = g_ft.int_sum = 0; g_ft.n = g_ft.slow = 0; g_ft.dropped = 0;
    }
}

// next graphics preset (left grip): buzz + floating text
static void quality_next(UEVR_InputSourceHandle src) {
    int idx = 0;
    for (int q = 0; q < 3; ++q) if (g_cfg.quality == QUALITY_NAMES[q]) idx = q;
    idx = (idx + 1) % 3;
    g_cfg.quality = QUALITY_NAMES[idx];
    quality_save(g_cfg.quality);
    haptic(src, 50.0 + 110.0 * idx, 0.9); // the longer the buzz, the higher the preset
    static const char* label[3] = {"Graphics: LOW", "Graphics: MEDIUM", "Graphics: HIGH"};
    toast(label[idx]);
    LOGI("graphics preset switched to %s", g_cfg.quality.c_str());
}

static void gun_tick() {
    check_reload_config();
    if (!model_tick_safe()) {
        ++g_model.failures;
        g_model.holder_actors.clear(); g_model.holders.clear();
        g_model.actors.clear(); g_model.comps.clear(); g_model.part_index.clear(); g_model.part_hand.clear(); g_model.mid = nullptr; g_model.applied_key.clear();
        LOGI("3D gun: error, attempt %d of 3", g_model.failures);
    }
    // status line in the UEVR log: every 2 s for the first 2 minutes, then every 30 s
    {
        double t = now_s();
        if (g_diag.start == 0) g_diag.start = t;
        double every = (t - g_diag.start < 120.0 || g_cfg.debug_log) ? 2.0 : 30.0;
        if (t - g_diag.last >= every) {
            g_diag.last = t;
            POINT cur{};
            GetCursorPos(&cur);
            HWND fg = GetForegroundWindow();
            char fgname[128] = "";
            if (fg) GetWindowTextA(fg, fgname, sizeof(fgname));
            LOGI("status: guns placed %ld (skipped %ld) | p2 aim %d nx=%.2f ny=%.2f | fov %.1f%s | ", g_follow_n, g_follow_other, g_p2.have_aim ? 1 : 0, g_p2.nx, g_p2.ny, g_game_fov, g_fov_locked ? " locked" : "");
            LOGI("status: aim=%s (%s) nx=%.2f ny=%.2f depth=%.1fm | uevr camera callbacks early=%ld pre=%ld post=%ld last eye index=%ld | mouse sent=(%d,%d) now=(%ld,%ld) sendinput=%u err=%lu %s | game window=%p in front=%d (front: \"%s\") | actions=%d | gun: %s",
                 g_diag.aim_ok ? "ok" : g_diag.aim_fail, g_diag.aim_mode, g_diag.nx, g_diag.ny, g_aim_depth_m, g_cb_early, g_cb_pre, g_cb_post, (long)g_cb_last_index, g_diag.sent_x, g_diag.sent_y, cur.x, cur.y,
                 g_diag.si_ret, g_diag.si_err, g_diag.mouse_skip, (void*)g_game_hwnd, game_focused() ? 1 : 0, fgname,
                 g_act.ready ? 1 : 0, g_diag.gun_state);
        }
    }
    g_laser_rel[0].valid = g_laser_rel[1].valid = false;
    init_actions();
    if (!g_act.ready) return;

    refresh_game_fov();
    fps_setup_safe();
    if (get_pc()) { hooks_install_safe(); hooks_report(); }
    arcade_install_safe();
    arcade_tick_safe();
    screen_tick_safe();
    {
        // UEVR smooths attached objects by default: the gun would trail behind the hand
        static bool lerp_off = false;
        if (!lerp_off) { lerp_off = true; g_vr->set_mod_value("UObjectHook_AttachLerpEnabled", "false"); }
    }
    quality_tick_safe();
    flash_tick_safe();
    // keep the game window in front (the game ignores the aim while another window is active)
    if (g_cfg.auto_focus) {
        static double next_try = 0;
        double t = now_s();
        if (t >= next_try && !game_focused() && !g_param->functions->is_drawing_ui()) {
            focus_game();
            next_try = t + (game_focused() ? 2.0 : 10.0); // back off if Windows refuses
        }
    }
    fov_tick();
    apply_view_settings();

    const bool left = g_cfg.hand == "left";
    UEVR_InputSourceHandle gun_src = left ? g_vr->get_left_joystick_source() : g_vr->get_right_joystick_source();
    UEVR_InputSourceHandle off_src = left ? g_vr->get_right_joystick_source() : g_vr->get_left_joystick_source();

    // ---- aim ----
    g_diag.aim_ok = false;
    double nx, ny;
    if (compute_aim(nx, ny)) {
        g_diag.aim_ok = true; g_diag.nx = nx; g_diag.ny = ny;
        double m = g_cfg.offscreen_margin;
        g_gun.offscreen = nx < -m || nx > 1 + m || ny < -m || ny > 1 + m;
        if (!g_gun.have_aim || g_cfg.smoothing_ms <= 0.0) {
            g_gun.nx = nx; g_gun.ny = ny;
        } else {
            static double last_t = now_s();
            double t = now_s(), dt = std::clamp(t - last_t, 0.0, 0.1);
            last_t = t;
            double a = 1.0 - std::exp(-dt / (g_cfg.smoothing_ms / 1000.0));
            g_gun.nx += (nx - g_gun.nx) * a;
            g_gun.ny += (ny - g_gun.ny) * a;
        }
        g_gun.have_aim = true;

        const std::string& go = g_cfg.gun_output;
        if (go == "mouse" || go == "both") move_mouse(g_gun.nx, g_gun.ny);
        if (go == "pad" || go == "both") pad_ensure();
    }

    // ---- player 2 aim (off hand, dual wield) ----
    if (dual_active()) {
        const char* keep_fail = g_diag.aim_fail;
        const char* keep_mode = g_diag.aim_mode;
        double nx2, ny2;
        if (compute_aim(nx2, ny2, 1)) {
            double m = g_cfg.offscreen_margin;
            g_p2.offscreen = nx2 < -m || nx2 > 1 + m || ny2 < -m || ny2 > 1 + m;
            g_p2.nx = nx2; g_p2.ny = ny2;
            g_p2.have_aim = true;
            const bool p1_mouse = g_cfg.gun_output == "mouse" || g_cfg.gun_output == "both";
            if (g_cfg.p2_aim_output == "mouse") {
                if (!p1_mouse) move_mouse(nx2, ny2);
                else {
                    static bool warned = false;
                    if (!warned) { warned = true; LOGW("dual wield: player 1 and player 2 both want the mouse; set gun_output=pad for player 1"); }
                }
            } else {
                pad_ensure();
            }
        }
        g_diag.aim_fail = keep_fail;
        g_diag.aim_mode = keep_mode;
    } else {
        g_p2.have_aim = false;
        g_aim_world_valid[1] = false;
    }

    // ---- one real click in the game window once it is in front and aimed ----
    // (the game only starts reading the mouse after it has been clicked; it forgets
    // that on level changes, so this repeats after every level change)
    {
        static bool clicked = false;
        static double front_since = -1;
        static long seen_seq = 0;
        double t = now_s();
        if (g_cfg.level_click && seen_seq != g_level_seq) { seen_seq = g_level_seq; clicked = false; front_since = -1; }
        if (!game_focused() || g_param->functions->is_drawing_ui()) { front_since = -1; clicked = false; }
        else if (front_since < 0) front_since = t;
        if (g_cfg.startup_click && !clicked && front_since >= 0 && t - front_since > 1.5 && g_diag.aim_ok && g_diag.sent_x >= 0 &&
            !(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
            clicked = true;
            // menus: a thumb-button click (a left click would pick whatever is under the cursor)
            const int btn = (g_screen_2d && g_level_seq > 1) ? 4 : 1;
            send_mouse_button(btn, true);
            send_mouse_button(btn, false);
            LOGI("clicked once inside the game window so it reads the aim (%s)", btn == 1 ? "left button" : "thumb button");
        }
    }
    // ---- menus: the game's cursor only moves on mouse-button events, so tap the
    // thumb button (nothing in the game uses it) whenever the laser moved ----
    if (g_cfg.menu_hover && g_screen_2d && g_diag.aim_ok && game_focused() && !g_param->functions->is_drawing_ui()) {
        static int hx = -99999, hy = -99999;
        static double last = 0;
        double t = now_s();
        if ((std::abs(g_diag.sent_x - hx) > 2 || std::abs(g_diag.sent_y - hy) > 2) && t - last > 0.05 &&
            !(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
            hx = g_diag.sent_x; hy = g_diag.sent_y; last = t;
            send_mouse_button(4, true);
            send_mouse_button(4, false);
        }
    }

    laser_update();
    toast_tick();
    frametime_tick();
    box_update();

    // ---- buttons ----
    bool cur[NUM_INPUTS];
    auto act = [&](UEVR_ActionHandle h, UEVR_InputSourceHandle s) { return h && s && g_vr->is_action_active(h, s); };
    UEVR_ActionHandle a_gun = left ? g_act.a_l : g_act.a_r, b_gun = left ? g_act.b_l : g_act.b_r;
    UEVR_ActionHandle a_off = left ? g_act.a_r : g_act.a_l, b_off = left ? g_act.b_r : g_act.b_l;
    cur[0] = act(g_act.trigger, gun_src);
    cur[1] = act(g_act.grip, gun_src);
    cur[2] = act(a_gun, gun_src);
    cur[3] = act(b_gun, gun_src);
    cur[4] = act(g_act.stick, gun_src);
    cur[5] = act(g_act.trigger, off_src);
    cur[6] = act(g_act.grip, off_src);
    cur[7] = act(a_off, off_src);
    cur[8] = act(b_off, off_src);
    cur[9] = act(g_act.stick, off_src);
    {
        UEVR_Vector2f gs{}, os{};
        if (gun_src) g_vr->get_joystick_axis(gun_src, &gs);
        if (off_src) g_vr->get_joystick_axis(off_src, &os);
        const float t = 0.6f;
        cur[10] = gs.y > t; cur[11] = gs.y < -t; cur[12] = gs.x < -t; cur[13] = gs.x > t;
        cur[14] = os.y > t; cur[15] = os.y < -t; cur[16] = os.x < -t; cur[17] = os.x > t;
    }
    cur[18] = act(g_act.system, gun_src);
    cur[19] = act(g_act.system, off_src);
    // log every press of the menu-type buttons, so it is easy to see which button reaches which action
    {
        static bool was[8][2] = {};
        static const char* pn[8] = {"DPad_Up", "DPad_Down", "DPad_Left", "DPad_Right", "TouchpadClick", "Teleport", "Squeeze", "SystemButton"};
        UEVR_InputSourceHandle srcs[2] = {g_vr->get_left_joystick_source(), g_vr->get_right_joystick_source()};
        for (int a = 0; a < 8; ++a)
            for (int h = 0; h < 2; ++h) {
                UEVR_ActionHandle ah = a < 7 ? g_act.probe[a] : g_act.system;
                bool on = act(ah, srcs[h]);
                if (on != was[a][h]) { was[a][h] = on; if (on) LOGI("button: %s (%s hand) pressed", pn[a], h ? "right" : "left"); }
            }
    }

    // never fire while the UEVR menu is open
    if (g_param->functions->is_drawing_ui()) {
        for (int i = 0; i < NUM_INPUTS; ++i) cur[i] = false;
    }


    for (int i = 0; i < NUM_INPUTS; ++i) {
        if (cur[i] == g_gun.prev[i]) continue;
        g_gun.prev[i] = cur[i];
        UEVR_InputSourceHandle src = input_is_gun(i) ? gun_src : off_src;
        if (cur[i]) {
            auto it = g_cfg.bind.end();
            if (dual_active()) it = g_cfg.bind.find(std::string("dual_") + INPUT_NAMES[i]);
            if (it == g_cfg.bind.end()) it = g_cfg.bind.find(INPUT_NAMES[i]);
            Binding b = parse_binding(it == g_cfg.bind.end() ? "" : it->second);
            g_gun.active[i] = b;
            switch (b.type) {
            case Binding::TRIGGER:
                focus_game();
                if (g_cfg.offscreen_reload && g_gun.offscreen) {
                    g_gun.active[i].type = Binding::RELOAD; // remembered so release does nothing extra
                    start_reload(src);
                } else {
                    // menus are the game's HUD hit boxes: they only react to a real left click
                    g_gun.active[i].atoms = parse_atoms(g_screen_2d && g_cfg.menu_click ? g_cfg.trigger_output + "+lmb" : g_cfg.trigger_output);
                    atoms_set(g_gun.active[i].atoms, true);
                    haptic(src, g_cfg.haptic_ms, g_cfg.haptic_amp);
                    flash_fire_safe(0);
                }
                break;
            case Binding::P2TRIGGER:
                focus_game();
                if (g_cfg.offscreen_reload && g_p2.have_aim && g_p2.offscreen) {
                    g_gun.active[i].type = Binding::P2RELOAD;
                    p2_start_reload(src);
                } else {
                    g_gun.active[i].type = Binding::TRIGGER; // release = let go of the atoms below
                    g_gun.active[i].atoms = parse_atoms(g_cfg.p2_trigger_output);
                    atoms_set(g_gun.active[i].atoms, true);
                    haptic(src, g_cfg.haptic_ms, g_cfg.haptic_amp);
                    flash_fire_safe(1);
                }
                break;
            case Binding::P2RELOAD: p2_start_reload(src); break;
            case Binding::P2START:
                focus_game();
                atoms_set(b.atoms, true);
                haptic(src, 40, 0.6);
                if (g_cfg.auto_join_p2 && !g_p2_joined && !g_cfg.dual_wield) {
                    g_p2_joined = true;
                    LOGI("player 2 joined: the off hand is now player 2's gun");
                }
                break;
            case Binding::RELOAD: start_reload(src); break;
            case Binding::QUALITY: quality_next(src); break;
            case Binding::ATOMS: atoms_set(b.atoms, true); haptic(src, 15, 0.3); break;
            default: break;
            }
        } else {
            Binding& b = g_gun.active[i];
            if ((b.type == Binding::TRIGGER || b.type == Binding::ATOMS || b.type == Binding::P2START) && !b.atoms.empty()) atoms_set(b.atoms, false);
            b = Binding{};
        }
    }
    update_reload();
    p2_update_reload();

    // ---- virtual pad ----
    if (g_pad.state == 2) {
        XUSB_REPORT_ r{};
        r.wButtons = (USHORT)(g_pad_buttons & 0xFFFF);
        r.bLeftTrigger = (g_pad_buttons & 0x10000) ? 255 : 0;
        r.bRightTrigger = (g_pad_buttons & 0x20000) ? 255 : 0;
        const std::string& go = g_cfg.gun_output;
        if (g_gun.have_aim && (go == "pad" || go == "both")) {
            double x = std::clamp(g_gun.nx, 0.0, 1.0), y = std::clamp(g_gun.ny, 0.0, 1.0);
            r.sThumbLX = (SHORT)std::lround((x * 2.0 - 1.0) * 32767.0);
            r.sThumbLY = (SHORT)std::lround((1.0 - y * 2.0) * 32767.0);
        }
        // player 2 aim: right stick (and the left stick too when player 1 is not on the pad)
        if (dual_active() && g_p2.have_aim && g_cfg.p2_aim_output != "mouse") {
            double x = std::clamp(g_p2.nx, 0.0, 1.0), y = std::clamp(g_p2.ny, 0.0, 1.0);
            SHORT sx = (SHORT)std::lround((x * 2.0 - 1.0) * 32767.0), sy = (SHORT)std::lround((1.0 - y * 2.0) * 32767.0);
            r.sThumbRX = sx; r.sThumbRY = sy;
            if (!(g_gun.have_aim && (go == "pad" || go == "both"))) { r.sThumbLX = sx; r.sThumbLY = sy; }
        }
        pad_send(r);
    }
}

// ----------------------------------------------------------------------------
// UEVR entry points
// ----------------------------------------------------------------------------
static void on_pre_engine_tick(UEVR_UGameEngineHandle, float) {
    g_game_thread = GetCurrentThreadId();
    __try {
        gun_tick();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // never take the game down because of the gun plugin
    }
}

extern "C" __declspec(dllexport) void uevr_plugin_required_version(UEVR_PluginVersion* version) {
    version->major = UEVR_PLUGIN_VERSION_MAJOR;
    version->minor = UEVR_PLUGIN_VERSION_MINOR;
    version->patch = UEVR_PLUGIN_VERSION_PATCH;
}

// ----------------------------------------------------------------------------
// Steam Frame controller binding. UEVR only ships bindings for Touch / Index /
// Vive, so SteamVR converts the Touch one for the Frame, and that one never uses
// the Frame's VIEW (left) and MENU (right) buttons. We add a native Frame binding
// (VIEW / MENU -> SystemButton, read per hand: P2 / P1 START) to UEVR's action
// manifest and mark the manifest read-only so UEVR does not rewrite it at the
// next launch. SteamVR reads the manifest before plugins load, so a change made
// here takes effect from the next start of the game.
// ----------------------------------------------------------------------------
#include "frame_binding.h"
#include "other_bindings.h"
static std::string read_file_str(const std::wstring& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
static bool write_file_str(const std::wstring& p, const std::string& s) {
    DWORD a = GetFileAttributesW(p.c_str());
    if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_READONLY)) SetFileAttributesW(p.c_str(), a & ~FILE_ATTRIBUTE_READONLY);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(s.data(), (std::streamsize)s.size());
    return (bool)f;
}
static void ensure_frame_bindings() {
    if (!g_cfg.frame_binding) return;
    const std::wstring prof = g_dir.substr(0, g_dir.find_last_of(L"\\/"));
    const std::wstring bpath = prof + L"\\bindings_frame_controller.json", apath = prof + L"\\actions.json";
    bool changed = false;
    if (read_file_str(bpath) != FRAME_BINDING_JSON) changed |= write_file_str(bpath, FRAME_BINDING_JSON);
    // Quest / Rift Touch, Index and Vive: replace UEVR's defaults (on Index those make
    // touching the right stick count as grip, and the left hand has no grip at all).
    // Read-only so UEVR does not put its own back at the next launch.
    {
        const struct { const wchar_t* file; const char* json; } other[] = {
            {L"\\bindings_oculus_touch.json", TOUCH_BINDING_JSON},
            {L"\\bindings_knuckles.json", INDEX_BINDING_JSON},
            {L"\\bindings_vive_controller.json", VIVE_BINDING_JSON}};
        for (auto& o : other) {
            const std::wstring p = prof + o.file;
            if (read_file_str(p) != o.json && write_file_str(p, o.json)) { changed = true; LOGI("controller binding written: %ls", o.file + 1); }
            DWORD fa = GetFileAttributesW(p.c_str());
            if (fa != INVALID_FILE_ATTRIBUTES && !(fa & FILE_ATTRIBUTE_READONLY)) SetFileAttributesW(p.c_str(), fa | FILE_ATTRIBUTE_READONLY);
        }
    }
    std::string act = read_file_str(apath);
    if (act.empty()) { LOGW("Steam Frame binding: UEVR's actions.json not found"); return; }
    if (act.find("bindings_frame_controller.json") == std::string::npos) {
        size_t p = act.find("\"default_bindings\"");
        if (p != std::string::npos) p = act.find('[', p);
        if (p == std::string::npos) { LOGW("Steam Frame binding: actions.json has no default_bindings list"); return; }
        act.insert(p + 1, "\n    {\n      \"controller_type\": \"frame_controller\",\n      \"binding_url\": \"bindings_frame_controller.json\"\n    },");
        if (!write_file_str(apath, act)) { LOGW("Steam Frame binding: could not write actions.json"); return; }
        changed = true;
    }
    DWORD a = GetFileAttributesW(apath.c_str());
    if (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_READONLY)) SetFileAttributesW(apath.c_str(), a | FILE_ATTRIBUTE_READONLY);
    if (changed) LOGI("controller bindings installed (Steam Frame, Touch, Index, Vive) - take effect the next time the game starts");
    else LOGI("Steam Frame binding: in place");
}

extern "C" __declspec(dllexport) bool uevr_plugin_initialize(const UEVR_PluginInitializeParam* param) {
    g_param = param;
    g_vr = param->vr;

    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(g_module, path, MAX_PATH);
    g_dir = path;
    g_dir = g_dir.substr(0, g_dir.find_last_of(L"\\/"));
    g_ini_path = g_dir + L"\\hotd_gun.ini";
    load_config();
    ensure_frame_bindings();

    auto sdk_cb = param->sdk->callbacks;
    sdk_cb->on_pre_engine_tick(&on_pre_engine_tick);
    if (sdk_cb->on_early_calculate_stereo_view_offset) sdk_cb->on_early_calculate_stereo_view_offset(&on_early_view);
    sdk_cb->on_pre_calculate_stereo_view_offset(&on_pre_view);
    sdk_cb->on_post_calculate_stereo_view_offset(&on_post_view);

    // create the virtual pad early if any binding uses it (it takes a moment to appear)
    for (auto& kv : g_cfg.bind) if (kv.second.find("pad:") != std::string::npos) { pad_ensure(); break; }
    if (g_cfg.gun_output != "mouse") pad_ensure();

    LOGI("HOTD Scarlet Dawn VR Gun loaded");
    return true;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        DisableThreadLibraryCalls(module);
    } else if (reason == DLL_PROCESS_DETACH) {
        release_all_outputs();
    }
    return TRUE;
}
