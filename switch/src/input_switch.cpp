// Switch controllers (libnx HID) as the game's four Classic Controllers (kartpad_mobile_runtime_host.h).
// Player N reads HID npad No.N; player 1 also reads the handheld console. The system controller
// applet (KartPadShowControllerApplet) assigns controllers to players: at start when player 1 has
// none, and from the port menu (Controls). A Pro Controller, a Joy-Con pair or the handheld console
// is one player, and so is one Joy-Con on its own, held sideways (SL and SR on top).
//
// Every physical input sends one Classic Controller button, per player and controller style. The
// port menu edits these tables (KartPadInput*); sdmc:/switch/kartpad/controls.cfg keeps what
// differs from the defaults.
//
// Motion controls (pN.motion = on, off by default): player N's controller, whichever style, reaches
// the game as a sideways Wii Remote with its accelerometer, so the game's own Wii Wheel code steers
// by tilting the controller like a wheel and does tricks on a shake. The mapping above still
// applies: each Classic Controller button becomes the Wii Remote button with the same race use
// (kTargets; A, the go button, sends 2), the D-pad buttons a shake, and the stick the remote's
// +Control Pad.
//
// Vibration (pN.vibration): the game drives four Wii Remote motors (WPADControlMotor); MotorMain
// turns that into the vibration of player N's controller.
//
// Reference for the target bit layout and stick scaling:
//   ref/kartpad-main/runtime/src/android/controller_mapping.cpp
//
#include "kartpad_mobile_runtime_host.h"
#include "kartpad/android/gamepad_contract.h"

#include <switch.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

// Consume the shared Classic Controller ABI rather than duplicating bit values.
namespace cc = kartpad::android;

constexpr unsigned kPlayers = 4;
constexpr const char* kMappingPath = "sdmc:/switch/kartpad/controls.cfg";

// Physical inputs. The sideways ones are places on one Joy-Con held with SL and SR on top;
// HeldInputs() finds them on a left or a right Joy-Con.
enum Input : unsigned {
  kInA, kInB, kInX, kInY, kInL, kInR, kInZl, kInZr, kInPlus, kInMinus,
  kInUp, kInDown, kInLeft, kInRight, kInStickL, kInStickR,
  kInLeftSl, kInLeftSr, kInRightSl, kInRightSr,
  kInFaceRight, kInFaceBottom, kInFaceTop, kInFaceLeft, kInSl, kInSr, kInStick, kInPlusMinus,
  kInShoulder, kInTrigger,
  kInputCount
};

struct InputInfo {
  const char* key;   // controls.cfg
  const char* name;  // port menu
};
constexpr InputInfo kInputs[kInputCount] = {
    {"a", "A"}, {"b", "B"}, {"x", "X"}, {"y", "Y"}, {"l", "L"}, {"r", "R"}, {"zl", "ZL"}, {"zr", "ZR"},
    {"plus", "+"}, {"minus", "-"}, {"up", "D-pad Up"}, {"down", "D-pad Down"}, {"left", "D-pad Left"},
    {"right", "D-pad Right"}, {"lstick", "Left stick press"}, {"rstick", "Right stick press"},
    {"left_sl", "Left Joy-Con SL"}, {"left_sr", "Left Joy-Con SR"}, {"right_sl", "Right Joy-Con SL"},
    {"right_sr", "Right Joy-Con SR"},
    {"face_right", "Right button"}, {"face_bottom", "Bottom button"}, {"face_top", "Top button"},
    {"face_left", "Left button"}, {"sl", "SL"}, {"sr", "SR"}, {"stick", "Stick press"},
    {"plus_minus", "+ or -"}, {"shoulder", "L or R (on the end)"}, {"trigger", "ZL or ZR (on the end)"},
};

// HID buttons of the inputs a Pro Controller, a Joy-Con pair or the handheld console has.
constexpr u64 kInputButtons[kInRightSr + 1] = {
    HidNpadButton_A, HidNpadButton_B, HidNpadButton_X, HidNpadButton_Y, HidNpadButton_L, HidNpadButton_R,
    HidNpadButton_ZL, HidNpadButton_ZR, HidNpadButton_Plus, HidNpadButton_Minus, HidNpadButton_Up,
    HidNpadButton_Down, HidNpadButton_Left, HidNpadButton_Right, HidNpadButton_StickL, HidNpadButton_StickR,
    HidNpadButton_LeftSL, HidNpadButton_LeftSR, HidNpadButton_RightSL, HidNpadButton_RightSR,
};

struct StyleInfo {
  const char* key;
  const char* name;
  unsigned first, count;  // its inputs
};
constexpr StyleInfo kStyles[KARTPAD_INPUT_STYLE_COUNT] = {
    {"pro", "Pro Controller", kInA, kInStickR + 1},
    {"pair", "Joy-Con pair", kInA, kInRightSr + 1},  // SL and SR too, for Joy-Cons held apart
    {"sideways", "One Joy-Con, sideways", kInFaceRight, kInputCount - kInFaceRight},
    {"handheld", "Handheld", kInA, kInStickR + 1},
};

// Wii Remote buttons (WPAD_BUTTON_*) for motion controls, and kShake: a flick of the remote.
constexpr std::uint32_t kWpadLeft = 0x0001, kWpadRight = 0x0002, kWpadDown = 0x0004, kWpadUp = 0x0008,
                        kWpadPlus = 0x0010, kWpadTwo = 0x0100, kWpadOne = 0x0200, kWpadB = 0x0400,
                        kWpadA = 0x0800, kWpadMinus = 0x1000, kShake = 0x10000;

