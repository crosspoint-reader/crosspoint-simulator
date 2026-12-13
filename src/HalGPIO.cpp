#include "HalGPIO.h"

#include <BoardConfig.h>
#include <GfxRenderer.h>
#include <SDL.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <regex>
#include <string>
#include <vector>

#include "HalDisplay.h"
#include "SimLog.h"
#include "SimulatorLifecycle.h"

// Defined in HalDisplay.cpp — set here so all SDL event polling lives in one
// place.
extern std::atomic<bool> quitRequested;
extern GfxRenderer renderer;
// Defined in HalDisplay.cpp: saves the next presented frame to `path`.
void scheduleSimulatorScreenshot(const std::string &path);

// Keyboard mapping:
//   BTN_BACK    (0) → Escape
//   BTN_CONFIRM (1) → Return
//   BTN_LEFT    (2) → Left arrow
//   BTN_RIGHT   (3) → Right arrow
//   BTN_UP      (4) → Up arrow
//   BTN_DOWN    (5) → Down arrow
//   BTN_POWER   (6) → P
//   Simulator sleep shortcut → S

static constexpr int NUM_BUTTONS = 7;
static constexpr SDL_Scancode SIMULATOR_SLEEP_SCANCODE = SDL_SCANCODE_S;
static constexpr SDL_Scancode HOME_KEY_SCANCODE = SDL_SCANCODE_H;
static constexpr SDL_Scancode SLIDE_SWITCH_SCANCODE = SDL_SCANCODE_T;
static constexpr int TOUCH_TAP_SLOP_PX = 28;
static constexpr int TOUCH_SWIPE_MIN_PX = 60;
static constexpr unsigned long TOUCH_SWIPE_MAX_MS = 700;
static constexpr unsigned long TOUCH_LONG_PRESS_MS = 500;
static constexpr unsigned long HOME_KEY_LONG_PRESS_MS = 700;

static const SDL_Scancode buttonScancode[NUM_BUTTONS] = {
    SDL_SCANCODE_ESCAPE, // BTN_BACK
    SDL_SCANCODE_RETURN, // BTN_CONFIRM
    SDL_SCANCODE_LEFT,   // BTN_LEFT
    SDL_SCANCODE_RIGHT,  // BTN_RIGHT
    SDL_SCANCODE_UP,     // BTN_UP
    SDL_SCANCODE_DOWN,   // BTN_DOWN
    SDL_SCANCODE_P,      // BTN_POWER
};

static bool pressedThisFrame[NUM_BUTTONS] = {};
static bool releasedThisFrame[NUM_BUTTONS] = {};
static unsigned long buttonPressTime[NUM_BUTTONS] = {};
static bool syntheticButtonDown[NUM_BUTTONS] = {};
static bool simulatorSleepRequested = false;
static bool coverButtonDown[NUM_BUTTONS] = {};
static bool capacitivePagePressedThisFrame = false;