struct Target {
  const char* key;
  const char* name;
  const char* use;  // in a race
  std::uint32_t button;
  std::uint32_t remote;  // with motion controls: the sideways Wii Remote's button for the same use
};
enum : std::uint8_t {
  kToNone, kToA, kToB, kToX, kToY, kToL, kToR, kToZl, kToZr, kToPlus, kToMinus,
  kToUp, kToDown, kToLeft, kToRight, kTargetCount
};
// The Wii Wheel layout: 2 accelerates, 1 brakes, B drifts, the +Control Pad uses items, A looks
// behind, a shake does tricks and wheelies.
constexpr Target kTargets[kTargetCount] = {
    {"none", "Nothing", "", 0, 0},
    {"a", "A", "accelerate", cc::kClassicA, kWpadTwo},
    {"b", "B", "brake, drift", cc::kClassicB, kWpadOne},
    {"x", "X", "look behind", cc::kClassicX, kWpadA},
    {"y", "Y", "", cc::kClassicY, 0},
    {"l", "L", "use item", cc::kClassicL, kWpadUp},
    {"r", "R", "drift, brake", cc::kClassicR, kWpadB},
    {"zl", "ZL", "", cc::kClassicZl, 0},
    {"zr", "ZR", "look behind", cc::kClassicZr, kWpadA},
    {"plus", "+", "pause", cc::kClassicPlus, kWpadPlus},
    {"minus", "-", "", cc::kClassicMinus, kWpadMinus},
    {"up", "D-pad Up", "trick, wheelie", cc::kClassicUp, kShake},
    {"down", "D-pad Down", "trick", cc::kClassicDown, kShake},
    {"left", "D-pad Left", "trick", cc::kClassicLeft, kShake},
    {"right", "D-pad Right", "trick", cc::kClassicRight, kShake},
};

// Each button sends the Classic Controller button of the same name. One Joy-Con sideways: its face
// buttons by place (A right, B bottom, X top, Y left), SL and SR as L and R, + or - as +; it has
// no D-pad, so its stick press does tricks and wheelies.
std::uint8_t DefaultTarget(unsigned input) {
  switch (input) {
    case kInA: case kInFaceRight: return kToA;
    case kInB: case kInFaceBottom: return kToB;
    case kInX: case kInFaceTop: return kToX;
    case kInY: case kInFaceLeft: return kToY;
    case kInL: case kInSl: return kToL;
    case kInR: case kInSr: return kToR;
    case kInZl: return kToZl;
    case kInZr: return kToZr;
    case kInPlus: case kInPlusMinus: return kToPlus;
    case kInMinus: return kToMinus;
    case kInUp: case kInStick: return kToUp;
    case kInDown: return kToDown;
    case kInLeft: return kToLeft;
    case kInRight: return kToRight;
    default: return kToNone;
  }
}

struct Mapping {
  std::uint8_t target[kInputCount];
  std::uint8_t steer;  // 0 left stick, 1 right stick
};

// Player colours and texts in the controller applet. Two players split the screen top and bottom,
// three or four into quarters.
constexpr HidLaControllerSupportArgColor kPlayerColors[kPlayers] = {
    {0xe6, 0x2e, 0x2e, 0xff}, {0x2e, 0x6b, 0xe6, 0xff}, {0xf2, 0xc4, 0x1b, 0xff}, {0x2e, 0xb8, 0x4a, 0xff}};
constexpr const char* kPlayerTexts[kPlayers] = {
    "Player 1: top screen (top left with 3-4 players)",
    "Player 2: bottom screen (top right with 3-4 players)",
    "Player 3: bottom left screen",
    "Player 4: bottom right screen",
};

Mutex g_lock;  // the game's pad reads (guest thread) and the port menu (GX HLE thread)
PadState g_pads[kPlayers]{};
std::atomic<u32> g_styles[kPlayers]{};  // the motor thread reads it without g_lock
Mapping g_mapping[kPlayers][KARTPAD_INPUT_STYLE_COUNT];
bool g_padsReady = false;
bool g_configuredForGame = false;

// The six-axis sensors and vibration actuators of each controller style, indexed by
// KartPadInputStyle (one Joy-Con sideways: the left one), then a lone right Joy-Con's (DeviceOf).
// A Joy-Con pair tilts with its right Joy-Con.
constexpr struct {
  u32 tag;
  s32 sensors;
  s32 actuators;
  const char* name;
} kDevices[KARTPAD_INPUT_STYLE_COUNT + 1] = {
    {HidNpadStyleTag_NpadFullKey, 1, 2, "Pro Controller"}, {HidNpadStyleTag_NpadJoyDual, 2, 2, "Joy-Con pair"},
    {HidNpadStyleTag_NpadJoyLeft, 1, 1, "left Joy-Con"},   {HidNpadStyleTag_NpadHandheld, 1, 2, "handheld"},
    {HidNpadStyleTag_NpadJoyRight, 1, 1, "right Joy-Con"},
};
int DeviceOf(int style, bool leftJoyCon) {
  return style == KARTPAD_INPUT_JOYCON_SIDEWAYS && !leftJoyCon ? KARTPAD_INPUT_STYLE_COUNT : style;
}

// Motion controls: whether each player has them on, their sensors (started the first time they are
// read), and the button flick in progress.
struct Motion {
  bool on = false;
  HidSixAxisSensorHandle handle[KARTPAD_INPUT_STYLE_COUNT + 1];
  bool started[KARTPAD_INPUT_STYLE_COUNT + 1] = {};
  bool logged = false;
  u64 logBlock = 0;
  u64 flickStart = 0;  // tick the flick began, 0: none
};
Motion g_motion[kPlayers];

// Vibration strengths: controls.cfg, and the actuators' amplitude with the motor at full speed.
constexpr struct {
  const char* key;
  float amplitude;
} kVibration[] = {{"off", 0.0f}, {"weak", 0.25f}, {"normal", 0.45f}, {"strong", 0.8f}};
constexpr int kVibrationCount = static_cast<int>(sizeof(kVibration) / sizeof(kVibration[0]));
constexpr int kVibrationDefault = 2;

struct Motor {
  std::atomic<u64> onUntil{0};                   // system tick; the game's command, or the settings page's sample
  std::atomic<int> strength{kVibrationDefault};  // index into kVibration
  // The motor thread's own.
  float speed = 0.0f;  // 0 to 1
  u32 styles = 0;      // whose actuators these are
  s32 actuators = 0;
  HidVibrationDeviceHandle handle[2];
};
Motor g_motors[kPlayers];
LEvent g_motorWake;
Thread g_motorThread;

struct Lock {
  Lock() { mutexLock(&g_lock); }
  ~Lock() { mutexUnlock(&g_lock); }
  Lock(const Lock&) = delete;
  Lock& operator=(const Lock&) = delete;
};

HidNpadIdType NpadOf(unsigned player) { return static_cast<HidNpadIdType>(HidNpadIdType_No1 + player); }

bool ValidStyle(int style) { return style >= 0 && style < KARTPAD_INPUT_STYLE_COUNT; }

// Four players, every controller style the applet can assign, Joy-Cons held sideways when alone.
// SDL's joystick start-up configures one player, so the game's first input read configures again.
void ConfigureHid() {
  padConfigureInput(kPlayers, HidNpadStyleSet_NpadStandard);
  hidSetNpadJoyHoldType(HidNpadJoyHoldType_Horizontal);
}

// Player N reads npad No.N, player 1 the handheld console too.
void InitializePads() {
  padInitializeDefault(&g_pads[0]);
  padInitialize(&g_pads[1], HidNpadIdType_No2);
  padInitialize(&g_pads[2], HidNpadIdType_No3);
  padInitialize(&g_pads[3], HidNpadIdType_No4);
  for (auto& style : g_styles) style = 0;
}

void ResetMapping(Mapping& mapping) {
  for (unsigned input = 0; input < kInputCount; ++input) mapping.target[input] = DefaultTarget(input);
  mapping.steer = 0;
}

int FindStyle(const char* key) {
  for (int style = 0; style < KARTPAD_INPUT_STYLE_COUNT; ++style) {
    if (std::strcmp(kStyles[style].key, key) == 0) return style;
  }
  return -1;
}

int FindInput(int style, const char* key) {
  const StyleInfo& info = kStyles[style];
  for (unsigned input = info.first; input < info.first + info.count; ++input) {
    if (std::strcmp(kInputs[input].key, key) == 0) return static_cast<int>(input);
  }
  return -1;
}

int FindTarget(const char* key) {
  for (int target = 0; target < kTargetCount; ++target) {
    if (std::strcmp(kTargets[target].key, key) == 0) return target;
  }
  return -1;
}

// controls.cfg: `p<player>.<style>.<input> = <target>`, `p<player>.<style>.steer = right`,
// `p<player>.vibration = <strength>` and `p<player>.motion = on` (also read as
// `p<player>.<style>.motion = on`, the first builds' form).
void LoadMapping() {
  for (auto& player : g_mapping) {
    for (Mapping& mapping : player) ResetMapping(mapping);
  }
  std::FILE* f = std::fopen(kMappingPath, "r");
  if (f == nullptr) return;
  char line[160];
  int applied = 0;
  while (std::fgets(line, sizeof(line), f) != nullptr) {
    unsigned player = 0;
    char style[16], input[16], value[16];
    const bool motion = std::sscanf(line, " p%u.motion = %15[a-z]", &player, value) == 2 ||
                        (std::sscanf(line, " p%u.%15[a-z].motion = %15[a-z]", &player, style, value) == 3);
    if (motion) {
      if (player < 1 || player > kPlayers) continue;
      g_motion[player - 1].on = std::strcmp(value, "on") == 0;
      ++applied;
      continue;
    }
    if (std::sscanf(line, " p%u.vibration = %15[a-z]", &player, value) == 2) {
      for (int strength = 0; strength < kVibrationCount && player >= 1 && player <= kPlayers; ++strength) {
        if (std::strcmp(value, kVibration[strength].key) != 0) continue;
        g_motors[player - 1].strength = strength;
        ++applied;
      }
      continue;
    }
    if (std::sscanf(line, " p%u.%15[a-z].%15[a-z_] = %15[a-z_]", &player, style, input, value) != 4) continue;
    const int s = FindStyle(style);
    if (player < 1 || player > kPlayers || s < 0) continue;
    Mapping& mapping = g_mapping[player - 1][s];
    if (std::strcmp(input, "steer") == 0) {
      if (s == KARTPAD_INPUT_JOYCON_SIDEWAYS) continue;
      mapping.steer = std::strcmp(value, "right") == 0 ? 1 : 0;
      ++applied;
      continue;
    }
    const int in = FindInput(s, input);
    const int target = FindTarget(value);
    if (in < 0 || target < 0) continue;
    mapping.target[in] = static_cast<std::uint8_t>(target);
    ++applied;
  }
  std::fclose(f);
  std::fprintf(stderr, "[input] %s: %d change(s) from the default mapping\n", kMappingPath, applied);
}