namespace {

struct TouchState {
  bool down = false;
  bool pressedThisFrame = false;
  bool releasedThisFrame = false;
  bool movedBeyondTapSlop = false;
  bool longPressThisFrame = false;
  bool longPressFired = false;
  bool suppressed = false;
  bool activityThisFrame = false;
  float startNx = 0.0f;
  float startNy = 0.0f;
  float currentNx = 0.0f;
  float currentNy = 0.0f;
  unsigned long pressedAt = 0;
  unsigned long lastHeldMs = 0;
};

TouchState touchState;
bool homeKeyDown = false;
bool homeKeyPressedThisFrame = false;
bool homeKeyTappedThisFrame = false;
bool homeKeyLongPressedThisFrame = false;
bool homeKeyLongFired = false;
unsigned long homeKeyPressedAt = 0;
bool toggleSwitchOn = false;

void setToggleSwitch(bool on) {
  if (BoardConfig::ACTIVE.input.toggleSwitch < 0)
    return;
  toggleSwitchOn = on;
}

enum class SyntheticAction {
  KeyDown,
  KeyUp,
  CoverDown,
  CoverUp,
  TouchDown,
  TouchUp,
  HomeDown,
  HomeUp,
  SwitchOn,
  SwitchOff,
  Sleep,
  Quit,
  Wait,
  Screenshot
};

struct SyntheticEvent {
  unsigned long atMs;
  SyntheticAction action;
  int button = -1;
  float logicalNx = 0.0f;
  float logicalNy = 0.0f;
  bool handled = false;
  // Each WAIT starts a new segment; atMs counts from the segment start.
  size_t segment = 0;
  std::string text{}; // WAIT pattern or SHOT path
  std::regex pattern{};
  unsigned long waitingSinceMs = 0;
  unsigned long swipeDurationMs = 0;
  float swipeEndNx = 0.0f;
  float swipeEndNy = 0.0f;
};

std::vector<SyntheticEvent> syntheticEvents;
// The event list stays in place once initialized.
const SyntheticEvent *activeSwipe = nullptr;
bool syntheticEventsInitialized = false;
// millis() when each script segment started; segment 0 starts at boot.
std::vector<long> segmentStartMs;
// Start of the last scripted input, so WAIT also sees lines it caused.
unsigned long lastInputMs = 0;
unsigned long waitTimeoutMs = 30000;

float clamp01(float value) { return std::max(0.0f, std::min(1.0f, value)); }

bool isPortraitOrientation() {
  const auto o = renderer.getOrientation();
  return o == GfxRenderer::Portrait || o == GfxRenderer::PortraitInverted;
}

int orientedPanelWidth() {
  return isPortraitOrientation() ? HalDisplay::DISPLAY_HEIGHT
                                 : HalDisplay::DISPLAY_WIDTH;
}

int orientedPanelHeight() {
  return isPortraitOrientation() ? HalDisplay::DISPLAY_WIDTH
                                 : HalDisplay::DISPLAY_HEIGHT;
}

void logicalToPanelNormalized(float logicalNx, float logicalNy, float &panelNx,
                              float &panelNy) {
  const int logicalWidth = orientedPanelWidth();
  const int logicalHeight = orientedPanelHeight();
  const int lx = static_cast<int>(clamp01(logicalNx) *
                                  static_cast<float>(logicalWidth - 1));
  const int ly = static_cast<int>(clamp01(logicalNy) *
                                  static_cast<float>(logicalHeight - 1));

  int physicalX = 0;
  int physicalY = 0;
  switch (renderer.getOrientation()) {
  case GfxRenderer::Portrait:
    physicalX = ly;
    physicalY = HalDisplay::DISPLAY_HEIGHT - 1 - lx;
    break;
  case GfxRenderer::PortraitInverted:
    physicalX = HalDisplay::DISPLAY_WIDTH - 1 - ly;
    physicalY = lx;
    break;
  case GfxRenderer::LandscapeClockwise:
    physicalX = HalDisplay::DISPLAY_WIDTH - 1 - lx;
    physicalY = HalDisplay::DISPLAY_HEIGHT - 1 - ly;
    break;
  case GfxRenderer::LandscapeCounterClockwise:
  default:
    physicalX = lx;
    physicalY = ly;
    break;
  }

  panelNx = clamp01(static_cast<float>(physicalX) /
                    static_cast<float>(HalDisplay::DISPLAY_WIDTH - 1));
  panelNy = clamp01(static_cast<float>(physicalY) /
                    static_cast<float>(HalDisplay::DISPLAY_HEIGHT - 1));
}

void updateTouchMovement(float panelNx, float panelNy) {
  touchState.currentNx = panelNx;
  touchState.currentNy = panelNy;
  const float dx =
      (touchState.currentNx - touchState.startNx) * HalDisplay::DISPLAY_WIDTH;
  const float dy =
      (touchState.currentNy - touchState.startNy) * HalDisplay::DISPLAY_HEIGHT;
  if (std::abs(dx) > TOUCH_TAP_SLOP_PX || std::abs(dy) > TOUCH_TAP_SLOP_PX) {
    touchState.movedBeyondTapSlop = true;
  }
}

void beginTouch(float logicalNx, float logicalNy) {
  if (!BoardConfig::hasTouch())
    return;
  activeSwipe = nullptr;
  float panelNx = 0.0f;
  float panelNy = 0.0f;
  logicalToPanelNormalized(logicalNx, logicalNy, panelNx, panelNy);
  touchState.down = true;
  touchState.pressedThisFrame = true;
  touchState.activityThisFrame = true;
  touchState.movedBeyondTapSlop = false;
  touchState.longPressThisFrame = false;
  touchState.longPressFired = false;
  touchState.suppressed = false;
  touchState.startNx = panelNx;
  touchState.startNy = panelNy;
  touchState.currentNx = panelNx;
  touchState.currentNy = panelNy;
  touchState.pressedAt = SDL_GetTicks();
}

void moveTouch(float logicalNx, float logicalNy) {
  if (!touchState.down)
    return;
  float panelNx = 0.0f;
  float panelNy = 0.0f;
  logicalToPanelNormalized(logicalNx, logicalNy, panelNx, panelNy);
  updateTouchMovement(panelNx, panelNy);
}

void endTouch(float logicalNx, float logicalNy) {
  activeSwipe = nullptr;
  if (!touchState.down)
    return;
  moveTouch(logicalNx, logicalNy);
  touchState.down = false;
  touchState.releasedThisFrame = true;
  touchState.activityThisFrame = true;
  touchState.lastHeldMs = SDL_GetTicks() - touchState.pressedAt;
}

void updateTouchHold() {
  if (touchState.down && !touchState.movedBeyondTapSlop &&
      !touchState.longPressFired && !touchState.suppressed &&
      SDL_GetTicks() - touchState.pressedAt >= TOUCH_LONG_PRESS_MS) {
    touchState.longPressFired = true;
    touchState.longPressThisFrame = true;
  }
}

void beginHomeKey() {
  if (!BoardConfig::hasHomeKey() || homeKeyDown)
    return;
  homeKeyDown = true;
  homeKeyPressedThisFrame = true;
  homeKeyLongFired = false;
  homeKeyPressedAt = SDL_GetTicks();
}

void endHomeKey() {
  if (!homeKeyDown)
    return;
  if (!homeKeyLongFired &&
      SDL_GetTicks() - homeKeyPressedAt < HOME_KEY_LONG_PRESS_MS) {
    homeKeyTappedThisFrame = true;
  }
  homeKeyDown = false;
}

void updateHomeKeyHold() {
  if (homeKeyDown && !homeKeyLongFired &&
      SDL_GetTicks() - homeKeyPressedAt >= HOME_KEY_LONG_PRESS_MS) {
    homeKeyLongFired = true;
    homeKeyLongPressedThisFrame = true;
  }
}

bool parseTouchSpec(const std::string &detail, float &x1, float &y1, float &x2,
                    float &y2, unsigned long &duration, bool swipe) {
  unsigned parsedDuration = swipe ? 250 : 80;
  int parsed = 0;
  if (swipe) {
    parsed = std::sscanf(detail.c_str(), "%f,%f,%f,%f,%u", &x1, &y1, &x2, &y2,
                         &parsedDuration);
    if (parsed < 4)
      return false;
  } else {
    parsed = std::sscanf(detail.c_str(), "%f,%f,%u", &x1, &y1, &parsedDuration);
    if (parsed < 2)
      return false;
    x2 = x1;
    y2 = y1;
  }

  // Scripts normally use logical display pixels because those coordinates are
  // easy to read from UI layouts and screenshots. Preserve support for the
  // earlier 0.0-1.0 normalized form so existing local QA scripts keep working.
  const auto normalize = [](float value, int extent) {
    if (value >= 0.0f && value <= 1.0f)
      return value;
    return clamp01(value / static_cast<float>(std::max(1, extent - 1)));
  };
  const int logicalWidth = orientedPanelWidth();
  const int logicalHeight = orientedPanelHeight();
  x1 = normalize(x1, logicalWidth);
  y1 = normalize(y1, logicalHeight);
  x2 = normalize(x2, logicalWidth);
  y2 = normalize(y2, logicalHeight);
  duration = parsedDuration;
  return true;
}

void requestSimulatorSleep() {
  simulatorSleepRequested = true;
  // Current CrossPoint firmware sleeps on a held physical power button. Keep
  // the compatibility latch above for older consumers, and also drive the
  // current public HalGPIO state so the S shortcut follows the real firmware
  // sleep path.
  pressedThisFrame[HalGPIO::BTN_POWER] = true;
  syntheticButtonDown[HalGPIO::BTN_POWER] = true;
  buttonPressTime[HalGPIO::BTN_POWER] = SDL_GetTicks();
}

bool buttonAvailable(int button) {
  if (BoardConfig::isPicco())
    return button == HalGPIO::BTN_CONFIRM || button == HalGPIO::BTN_POWER ||
           button == HalGPIO::BTN_UP || button == HalGPIO::BTN_DOWN;
  if (BoardConfig::isEegoA4())
    return button == HalGPIO::BTN_POWER || button == HalGPIO::BTN_UP ||
           button == HalGPIO::BTN_DOWN;
  if (!BoardConfig::isMetalioEInk4() && !BoardConfig::isMetalioEInk4Plus())
    return true;
  // BOOT/POWER and the expander/cover page keys are the only button inputs.
  return button == HalGPIO::BTN_CONFIRM || button == HalGPIO::BTN_POWER ||
         button == HalGPIO::BTN_UP || button == HalGPIO::BTN_DOWN;
}

void beginCoverButton(int button) {
  if ((!BoardConfig::isMetalioEInk4() && !BoardConfig::isMetalioEInk4Plus()) ||
      coverButtonDown[button])
    return;
  coverButtonDown[button] = true;
  capacitivePagePressedThisFrame = true;
  if (!syntheticButtonDown[button] &&
      !SDL_GetKeyboardState(nullptr)[buttonScancode[button]]) {
    pressedThisFrame[button] = true;
    buttonPressTime[button] = SDL_GetTicks();
  }
}

void endCoverButton(int button) {
  if (!coverButtonDown[button])
    return;
  coverButtonDown[button] = false;
  if (!syntheticButtonDown[button] &&
      !SDL_GetKeyboardState(nullptr)[buttonScancode[button]])
    releasedThisFrame[button] = true;
}

std::string uppercase(std::string value) {
  std::transform(
      value.begin(), value.end(), value.begin(),
      [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  return value;
}

int namedButton(const std::string &name) {
  if (name == "ESCAPE" || name == "BACK")
    return HalGPIO::BTN_BACK;
  if (name == "RETURN" || name == "ENTER" || name == "CONFIRM")
    return HalGPIO::BTN_CONFIRM;
  if (name == "LEFT")
    return HalGPIO::BTN_LEFT;
  if (name == "RIGHT")
    return HalGPIO::BTN_RIGHT;
  if (name == "UP")
    return HalGPIO::BTN_UP;
  if (name == "DOWN")
    return HalGPIO::BTN_DOWN;
  if (name == "P" || name == "POWER")
    return HalGPIO::BTN_POWER;
  return -1;
}

void initializeSyntheticEvents() {
  if (syntheticEventsInitialized)
    return;
  syntheticEventsInitialized = true;

  const char *script = std::getenv("CROSSPOINT_SIM_INPUT_SCRIPT");
  if (!script || script[0] == '\0')
    return;

  if (const char *timeout = std::getenv("CROSSPOINT_SIM_WAIT_TIMEOUT_MS"))
    waitTimeoutMs = std::strtoul(timeout, nullptr, 10);

  const std::string spec(script);
  size_t segment = 0;
  size_t start = 0;
  while (start < spec.size()) {
    const size_t end = spec.find(';', start);
    const std::string item = spec.substr(
        start, end == std::string::npos ? std::string::npos : end - start);
    const size_t firstEvent = syntheticEvents.size();
    const size_t firstColon = item.find(':');
    const size_t secondColon = firstColon == std::string::npos
                                   ? std::string::npos
                                   : item.find(':', firstColon + 1);
    if (firstColon != std::string::npos) {
      const unsigned long atMs =
          std::strtoul(item.substr(0, firstColon).c_str(), nullptr, 10);
      const std::string key = uppercase(
          item.substr(firstColon + 1, secondColon == std::string::npos
                                          ? std::string::npos
                                          : secondColon - firstColon - 1));
      if (key == "SWITCH_ON" || key == "SWITCH_OFF") {
        syntheticEvents.push_back({atMs, key == "SWITCH_ON"
                                             ? SyntheticAction::SwitchOn
                                             : SyntheticAction::SwitchOff});
      } else if (key == "QUIT") {
        syntheticEvents.push_back({atMs, SyntheticAction::Quit});
      } else if ((key == "WAIT" || key == "SHOT") &&
                 secondColon != std::string::npos) {
        SyntheticEvent event{atMs, key == "WAIT" ? SyntheticAction::Wait
                                                 : SyntheticAction::Screenshot};
        event.text = item.substr(secondColon + 1);
        if (key == "WAIT") {
          try {
            event.pattern = std::regex(event.text);
          } catch (const std::regex_error &e) {
            std::fprintf(stderr, "[SIM] Bad WAIT pattern \"%s\": %s\n",
                         event.text.c_str(), e.what());
            SimulatorLifecycle::setExitCode(2);
            quitRequested.store(true);
          }
        }
        syntheticEvents.push_back(std::move(event));
      } else if (key == "S" || key == "SLEEP") {
        syntheticEvents.push_back({atMs, SyntheticAction::Sleep});
      } else if (key == "PREV" || key == "NEXT") {
        const int button = key == "PREV" ? HalGPIO::BTN_UP : HalGPIO::BTN_DOWN;
        const unsigned long holdMs =
            secondColon == std::string::npos
                ? 80
                : std::strtoul(item.substr(secondColon + 1).c_str(), nullptr,
                               10);
        syntheticEvents.push_back({atMs, SyntheticAction::CoverDown, button});
        syntheticEvents.push_back(
            {atMs + holdMs, SyntheticAction::CoverUp, button});
      } else if (key == "HOME") {
        const unsigned long holdMs =
            secondColon == std::string::npos
                ? 80
                : std::strtoul(item.substr(secondColon + 1).c_str(), nullptr,
                               10);
        syntheticEvents.push_back({atMs, SyntheticAction::HomeDown});
        syntheticEvents.push_back({atMs + holdMs, SyntheticAction::HomeUp});
      } else if ((key == "TAP" || key == "SWIPE") &&
                 secondColon != std::string::npos) {
        float x1 = 0.0f;
        float y1 = 0.0f;
        float x2 = 0.0f;
        float y2 = 0.0f;
        unsigned long duration = 0;
        const bool swipe = key == "SWIPE";
        if (parseTouchSpec(item.substr(secondColon + 1), x1, y1, x2, y2,
                           duration, swipe)) {
          SyntheticEvent touchDown{atMs, SyntheticAction::TouchDown, -1, x1,
                                   y1};
          if (swipe) {
            touchDown.swipeDurationMs = duration;
            touchDown.swipeEndNx = x2;
            touchDown.swipeEndNy = y2;
          }
          syntheticEvents.push_back(std::move(touchDown));
          syntheticEvents.push_back(
              {atMs + duration, SyntheticAction::TouchUp, -1, x2, y2});
        }
      } else {
        const int button = namedButton(key);
        if (button >= 0) {
          const unsigned long holdMs =
              secondColon == std::string::npos
                  ? 80
                  : std::strtoul(item.substr(secondColon + 1).c_str(), nullptr,
                                 10);
          syntheticEvents.push_back({atMs, SyntheticAction::KeyDown, button});
          syntheticEvents.push_back(
              {atMs + holdMs, SyntheticAction::KeyUp, button});
        }
      }
    }

    for (size_t i = firstEvent; i < syntheticEvents.size(); ++i) {
      syntheticEvents[i].segment = segment;
      if (syntheticEvents[i].action == SyntheticAction::Wait)
        ++segment;
    }

    if (end == std::string::npos)
      break;
    start = end + 1;
  }

  segmentStartMs.assign(segment + 1, -1);
  segmentStartMs[0] = 0;
  std::stable_sort(syntheticEvents.begin(), syntheticEvents.end(),
                   [](const SyntheticEvent &a, const SyntheticEvent &b) {
                     return a.segment != b.segment ? a.segment < b.segment
                                                   : a.atMs < b.atMs;
                   });
}

// True once a WAIT's pattern is seen; times out the run after waitTimeoutMs.
bool waitFinished(SyntheticEvent &event, unsigned long now) {
  std::string line;
  if (sim_log::findSince(lastInputMs, event.pattern, &line)) {
    std::fprintf(stderr, "[SIM] WAIT matched: %s\n", line.c_str());
    segmentStartMs[event.segment + 1] = static_cast<long>(now);
    return true;
  }
  if (event.waitingSinceMs == 0) {
    event.waitingSinceMs = now;
  } else if (now - event.waitingSinceMs > waitTimeoutMs) {
    std::fprintf(stderr, "[SIM] WAIT timed out after %lu ms: %s\n",
                 waitTimeoutMs, event.text.c_str());
    SimulatorLifecycle::setExitCode(1);
    quitRequested.store(true);
    return true;
  }
  return false;
}

void processSyntheticEvents() {
  initializeSyntheticEvents();
  const unsigned long now = millis();
  for (auto &event : syntheticEvents) {
    const long segmentStart = segmentStartMs[event.segment];
    if (event.handled || segmentStart < 0 ||
        static_cast<unsigned long>(segmentStart) + event.atMs > now)
      continue;
    if (event.action == SyntheticAction::Wait) {
      event.handled = waitFinished(event, now);
      continue;
    }
    event.handled = true;
    switch (event.action) {
    case SyntheticAction::KeyDown:
    case SyntheticAction::CoverDown:
    case SyntheticAction::TouchDown:
    case SyntheticAction::HomeDown:
    case SyntheticAction::SwitchOn:
    case SyntheticAction::SwitchOff:
    case SyntheticAction::Sleep:
      lastInputMs = now;
      break;
    default:
      break;
    }
    switch (event.action) {
    case SyntheticAction::KeyDown:
      if (!buttonAvailable(event.button))
        break;
      // Held-time calculations use SDL_GetTicks() for real keyboard events;
      // synthetic presses must use the same clock origin to avoid unsigned
      // underflow being mistaken for an immediate long press.
      if (!coverButtonDown[event.button]) {
        pressedThisFrame[event.button] = true;
        buttonPressTime[event.button] = SDL_GetTicks();
      }
      syntheticButtonDown[event.button] = true;
      break;
    case SyntheticAction::KeyUp:
      if (!buttonAvailable(event.button))
        break;
      if (!coverButtonDown[event.button])
        releasedThisFrame[event.button] = true;
      syntheticButtonDown[event.button] = false;
      break;
    case SyntheticAction::CoverDown:
      beginCoverButton(event.button);
      break;
    case SyntheticAction::CoverUp:
      endCoverButton(event.button);
      break;
    case SyntheticAction::TouchDown:
      beginTouch(event.logicalNx, event.logicalNy);
      if (touchState.down && event.swipeDurationMs > 0)
        activeSwipe = &event;
      break;
    case SyntheticAction::TouchUp:
      endTouch(event.logicalNx, event.logicalNy);
      break;
    case SyntheticAction::HomeDown:
      beginHomeKey();
      break;
    case SyntheticAction::HomeUp:
      endHomeKey();
      break;
    case SyntheticAction::SwitchOn:
      setToggleSwitch(true);
      break;
    case SyntheticAction::SwitchOff:
      setToggleSwitch(false);
      break;
    case SyntheticAction::Sleep:
      requestSimulatorSleep();
      break;
    case SyntheticAction::Quit:
      quitRequested.store(true);
      break;
    case SyntheticAction::Screenshot:
      scheduleSimulatorScreenshot(event.text);
      break;
    case SyntheticAction::Wait:
      break;
    }
  }
  if (activeSwipe) {
    const auto &swipe = *activeSwipe;
    const auto startedAt =
        static_cast<unsigned long>(segmentStartMs[swipe.segment]) + swipe.atMs;
    const float progress = static_cast<float>(now - startedAt) /
                           static_cast<float>(swipe.swipeDurationMs);
    moveTouch(std::lerp(swipe.logicalNx, swipe.swipeEndNx, progress),
              std::lerp(swipe.logicalNy, swipe.swipeEndNy, progress));
  }
}

} // namespace

static void clearButtonState() {
  for (int i = 0; i < NUM_BUTTONS; i++) {
    pressedThisFrame[i] = false;
    releasedThisFrame[i] = false;
    buttonPressTime[i] = 0;
    syntheticButtonDown[i] = false;
    coverButtonDown[i] = false;
  }
  touchState = {};
  activeSwipe = nullptr;
  homeKeyDown = false;
  homeKeyPressedThisFrame = false;
  homeKeyTappedThisFrame = false;
  homeKeyLongPressedThisFrame = false;
  homeKeyLongFired = false;
  homeKeyPressedAt = 0;
}

static int scancodeToButton(SDL_Scancode sc) {
  for (int i = 0; i < NUM_BUTTONS; i++) {
    if (buttonScancode[i] == sc)
      return i;
  }
  return -1;
}

void HalGPIO::begin() {
#if defined(SIMULATOR_DEVICE_PICCO)
  _deviceType = DeviceType::X4;
  BoardConfig::selectDevice(BoardConfig::Board::Picco);
#elif defined(SIMULATOR_DEVICE_EEGO_A4)
  _deviceType = DeviceType::X4;
  BoardConfig::selectDevice(BoardConfig::Board::EegoA4);
#elif defined(SIMULATOR_DEVICE_METALIO_EINK4)
  _deviceType = DeviceType::X4;
  BoardConfig::selectDevice(BoardConfig::Board::MetalioEInk4);
#elif defined(SIMULATOR_DEVICE_METALIO_EINK4_PLUS)
  _deviceType = DeviceType::X4;
  BoardConfig::selectDevice(BoardConfig::Board::MetalioEInk4Plus);
#elif defined(SIMULATOR_DEVICE_PAPERMONO)
  _deviceType = DeviceType::X4;
  BoardConfig::selectDevice(BoardConfig::Board::PaperMono);
#elif defined(SIMULATOR_DEVICE_STICKY)
  // The firmware's non-C3 path leaves the legacy device discriminator on X4;
  // BoardConfig carries the actual Sticky identity and capabilities.
  _deviceType = DeviceType::X4;
  BoardConfig::selectDevice(BoardConfig::Board::Sticky);
#elif defined(SIMULATOR_DEVICE_X4_PRO)
  _deviceType = DeviceType::X4;
  BoardConfig::selectDevice(BoardConfig::Board::XteinkX4Pro);
#elif defined(SIMULATOR_DEVICE_X4_CLASSIC)
  _deviceType = DeviceType::X4;
  BoardConfig::selectDevice(BoardConfig::Board::XteinkX4Classic);
#elif defined(SIMULATOR_DEVICE_X3)
  _deviceType = DeviceType::X3;
#if defined(SIMULATOR_DISPLAY_UC8279)
  BoardConfig::selectDevice(BoardConfig::Board::XteinkX3Uc8279);
#else
  BoardConfig::selectDevice(BoardConfig::Board::XteinkX3);
#endif
#else
  _deviceType = DeviceType::X4;
  BoardConfig::selectDevice(BoardConfig::Board::XteinkX4);
#endif
  const char *position = std::getenv("CROSSPOINT_SIM_SLIDE_SWITCH");
  toggleSwitchOn = false;
  setToggleSwitch(position && std::strcmp(position, "on") == 0);
  // A key a script presses at 0 ms is held at power-on, so setup() sees it
  // the way the device sees a held button (Back skips reopening the book).
  processSyntheticEvents();
}

bool HalGPIO::isXteinkDevice() const {
  // Match the firmware helper's narrower meaning: the runtime-detected C3
  // X3/X4 pair. X4 Pro and X4 Classic use their own S3 board profiles.
  return BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX3 ||
         BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX3Uc8279 ||
         BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX4;
}

bool HalGPIO::hasEdgeSideButtons() const {
  return BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX3 ||
         BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX3Uc8279 ||
         BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX4Pro ||
         BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX4Classic;
}

void HalGPIO::beginFrame() {
  // Clear the press/release edge latches once per frame. See update() for why
  // this is deliberately separate from the SDL poll.
  for (int i = 0; i < NUM_BUTTONS; i++) {
    pressedThisFrame[i] = false;
    releasedThisFrame[i] = false;
  }
  capacitivePagePressedThisFrame = false;
  touchState.pressedThisFrame = false;
  touchState.releasedThisFrame = false;
  touchState.activityThisFrame = false;
  touchState.longPressThisFrame = false;
  homeKeyPressedThisFrame = false;
  homeKeyTappedThisFrame = false;
  homeKeyLongPressedThisFrame = false;
}

void HalGPIO::update() {
  // Per-frame press/release edges are intentionally NOT cleared here; that
  // happens once per frame in beginFrame(). The firmware calls update() several
  // times within a single frame (e.g. CrossPointWebServerActivity polls input
  // between handleClient() bursts, on top of the top-of-loop gpio.update() in
  // main.cpp). If edges were cleared on every update(), a key press drained by
  // an earlier update() would be wiped before a later update()'s wasPressed()
  // check could observe it — which made Back/Exit require repeated presses.
  // Latching edges for the whole frame keeps wasPressed() stable across all
  // update() calls in that frame, matching the on-device InputManager.

  // HalGPIO owns all SDL event polling so keyboard and quit events are never
  // split between two callers (HalDisplay::presentIfNeeded only renders).
  SDL_Event e;
  while (SDL_PollEvent(&e) != 0) {
    if (e.type == SDL_QUIT) {
      quitRequested.store(true);
    } else if (e.type == SDL_KEYDOWN && !e.key.repeat) {
      if (e.key.keysym.scancode == SLIDE_SWITCH_SCANCODE) {
        setToggleSwitch(!toggleSwitchOn);
        continue;
      }
      if (e.key.keysym.scancode == SDL_SCANCODE_PAGEUP ||
          e.key.keysym.scancode == SDL_SCANCODE_PAGEDOWN) {
        beginCoverButton(
            e.key.keysym.scancode == SDL_SCANCODE_PAGEUP ? BTN_UP : BTN_DOWN);
        continue;
      }
      if (e.key.keysym.scancode == HOME_KEY_SCANCODE) {
        beginHomeKey();
        continue;
      }
      if (e.key.keysym.scancode == SIMULATOR_SLEEP_SCANCODE) {
        requestSimulatorSleep();
        continue;
      }
      int btn = scancodeToButton(e.key.keysym.scancode);
      if (btn >= 0 && buttonAvailable(btn)) {
        if (!coverButtonDown[btn]) {
          pressedThisFrame[btn] = true;
          buttonPressTime[btn] = SDL_GetTicks();
        }
      }
    } else if (e.type == SDL_KEYUP) {
      if (e.key.keysym.scancode == SDL_SCANCODE_PAGEUP ||
          e.key.keysym.scancode == SDL_SCANCODE_PAGEDOWN) {
        endCoverButton(e.key.keysym.scancode == SDL_SCANCODE_PAGEUP ? BTN_UP
                                                                    : BTN_DOWN);
        continue;
      }
      if (e.key.keysym.scancode == HOME_KEY_SCANCODE) {
        endHomeKey();
        continue;
      }
      int btn = scancodeToButton(e.key.keysym.scancode);
      if (btn >= 0 && buttonAvailable(btn)) {
        if (!coverButtonDown[btn])
          releasedThisFrame[btn] = true;
      }
    } else if (e.type == SDL_MOUSEBUTTONDOWN &&
               e.button.button == SDL_BUTTON_LEFT) {
      const float logicalNx =
          static_cast<float>(e.button.x) /
          std::max(1, orientedPanelWidth() - 1);
      const float logicalNy =
          static_cast<float>(e.button.y) /
          std::max(1, orientedPanelHeight() - 1);
      beginTouch(logicalNx, logicalNy);
    } else if (e.type == SDL_MOUSEMOTION && touchState.down) {
      const float logicalNx =
          static_cast<float>(e.motion.x) /
          std::max(1, orientedPanelWidth() - 1);
      const float logicalNy =
          static_cast<float>(e.motion.y) /
          std::max(1, orientedPanelHeight() - 1);
      moveTouch(logicalNx, logicalNy);
    } else if (e.type == SDL_MOUSEBUTTONUP &&
               e.button.button == SDL_BUTTON_LEFT) {
      const float logicalNx =
          static_cast<float>(e.button.x) /
          std::max(1, orientedPanelWidth() - 1);
      const float logicalNy =
          static_cast<float>(e.button.y) /
          std::max(1, orientedPanelHeight() - 1);
      endTouch(logicalNx, logicalNy);
    }
  }
  processSyntheticEvents();
  updateTouchHold();
  updateHomeKeyHold();
}

bool HalGPIO::isPressed(uint8_t buttonIndex) const {
  if (buttonIndex >= NUM_BUTTONS || !buttonAvailable(buttonIndex))
    return false;
  const uint8_t *state = SDL_GetKeyboardState(NULL);
  return state[buttonScancode[buttonIndex]] ||
         syntheticButtonDown[buttonIndex] || coverButtonDown[buttonIndex];
}

bool HalGPIO::rawInputActive() {
  for (uint8_t button = 0; button < NUM_BUTTONS; ++button) {
    if (isPressed(button)) return true;
  }
  return touchState.down || homeKeyDown;
}

bool HalGPIO::wasPressed(uint8_t buttonIndex) const {
  if (buttonIndex >= NUM_BUTTONS || !buttonAvailable(buttonIndex))
    return false;
  return pressedThisFrame[buttonIndex];
}

bool HalGPIO::wasReleased(uint8_t buttonIndex) const {
  if (buttonIndex >= NUM_BUTTONS || !buttonAvailable(buttonIndex))
    return false;
  return releasedThisFrame[buttonIndex];
}

bool HalGPIO::wasAnyPressed() const {
  for (int i = 0; i < NUM_BUTTONS; i++) {
    if (pressedThisFrame[i])
      return true;
  }
  return false;
}

bool HalGPIO::wasAnyReleased() const {
  for (int i = 0; i < NUM_BUTTONS; i++) {
    if (releasedThisFrame[i])
      return true;
  }
  return false;
}

unsigned long HalGPIO::getHeldTime() const {
  // Return the longest held time among all currently pressed buttons
  unsigned long now = SDL_GetTicks();
  unsigned long maxHeld = 0;
  const uint8_t *state = SDL_GetKeyboardState(NULL);
  for (int i = 0; i < NUM_BUTTONS; i++) {
    if (buttonAvailable(i) &&
        (state[buttonScancode[i]] || syntheticButtonDown[i] ||
         coverButtonDown[i]) &&
        buttonPressTime[i] > 0) {
      unsigned long held = now - buttonPressTime[i];
      if (held > maxHeld)
        maxHeld = held;
    }
  }
  return maxHeld;
}

unsigned long HalGPIO::getPowerButtonHeldTime() const {
  const uint8_t *state = SDL_GetKeyboardState(NULL);
  if ((!state[buttonScancode[BTN_POWER]] && !syntheticButtonDown[BTN_POWER]) ||
      buttonPressTime[BTN_POWER] == 0)
    return 0;
  return SDL_GetTicks() - buttonPressTime[BTN_POWER];
}

bool HalGPIO::wasCapacitivePagePressed() const {
  return capacitivePagePressedThisFrame;
}

bool HalGPIO::isCapacitivePagePressed(uint8_t buttonIndex) const {
  return buttonIndex < NUM_BUTTONS && coverButtonDown[buttonIndex];
}

bool HalGPIO::hasTouch() const { return BoardConfig::hasTouch(); }

bool HalGPIO::hasHomeKey() const { return BoardConfig::hasHomeKey(); }

bool HalGPIO::hasToggleSwitch() const {
  return BoardConfig::ACTIVE.input.toggleSwitch >= 0;
}

bool HalGPIO::isToggleSwitchOn() const {
  return hasToggleSwitch() && toggleSwitchOn;
}

bool HalGPIO::wasHomeKeyPressed() const { return homeKeyPressedThisFrame; }

bool HalGPIO::wasHomeKeyTapped() const { return homeKeyTappedThisFrame; }

bool HalGPIO::wasHomeKeyLongPressed() const {
  return homeKeyLongPressedThisFrame;
}

bool HalGPIO::wasTouchTap(float &nx, float &ny) const {
  if (!touchState.releasedThisFrame || touchState.movedBeyondTapSlop ||
      touchState.suppressed)
    return false;
  nx = touchState.startNx;
  ny = touchState.startNy;
  return true;
}

bool HalGPIO::wasTouchDown(float &nx, float &ny) const {
  if (!touchState.pressedThisFrame)
    return false;
  nx = touchState.startNx;
  ny = touchState.startNy;
  return true;
}

bool HalGPIO::wasTouchReleased() const { return touchState.releasedThisFrame; }

bool HalGPIO::wasTouchReleasedAt(float &nx, float &ny) const {
  if (!wasTouchReleased())
    return false;
  nx = touchState.currentNx;
  ny = touchState.currentNy;
  return true;
}

bool HalGPIO::isTouchTapCandidate(float &nx, float &ny,
                                  unsigned long &heldMs) const {
  if (!touchState.down || touchState.movedBeyondTapSlop ||
      touchState.suppressed) {
    heldMs = 0;
    return false;
  }
  nx = touchState.startNx;
  ny = touchState.startNy;
  heldMs = SDL_GetTicks() - touchState.pressedAt;
  return true;
}

bool HalGPIO::isTouchHeldAt(float &nx, float &ny) const {
  if (!touchState.down || touchState.suppressed)
    return false;
  nx = touchState.currentNx;
  ny = touchState.currentNy;
  return true;
}

bool HalGPIO::wasTouchLongPress(float &nx, float &ny) const {
  if (!touchState.longPressThisFrame || touchState.suppressed)
    return false;
  nx = touchState.startNx;
  ny = touchState.startNy;
  return true;
}

void HalGPIO::suppressTouchContact() {
  if (touchState.down || touchState.releasedThisFrame)
    touchState.suppressed = true;
}

unsigned long HalGPIO::lastTouchHeldMs() const { return touchState.lastHeldMs; }

bool HalGPIO::wasSwipe(float &nxStart, float &nyStart, float &nxEnd,
                       float &nyEnd) const {
  if (!touchState.releasedThisFrame || touchState.suppressed ||
      touchState.lastHeldMs > TOUCH_SWIPE_MAX_MS)
    return false;
  const float dx =
      (touchState.currentNx - touchState.startNx) * HalDisplay::DISPLAY_WIDTH;
  const float dy =
      (touchState.currentNy - touchState.startNy) * HalDisplay::DISPLAY_HEIGHT;
  if (std::abs(dx) < TOUCH_SWIPE_MIN_PX && std::abs(dy) < TOUCH_SWIPE_MIN_PX)
    return false;
  nxStart = touchState.startNx;
  nyStart = touchState.startNy;
  nxEnd = touchState.currentNx;
  nyEnd = touchState.currentNy;
  return true;
}

bool HalGPIO::wasTouchActivity() const { return touchState.activityThisFrame; }
void HalGPIO::setSharedConfirmPowerShortPressEmitsPower(bool /*enabled*/) {}

bool HalGPIO::consumeSimulatorSleepRequest() {
  const bool requested = simulatorSleepRequested;
  simulatorSleepRequested = false;
  return requested;
}

HalGPIO::WakeupReason HalGPIO::getWakeupReason() const {
  if (SimulatorLifecycle::consumeWakeReason() ==
      SimulatorLifecycle::WakeReason::PowerButton) {
    return WakeupReason::PowerButton;
  }
  return WakeupReason::Other;
}
bool HalGPIO::isUsbConnected() const { return true; }
bool HalGPIO::wasUsbStateChanged() const { return false; }
void HalGPIO::startDeepSleep() {
  clearButtonState();

  while (true) {
    processSyntheticEvents();
    if (quitRequested.load())
      return;
    for (int button = 0; button < NUM_BUTTONS; button++) {
      if (syntheticButtonDown[button]) {
        clearButtonState();
        SimulatorLifecycle::rebootAsPowerWake();
      }
    }

    SDL_Event e;
    while (SDL_PollEvent(&e) != 0) {
      if (e.type == SDL_QUIT) {
        quitRequested.store(true);
        return;
      }

      if (e.type == SDL_KEYDOWN && !e.key.repeat &&
          e.key.keysym.scancode == SLIDE_SWITCH_SCANCODE) {
        setToggleSwitch(!toggleSwitchOn);
        continue;
      }

      if (e.type == SDL_KEYDOWN && !e.key.repeat &&
          scancodeToButton(e.key.keysym.scancode) >= 0 &&
          buttonAvailable(scancodeToButton(e.key.keysym.scancode))) {
        clearButtonState();
        SimulatorLifecycle::rebootAsPowerWake();
      }
    }

    SDL_Delay(10);
  }
}
bool HalGPIO::verifyPowerButtonWakeup(unsigned long) { return true; }

HalGPIO gpio;