// What differs from the defaults, one line each.
std::string MappingText() {
  std::string text;
  char line[96];
  for (unsigned player = 0; player < kPlayers; ++player) {
    if (g_motion[player].on) {
      std::snprintf(line, sizeof(line), "p%u.motion = on\n", player + 1);
      text += line;
    }
    if (const int strength = g_motors[player].strength; strength != kVibrationDefault) {
      std::snprintf(line, sizeof(line), "p%u.vibration = %s\n", player + 1, kVibration[strength].key);
      text += line;
    }
    for (int s = 0; s < KARTPAD_INPUT_STYLE_COUNT; ++s) {
      const Mapping& mapping = g_mapping[player][s];
      const StyleInfo& style = kStyles[s];
      if (mapping.steer != 0) {
        std::snprintf(line, sizeof(line), "p%u.%s.steer = right\n", player + 1, style.key);
        text += line;
      }
      for (unsigned input = style.first; input < style.first + style.count; ++input) {
        if (mapping.target[input] == DefaultTarget(input)) continue;
        std::snprintf(line, sizeof(line), "p%u.%s.%s = %s\n", player + 1, style.key, kInputs[input].key,
                      kTargets[mapping.target[input]].key);
        text += line;
      }
    }
  }
  return text;
}

// Outside g_lock: an SD write must not hold up the game's pad reads.
void SaveMapping(const std::string& text) {
  if (text.empty()) {
    std::remove(kMappingPath);
    return;
  }
  std::FILE* f = std::fopen(kMappingPath, "w");
  if (f == nullptr) {
    std::fprintf(stderr, "[input] cannot write %s\n", kMappingPath);
    return;
  }
  std::fputs("# KartPad controller mapping (port menu > Controls): what differs from the defaults.\n"
             "# p<player>.<style>.<input> = <Classic Controller button>; p<player>.<style>.steer = right;\n"
             "# p<player>.motion = on (motion controls: the controller as a sideways Wii Remote, tilt to steer)\n"
             "# p<player>.vibration = off, weak or strong (normal without this line)\n",
             f);
  std::fputs(text.c_str(), f);
  std::fclose(f);
}

// The style of a pad's controller (-1: none) and, for one Joy-Con, whether it is the left one.
int StyleOf(u32 set, bool* leftJoyCon) {
  *leftJoyCon = (set & HidNpadStyleTag_NpadJoyLeft) != 0;
  if (set & HidNpadStyleTag_NpadHandheld) return KARTPAD_INPUT_HANDHELD;
  if (set & HidNpadStyleTag_NpadFullKey) return KARTPAD_INPUT_PRO;
  if (set & HidNpadStyleTag_NpadJoyDual) return KARTPAD_INPUT_JOYCON_PAIR;
  if (set & (HidNpadStyleTag_NpadJoyLeft | HidNpadStyleTag_NpadJoyRight)) return KARTPAD_INPUT_JOYCON_SIDEWAYS;
  return -1;
}

void SendVibration(const Motor& motor, float amplitude) {
  // The two resonances of the actuators.
  const HidVibrationValue value = {amplitude, 160.0f, amplitude * 0.6f, 320.0f};
  const HidVibrationValue values[2] = {value, value};
  if (motor.actuators > 0) hidSendVibrationValues(motor.handle, values, motor.actuators);
}

// The actuators of the controller player N holds now; the one they held before is stilled.
void FindActuators(unsigned player, Motor& motor) {
  const u32 styles = g_styles[player];
  if (styles == motor.styles) return;
  SendVibration(motor, 0.0f);
  motor.styles = styles;
  motor.actuators = 0;
  bool left = false;
  const int style = StyleOf(styles, &left);
  if (style < 0) return;
  const auto& device = kDevices[DeviceOf(style, left)];
  const Result rc = hidInitializeVibrationDevices(motor.handle, device.actuators,
                                                  style == KARTPAD_INPUT_HANDHELD ? HidNpadIdType_Handheld : NpadOf(player),
                                                  static_cast<HidNpadStyleTag>(device.tag));
  if (R_SUCCEEDED(rc)) motor.actuators = device.actuators;
  std::fprintf(stderr, "[input] player %u: vibration on the %s, rc=0x%x\n", player + 1, device.name, rc);
}

// The game asks for a weak rumble by switching the motor on for one frame in every few; the motor's
// inertia evens that out. The console's actuators have none, so every kStepNs this gives each motor
// a speed (time constants 25 ms up, 60 ms down) and sends it as an amplitude. False: all stand still.
constexpr u64 kStepNs = 8'000'000;
bool StepMotors() {
  bool turning = false;
  for (unsigned player = 0; player < kPlayers; ++player) {
    Motor& motor = g_motors[player];
    const int strength = motor.strength;
    const bool on = strength != 0 && armGetSystemTick() < motor.onUntil;
    if (!on && motor.speed == 0.0f) continue;
    motor.speed += on ? (1.0f - motor.speed) * 0.27f : motor.speed * -0.125f;
    if (!on && (motor.speed < 0.03f || strength == 0)) motor.speed = 0.0f;
    FindActuators(player, motor);
    SendVibration(motor, motor.speed * kVibration[strength].amplitude);
    turning |= motor.speed != 0.0f;
  }
  return turning;
}

// Its own thread, on a worker core: each send is a call into the hid service, too slow for the
// game's thread, and a motor has to run down while the game shows no frames.
void MotorMain(void*) {
  for (;;) {
    leventWait(&g_motorWake, UINT64_MAX);
    leventClear(&g_motorWake);
    while (StepMotors()) svcSleepThread(kStepNs);
  }
}

// Everything below runs with g_lock held.
void EnsureReady() {
  if (!g_padsReady) {
    InitializePads();
    LoadMapping();
    leventInit(&g_motorWake, false, false);  // an autoclear one never wakes a sleeper: see gx_worker.cpp
    if (R_FAILED(threadCreate(&g_motorThread, MotorMain, nullptr, nullptr, 0x8000, 0x2C, 0)) ||
        R_FAILED(threadStart(&g_motorThread))) {
      std::fprintf(stderr, "[input] no motor thread: no vibration\n");
    }
    g_padsReady = true;
  }
  if (!g_configuredForGame) {
    ConfigureHid();
    g_configuredForGame = true;
  }
}

const char* ControllerName(u32 set) {
  bool left = false;
  switch (StyleOf(set, &left)) {
    case KARTPAD_INPUT_HANDHELD: return "Handheld";
    case KARTPAD_INPUT_PRO: return "Pro Controller";
    case KARTPAD_INPUT_JOYCON_PAIR: return "Joy-Con pair";
    case KARTPAD_INPUT_JOYCON_SIDEWAYS: return left ? "Left Joy-Con, sideways" : "Right Joy-Con, sideways";
    default: return set != 0 ? "other controller" : nullptr;
  }
}

// Updates player N's pad; returns its style, -1 when nothing is connected.
int UpdatePad(unsigned player, bool* leftJoyCon) {
  PadState& pad = g_pads[player];
  padUpdate(&pad);
  const u32 set = padIsConnected(&pad) ? padGetStyleSet(&pad) : 0;
  if (set != g_styles[player]) {
    const char* name = ControllerName(set);
    std::fprintf(stderr, "[input] player %u: %s\n", player + 1, name != nullptr ? name : "none");
    g_styles[player] = set;
  }
  *leftJoyCon = false;
  if (!padIsConnected(&pad)) return -1;
  const int style = StyleOf(set, leftJoyCon);
  return style >= 0 ? style : KARTPAD_INPUT_PRO;
}

// The inputs held on a controller of this style: bit N for input N.
u64 HeldInputs(u64 nx, int style, bool leftJoyCon) {
  u64 held = 0;
  if (style == KARTPAD_INPUT_JOYCON_SIDEWAYS) {
    // Turned with SL and SR on top: the left Joy-Con anticlockwise (its Down button on the right),
    // the right one clockwise (its X on the right).
    const u64 places[kInputCount - kInFaceRight] = {
        leftJoyCon ? u64{HidNpadButton_Down} : u64{HidNpadButton_X},
        leftJoyCon ? u64{HidNpadButton_Left} : u64{HidNpadButton_A},
        leftJoyCon ? u64{HidNpadButton_Right} : u64{HidNpadButton_Y},
        leftJoyCon ? u64{HidNpadButton_Up} : u64{HidNpadButton_B},
        HidNpadButton_AnySL,
        HidNpadButton_AnySR,
        HidNpadButton_StickL | HidNpadButton_StickR,
        HidNpadButton_Plus | HidNpadButton_Minus,
        HidNpadButton_L | HidNpadButton_R,
        HidNpadButton_ZL | HidNpadButton_ZR,
    };
    for (unsigned i = 0; i < kInputCount - kInFaceRight; ++i) {
      if (nx & places[i]) held |= u64{1} << (kInFaceRight + i);
    }
    return held;
  }
  for (unsigned input = 0; input <= kInRightSr; ++input) {
    if (nx & kInputButtons[input]) held |= u64{1} << input;
  }
  return held;
}

float NormalizeStick(std::int32_t raw) {
  const float v = static_cast<float>(raw) / 32767.0f;
  return v > 1.0f ? 1.0f : (v < -1.0f ? -1.0f : v);
}

// The stick as the sideways remote's +Control Pad: eight directions past half its travel. Held
// sideways with the pad under the left thumb, its Up arrow points left, Right up, Down right, Left down.
std::uint32_t RemoteDpad(float x, float y) {
  constexpr float kMin = 0.5f, kSlope = 0.4142136f;  // tan(22.5 degrees)
  if (x * x + y * y < kMin * kMin) return 0;
  std::uint32_t bits = 0;
  if (std::fabs(x) >= kSlope * std::fabs(y)) bits |= x < 0.0f ? kWpadUp : kWpadDown;
  if (std::fabs(y) >= kSlope * std::fabs(x)) bits |= y < 0.0f ? kWpadLeft : kWpadRight;
  return bits;
}

// The controller's accelerometer as the sideways remote's KPADStatus.acc, in g. HID gives it in
// the controller's own frame whatever the hold type: x to its right, y to its top (the shoulder
// buttons; a Joy-Con's top end), z out of its face, pointing the way gravity pulls (lying face up:
// 0, 0, -1). A lone Joy-Con held sideways is turned a quarter: the left one anticlockwise, the
// right one clockwise. KPADStatus.acc as the game's Wii Wheel code reads it (checked in Eden with
// scripted tilts): y out of the face (held level: 0, -1, 0), z falls as the remote's right end
// drops (steers right), x is +1 held upright like a wheel, face towards the player. False (acc
// untouched) without a reading.
bool ReadRemoteAcc(unsigned player, int style, bool leftJoyCon, float acc[3]) {
  Motion& motion = g_motion[player];
  const int sensor = DeviceOf(style, leftJoyCon);
  if (!motion.started[sensor]) {
    HidSixAxisSensorHandle handles[2] = {};
    const s32 count = kDevices[sensor].sensors;
    hidGetSixAxisSensorHandles(handles, count,
                               style == KARTPAD_INPUT_HANDHELD ? HidNpadIdType_Handheld : NpadOf(player),
                               static_cast<HidNpadStyleTag>(kDevices[sensor].tag));
    motion.handle[sensor] = handles[count - 1];  // a pair: its right Joy-Con
    const Result rc = hidStartSixAxisSensor(motion.handle[sensor]);
    std::fprintf(stderr, "[input] player %u: %s motion sensor started, rc=0x%x\n", player + 1,
                 kDevices[sensor].name, rc);
    motion.started[sensor] = true;
  }
  HidSixAxisSensorState state{};
  const size_t states = hidGetSixAxisSensorStates(motion.handle[sensor], &state, 1);
  if (states == 0 || !(state.attributes & HidSixAxisSensorAttribute_IsConnected)) {
    if (!motion.logged) {
      motion.logged = true;
      std::fprintf(stderr, "[input] player %u: no motion reading (handle 0x%x, %zu state(s), attributes 0x%x)\n",
                   player + 1, motion.handle[sensor].type_value, states, state.attributes);
    }
    return false;
  }
  const HidVector& h = state.acceleration;
  // Held level in front of the player: right, away from the player.
  float right = h.x, away = h.y;
  if (style == KARTPAD_INPUT_JOYCON_SIDEWAYS) {
    right = leftJoyCon ? -h.y : h.y;
    away = leftJoyCon ? h.x : -h.x;
  }
  const float x = -away, y = h.z, z = -right;
  const float length2 = x * x + y * y + z * z;
  if (!std::isfinite(length2) || length2 == 0.0f || length2 > 64.0f) return false;  // beyond the sensor's 8 g
  acc[0] = x;
  acc[1] = y;
  acc[2] = z;
  if (!motion.logged || state.sampling_number / 2000 != motion.logBlock) {  // then every ~10 s (200 Hz)
    motion.logged = true;
    motion.logBlock = state.sampling_number / 2000;
    std::fprintf(stderr, "[input] player %u: motion controls: %s %+.2f %+.2f %+.2f g -> Wii Remote %+.2f %+.2f %+.2f "
                 "(held level: 0 -1 0)\n", player + 1, kDevices[sensor].name, h.x, h.y, h.z, x, y, z);
  }
  return true;
}

// A shake from a button (kShake): one flick of the remote, up and back along gravity, a step per
// 60th of a second; held, it flicks again. The profile is spm-nx's emulated sideways remote's.
float FlickG(Motion& motion, bool held) {
  constexpr float kFlickG[] = {-1.6f, -4.4f, -1.2f, 0.8f, 2.8f, 4.8f, 4.8f, 2.4f, 0.0f};
  constexpr int kSteps = static_cast<int>(sizeof(kFlickG) / sizeof(kFlickG[0]));
  const u64 now = armGetSystemTick();
  int step = motion.flickStart != 0 ? static_cast<int>((now - motion.flickStart) * 60 / armGetSystemTickFreq()) : kSteps;
  if (step >= kSteps && held) {
    motion.flickStart = now;
    step = 0;
  }
  if (step >= kSteps) {
    motion.flickStart = 0;
    return 0.0f;
  }
  return kFlickG[step];
}

// After the applet or a Joy-Con split or join: fresh pad state for players 1-4, and the log says
// who now holds what.
void ReassignPads(const char* when) {
  ConfigureHid();
  InitializePads();
  for (Motion& motion : g_motion) {
    for (bool& started : motion.started) started = false;  // start the sensors again
    motion.logged = false;
  }
  char line[256];
  int length = std::snprintf(line, sizeof(line), "[input] %s:", when);
  for (unsigned player = 0; player < kPlayers; ++player) {
    PadState& pad = g_pads[player];
    padUpdate(&pad);
    g_styles[player] = padIsConnected(&pad) ? padGetStyleSet(&pad) : 0;
    const char* name = ControllerName(g_styles[player]);
    if (length > 0 && length < static_cast<int>(sizeof(line))) {
      length += std::snprintf(line + length, sizeof(line) - length, " player %u %s;", player + 1,
                              name != nullptr ? name : "none");
    }
  }
  std::fprintf(stderr, "%s\n", line);
}

bool LoneJoyCon(u32 set) {
  return !(set & HidNpadStyleTag_NpadJoyDual) &&
         (set & (HidNpadStyleTag_NpadJoyLeft | HidNpadStyleTag_NpadJoyRight));
}

}  // namespace

extern "C" {

bool KartPadMobileIsControllerConnected(unsigned int player) {
  if (player >= kPlayers) return false;
  Lock lock;
  EnsureReady();
  bool left = false;
  return UpdatePad(player, &left) >= 0;
}

bool KartPadMobileReadClassicInputForPlayer(
    unsigned int player, KartPadMobileClassicInputSnapshot* snapshot) {
  if (snapshot == nullptr) return false;
  *snapshot = {};
  if (player >= kPlayers) return false;
  Lock lock;
  EnsureReady();
  bool left = false;
  const int style = UpdatePad(player, &left);
  if (style < 0) return false;
  const PadState& pad = g_pads[player];
  const Mapping& mapping = g_mapping[player][style];
  const StyleInfo& info = kStyles[style];
  const u64 held = HeldInputs(padGetButtons(&pad), style, left);
  std::uint32_t buttons = 0, remote = 0;
  for (unsigned input = info.first; input < info.first + info.count; ++input) {
    if (held & (u64{1} << input)) {
      buttons |= kTargets[mapping.target[input]].button;
      remote |= kTargets[mapping.target[input]].remote;
    }
  }
  HidAnalogStickState stick;
  if (style == KARTPAD_INPUT_JOYCON_SIDEWAYS) {
    // libnx reports a right Joy-Con's stick as the right stick. HID gives it as the Joy-Con is
    // built (up = towards its top end) whatever the hold type, so it turns with the Joy-Con here:
    // anticlockwise for the left one, clockwise for the right one.
    const HidAnalogStickState raw = padGetStickPos(&pad, left ? 0 : 1);
    stick.x = left ? -raw.y : raw.y;
    stick.y = left ? raw.x : -raw.x;
  } else {
    stick = padGetStickPos(&pad, mapping.steer);
  }
  snapshot->buttons = buttons;
  snapshot->leftStickX = NormalizeStick(stick.x);
  snapshot->leftStickY = NormalizeStick(stick.y);
  snapshot->connected = 1;
  if (g_motion[player].on) {
    remote |= RemoteDpad(snapshot->leftStickX, snapshot->leftStickY);
    float* acc = snapshot->acc;  // level until the sensor reads
    ReadRemoteAcc(player, style, left, acc);
    const float flick = FlickG(g_motion[player], (remote & kShake) != 0);
    if (flick != 0.0f) {
      const float length = std::sqrt(acc[0] * acc[0] + acc[1] * acc[1] + acc[2] * acc[2]);
      for (int i = 0; i < 3; ++i) acc[i] -= acc[i] / length * flick;  // flick along "up"
    }
    snapshot->buttons = remote & ~kShake;
    snapshot->remote = 1;
  }
  return true;
}

bool KartPadMobileIsMotionRemote(unsigned int player) {
  if (player >= kPlayers) return false;
  Lock lock;
  EnsureReady();
  bool left = false;
  return UpdatePad(player, &left) >= 0 && g_motion[player].on;
}

// The system controller applet for players 1-4 (pairs, sideways Joy-Cons, Pro Controllers). Blocks
// until it closes. From the port menu, or at start when player 1 has no controller.
bool KartPadShowControllerApplet(void) {
  {
    Lock lock;
    EnsureReady();
    // Four players and the horizontal hold type before the applet starts: on the vertical one it
    // fails for two or more players in handheld mode (0x5D59).
    ConfigureHid();
  }
  HidLaControllerSupportArg arg;
  hidLaCreateControllerSupportArg(&arg);
  arg.hdr.player_count_min = 1;
  arg.hdr.player_count_max = kPlayers;
  arg.hdr.enable_permit_joy_dual = 1;
  arg.hdr.enable_identification_color = 1;
  arg.enable_explain_text = 1;
  for (unsigned player = 0; player < kPlayers; ++player) {
    arg.identification_color[player] = kPlayerColors[player];
    hidLaSetExplainText(&arg, kPlayerTexts[player], NpadOf(player));
  }
  HidLaControllerSupportResultInfo info{};
  const Result rc = hidLaShowControllerSupport(&info, &arg);
  std::fprintf(stderr, "[input] controller applet: rc=0x%x, %d player(s)\n", rc, int(info.player_count));
  Lock lock;
  ReassignPads("after the controller applet");
  return R_SUCCEEDED(rc);
}

// At start: the applet when player 1 has no controller (Joy-Cons detached and not yet assigned).
void KartPadEnsureControllerAtStart(void) {
  // HID reports what is connected a few frames after the configuration
  bool connected = false;
  for (int i = 0; i < 30 && !connected; ++i) {
    {
      Lock lock;
      EnsureReady();
      padUpdate(&g_pads[0]);
      connected = padIsConnected(&g_pads[0]);
    }
    if (!connected) svcSleepThread(16'000'000);
  }
  if (!connected) KartPadShowControllerApplet();
  Lock lock;
  g_configuredForGame = false;  // SDL starts later and configures one player: configure again then
}

const char* KartPadInputStyleName(int style) { return ValidStyle(style) ? kStyles[style].name : ""; }

int KartPadInputSourceCount(int style) { return ValidStyle(style) ? static_cast<int>(kStyles[style].count) : 0; }

const char* KartPadInputSourceName(int style, int source) {
  if (source < 0 || source >= KartPadInputSourceCount(style)) return "";
  return kInputs[kStyles[style].first + source].name;
}

int KartPadInputTargetCount(void) { return kTargetCount; }

const char* KartPadInputTargetName(int target) {
  return target >= 0 && target < kTargetCount ? kTargets[target].name : "";
}

const char* KartPadInputTargetUse(int target) {
  return target >= 0 && target < kTargetCount ? kTargets[target].use : "";
}

unsigned int KartPadInputTargetButton(int target) {
  return target >= 0 && target < kTargetCount ? kTargets[target].button : 0;
}

int KartPadInputGetTarget(unsigned int player, int style, int source) {
  if (player >= kPlayers || source < 0 || source >= KartPadInputSourceCount(style)) return kToNone;
  Lock lock;
  EnsureReady();
  return g_mapping[player][style].target[kStyles[style].first + source];
}

void KartPadInputSetTarget(unsigned int player, int style, int source, int target) {
  if (player >= kPlayers || source < 0 || source >= KartPadInputSourceCount(style) || target < 0 ||
      target >= kTargetCount) {
    return;
  }
  std::string text;
  {
    Lock lock;
    EnsureReady();
    g_mapping[player][style].target[kStyles[style].first + source] = static_cast<std::uint8_t>(target);
    text = MappingText();
  }
  SaveMapping(text);
}

int KartPadInputGetSteeringStick(unsigned int player, int style) {
  if (player >= kPlayers || !ValidStyle(style) || style == KARTPAD_INPUT_JOYCON_SIDEWAYS) return -1;
  Lock lock;
  EnsureReady();
  return g_mapping[player][style].steer;
}

void KartPadInputSetSteeringStick(unsigned int player, int style, int stick) {
  if (player >= kPlayers || !ValidStyle(style) || style == KARTPAD_INPUT_JOYCON_SIDEWAYS || stick < 0 || stick > 1) {
    return;
  }
  std::string text;
  {
    Lock lock;
    EnsureReady();
    g_mapping[player][style].steer = static_cast<std::uint8_t>(stick);
    text = MappingText();
  }
  SaveMapping(text);
}

int KartPadInputGetMotion(unsigned int player) {
  if (player >= kPlayers) return 0;
  Lock lock;
  EnsureReady();
  return g_motion[player].on ? 1 : 0;
}

void KartPadInputSetMotion(unsigned int player, int on) {
  if (player >= kPlayers) return;
  std::string text;
  {
    Lock lock;
    EnsureReady();
    g_motion[player].on = on != 0;
    text = MappingText();
  }
  SaveMapping(text);
}

int KartPadInputGetVibration(unsigned int player) {
  if (player >= kPlayers) return 0;
  Lock lock;
  EnsureReady();
  return g_motors[player].strength;
}

void KartPadInputSetVibration(unsigned int player, int strength) {
  if (player >= kPlayers || strength < 0 || strength >= kVibrationCount) return;
  std::string text;
  {
    Lock lock;
    EnsureReady();
    g_motors[player].strength = strength;
    g_motors[player].onUntil = armGetSystemTick() + armGetSystemTickFreq() / 4;
    text = MappingText();
  }
  leventSignal(&g_motorWake);
  SaveMapping(text);
}

// The game repeats "on" every frame, so half a second without it means the game stands still.
void KartPadSetMotor(unsigned int player, bool on) {
  if (player >= kPlayers) return;
  const u64 now = armGetSystemTick();
  const u64 before = g_motors[player].onUntil.exchange(on ? now + armGetSystemTickFreq() / 2 : 0);
  if (on && before <= now) leventSignal(&g_motorWake);
}

void KartPadStopMotors(void) {
  for (const Motor& motor : g_motors) SendVibration(motor, 0.0f);
}

void KartPadInputResetMapping(unsigned int player, int style) {
  if (player >= kPlayers || !ValidStyle(style)) return;
  std::string text;
  {
    Lock lock;
    EnsureReady();
    ResetMapping(g_mapping[player][style]);
    text = MappingText();
  }
  SaveMapping(text);
}

void KartPadInputCopyMappingToAllPlayers(unsigned int player, int style) {
  if (player >= kPlayers || !ValidStyle(style)) return;
  std::string text;
  {
    Lock lock;
    EnsureReady();
    for (unsigned other = 0; other < kPlayers; ++other) g_mapping[other][style] = g_mapping[player][style];
    text = MappingText();
  }
  SaveMapping(text);
}

int KartPadInputPlayerStyle(unsigned int player) {
  if (player >= kPlayers) return -1;
  Lock lock;
  EnsureReady();
  bool left = false;
  return UpdatePad(player, &left);
}

const char* KartPadInputPlayerController(unsigned int player) {
  if (player >= kPlayers) return nullptr;
  Lock lock;
  EnsureReady();
  bool left = false;
  UpdatePad(player, &left);
  return ControllerName(g_styles[player]);
}

unsigned long long KartPadInputHeldSources(unsigned int player, int style) {
  if (player >= kPlayers || !ValidStyle(style)) return 0;
  Lock lock;
  EnsureReady();
  bool left = false;
  if (UpdatePad(player, &left) != style) return 0;
  const u64 held = HeldInputs(padGetButtons(&g_pads[player]), style, left);
  return (held >> kStyles[style].first) & ((u64{1} << kStyles[style].count) - 1);
}

int KartPadInputSplitJoyCons(unsigned int player) {
  if (player >= kPlayers) return -1;
  Lock lock;
  EnsureReady();
  const HidNpadIdType id = NpadOf(player);
  if (!(hidGetNpadStyleSet(id) & HidNpadStyleTag_NpadJoyDual)) return -1;
  // Single assignment: the left Joy-Con keeps this npad, HID moves the right one to a free one.
  bool moved = false;
  HidNpadIdType dest = id;
  Result rc = hidSetNpadJoyAssignmentModeSingleWithDestination(id, HidNpadJoyDeviceType_Left, &moved, &dest);
  if (R_FAILED(rc)) {
    moved = false;
    rc = hidSetNpadJoyAssignmentModeSingle(id, HidNpadJoyDeviceType_Left);  // before 5.0.0
  }
  std::fprintf(stderr, "[input] split player %u's Joy-Cons: rc=0x%x, right Joy-Con to npad %d\n", player + 1, rc,
               moved ? int(dest) : -1);
  ReassignPads("after a Joy-Con split");
  if (R_FAILED(rc)) return -1;
  if (moved) return dest <= HidNpadIdType_No4 ? int(dest - HidNpadIdType_No1) : -1;
  // Without a destination: the first player that now has a right Joy-Con alone.
  for (unsigned other = 0; other < kPlayers; ++other) {
    const u32 set = hidGetNpadStyleSet(NpadOf(other));
    if (other != player && LoneJoyCon(set) && (set & HidNpadStyleTag_NpadJoyRight)) return int(other);
  }
  return -1;
}

int KartPadInputJoinJoyCons(unsigned int player) {
  if (player >= kPlayers) return -1;
  Lock lock;
  EnsureReady();
  const u32 mine = hidGetNpadStyleSet(NpadOf(player));
  if (!LoneJoyCon(mine)) return -1;
  const u32 partner = (mine & HidNpadStyleTag_NpadJoyLeft) ? HidNpadStyleTag_NpadJoyRight : HidNpadStyleTag_NpadJoyLeft;
  for (unsigned other = 0; other < kPlayers; ++other) {
    const u32 set = hidGetNpadStyleSet(NpadOf(other));
    if (other == player || !LoneJoyCon(set) || !(set & partner)) continue;
    Result rc = hidMergeSingleJoyAsDualJoy(NpadOf(player), NpadOf(other));
    if (R_FAILED(rc)) {
      // Joy-Cons in single assignment merge after both npads are back in dual assignment.
      hidSetNpadJoyAssignmentModeDual(NpadOf(player));
      hidSetNpadJoyAssignmentModeDual(NpadOf(other));
      rc = hidMergeSingleJoyAsDualJoy(NpadOf(player), NpadOf(other));
    }
    std::fprintf(stderr, "[input] join players %u and %u's Joy-Cons: rc=0x%x\n", player + 1, other + 1, rc);
    ReassignPads("after a Joy-Con join");
    return R_SUCCEEDED(rc) ? int(other) : -1;
  }
  return -1;
}

}  // extern "C"
