#include "AimAssist.hpp"

#include <android/log.h>

#include "AntiBot.hpp"
#include "DiagLog.hpp"
#include "Esp.hpp"

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <random>

#include "GameEcs.hpp"
#include "Memory.hpp"
#include "Offsets.hpp"
#include "CombatState.hpp"

namespace aimbot {
namespace {

constexpr const char *kTag = "AimAssist";
constexpr float kPi = 3.14159265358979323846f;
constexpr float kRadToDeg = 180.0f / kPi;
constexpr float kDegToRad = kPi / 180.0f;
constexpr float kMaxDt = 0.05f;
// Vanilla Bedrock attack reach is 3.0 blocks from the eyes.
constexpr float kVanillaAttackReach = 3.0f;
// v42: exactly vanilla reach. The target's horizontal center may be up to
// 3.0 blocks away, and the attack ray/hit point are limited to 3.0 with a
// 1 cm float guard. Attacks beyond 3.0 are never generated, regardless of
// the AimAssist tracking range. Both the committed and live rotation rays
// must hit the real hitbox, which keeps manual-like 3.0 hits and TriggerBot
// hits aligned with the server view (no rotation/range desync).
constexpr float kSafeAttackReach = kVanillaAttackReach - 0.01f;
constexpr float kSafeAttackCenterXZ = kVanillaAttackReach;

float clampf(float value, float minValue, float maxValue) {
  return std::max(minValue, std::min(maxValue, value));
}

// v40: 0 at vanilla reach (3 blocks), 1 at 5+ blocks. Used only by AimAssist
// to make out-of-reach targets much less machine-like than close combat.
// Stable block-distance metric: horizontal distance between player feet.
// Vertical motion (jumping, crouching, stairs) must not shrink/grow or reset
// the configured range; exactly settings.range is honored in XZ.
float horizontalRangeXZ(const Vec3 &a, const Vec3 &b) {
  const float dx = a.x - b.x;
  const float dz = a.z - b.z;
  return std::sqrt(dx * dx + dz * dz);
}

float farRangeT(float distance) {
  return clampf((distance - kVanillaAttackReach) / 2.0f, 0.0f, 1.0f);
}


float softLimitPositive(float value, float limit, float kneeFraction = 0.86f) {
  if (limit <= 1.0e-6f) return 0.0f;
  const float x = std::max(0.0f, value);
  const float knee = limit * kneeFraction;
  if (x <= knee) return x;
  const float room = std::max(1.0e-6f, limit - knee);
  return knee + room * (1.0f - std::exp(-(x - knee) / room));
}

float softLimitDelta(float value, float negLimit, float posLimit) {
  if (value >= 0.0f) {
    return softLimitPositive(value, std::max(0.0f, posLimit), 0.78f);
  }
  return -softLimitPositive(-value, std::max(0.0f, negLimit), 0.78f);
}

uint64_t mixSelectionBits(uint64_t x) {
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}

float selectionUnit(uint64_t key) {
  return static_cast<float>((mixSelectionBits(key) >> 40) & 0xFFFFFFu) /
         16777215.0f;
}

float selectionGauss(uint64_t key) {
  const float u = selectionUnit(key ^ 0x243f6a8885a308d3ULL) +
                  selectionUnit(key ^ 0x13198a2e03707344ULL) +
                  selectionUnit(key ^ 0xa4093822299f31d0ULL) +
                  selectionUnit(key ^ 0x082efa98ec4e6c89ULL) - 2.0f;
  return u * 1.7320508f;
}

int64_t monotonicMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

float normalizeYaw(float yaw) {
  yaw = std::fmod(yaw + 180.0f, 360.0f);
  if (yaw < 0.0f) yaw += 360.0f;
  return yaw - 180.0f;
}

float shortestDelta(float current, float target) {
  return std::fmod(target - current + 540.0f, 360.0f) - 180.0f;
}

int64_t nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Направление взгляда из углов Bedrock: pitch < 0 — вверх, yaw > 0 — вправо.
Vec3 directionFromAngles(const ViewAngles &view) {
  const float yaw = view.yaw * kDegToRad;
  const float pitch = view.pitch * kDegToRad;
  const float cp = std::cos(pitch);
  Vec3 dir{};
  dir.x = -std::sin(yaw) * cp;
  dir.y = -std::sin(pitch);
  dir.z = std::cos(yaw) * cp;
  return dir;
}

// Пересечение луча с AABB (slab method). Возвращает ближайшее t в [0, maxT].
bool rayIntersectsAabb(const Vec3 &origin, const Vec3 &dir, const Aabb &box,
                       float maxT, float &hitT) {
  float tMin = 0.0f;
  float tMax = maxT;
  const float o[3] = {origin.x, origin.y, origin.z};
  const float d[3] = {dir.x, dir.y, dir.z};
  const float lo[3] = {box.min.x, box.min.y, box.min.z};
  const float hi[3] = {box.max.x, box.max.y, box.max.z};

  for (int axis = 0; axis < 3; ++axis) {
    if (std::fabs(d[axis]) < 1e-6f) {
      if (o[axis] < lo[axis] || o[axis] > hi[axis]) return false;
      continue;
    }
    const float inv = 1.0f / d[axis];
    float t1 = (lo[axis] - o[axis]) * inv;
    float t2 = (hi[axis] - o[axis]) * inv;
    if (t1 > t2) std::swap(t1, t2);
    if (t1 > tMin) tMin = t1;
    if (t2 < tMax) tMax = t2;
    if (tMin > tMax) return false;
  }

  hitT = tMin;
  return tMin <= maxT;
}

// Full entry/exit interval of a ray against an AABB. Used to pick an attack
// point that stays exactly on the committed auth-input ray instead of being
// nudged sideways into the box (which desyncs hit position from the rotation
// the server actually received).
bool rayBoxInterval(const Vec3 &origin, const Vec3 &dir, const Aabb &box,
                    float &tIn, float &tOut) {
  tIn = -1.0e30f;
  tOut = 1.0e30f;
  const float o[3] = {origin.x, origin.y, origin.z};
  const float d[3] = {dir.x, dir.y, dir.z};
  const float lo[3] = {box.min.x, box.min.y, box.min.z};
  const float hi[3] = {box.max.x, box.max.y, box.max.z};

  for (int axis = 0; axis < 3; ++axis) {
    if (std::fabs(d[axis]) < 1e-6f) {
      if (o[axis] < lo[axis] || o[axis] > hi[axis]) return false;
      continue;
    }
    const float inv = 1.0f / d[axis];
    float t1 = (lo[axis] - o[axis]) * inv;
    float t2 = (hi[axis] - o[axis]) * inv;
    if (t1 > t2) std::swap(t1, t2);
    if (t1 > tIn) tIn = t1;
    if (t2 < tOut) tOut = t2;
    if (tIn > tOut) return false;
  }
  return tOut > 0.0f;
}


} // namespace

AimAssist &AimAssist::instance() {
  static AimAssist module;
  return module;
}

// ============================================================
// ModuleBase
// ============================================================
void AimAssist::onEnable() {
  m_hasLocal = false;
  m_velYaw = 0.0f;
  m_velPitch = 0.0f;
  m_target = {};
  m_targetHistory.clear();
  m_historyActor = nullptr;
  m_stickyLeft = 0;
  m_targetGrace = 0;
  m_targetGraceDraw = 0;
  m_frameCounter = 0;
  m_lastStepYaw = 0.0f;
  m_lastStepPitch = 0.0f;
  m_lastDelta = 0.0f;
  m_lastFactor = 0.0f;
  m_deadzoneHit = false;
  m_aimEngageAtMs = 0;
  m_targetLockMs = 0;
  m_lastAimActor = nullptr;
  m_manualHoldActive = false;
  m_jitterYaw = 0.0f;
  m_jitterPitch = 0.0f;
  m_lastSwitchMs = 0;
  m_triggerDelayForTargetMs = 0;
  m_fatigueScale = 1.0f;
  m_nextFatigueMs = 0;
  m_fatigueUntilMs = 0;
  m_tickAccumYaw = 0.0f;
  m_tickAccumPitch = 0.0f;
  m_lastTickYaw = 0.0f;
  m_lastTickPitch = 0.0f;
  m_prevTickDeltaDeg = 0.0f;
  m_haveTickSample = false;
  m_lastNetTickMs = 0;
  m_serverViewSinceMs = 0;
  m_flickTicksLeft = 0;
  m_haveEyeSample = false;
  m_lastEyeY = 0.0f;
  m_lastEyeMs = 0;
  m_vertVel = 0.0f;
  m_fallingSinceMs = 0;
  resetHumanProfile();
  m_fastAimTurnApplied = false;
  // Per-session reseed from entropy + clock + address + stack: a fixed seed
  // (and the old 31-bit LCG) gave an identical, low-dimensional noise trace
  // every launch, which long-session ML can fingerprint.
  std::random_device rd;
  uint64_t seed =
      static_cast<uint64_t>(
          std::chrono::high_resolution_clock::now().time_since_epoch().count()) ^
      (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd()) ^
      (reinterpret_cast<uintptr_t>(this) * 0x9E3779B97F4A7C15ULL);
  int stackProbe = 0;
  seed ^= reinterpret_cast<uintptr_t>(&stackProbe) * 0xBF58476D1CE4E5B9ULL;
  m_rng.seed(seed);
  resetSessionProfile();
  m_faAuthSeqSeen = m_authCommitSeq.load(std::memory_order_acquire);
  m_onTarget.store(false, std::memory_order_release);
  // Release-публикация после сброса состояния: render-поток увидит
  // согласованные поля, а не полу-инициализированные.
  m_enabled.store(true, std::memory_order_release);
  // Fast aim стартует разворот в тот же кадр, без ожидания тика поиска.
  const Settings bootSettings = getSettings();
  if (bootSettings.fastAim) {
    void *player = m_bridge.getLocalPlayer();
    if (player) findTargetInternal(player, bootSettings);
  }
  aimbot::diagLog(kTag, "module enabled");
}

void AimAssist::onDisable() {
  m_enabled.store(false, std::memory_order_release);
  m_bridge.setSilentAim(false, 0.0f, 0.0f);
  kaReset();
  clearTarget();
  m_velYaw = 0.0f;
  m_velPitch = 0.0f;
  m_onTarget.store(false, std::memory_order_release);
  aimbot::diagLog(kTag, "module disabled");
}

void AimAssist::onTick() { updateNetwork(); }

void AimAssist::onRender(float dt) { updateVisual(dt); }

void AimAssist::onConfigLoad() {
  // Здесь можно вызвать конфиг-систему клиента.
  // В текущем APK настройки приходят через setRange/setStrength/setLegitMode.
  m_hasLocal = false;
  m_velYaw = 0.0f;
  m_velPitch = 0.0f;
  kaReset();
  clearTarget();
}

// ============================================================
// Настройки
// ============================================================
Settings AimAssist::getSettings() const {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  return m_settings;
}

void AimAssist::setSettings(const Settings &settings) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings = settings;
}

void AimAssist::setEnabled(bool enabled) {
  {
    std::lock_guard<std::mutex> lock(m_settingsMutex);
    m_settings.enabled = enabled;
  }
  if (enabled) {
    onEnable();
  } else {
    onDisable();
  }
}

bool AimAssist::isEnabled() const {
  return m_enabled.load(std::memory_order_acquire);
}

void AimAssist::setRange(float range) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.range = clampf(range, 3.0f, 20.0f);
}

void AimAssist::setStrength(float strength) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.strength = clampf(strength, 0.0f, 100.0f);
}

void AimAssist::setFov(float fovDeg) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.fovDeg = clampf(fovDeg, 1.0f, 360.0f);
}

void AimAssist::setWallCheck(bool enabled) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.visibleCheck = enabled;
}

void AimAssist::setIgnoreInvisible(bool enabled) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.ignoreInvisible = enabled;
}

void AimAssist::setTargetPlayers(bool enabled) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.targetPlayers = enabled;
}

void AimAssist::setTargetMobs(bool enabled) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.targetMobs = enabled;
}

void AimAssist::setTriggerTargetPlayers(bool enabled) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.triggerTargetPlayers = enabled;
}

void AimAssist::setTriggerTargetMobs(bool enabled) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.triggerTargetMobs = enabled;
}

void AimAssist::setBodyPart(int bodyPart) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  switch (std::max(0, std::min(4, bodyPart))) {
  case 1:
    m_settings.targetBone = TargetBone::Chest;
    break;
  case 2:
    m_settings.targetBone = TargetBone::Legs;
    break;
  case 3:
    m_settings.targetBone = TargetBone::UpperChest;
    break;
  case 4:
    m_settings.targetBone = TargetBone::LowerChest;
    break;
  default:
    m_settings.targetBone = TargetBone::Head;
    break;
  }
}

void AimAssist::setMaxSpeed(float degPerSecond) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.maxDegPerSecond = clampf(degPerSecond, 60.0f, 2000.0f);
}

void AimAssist::setSmoothing(float speed) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.smoothingSpeed = clampf(speed, 1.0f, 60.0f);
}

void AimAssist::setAcceleration(float degPerSecond2) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.maxAccelDegPerSecond2 = clampf(degPerSecond2, 100.0f, 12000.0f);
}

void AimAssist::setDeadzone(float deg) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.deadzoneDeg = clampf(deg, 0.0f, 5.0f);
}

void AimAssist::setFullSpeedRange(float deg) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.fullSpeedRangeDeg = clampf(deg, 1.0f, 90.0f);
}

void AimAssist::setStickyTicks(int ticks) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.stickyTicks = std::max(0, std::min(40, ticks));
}

void AimAssist::setTargetLock(bool enabled) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.targetLock = enabled;
  if (!enabled) {
    m_stickyLeft = 0;
  }
}

void AimAssist::setFastAim(bool enabled) {
  {
    std::lock_guard<std::mutex> lock(m_settingsMutex);
    m_settings.fastAim = enabled;
    if (enabled) {
      m_settings.targetPriority = TargetPriority::Angle;
    }
  }
  if (enabled && m_enabled.load(std::memory_order_acquire)) {
    // Не ждём следующего кадра: захватываем цель сразу.
    void *player = m_bridge.getLocalPlayer();
    if (player) findTargetInternal(player, getSettings());
  }
}

void AimAssist::setFastAimTime(float timeMs) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.fastAimTimeMs = clampf(timeMs, 20.0f, 200.0f);
}

void AimAssist::setFastAimMaxSpeed(float degPerSecond) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.fastAimMaxSpeed = clampf(degPerSecond, 120.0f, 4000.0f);
}

void AimAssist::setTargetGrace(int frames) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.targetGraceFrames = std::max(0, std::min(60, frames));
}

void AimAssist::setPreferClosest(bool preferClosest) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.targetPriority = preferClosest ? TargetPriority::Distance
                                            : TargetPriority::Angle;
}

void AimAssist::setLegitMode(bool legit) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.legit = legit;
  if (legit) {
    m_settings.smoothingSpeed = 60.0f;
    m_settings.maxDegPerSecond = 2200.0f;
    m_settings.maxAccelDegPerSecond2 = 12000.0f;
    m_settings.deadzoneDeg = 0.0f;
    m_settings.fullSpeedRangeDeg = 60.0f;
    m_settings.targetSmoothFrames = 0;
  } else {
    m_settings.smoothingSpeed = 70.0f;
    m_settings.maxDegPerSecond = 2800.0f;
    m_settings.maxAccelDegPerSecond2 = 16000.0f;
    m_settings.deadzoneDeg = 0.0f;
    m_settings.fullSpeedRangeDeg = 70.0f;
    m_settings.targetSmoothFrames = 0;
  }
}

void AimAssist::setTriggerBot(bool enabled) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.triggerBot = enabled;
  m_triggerSinceActor = nullptr;
  m_triggerSinceMs = 0;
  m_triggerLastSeenMs = 0;
  m_triggerDelayForTargetMs = 0;
  m_nextAttackAtMs = 0;
  // Leave m_triggerJumpUntilMs for the game thread: it still owns the native
  // jump input and must release it on the next tick when trigger is disabled.
  if (!enabled) {
    m_onTarget.store(false, std::memory_order_release);
    m_externalTapInFlight.store(false, std::memory_order_release);
    m_externalTapAtMs.store(0, std::memory_order_relaxed);
  }
  aimbot::diagLog(kTag, "setTriggerBot(%d)",
                      enabled ? 1 : 0);
}

void AimAssist::setTriggerDelay(int delayMs) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  // 0 is valid: PvP needs the hit on the first frame the crosshair lands.
  m_settings.triggerDelayMs = std::max(0, std::min(400, delayMs));
}

void AimAssist::setTriggerInterval(int intervalMs) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  // Legacy field; v9 schedules TriggerBot exclusively from CPS 1..20.
  m_settings.triggerIntervalMs = std::max(0, std::min(2000, intervalMs));
}

void AimAssist::setTriggerCps(int minCps, int maxCps) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  const int lo = std::max(1, std::min(20, minCps));
  const int hi = std::max(lo, std::min(20, maxCps));
  m_settings.triggerCpsMin = lo;
  m_settings.triggerCpsMax = hi;
}

void AimAssist::setTriggerRandomize(bool enabled) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.triggerRandomize = enabled;
}

void AimAssist::setTriggerAutoJump(bool enabled) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.triggerAutoJump = enabled;
  // The game thread releases the native jump on the next updateTrigger or
  // disabled processTriggerTick; clearing the deadline here would skip that.
}

void AimAssist::setTriggerRange(float range) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.triggerRange = std::max(2.0f, std::min(5.0f, range));
}

void AimAssist::setTriggerTolerance(float tolerance) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.triggerBoxTolerance = std::max(0.0f, std::min(0.25f, tolerance));
}

void AimAssist::setHumanization(bool enabled) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.humanize = enabled;
  if (!enabled) {
    m_aimEngageAtMs = 0;
    m_lastAimActor = nullptr;
    m_targetLockMs = 0;
    resetHumanProfile();
  }
}

void AimAssist::setReactionDelay(int baseMs, int jitterMs) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.reactionDelayMs =
      static_cast<float>(std::max(0, std::min(600, baseMs)));
  m_settings.reactionJitterMs =
      static_cast<float>(std::max(0, std::min(400, jitterMs)));
}

void AimAssist::setAimTremor(float degrees) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.aimTremorDeg = std::max(0.0f, std::min(0.5f, degrees));
}

void AimAssist::setAntiCheatMode(bool enabled) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.antiCheatMode = enabled;
}

void AimAssist::setAssistCone(float degrees) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.assistConeDeg = clampf(degrees, 10.0f, 360.0f);
}

void AimAssist::setAttackMissChance(float chance) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.attackMissChance = clampf(chance, 0.0f, 0.35f);
}

void AimAssist::setServerViewGuard(bool enabled) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.serverViewGuard = enabled;
}

void AimAssist::setSustainedTickDelta(float degrees) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.sustainedTickDeltaDeg = clampf(degrees, 4.0f, 40.0f);
}

void AimAssist::setOnlyCrit(bool enabled) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.onlyCrit = enabled;
  if (enabled) {
    m_fallingSinceMs = 0;
  }
}

void AimAssist::setAntiBot(bool enabled) {
  {
    std::lock_guard<std::mutex> lock(m_settingsMutex);
    m_settings.antiBot = enabled;
  }
  AntiBot::instance().setEnabled(enabled);
}

void AimAssist::setRandomAimPoint(bool enabled) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.randomAimPoint = enabled;
}

void AimAssist::setNeuralRotation(bool enabled) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.neuralRotation = enabled;
}

void AimAssist::setKillaura(bool enabled) {
  {
    std::lock_guard<std::mutex> lock(m_settingsMutex);
    m_settings.killaura = enabled;
  }
  if (!enabled) {
    m_bridge.setSilentAim(false, 0.0f, 0.0f);
    void *player = m_bridge.getLocalPlayer();
    if (player && m_kv.critPhase != 0) {
      gameecs::setMoveJumping(player, false);
      if (m_kv.critSprintWas) {
        gameecs::setMoveSprinting(player, true);
        gameecs::setSprintingFlag(player, true);
      }
    }
    m_killauraSprintOffSinceMs = 0;
    kaReset();
  }
}

void AimAssist::setKillauraRange(float range) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.killauraDistance = clampf(range, 2.0f, 4.0f);
}

void AimAssist::setKillauraTargetRange(float range) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.killauraTargetRange = clampf(range, 2.0f, 6.0f);
}

void AimAssist::setKillauraConeDeg(float deg) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.killauraConeDeg = clampf(deg, 30.0f, 360.0f);
}

void AimAssist::setKillauraProfile(const float *v, int count) {
  if (!v || count < 23) return;
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.killauraDistance = clampf(v[0], 2.0f, 4.0f);
  m_settings.killauraTargetRange = clampf(v[1], 2.0f, 6.0f);
  m_settings.killauraConeDeg = clampf(v[2], 30.0f, 360.0f);
  m_settings.killauraRotationMode =
      static_cast<int>(clampf(v[3], 0.0f, 3.0f));
  m_settings.killauraRotationSpeed = clampf(v[4], 1.0f, 1440.0f);
  m_settings.killauraAttackTargetPurpose = v[5] >= 0.5f;
  m_settings.killauraHitExpand = clampf(v[6], 0.0f, 0.5f);
  m_settings.killauraCpsMin = clampf(v[7], 1.0f, 15.0f);
  m_settings.killauraCpsMax =
      clampf(v[8], m_settings.killauraCpsMin, 20.0f);
  m_settings.killauraAimNoise = clampf(v[9], 0.0f, 5.0f);
  m_settings.killauraMissChance = clampf(v[10], 0.0f, 20.0f);
  m_settings.killauraLockBreakDistance = clampf(v[11], 1.0f, 20.0f);
  m_settings.killauraWallCheck = v[12] >= 0.5f;
  m_settings.onlyCrit = v[13] >= 0.5f;
  m_settings.killauraCritMinGapMs = clampf(v[14], 50.0f, 600.0f);
  m_settings.killauraCritPrecise = v[15] >= 0.5f;
  m_settings.killauraCritFallGate = clampf(v[16], -0.5f, -0.001f);
  m_settings.killauraCritMinFall = clampf(v[17], 0.0f, 1.0f);
  m_settings.killauraAttackHumanize = v[18] >= 0.5f;
  m_settings.killauraAttackSkipChance = clampf(v[19], 0.0f, 40.0f);
  m_settings.killauraCritGateJitter = clampf(v[20], 0.0f, 0.1f);
  m_settings.killauraAimTremor = clampf(v[21], 0.0f, 0.1f);
  m_settings.killauraPauseInGui = v[22] >= 0.5f;
  if (count > 23) m_settings.killauraAutoJump = v[23] >= 0.5f;
}

void AimAssist::setKillauraReactionMs(float ms) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_settings.killauraReactionMs = clampf(ms, 0.0f, 600.0f);
}

void AimAssist::setRotationRecording(bool enabled) {
  {
    std::lock_guard<std::mutex> lock(m_settingsMutex);
    if (enabled && !m_rotRecording) {
      m_rotPattern.clear();
      m_rotPlayIndex = 0;
      m_havePrevLocal = false;
    }
    m_rotRecording = enabled;
  }
  if (!enabled) saveRotationPattern();
}

void AimAssist::setRotationPatternPath(const std::string &path) {
  std::lock_guard<std::mutex> lock(m_settingsMutex);
  m_rotPatternPath = path;
  loadRotationPattern();
}

void AimAssist::saveRotationPattern() {
  if (m_rotPatternPath.empty()) return;
  std::ofstream out(m_rotPatternPath, std::ios::binary | std::ios::trunc);
  if (!out) return;
  const uint32_t count = static_cast<uint32_t>(m_rotPattern.size());
  out.write(reinterpret_cast<const char *>(&count), sizeof(count));
  if (count) {
    out.write(reinterpret_cast<const char *>(m_rotPattern.data()),
              static_cast<std::streamsize>(count) * sizeof(float));
  }
}

void AimAssist::loadRotationPattern() {
  if (m_rotPatternPath.empty()) return;
  std::ifstream in(m_rotPatternPath, std::ios::binary);
  if (!in) return;
  uint32_t count = 0;
  in.read(reinterpret_cast<char *>(&count), sizeof(count));
  if (!in || count == 0 || count > 500000) return;
  m_rotPattern.resize(count);
  in.read(reinterpret_cast<char *>(m_rotPattern.data()),
          static_cast<std::streamsize>(count) * sizeof(float));
  if (!in) m_rotPattern.clear();
  m_rotPlayIndex = 0;
}

void AimAssist::setExternalAttack(bool enabled) {
  m_externalAttack.store(enabled, std::memory_order_release);
}

uint32_t AimAssist::consumeTapRequest() {
  return m_tapRequests.exchange(0, std::memory_order_acq_rel);
}

void AimAssist::notifyExternalTapResult(bool sent) {
  if (!m_externalTapInFlight.exchange(false, std::memory_order_acq_rel)) {
    return;
  }
  // Interval уже выставлен успешным GameMode::attack. Здесь только
  // подтверждаем, что touch-чек отработал; при провале оставляем нативный
  // удар и не ждём input-инъекцию.
  if (!sent) {
    m_externalAttack.store(true, std::memory_order_release);
  }
}

void AimAssist::setTouchActive(bool) {
  // Ручной look больше не ставит наведение на паузу. View всё равно
  // перечитывается каждый кадр, поэтому цель не теряется.
}

void AimAssist::notifyCameraLook(float, float) {
  // Наведение не должно замолкать, пока игрок двигает камеру.
  // Фактический view читается в updateVisual каждый кадр.
}

void AimAssist::setActivationHeld(bool held) {
  m_activationHeld.store(held, std::memory_order_release);
}

bool AimAssist::isOnTarget() const {
  return m_onTarget.load(std::memory_order_acquire);
}

DebugState AimAssist::getDebugState() const {
  DebugState state{};
  const Settings settings = getSettings();
  state.enabled = m_enabled.load(std::memory_order_acquire);
  state.hasTarget = m_target.valid;
  state.onTarget = m_onTarget.load(std::memory_order_acquire);
  state.deadzoneHit = m_deadzoneHit;
  state.freezeNetwork = settings.freezeNetwork;
  state.localPitch = m_localPitch.load(std::memory_order_relaxed);
  state.localYaw = m_localYaw.load(std::memory_order_relaxed);
  state.targetPitch = m_target.pitch;
  state.targetYaw = m_target.yaw;
  state.delta = m_lastDelta;
  state.factor = m_lastFactor;
  state.dt = m_lastDt;
  state.target = m_target.actor;
  state.targetDistance = m_target.distance;
  return state;
}

// ============================================================
// Активность / пауза
// ============================================================
bool AimAssist::isActive(const Settings &settings) const {
  if (!settings.enabled) return false;
  switch (settings.activationMode) {
  case ActivationMode::Always:
    return true;
  case ActivationMode::Key:
  case ActivationMode::Attack:
    return m_activationHeld.load(std::memory_order_acquire);
  }
  return false;
}

// ============================================================
// Основной визуальный апдейт (каждый кадр)
// ============================================================
void AimAssist::updateVisual(float dt) {
  dt = clampf(dt, 0.0f, kMaxDt);
  m_lastDt = dt;

  static uint64_t s_visualCalls = 0;
  const uint64_t visualCall = ++s_visualCalls;

  void *player = m_bridge.getLocalPlayer();
  if (visualCall <= 3 || (visualCall % 3600) == 0) {
    aimbot::diagLog(kTag, "updateVisual#%llu client=%p player=%p",
                    static_cast<unsigned long long>(visualCall),
                    m_bridge.getClientInstance(), player);
  }
  if (player != m_lastLocalPlayer) {
    // World exit/enter or session change: the previous target actor belongs
    // to a different Level and may already be freed.
    m_lastLocalPlayer = player;
    clearTarget();
    kaReset();
    m_bridge.setSilentAim(false, 0.0f, 0.0f);
    m_triggerSinceActor = nullptr;
    m_triggerSinceMs = 0;
    m_lastCombatMs = 0;
  }
  if (!player) {
    clearTarget();
    m_onTarget.store(false, std::memory_order_release);
    m_triggerActor.store(nullptr, std::memory_order_release);
    static uint64_t s_noPlayer = 0;
    if ((++s_noPlayer % 240) == 1) {
      aimbot::diagLog(kTag,
                          "updateVisual: no local player (client=%p)",
                          m_bridge.getClientInstance());
    }
    return;
  }

  updateManualAttackState(player, nowMs());

  ViewAngles current{};
  if (!m_bridge.getViewAngles(player, current)) {
    m_onTarget.store(false, std::memory_order_release);
    m_triggerActor.store(nullptr, std::memory_order_release);
    static uint64_t s_noAngles = 0;
    if ((++s_noAngles % 240) == 1) {
      aimbot::diagLog(kTag, "updateVisual: getViewAngles failed (player=%p)",
                      player);
    }
    return;
  }

  Vec3 eyeNow{};
  const bool haveEye = m_bridge.getEyePosition(player, eyeNow);
  if (haveEye) {
    m_eye = eyeNow;
    // Вертикальная скорость локального игрока — нужна для only crit.
    // Считаем по низу хитбокса (ноги), а не по глазам: приседание меняет
    // высоту глаз и давало ложное «падение».
    Aabb localBounds{};
    if (m_bridge.getActorBounds(player, localBounds)) {
      updateVerticalMotion(localBounds.min.y, nowMs());
    }
  }
  m_localOnGround = gameecs::hasOnGround(player);

  const Settings settings = getSettings();

  // ActorRotationComponent — фактический view камеры. Синхронизируем local
  // каждый кадр, чтобы ручное движение и ходьба не оставляли устаревший угол.
  m_localPitch.store(current.pitch, std::memory_order_relaxed);
  m_localYaw.store(current.yaw, std::memory_order_relaxed);
  m_hasLocal = true;


  // ---------------------------------------------------------------
  // Триггер: работает всегда, даже когда aim assist выключен.
  // Решение — пересечение луча прицела с хитбоксом игрока/моба,
  // а не угол до цели, выбранной aim assist.
  // ---------------------------------------------------------------
  float actorRange =
      std::max(settings.range, settings.triggerRange + 0.5f);
  if (settings.killaura) {
    actorRange = std::max(actorRange, settings.killauraTargetRange + 0.5f);
    actorRange = std::max(actorRange, settings.killauraLockBreakDistance);
  }
  if (settings.triggerBot || m_enabled.load(std::memory_order_acquire)) {
    // Aim assist needs a fresh list every frame for responsive acquisition.
    m_bridge.fillNearbyActors(player, actorRange, m_actors);
  }
  if (settings.antiBot) {
    AntiBot::instance().update(m_actors, player);
  }
  // Killaura — это часть того же нативного модуля. Раньше ветка не
  // проверяла m_enabled, поэтому при выключенном AimAssist (или выключенном
  // модуле Killaura) silent-aura продолжала разворачивать исходящие
  // пакеты — со стороны это выглядело как «аим ассист всё ещё наводится».
  if (settings.killaura && m_enabled.load(std::memory_order_acquire)) {
    // The queued hit is executed from normalTickDetour while the scheduler
    // aim is still active; here we only refresh actors/target state.
    updateKillaura(player, settings, dt);
    return;
  }
  if (settings.killaura) {
    m_bridge.setSilentAim(false, 0.0f, 0.0f);
  }
  if (!settings.triggerBot || !haveEye) {
    m_onTarget.store(false, std::memory_order_release);
    m_triggerActor.store(nullptr, std::memory_order_release);
    m_triggerDistance.store(0.0f, std::memory_order_relaxed);
  }
  // TriggerBot selection and attack run from processTriggerTick() after the
  // local player's normalTick, so the attack always uses the tick's camera
  // and arrives after that tick's PlayerAuthInput packet.

  // Диагностика: раз в ~60 кадров пишем состояние и реальный dt.
  // Помогает понять, где именно обрывается цепочка на устройстве и с какой
  // частотой игра вызывает ClientInstance::update (от неё зависит плавность).
  static uint64_t s_diagFrame = 0;
  static float s_diagDtSum = 0.0f;
  static int s_diagDtCount = 0;
  s_diagDtSum += dt;
  ++s_diagDtCount;
  if ((++s_diagFrame % 300) == 0) {
    const float avgDt = s_diagDtSum / static_cast<float>(
        std::max(1, s_diagDtCount));
    s_diagDtSum = 0.0f;
    s_diagDtCount = 0;
    aimbot::diagLog(kTag,
        "diag t=%lld player=%p view=(%.1f,%.1f) eye=(%.2f,%.2f,%.2f) "
        "actors=%zu trigger=%d triggerRange=%.2f aimRange=%.2f "
        "target=%p onTarget=%d gm=%p "
        "dt=%.4f fps=%.1f fast=%d legit=%d smooth=%.1f fastTime=%.1f "
        "maxSpeed=%.0f strength=%.0f",
        static_cast<long long>(nowMs()), player,
        static_cast<double>(current.pitch),
        static_cast<double>(current.yaw), static_cast<double>(eyeNow.x),
        static_cast<double>(eyeNow.y), static_cast<double>(eyeNow.z),
        m_actors.size(), settings.triggerBot ? 1 : 0,
        static_cast<double>(settings.triggerRange),
        static_cast<double>(settings.range),
        m_triggerActor.load(std::memory_order_acquire),
        m_onTarget.load(std::memory_order_acquire) ? 1 : 0,
        m_bridge.getGameMode(),
        static_cast<double>(avgDt),
        static_cast<double>(avgDt > 1e-5f ? 1.0f / avgDt : 0.0f),
        settings.fastAim ? 1 : 0, settings.legit ? 1 : 0,
        static_cast<double>(settings.smoothingSpeed),
        static_cast<double>(settings.fastAimTimeMs),
        static_cast<double>(settings.fastAimMaxSpeed),
        static_cast<double>(settings.strength));
  }

  if (!m_enabled.load(std::memory_order_acquire)) {
    return;
  }

  if (!isActive(settings)) {
    clearTarget();
    return;
  }

  // Поиск цели каждый кадр: иначе цель, прошедшая рядом/сбоку, теряется
  // на несколько кадров. Список актёров переиспользует capacity.
  m_frameCounter++;
  findTargetInternal(player, settings, true);

  if (!m_target.valid) {
    // Цели нет: не двигаем камеру вообще. Скорость гасим плавно,
    // чтобы при появлении цели не было накопленного импульса.
    m_velYaw *= 0.85f;
    m_velPitch *= 0.85f;
    m_lastAimActor = nullptr;
    m_aimEngageAtMs = 0;
    m_targetLockMs = 0;
    m_reachFrames = 0;
    resetHumanProfile();
    return;
  }

  // Высота цели задаётся режимом: голова / грудь / ноги.
  // Chest is a ZONE, not a single point: a stable per-target fraction inside
  // [chest .. eyes] is chosen once per engagement. It never leaves the zone
  // and it does not change frame-to-frame, so the aim cannot tremor.
  // Зона смещена к центру груди, а не к глазам: точка у глаз заставляла
  // камеру качаться вверх-вниз на каждом прыжке и выносила луч за хитбокс.
  if (m_zoneActor != m_target.actor) {
    m_zoneActor = m_target.actor;
    // Lower chest centre. It reduces the angular pitch swing during jumps
    // (less "nodding" when the local player or the target leaves the ground)
    // while staying far inside the hitbox.
    m_zoneFrac = clampf(
        0.68f * std::exp(0.07f * gaussRandom()), 0.58f, 0.80f);
    m_bodyOffActor = m_target.actor;
    const float bodyTravel =
        clampf(m_sessPointTravelScale, 0.80f, 1.25f);
    auto drawBodyOff = [&](float cap) -> float {
      const float sign = randomFloat(0.0f, 1.0f) < 0.5f ? -1.0f : 1.0f;
      const float mag =
          std::min(1.0f, std::fabs(gaussRandom()) * 0.42f) * cap * bodyTravel;
      return sign * mag;
    };
    m_bodyOffX = clampf(drawBodyOff(0.115f), -0.135f, 0.135f);
    m_bodyOffY = clampf(drawBodyOff(0.032f), -0.040f, 0.040f);
    m_bodyOffZ = clampf(drawBodyOff(0.115f), -0.135f, 0.135f);
    m_faPointOriginMs = nowMs();
    // v25 stochastic aim-point placement. A smooth OU process has no fixed
    // frequency; the old sum of sines repeated a recognisable pattern on
    // long tracks and changed the point in a mechanically periodic way.
    m_faPointNoiseX = clampf(gaussRandom() * 0.42f, -1.05f, 1.05f);
    m_faPointNoiseY = clampf(gaussRandom() * 0.24f, -0.80f, 0.80f);
    m_faPointNoiseZ = clampf(gaussRandom() * 0.42f, -1.05f, 1.05f);
    m_faPointNoiseTauX = randomFloat(0.55f, 1.80f);
    m_faPointNoiseTauY = randomFloat(0.90f, 2.40f);
    m_faPointNoiseTauZ = randomFloat(0.55f, 1.80f);
    m_faPointNoiseSigmaX = randomFloat(0.34f, 0.62f);
    m_faPointNoiseSigmaY = randomFloat(0.18f, 0.38f);
    m_faPointNoiseSigmaZ = randomFloat(0.34f, 0.62f);
    m_faPointRadiusX = clampf(
        0.130f * std::exp(0.32f * gaussRandom()) * bodyTravel, 0.050f, 0.225f);
    m_faPointRadiusZ = clampf(
        0.130f * std::exp(0.32f * gaussRandom()) * bodyTravel, 0.050f, 0.225f);
    m_faPointRadiusY = clampf(
        0.014f * std::exp(0.32f * gaussRandom()) * bodyTravel, 0.005f, 0.030f);
    m_faPointZoneFracTarget = m_zoneFrac;
    m_faPointBodyXTarget = m_bodyOffX;
    m_faPointBodyYTarget = m_bodyOffY;
    m_faPointBodyZTarget = m_bodyOffZ;
    m_faPointRadiusXTarget = m_faPointRadiusX;
    m_faPointRadiusYTarget = m_faPointRadiusY;
    m_faPointRadiusZTarget = m_faPointRadiusZ;
    m_faPointShiftTau = randomFloat(0.45f, 1.00f);
    m_faNextPointShiftAt = m_faPointOriginMs + randomInt(2400, 6800);
    // New engagement: start the deadzone unlatch so the first correction is
    // not swallowed by the previous target's latch.
    m_deadzoneHit = false;
    m_smoothStep = 0.0f;
  }
  Vec3 goalPoint = getTargetPoint(m_target.actor, settings.targetBone,
                                  settings.triggerBot);
  {
    Aabb bb{};
    if (m_bridge.getActorBounds(m_target.actor, bb)) {
      const float bw = std::max(0.10f, bb.max.x - bb.min.x);
      const float bh = std::max(0.20f, bb.max.y - bb.min.y);
      const float bd = std::max(0.10f, bb.max.z - bb.min.z);
      const float cx = (bb.min.x + bb.max.x) * 0.5f;
      const float cz = (bb.min.z + bb.max.z) * 0.5f;
      const float edgeXZ =
          clampf(0.10f + 0.18f * m_sessPlaceBase, 0.10f, 0.24f);
      const float edgeY =
          clampf(0.06f + 0.12f * m_sessPlaceBase, 0.06f, 0.18f);
      float offX = m_bodyOffX;
      float offY = m_bodyOffY;
      float offZ = m_bodyOffZ;
      if (settings.randomAimPoint && m_faPointOriginMs != 0) {
        offX += m_faPointRadiusX *
                clampf(m_faPointNoiseX, -1.25f, 1.25f);
        offY += m_faPointRadiusY *
                clampf(m_faPointNoiseY, -1.25f, 1.25f);
        offZ += m_faPointRadiusZ *
                clampf(m_faPointNoiseZ, -1.25f, 1.25f);
      }
      const float limXZ = std::max(0.0f, 0.5f - edgeXZ);
      goalPoint.x = cx + softLimitDelta(offX, limXZ, limXZ) * bw;
      goalPoint.z = cz + softLimitDelta(offZ, limXZ, limXZ) * bd;
      const float lowY = bb.min.y + edgeY * bh;
      const float highY = bb.max.y - edgeY * bh;
      const float baseY = clampf(goalPoint.y, lowY, highY);
      goalPoint.y =
          baseY + softLimitDelta(offY * bh, baseY - lowY, highY - baseY);
    }
  }
  // Vertical lead: the position EMA (when smoothing is on) lags by
  // targetSmoothFrames/120 s. Compensating exactly that keeps the crosshair
  // inside the box while the target rises/falls instead of trailing it.
  {
    const int64_t pointNow = nowMs();
    if (m_pointActor == m_target.actor && m_pointPrevMs != 0) {
      const float pdt = clampf(
          static_cast<float>(pointNow - m_pointPrevMs) / 1000.0f, 0.001f,
          0.20f);
      const float inst = (goalPoint.y - m_pointPrevY) / pdt;
      const float instGate =
          std::fabs(inst) /
          std::max(1.0e-3f, std::fabs(inst) + m_sessPointVelGate);
      const float pointTau = clampf(m_sessPointVelTau, 0.04f, 0.17f);
      m_pointVy += (inst * instGate - m_pointVy) *
                   clampf(pdt / pointTau, 0.0f, 1.0f);
    } else {
      m_pointVy = 0.0f;
    }
    m_pointActor = m_target.actor;
    m_pointPrevMs = pointNow;
    m_pointPrevY = goalPoint.y;
    // Компенсируем ровно ту задержку, которую вносит EMA позиции
    // (targetSmoothFrames/120 c). Без сглаживания упреждение не нужно.
    const float leadFar = 1.0f - 0.55f * farRangeT(m_target.distance);
    const float leadT =
        clampf(static_cast<float>(settings.targetSmoothFrames) / 120.0f *
                   clampf(m_sessLeadScale, 0.70f, 1.32f),
               0.0f, 0.14f) * leadFar;
    const float leadCap = clampf(m_sessLeadClamp, 0.055f, 0.19f) * leadFar;
    goalPoint.y += clampf(m_pointVy * leadT, -leadCap, leadCap);
  }
  if (settings.antiCheatMode) {
    // If the crosshair is already inside the hitbox but the configured bone
    // point is far from it (v49 log: angle=7.86 while the ray hit the box),
    // aim at the ray hit instead of snapping to another body part. Server
    // rotation models read that snap as aimbot; a human does not jump from
    // legs to chest while already touching the target.
    Aabb aimBox{};
    ViewAngles aimView{};
    float aimIn = 0.0f;
    float aimOut = 0.0f;
    if (m_bridge.getViewAngles(player, aimView) &&
        m_bridge.getActorBounds(m_target.actor, aimBox)) {
      const Vec3 aimDir = directionFromAngles(aimView);
      if (rayBoxInterval(m_eye, aimDir, aimBox, aimIn, aimOut) &&
          aimOut > 0.0f) {
        const Angles goalAngles = calculateAnglesToPoint(goalPoint);
        const float dy = shortestDelta(aimView.yaw, goalAngles.yaw);
        const float dp = goalAngles.pitch - aimView.pitch;
        if (std::sqrt(dy * dy + dp * dp) > 3.0f) {
          const float t =
              clampf((std::max(aimIn, 0.0f) + std::max(aimOut, 0.0f)) * 0.5f,
                     0.05f, 32.0f);
          goalPoint = {m_eye.x + aimDir.x * t, m_eye.y + aimDir.y * t,
                       m_eye.z + aimDir.z * t};
        }
      }
    }
  }
  m_target.point = goalPoint;
  const Angles latest = calculateAnglesToPoint(m_target.point);
  m_target.yaw = latest.yaw;
  m_target.pitch = latest.pitch;
  // Stable range: horizontal feet-to-feet distance. Jumping/crouching moves
  // the eye and chest aim point vertically but must not change the configured
  // block limit or reset the target at the edge.
  {
    Vec3 localPos{};
    if (!m_bridge.getPosition(player, localPos)) {
      localPos = {m_eye.x, m_eye.y - 1.62f, m_eye.z};
    }
    Vec3 targetPos{};
    if (!m_bridge.getPosition(m_target.actor, targetPos)) {
      clearTarget();
      return;
    }
    m_target.distance = horizontalRangeXZ(targetPos, localPos);
  }
  if (m_target.distance > settings.range) {
    clearTarget();
    return;
  }

  const int64_t aimNow = nowMs();

  // Target ESP живёт на валидной цели AimAssist, а не только на ударе:
  // иначе без TriggerBot модуль всегда пустой.
  Esp::instance().markTargetEspHit(m_target.actor);

  // Fast aim: без человеческого профиля и EMA позиции. Чистая экспонента
  // плюс лимит скорости и бюджет на серверный тик.
  if (settings.fastAim) {
    if (m_lastAimActor != m_target.actor) {
      m_lastAimActor = m_target.actor;
      // Human reaction (v9): log-normal around a realistic visual-motor
      // median, eccentricity cost, a narrower anticipatory branch (never
      // reflex-fast), a peripheral-target penalty and rare lapses.
      const float dy0 = shortestDelta(current.yaw, m_target.yaw);
      const float dp0 = m_target.pitch - current.pitch;
      const float ecc0 = std::sqrt(dy0 * dy0 + dp0 * dp0);
      const float farReactT = farRangeT(m_target.distance);
      float reactionF = 0.0f;
      if (settings.antiCheatMode) {
        // v37: fast acquisition without the rare 200-900 ms inattention /
        // peripheral pauses that read as "stopped aiming and restarted".
        // Keep a bounded human-scale latency so the floor stays above reflex.
        const float med =
            (m_sessReactBase +
             m_sessReactEccCoef * 0.55f * std::log2(1.0f + ecc0 / 7.0f)) *
            m_sessReactionScale;
        reactionF = drawReactionMs(med, m_sessReactSigma * 0.95f,
                                   m_sessReactionFloor, m_sessReactionCeil);
        if (randomFloat(0.0f, 1.0f) < 0.07f) {
          reactionF += randomFloat(35.0f, 110.0f);
        }
        // v40: noticing a distant actor takes longer than a close opponent.
        reactionF += farReactT * (90.0f + randomFloat(0.0f, 120.0f));
        m_faReactScale =
            clampf(std::exp(0.12f * gaussRandom()), 0.86f, 1.16f);
        reactionF = clampf(reactionF * 0.92f * m_faReactScale,
                           m_sessReactionFloor * 0.92f,
                           340.0f + 160.0f * farReactT);
      } else {
        reactionF = static_cast<float>(randomInt(0, 25));
      }
      m_aimEngageAtMs = aimNow + static_cast<int64_t>(reactionF);
      m_faCorePrevMs = 0;
      m_faCoreVelYaw = m_faCoreVelPitch = 0.0f;
      m_fastTimeScale = clampf(std::exp(0.16f * gaussRandom()), 0.62f, 1.30f);
      m_fastSpeedScale = clampf(
          std::exp(0.16f * gaussRandom()) *
              (1.0f + m_sessSpeedJitter * gaussRandom()) *
              clampf(m_sessSpeedScale, 0.80f, 1.25f),
          0.66f, 1.85f);
      m_fastStealthScale =
          clampf(std::exp(0.045f * gaussRandom()), 0.90f, 1.10f);
      m_nextFastPauseMs =
          aimNow +
          static_cast<int64_t>(
              (settings.antiCheatMode
                   ? randomFloat(m_sessPauseGapLo, m_sessPauseGapHi)
                   : 60000.0f) /
              clampf(m_sessPauseScale, 0.6f, 1.6f));
      m_fastPauseIsDrop = false;
      m_fastPauseUntilMs = 0;
      resetHumanProfile();
      // v15: session profile drift is event-driven at engagement boundaries
      // with an exponential (heavy-tailed) deadline, never a periodic timer.
      if (m_faNextDriftAt == 0) {
        const float u = std::max(1.0e-4f, randomFloat(0.0f, 1.0f));
        m_faNextDriftAt =
            aimNow + static_cast<int64_t>(
                         clampf(9000.0f + (-std::log(u)) * 52000.0f, 9000.0f,
                                260000.0f));
      } else if (aimNow >= m_faNextDriftAt) {
        driftAimSession();
        const float u = std::max(1.0e-4f, randomFloat(0.0f, 1.0f));
        m_faNextDriftAt =
            aimNow + static_cast<int64_t>(
                         clampf(9000.0f + (-std::log(u)) * 52000.0f, 9000.0f,
                                260000.0f));
      }
      initFastAimHand(settings, aimNow, m_aimEngageAtMs, current.yaw,
                      current.pitch, m_target.yaw, m_target.pitch);
      m_reachFrames = 0;
      m_reachStartMs = 0;
      m_reachMaxStep = 0.0f;
    }
    if (aimNow < m_aimEngageAtMs) {
      m_fastAimTurnApplied = false;
      return;
    }
    // A manual hit owns the outgoing attack rotation. Keep the camera still
    // for the short hold window so the next PlayerAuthInput cannot carry a
    // rotation newer than the hit vector the server just validated. Also drop
    // the current burst momentum; restarting with a fresh random gap avoids a
    // corrective snap when the hold ends.
    if (manualAttackHold(aimNow)) {
      if (!m_manualHoldActive) {
        m_manualHoldActive = true;
        m_faVelYaw = m_faVelPitch = 0.0f;
        m_faAccYaw = m_faAccPitch = 0.0f;
        m_faBurstStartAt = 0;
        m_faBurstUntil = 0;
        m_faNextBurstAt = aimNow + randomInt(35, 95);
        m_faCorePrevMs = 0;
        m_faCoreVelYaw = m_faCoreVelPitch = 0.0f;
      }
      ViewAngles held{};
      if (m_bridge.getViewAngles(player, held) &&
          std::isfinite(held.yaw) && std::isfinite(held.pitch)) {
        m_localYaw.store(normalizeYaw(held.yaw), std::memory_order_relaxed);
        m_localPitch.store(clampf(held.pitch, -89.9f, 89.9f),
                           std::memory_order_relaxed);
      }
      m_fastAimTurnApplied = false;
      return;
    }
    m_manualHoldActive = false;
    m_targetLockMs = aimNow;
    m_fastAimTurnApplied = false;
    stabilizeFastAimAngles(dt);
    updateFastAimStealth(settings, dt);
    // Broadband human hand model (multi-timescale OU wander, wandering aim
    // placement, overshoot, slips, blinks/rests) replaces the old fixed
    // two-sine sway, whose narrowband spectral peaks became visible over a
    // multi-minute session.
    const float fastDt = clampf(dt, 0.001f, 0.05f);
    float handYaw = 0.0f;
    float handPitch = 0.0f;
    updateFastAimHand(settings, dt, aimNow, handYaw, handPitch);
    // v9: speed-dependent visuomotor lag. The crosshair trails a strafing
    // target by a small, session/engagement-drawn latency instead of tracking
    // with zero phase error; the next corrective saccade catches up.
    if (m_faCorePrevMs != 0 && aimNow > m_faCorePrevMs) {
      const float cdt = clampf(
          static_cast<float>(aimNow - m_faCorePrevMs) * 0.001f, 0.001f, 0.08f);
      float vy = clampf(shortestDelta(m_faCorePrevYaw, m_target.yaw) / cdt,
                        -1000.0f, 1000.0f);
      float vp = clampf((m_target.pitch - m_faCorePrevPitch) / cdt,
                        -240.0f, 240.0f);
      // v15 continuous sub-degree attenuation: no hard zero band, so tiny
      // real target motion is never snapped away and no threshold is fixed.
      const float coreMag = std::sqrt(vy * vy + vp * vp);
      const float coreGate =
          coreMag /
          std::max(1.0e-4f, coreMag + clampf(m_faVelDeadLo, 0.55f, 1.80f));
      vy *= coreGate;
      vp *= coreGate;
      // v25: vertical velocity is measured through a much slower filter and
      // is damped while the local player is airborne. Jump arcs are not a
      // predictable straight-line motion; feeding them forward only adds
      // overshoot and a nod when the player leaves and touches the ground.
      const float localAirFF = std::max(
          m_localOnGround ? 0.0f : 1.0f,
          clampf(std::fabs(m_vertVel) / 2.5f, 0.0f, 1.0f));
      vp *= 1.0f - 0.35f * localAirFF;
      const float filterFarT = farRangeT(m_target.distance);
      const float ka = 1.0f - std::exp(
                              -cdt / clampf(m_faCoreTau *
                                                (1.0f + 0.45f * filterFarT),
                                            0.038f, 0.140f));
      const float kaP =
          1.0f - std::exp(-cdt /
                          clampf(m_faCoreTau * 1.5f *
                                     (1.0f + 0.45f * filterFarT),
                                 0.060f, 0.190f));
      m_faCoreVelYaw += (vy - m_faCoreVelYaw) * ka;
      m_faCoreVelPitch += (vp - m_faCoreVelPitch) * kaP;
    } else {
      m_faCoreVelYaw = m_faCoreVelPitch = 0.0f;
    }
    m_faCorePrevYaw = m_target.yaw;
    m_faCorePrevPitch = m_target.pitch;
    m_faCorePrevMs = aimNow;
    // v12: no explicit velocity-proportional lag offset. It subtracted a
    // moving point from the target and then the feed-forward error pulled
    // back toward it, which read as a small back-and-forth. The partial
    // feed-forward plus slow placement drift already leaves a human trail;
    // the aim point itself now moves continuously in one direction.
    const float beforeYaw = m_localYaw.load(std::memory_order_relaxed);
    const float beforePitch = m_localPitch.load(std::memory_order_relaxed);
    float aimYaw = m_target.yaw + handYaw;
    float aimPitch = m_target.pitch + handPitch;
    // v30: during a tracking lapse the desired point is blended toward the
    // current camera. The assist stops holding the target (and the hand
    // offsets shrink with it); the camera is never frozen, so the player's
    // own input still works and a moving target opens natural error.
    if (settings.antiCheatMode) {
      const float farAuthT = farRangeT(m_target.distance);
      const float auth = clampf(
          m_faTrackAuth * (1.0f - 0.18f * farAuthT), 0.0f, 1.0f);
      if (auth < 0.9995f) {
        aimYaw = normalizeYaw(beforeYaw +
                              shortestDelta(beforeYaw, aimYaw) * auth);
        aimPitch = clampf(beforePitch + (aimPitch - beforePitch) * auth,
                          -89.9f, 89.9f);
      }
    }
    const float preErrYaw = shortestDelta(beforeYaw, aimYaw);
    const float preErrPitch = aimPitch - beforePitch;
    const float preErr =
        std::sqrt(preErrYaw * preErrYaw + preErrPitch * preErrPitch);
    applySmoothRotationInternal(aimYaw, aimPitch, dt, settings);
    const float afterYaw = m_localYaw.load(std::memory_order_relaxed);
    const float afterPitch = m_localPitch.load(std::memory_order_relaxed);
    m_lastStepYaw = shortestDelta(beforeYaw, afterYaw);
    m_lastStepPitch = afterPitch - beforePitch;
    m_lastDelta = std::sqrt(m_lastStepYaw * m_lastStepYaw +
                            m_lastStepPitch * m_lastStepPitch);
    // One log line per engagement (not per frame): a per-frame file write
    // opened/closed the log 45 times in the middle of every approach, which
    // itself caused frame hitches.
    if (m_reachFrames == 0) {
      m_reachStartMs = aimNow;
      m_reachStartErr = preErr;
      m_reachMaxStep = 0.0f;
    }
    ++m_reachFrames;
    m_reachMaxStep = std::max(m_reachMaxStep, m_lastDelta);
    if (preErr < 0.5f || m_reachFrames >= 60) {
      const int64_t durMs =
          m_reachStartMs != 0 ? aimNow - m_reachStartMs : 0;
      aimbot::diagLog(kTag,
          "reach frames=%d dur=%lldms startErr=%.2f endErr=%.2f "
          "maxStep=%.2f fps=%.1f fastTime=%.1f legit=%d",
          m_reachFrames, static_cast<long long>(durMs),
          static_cast<double>(m_reachStartErr),
          static_cast<double>(preErr),
          static_cast<double>(m_reachMaxStep),
          static_cast<double>(m_lastDt > 1e-5f ? 1.0f / m_lastDt : 0.0f),
          static_cast<double>(settings.fastAimTimeMs),
          settings.legit ? 1 : 0);
      m_reachFrames = 0;
    }
    if (settings.debugOverlay) {
      aimbot::diagLog(kTag,
          "fast aim target=%p step=(p %.3f y %.3f) dt=%.4f",
          m_target.actor, static_cast<double>(m_lastStepPitch),
          static_cast<double>(m_lastStepYaw),
          static_cast<double>(m_lastDt));
    }
    return;
  }

  // Человеческая реакция: на новую цель камера выходит не мгновенно.
  // Триггер от этого не зависит и продолжает работать во время задержки.
  if (settings.humanize) {
    if (m_lastAimActor != m_target.actor) {
      m_lastAimActor = m_target.actor;
      // Новая цель — новый моторный профиль. Ошибки/смещения прошлой цели
      // не переносятся, иначе переключение выглядит как «телепорт» точки.
      resetHumanProfile();
      if (settings.antiCheatMode) {
        const float dy0 = shortestDelta(current.yaw, m_target.yaw);
        const float dp0 = m_target.pitch - current.pitch;
        const float ecc0 = std::sqrt(dy0 * dy0 + dp0 * dp0);
        const float med =
            (m_sessReactBase +
             m_sessReactEccCoef * 0.55f * std::log2(1.0f + ecc0 / 7.0f)) *
            m_sessReactionScale;
        float rt = drawReactionMs(med, m_sessReactSigma * 0.95f,
                                  m_sessReactionFloor, m_sessReactionCeil);
        if (randomFloat(0.0f, 1.0f) < 0.07f) {
          rt += randomFloat(35.0f, 110.0f);
        }
        rt = clampf(rt * 0.92f, m_sessReactionFloor * 0.92f, 340.0f);
        m_aimEngageAtMs = aimNow + static_cast<int64_t>(rt);
      } else {
        int reactionJitter = 0;
        if (settings.reactionJitterMs > 0.0f) {
          reactionJitter =
              randomInt(0, static_cast<int>(settings.reactionJitterMs));
        }
        m_aimEngageAtMs = aimNow +
                          static_cast<int64_t>(settings.reactionDelayMs) +
                          reactionJitter;
      }
    }
    if (aimNow < m_aimEngageAtMs) {
      // Держим камеру неподвижно, но не копим скорость.
      m_velYaw *= 0.6f;
      m_velPitch *= 0.6f;
      return;
    }
  } else {
    if (m_lastAimActor != m_target.actor) {
      resetHumanProfile();
    }
    m_lastAimActor = m_target.actor;
    m_aimEngageAtMs = 0;
  }

  // Same manual-hit coordination for the non-fast path: never keep rotating
  // the camera underneath an attack the user just sent.
  if (manualAttackHold(aimNow)) {
    if (!m_manualHoldActive) {
      m_manualHoldActive = true;
      m_velYaw = 0.0f;
      m_velPitch = 0.0f;
    }
    ViewAngles held{};
    if (m_bridge.getViewAngles(player, held) &&
        std::isfinite(held.yaw) && std::isfinite(held.pitch)) {
      m_localYaw.store(normalizeYaw(held.yaw), std::memory_order_relaxed);
      m_localPitch.store(clampf(held.pitch, -89.9f, 89.9f),
                         std::memory_order_relaxed);
    }
    return;
  }
  m_manualHoldActive = false;

  const Vec3 point = smoothedPoint(m_target, settings);
  Angles aim = calculateAnglesToPoint(point);
  if (settings.humanize && settings.antiCheatMode) {
    float nfHandYaw = 0.0f;
    float nfHandPitch = 0.0f;
    updateFastAimHand(settings, dt, aimNow, nfHandYaw, nfHandPitch);
    aim.yaw = normalizeYaw(aim.yaw + nfHandYaw);
    aim.pitch = clampf(aim.pitch + nfHandPitch, -89.9f, 89.9f);
    const float auth = clampf(
        m_faTrackAuth * (1.0f - 0.18f * farRangeT(m_target.distance)),
        0.0f, 1.0f);
    if (auth < 0.9995f) {
      const float curYaw = m_localYaw.load(std::memory_order_relaxed);
      const float curPitch = m_localPitch.load(std::memory_order_relaxed);
      aim.yaw = normalizeYaw(
          curYaw + shortestDelta(curYaw, aim.yaw) * auth);
      aim.pitch = clampf(
          curPitch + (aim.pitch - curPitch) * auth, -89.9f, 89.9f);
    }
  }

  if (m_targetLockMs == 0) {
    m_targetLockMs = aimNow;
  }

  if (settings.humanize) {
    updateHumanProfile(settings, dt, aimNow);
    updateFatigue(settings, aimNow);
  }

  // Окно «флика»: быстрый поворот разрешён только сразу после захвата
  // цели или при большой ошибке. Постоянное сопровождение на 500°/с —
  // сильный маркер ML-моделей.
  {
    const float curYaw = m_localYaw.load(std::memory_order_relaxed);
    const float curPitch = m_localPitch.load(std::memory_order_relaxed);
    const float errYaw = shortestDelta(curYaw, aim.yaw);
    const float errPitch = aim.pitch - curPitch;
    const float err = std::sqrt(errYaw * errYaw + errPitch * errPitch);
    if (m_targetLockMs == aimNow || err > 25.0f) {
      m_flickTicksLeft =
          std::max(m_flickTicksLeft, settings.flickTickBudget);
    }
  }

  // v13: same for the non-fast path — keep the camera tracking through a
  // manual hit instead of freezing and correcting afterwards.

  const float beforeYaw = m_localYaw.load(std::memory_order_relaxed);
  const float beforePitch = m_localPitch.load(std::memory_order_relaxed);
  applySmoothRotationInternal(aim.yaw, aim.pitch, dt, settings);
  const float afterYaw = m_localYaw.load(std::memory_order_relaxed);
  const float afterPitch = m_localPitch.load(std::memory_order_relaxed);

  const float stepYaw = shortestDelta(beforeYaw, afterYaw);
  const float stepPitch = afterPitch - beforePitch;
  if (std::isfinite(stepYaw) && std::isfinite(stepPitch) &&
      std::fabs(stepYaw) < 45.0f && std::fabs(stepPitch) < 45.0f &&
      (std::fabs(stepYaw) > 0.0001f || std::fabs(stepPitch) > 0.0001f)) {
    // Только applyTurnDelta. Никаких записей rotation-компонента в кадре:
    // именно они давали feedback-петлю и дрожание камеры.
    m_bridge.applyTurnDelta(player, -stepPitch, stepYaw);
    m_lastAutoRotateMs.store(nowMs(), std::memory_order_release);
  }
  m_lastStepYaw = stepYaw;
  m_lastStepPitch = stepPitch;

  // m_onTarget здесь не трогаем: его владелец — updateTrigger (ray-vs-hitbox).

  if (settings.debugOverlay) {
    const auto now = std::chrono::steady_clock::now();
    if (m_lastDebug.time_since_epoch().count() == 0 ||
        std::chrono::duration_cast<std::chrono::milliseconds>(now - m_lastDebug)
                .count() >= 1000) {
      m_lastDebug = now;
      aimbot::diagLog(kTag,
          "local=(p %.2f y %.2f) target=(p %.2f y %.2f) delta=%.2f "
          "factor=%.3f step=(p %.3f y %.3f) dt=%.4f deadzone=%d target=%p",
          afterPitch, afterYaw, m_target.pitch, m_target.yaw, m_lastDelta,
          m_lastFactor, m_lastStepPitch, m_lastStepYaw, m_lastDt,
          m_deadzoneHit ? 1 : 0, m_target.actor);
    }
  }
}

// ============================================================
// Сетевой тик 20 Гц
// ============================================================
void AimAssist::updateNetwork() {
  const float localYaw = m_localYaw.load(std::memory_order_relaxed);
  const float localPitch = m_localPitch.load(std::memory_order_relaxed);
  // Это ровно та ротация, которую сервер получит в ближайшем
  // PlayerAuthInput/tick. Храним её отдельно от локальной камеры.
  m_networkYaw.store(localYaw, std::memory_order_relaxed);
  m_networkPitch.store(localPitch, std::memory_order_relaxed);

  const Settings settings = getSettings();
  const int64_t tickNow = monotonicMs();
  if (!m_haveTickSample) {
    m_lastTickYaw = localYaw;
    m_lastTickPitch = localPitch;
    m_prevTickDeltaDeg = 0.0f;
    m_haveTickSample = true;
  } else {
    const float tickDeltaYaw = shortestDelta(m_lastTickYaw, localYaw);
    const float tickDeltaPitch = localPitch - m_lastTickPitch;
    const float tickMagnitude =
        std::sqrt(tickDeltaYaw * tickDeltaYaw + tickDeltaPitch * tickDeltaPitch);
    m_lastTickYaw = localYaw;
    m_lastTickPitch = localPitch;
    m_prevTickDeltaDeg = tickMagnitude;

    static uint64_t s_netTicks = 0;
    const uint64_t netTicks = ++s_netTicks;
    if (settings.debugOverlay && (netTicks % 20) == 1) {
      aimbot::diagLog(kTag,
                      "net tick dy=%.2f dp=%.2f |d|=%.2f flick=%d "
                      "age=%lldms",
                      static_cast<double>(tickDeltaYaw),
                      static_cast<double>(tickDeltaPitch),
                      static_cast<double>(tickMagnitude), m_flickTicksLeft,
                      static_cast<long long>(tickNow - m_lastNetTickMs));
    }
  }
  m_lastNetTickMs = tickNow;
  m_tickAccumYaw = 0.0f;
  m_tickAccumPitch = 0.0f;
  if (m_flickTicksLeft > 0) {
    --m_flickTicksLeft;
  }

  if (m_stickyLeft > 0) {
    --m_stickyLeft;
  }

  if (settings.freezeNetwork || !m_enabled.load(std::memory_order_acquire)) {
    return;
  }

  void *player = m_bridge.getLocalPlayer();
  if (!player) return;

  // Body yaw — только 20 Гц и только если явно включено.
  // В 1.26.x applyTurnDelta обычно уже обновляет rotation-компонент.
  if (settings.syncBodyYaw) {
    m_bridge.setBodyYaw(player, localYaw);
  }

  // В 1.26.x локальные углы сами попадают в PlayerAuthInput.
  // Если нужен явный MovePlayerPacket — подключи sender через
  // ClientBridge::setMovePacketSender().
  m_bridge.sendMovePacket(player, localYaw, localPitch);
}

// ============================================================
// Поиск цели
// ============================================================
void AimAssist::findTarget() {
  void *player = m_bridge.getLocalPlayer();
  if (!player) return;
  const Settings settings = getSettings();
  findTargetInternal(player, settings);
}

void AimAssist::findTargetInternal(void *player, const Settings &settings,
                                   bool actorsAlreadyFilled) {
  if (!player) return;

  Vec3 eye{};
  if (!m_bridge.getEyePosition(player, eye)) {
    clearTarget();
    return;
  }
  m_eye = eye;
  Vec3 localPos{};
  if (!m_bridge.getPosition(player, localPos)) {
    localPos = {eye.x, eye.y - 1.62f, eye.z};
  }

  if (!actorsAlreadyFilled) {
    m_bridge.fillNearbyActors(player, settings.range, m_actors);
    if (settings.antiBot) {
      AntiBot::instance().update(m_actors, player);
    }
  }

  Target bestAngle{};
  Target bestDistance{};
  bestAngle.angle = FLT_MAX;
  bestDistance.distance = FLT_MAX;

  // Для выбора цели берём фактический view, а не local: если applyTurnDelta
  // и компонент камеры разошлись, старая логика «не видела» игрока прямо
  // под прицелом и теряла цель при проходе сбоку/сзади.
  ViewAngles view{};
  const bool hasView = m_bridge.getViewAngles(player, view);
  const float localYaw =
      hasView ? view.yaw : m_localYaw.load(std::memory_order_relaxed);
  const float localPitch =
      hasView ? view.pitch : m_localPitch.load(std::memory_order_relaxed);

  // Жёсткий конус захвата даже при FOV=360. Развороты на 90-180° —
  // самый явный маркер aimbot/aimassist для серверных эвристик.
  // Fast aim с anti-cheat профилем не разворачивается за спину: снапы
  // на 90-180° — первый маркер rotation-check'ов. Без профиля — 360°.
  // v20 attention cone: while the player is actually fighting (clicked or
  // landed a hit in the last 3.2 s) the assist may acquire targets in a wider
  // forward cone. In idle movement it only helps with targets near the
  // crosshair. This removes the "camera turns to someone I never looked at"
  // behavior that both heuristic and ML checks classify as aimbot.
  const int64_t combatNow = nowMs();
  const int64_t manualAt =
      m_manualAttackMs.load(std::memory_order_acquire);
  void *manualActor = m_manualActor.load(std::memory_order_acquire);
  const bool manualFocusFresh =
      manualActor && manualAt != 0 && combatNow >= manualAt &&
      combatNow - manualAt <= 400;
  const bool inCombat =
      m_lastCombatMs != 0 && combatNow >= m_lastCombatMs &&
      combatNow - m_lastCombatMs < 3200;
  const float baseAttentionCone = inCombat ? 76.0f : 38.0f;
  const float assistFov =
      settings.killaura
          ? std::min(settings.fovDeg, settings.killauraConeDeg)
          : (settings.antiCheatMode
                 ? std::min(settings.fovDeg,
                            std::min(settings.assistConeDeg,
                                     baseAttentionCone *
                                         clampf(m_sessConeScale, 0.86f, 1.12f)))
                 : settings.fovDeg);

  Target current = m_target;
  bool currentStillValid = false;
  // Отдельный флаг: актёр текущей цели всё ещё пришёл из свежего списка.
  // Нужен блоку hard-lock: тот работает даже вне конуса FOV, поэтому
  // currentStillValid (после проверок дистанции/FOV/LOS) для него не годится.
  bool currentInList = false;

  // Актёр, в чей хитбокс сейчас упирается прицел (посчитан updateTrigger).
  // Его aim assist обязан вести первым: иначе доводка утащит камеру с
  // хитбокса и триггер перестанет бить.
  // Whoever the crosshair ray is actually on is the aim target, fast aim or
  // not. Previously this priority was disabled with fastAim enabled, so the
  // assist could pull the crosshair off the enemy TriggerBot was hitting and
  // then swing to another actor - the goal jumps read as teleports.
  // v7 candidate pool: allows occasional near-tie non-optimal acquisition
  // instead of a perfectly deterministic "always best score" selector.
  Target candidates[24];
  const int candidateCap =
      std::max(8, std::min(24, m_sessCandidateCap));
  int candidateCount = 0;

  void *hitActor = settings.triggerBot
                       ? m_triggerActor.load(std::memory_order_acquire)
                       : nullptr;
  Target triggerTarget{};
  Target focusTarget{};
  float focusEntry = FLT_MAX;
  int focusPriority = 0;
  ViewAngles crossView{};
  crossView.pitch = localPitch;
  crossView.yaw = localYaw;
  const Vec3 crossDir = directionFromAngles(crossView);

  for (void *actor : m_actors) {
    if (!actor || actor == player) continue;
    const bool playerActor = m_bridge.isPlayer(actor);
    if (playerActor ? !settings.targetPlayers : !settings.targetMobs) continue;
    if (settings.ignoreInvisible && isInvisible(actor)) continue;
    if (settings.teamCheck && isSameTeam(player, actor)) continue;
    if (playerActor && Esp::instance().isFriend(actor)) continue;
    if (playerActor && settings.antiBot &&
        AntiBot::instance().isBot(actor)) {
      continue;
    }

    Vec3 targetPosition{};
    if (!m_bridge.getPosition(actor, targetPosition)) continue;
    if (actor == current.actor) currentInList = true;

    const Vec3 point = getTargetPoint(actor, settings.targetBone, settings.triggerBot);
    const Angles angles = calculateAnglesToPoint(point);

    const float deltaYaw = shortestDelta(localYaw, angles.yaw);
    const float deltaPitch = angles.pitch - localPitch;
    const float angular =
        std::sqrt(deltaYaw * deltaYaw + deltaPitch * deltaPitch);
    const float distance = horizontalRangeXZ(targetPosition, localPos);

    if (distance > settings.range) continue;

    // v50: even at 3 blocks the server sees autonomous rotation if the
    // assist chooses a target the player is not aiming at. Logs from v49
    // showed reason=select at 16-21 degrees while aimRange=3. Under the
    // anti-cheat profile assist is now crosshair-only at every distance: the
    // live ray must already intersect the actor's hitbox. Non-anti-cheat mode
    // keeps the old cone acquisition.
    Aabb crossBox{};
    float crossIn = 0.0f;
    float crossOut = 0.0f;
    const bool onCrosshair =
        m_bridge.getActorBounds(actor, crossBox) &&
        rayBoxInterval(eye, crossDir, crossBox, crossIn, crossOut) &&
        crossOut > 0.0f;
    const bool farActor = distance > kVanillaAttackReach;
    const bool keepLocked = settings.targetLock && current.actor &&
                            actor == current.actor;
    const bool manualFocusActor = manualFocusFresh && actor == manualActor;
    const float farT = farRangeT(distance);
    if (settings.antiCheatMode) {
      if (!onCrosshair) continue;
    } else if (manualFocusActor) {
      const float manualCone =
          farActor ? 6.0f
                   : std::min(std::max(assistFov, 80.0f), 80.0f);
      if (angular > manualCone) continue;
    } else if (keepLocked) {
      const float holdCone = std::min(assistFov, 80.0f - 60.0f * farT);
      if (angular > holdCone) continue;
    } else if (farActor) {
      const float farAcquire = 28.0f - 14.0f * farT;
      if (angular > std::min(assistFov, farAcquire)) continue;
    } else if (assistFov < 359.5f && angular > assistFov) {
      continue;
    }

    // Не наводимся/не выбираем цель сквозь блоки.
    if (!m_bridge.hasLineOfSight(player, eye, point)) {
      continue;
    }

    Target candidate{};
    candidate.actor = actor;
    candidate.point = point;
    candidate.distance = distance;
    candidate.angle = angular;
    candidate.yaw = angles.yaw;
    candidate.pitch = angles.pitch;
    candidate.valid = true;
    if (candidateCount < candidateCap) candidates[candidateCount++] = candidate;

    if (hitActor && actor == hitActor) {
      triggerTarget = candidate;
    }
    // Any actor actually under the live crosshair ray is the focus target,
    // even with TriggerBot disabled. Without this, a manual click can hit the
    // actor under the crosshair while the locked AimAssist target is someone
    // else (or behind the camera), producing the wrong rotation at the hit.
    {
      int priority = 0;
      float entry = FLT_MAX;
      if (manualFocusActor) {
        priority = 2;
        entry = 0.0f;
      } else if (onCrosshair) {
        priority = 1;
        entry = std::max(crossIn, 0.0f);
      }
      if (priority > focusPriority ||
          (priority == focusPriority && priority > 0 &&
           (entry < focusEntry ||
            (entry == focusEntry && angular < focusTarget.angle)))) {
        focusTarget = candidate;
        focusEntry = entry;
        focusPriority = priority;
      }
    }

    if (actor == current.actor) {
      current = candidate;
      currentStillValid = true;
    }

    if (candidate.angle < bestAngle.angle) {
      bestAngle = candidate;
    }
    if (candidate.distance < bestDistance.distance) {
      bestDistance = candidate;
    }
  }

  // Hard engagement lock. While the current target is alive, visible and
  // inside its forward lock cone, keep aiming at it. v48: the lock yields
  // immediately when TriggerBot or the live crosshair ray points at another
  // actor, and it no longer turns the camera around toward an actor that ran
  // behind the player.
  // currentInList обязателен: если цель умерла/выгрузилась, m_target.actor —
  // висячий указатель, и readHealth() уходил в освобождённый ECS-реестр
  // (SIGSEGV ровно в момент добивания цели).
  bool lockBroken = false;
  if (settings.targetLock && m_target.valid && m_target.actor &&
      currentInList) {
    const bool playerActor = m_bridge.isPlayer(m_target.actor);
    const bool allowed =
        playerActor ? settings.targetPlayers : settings.targetMobs;
    // v39: lock retention is bounded by the user's aim range, not by the
    // separate targetLockRange (default 7) which kept aiming past 3 blocks.
    const float lockRange = settings.range;
    const Vec3 lockPoint =
        getTargetPoint(m_target.actor, settings.targetBone, true);
    Vec3 lockPos{};
    const bool havePos = m_bridge.getPosition(m_target.actor, lockPos);
    if (allowed && havePos) {
      const float lockDist = horizontalRangeXZ(lockPos, localPos);
      const bool alive = gameecs::readHealth(m_target.actor) > 0.05f;
      const bool los = m_bridge.hasLineOfSight(player, eye, lockPoint);
      if (alive && lockDist <= lockRange && los) {
        const Angles a = calculateAnglesToPoint(lockPoint);
        const float ly = shortestDelta(localYaw, a.yaw);
        const float lp = a.pitch - localPitch;
        const float lockAng = std::sqrt(ly * ly + lp * lp);
        // v48: hold every locked target inside the same forward cone.
        // A 360-degree melee lock turned the camera to an actor behind the
        // player and ignored whoever was actually under the crosshair; a
        // 180-degree snap is also the clearest server rotation marker.
        const bool antiCrosshair = settings.antiCheatMode;
        const float lockCone =
            antiCrosshair
                ? std::min(assistFov, 6.0f)
                : std::min(assistFov,
                           80.0f - 60.0f * farRangeT(lockDist));
        // The hard lock must follow the same crosshair policy as the
        // candidate loop, otherwise it would re-lock an actor that just left
        // the crosshair and keep rotating after it.
        bool crosshairHit = true;
        if (antiCrosshair) {
          Aabb lockBox{};
          float lockIn = 0.0f;
          float lockOut = 0.0f;
          crosshairHit =
              m_bridge.getActorBounds(m_target.actor, lockBox) &&
              rayBoxInterval(eye, crossDir, lockBox, lockIn, lockOut) &&
              lockOut > 0.0f;
        }
        if ((triggerTarget.valid && triggerTarget.actor != m_target.actor) ||
            (focusTarget.valid && focusTarget.actor != m_target.actor)) {
          lockBroken = true;
        }
        if (lockAng <= lockCone && crosshairHit && !lockBroken) {
        Target locked{};
        locked.actor = m_target.actor;
        locked.point = lockPoint;
        locked.distance = lockDist;
        locked.yaw = a.yaw;
        locked.pitch = a.pitch;
        locked.angle = lockAng;
        locked.valid = true;
        // v9: soft attention lock. The player does not stare at one target
        // forever while a much better-placed opponent is in front, and does
        // not swap the instant the score improves either: reevaluation happens
        // on a session-drawn dwell, with an advantage threshold, stickiness
        // (attention capture), and a drawn hesitation before the switch.
        if (bestAngle.valid && bestAngle.actor != m_target.actor) {
          const float adv = 0.5f * (m_sessLockAdvLo + m_sessLockAdvHi);
          const bool muchBetter =
              bestAngle.angle + adv < locked.angle &&
              locked.angle > m_sessLockMinAngle;
          const bool nearRange =
              lockDist > lockRange * m_sessNearRangeFrac &&
              bestAngle.angle +
                      (0.7f + 0.8f * m_sessStickiness) <
                  locked.angle;
          const bool lowHealth =
              gameecs::readHealth(m_target.actor) < m_sessLowHealth &&
              bestAngle.angle +
                      (1.0f + 1.2f * m_sessStickiness) <
                  locked.angle;
          if (muchBetter || nearRange || lowHealth) {
            const int64_t evalNow = nowMs();
            if (m_lockReevalAt == 0) {
              m_lockReevalAt = evalNow + static_cast<int64_t>(
                  randomFloat(m_sessLockReevalLoMs, m_sessLockReevalHiMs));
            }
            if (evalNow >= m_lockReevalAt) {
              if (m_hesitateActor != bestAngle.actor) {
                if (randomFloat(0.0f, 1.0f) < m_sessStickiness) {
                  m_hesitateActor = nullptr;
                  m_switchHesitateUntil = 0;
                  m_lockReevalAt = evalNow + static_cast<int64_t>(
                      randomFloat(m_sessLockReevalLoMs,
                                  m_sessLockReevalHiMs));
                } else {
                  m_hesitateActor = bestAngle.actor;
                  float hes =
                      clampf((58.0f + std::fabs(gaussRandom()) * 125.0f) *
                                 m_sessSwitchScale,
                             32.0f, 420.0f);
                  if (randomFloat(0.0f, 1.0f) <
                      clampf(0.06f + 0.30f * m_sessStickiness, 0.06f, 0.30f)) {
                    hes += clampf(
                        (50.0f + std::fabs(gaussRandom()) * 90.0f) *
                            m_sessSwitchScale,
                        40.0f, 300.0f);
                  }
                  m_switchHesitateUntil =
                      evalNow +
                      static_cast<int64_t>(std::max(35.0f, hes));
                  m_lockReevalAt = evalNow + static_cast<int64_t>(
                      randomFloat(m_sessLockReevalLoMs,
                                  m_sessLockReevalHiMs));
                }
              }
              if (m_hesitateActor == bestAngle.actor &&
                  evalNow >= m_switchHesitateUntil) {
                lockBroken = true;
              }
            }
          } else {
            m_lockReevalAt = 0;
            if (m_hesitateActor == bestAngle.actor) m_hesitateActor = nullptr;
          }
        }
        if (!lockBroken) {
          m_target = locked;
          m_target.valid = true;
          m_targetGrace = settings.targetGraceFrames;
          return;
        }
        }
      }
    }
  }

  Target chosen = settings.targetPriority == TargetPriority::Angle
                      ? bestAngle
                      : bestDistance;

  // v9 attention selection: humans do not compute the exact optimum every
  // frame. Candidates are scored with a noisy utility (eccentricity, a small
  // distance preference, peripheral neglect) plus a sticky bonus for the
  // current target, and the pick is rejected if it is grossly worse than the
  // best candidate. This broadens acquisition and re-acquisition choices
  // across a long session.
  if (chosen.valid && candidateCount >= 2 && !triggerTarget.valid &&
      !currentStillValid) {
    Target noisy{};
    float noisyScore = FLT_MAX;
    const bool anglePrio = settings.targetPriority == TargetPriority::Angle;
    for (int i = 0; i < candidateCount; ++i) {
      const Target &c = candidates[i];
      float score;
      if (anglePrio) {
        score = c.angle + m_sessAngleDistBonus * c.distance;
      } else {
        score = c.distance * m_sessDistWeight + c.angle;
      }
      const float eccWeight =
          0.65f + m_sessEccWeight *
                      clampf(c.angle / (35.0f + 15.0f * m_sessStickiness),
                             0.0f, 1.0f);
      const uint64_t actorKey =
          reinterpret_cast<uintptr_t>(c.actor) ^ m_sessTieSalt;
      score += selectionGauss(actorKey ^ 0x5bd1e9955bd1e995ULL) *
               m_sessAttnNoise * eccWeight * m_sessScoreNoiseScale;
      if (assistFov < 359.5f) {
        const float coneStart =
            assistFov * clampf(m_sessConeSoftFrac, 0.58f, 0.92f);
        if (c.angle > coneStart) {
          const float edgeT = clampf(
              (c.angle - coneStart) / std::max(0.5f, assistFov - coneStart),
              0.0f, 1.0f);
          score += edgeT * edgeT *
                   clampf(m_sessConePenalty, 0.8f, 4.5f) * m_sessAttnNoise *
                   m_sessScoreNoiseScale;
        }
      }
      uint64_t t = actorKey;
      t ^= t >> 33;
      t *= 0xff51afd7ed558ccdULL;
      t ^= t >> 33;
      score += static_cast<float>((t >> 40) & 0xFFFFu) * (0.035f / 65535.0f);
      if (c.actor == m_target.actor) {
        score -= m_sessStickiness * 3.0f;
      }
      if (score < noisyScore) {
        noisyScore = score;
        noisy = c;
      }
    }
    if (noisy.valid) {
      const bool notGrosslyWorse =
          anglePrio ? (noisy.angle < chosen.angle * 1.9f + 6.0f)
                    : (noisy.distance < chosen.distance * 1.8f + 2.0f);
      if (notGrosslyWorse) chosen = noisy;
    }
  }

  // Attention noise: when acquiring or switching, a human sometimes picks a
  // near-tie candidate instead of the strictly optimal one. Only candidates
  // within a tight band of the best score are eligible.
  if (chosen.valid && candidateCount >= 2 && !triggerTarget.valid &&
      (!currentStillValid || chosen.actor != current.actor)) {
    const bool anglePrio = settings.targetPriority == TargetPriority::Angle;
    Target pool[8];
    int poolCount = 0;
    for (int i = 0; i < candidateCount; ++i) {
      const Target &c = candidates[i];
      if (c.actor == chosen.actor) continue;
      const bool close =
          anglePrio
              ? (c.angle <= chosen.angle * m_sessNearTieBand +
                                0.6f + 2.0f * (m_sessNearTieBand - 1.18f))
              : (c.distance <= chosen.distance +
                                  0.6f + 3.0f * (m_sessNearTieBand - 1.18f));
      if (close && poolCount < 8) pool[poolCount++] = c;
    }
    if (poolCount > 0 && randomFloat(0.0f, 1.0f) < m_sessNearTieProb) {
      chosen = pool[randomInt(0, poolCount - 1)];
    }
  }

  // Приоритет цели под прицелом: TriggerBot и ручной удар должны вести
  // наведение, а не старая заблокированная цель.
  const bool triggerOverride = triggerTarget.valid;
  const bool focusOverride = !triggerOverride && focusTarget.valid;
  if (triggerOverride) {
    chosen = triggerTarget;
  } else if (focusOverride) {
    chosen = focusTarget;
  }

  // Target lock: удерживаем выбранную цель, пока она валидна. Быстрое
  // переключение остаётся только когда прицел стоит точно на другой цели.
  if (settings.targetLock && currentStillValid && !triggerOverride &&
      !focusOverride && !lockBroken) {
    // Hard lock while the target is alive and visible. The only legitimate
    // switch is the TriggerBot ray picking a different actor (handled above),
    // or the current target becoming invalid. Angle-based switching between
    // two nearby enemies moved the goal tens of degrees and looked like a
    // teleport even when the per-frame step was small.
    chosen = current;
  }

  bool better = triggerOverride || focusOverride;
  bool directHit = false;
  if (!triggerOverride && !focusOverride && currentStillValid &&
      chosen.valid) {
    if (chosen.actor != current.actor) {
      const float hitDeg = clampf(m_sessDirectHitDeg, 0.7f, 2.8f);
      const float t = clampf(
          (hitDeg * 1.28f - chosen.angle) / std::max(0.2f, hitDeg * 0.56f),
          0.0f, 1.0f);
      const float chance = t * t * (3.0f - 2.0f * t);
      const uint64_t hitKey =
          reinterpret_cast<uintptr_t>(chosen.actor) ^
          reinterpret_cast<uintptr_t>(current.actor) ^
          static_cast<uint64_t>(m_lastSwitchMs) ^ m_sessTieSalt;
      directHit = selectionUnit(hitKey ^ 0x9e3779b97f4a7c15ULL) < chance;
    }
    // v12: while the current target is valid, switching needs a clear
    // margin, not a noisy near-tie. This prevents the crosshair toggling
    // between two targets (which looked like back-and-forth drift) while
    // keeping acquisition and re-acquisition varied.
    const float holdMargin =
        std::max(settings.switchHysteresisDeg,
                 (1.4f + 2.2f * m_sessStickiness) *
                     clampf(m_sessHysteresisScale, 0.70f, 1.40f) *
                     clampf(m_sessPriorityMarginScale, 0.62f, 1.50f));
    if (settings.targetPriority == TargetPriority::Angle) {
      better = directHit || chosen.angle + holdMargin < current.angle;
    } else {
      const float pm = clampf(m_sessPriorityMarginScale, 0.62f, 1.50f);
      better = directHit ||
               (chosen.distance + 1.2f * pm < current.distance &&
                chosen.angle + 1.0f * pm < current.angle);
    }
    // Минимальное время удержания цели. Без него assist перескакивает
    // между двумя близкими целями каждый кадр (multi-aura паттерн).
    const int64_t switchNow = nowMs();
    const int switchDelay = m_currentSwitchDelayMs > 0
                                ? m_currentSwitchDelayMs
                                : settings.switchDelayMs;
    if (!directHit && switchDelay > 0 &&
        m_lastSwitchMs != 0 &&
        switchNow - m_lastSwitchMs < switchDelay) {
      better = false;
    }
    // v7 switch hesitation: even when another target is better, a human
    // needs 40-280 ms to redirect attention. The pending candidate is
    // remembered so the delay is not restarted every frame.
    if (lockBroken && chosen.valid) {
      better = true;
    } else if (better && chosen.actor != current.actor) {
      if (m_hesitateActor != chosen.actor) {
        m_hesitateActor = chosen.actor;
        const float base =
            clampf((directHit ? 50.0f : 92.0f) *
                       std::exp(0.22f * gaussRandom()),
                   24.0f, 160.0f);
        const float spread =
            clampf((directHit ? 42.0f : 92.0f) *
                       std::exp(0.35f * gaussRandom()),
                   14.0f, 240.0f);
        float hes = (base + spread) * m_sessSwitchScale;
        if (randomFloat(0.0f, 1.0f) <
            clampf(0.06f + 0.24f * m_sessStickiness, 0.06f, 0.28f)) {
          hes += clampf(
              (38.0f + std::fabs(gaussRandom()) * 75.0f) *
                  m_sessSwitchScale,
              30.0f, 250.0f);
        }
        m_switchHesitateUntil =
            switchNow + static_cast<int64_t>(std::max(25.0f, hes));
        better = false;
      } else if (switchNow < m_switchHesitateUntil) {
        better = false;
      }
    } else if (!better) {
      m_hesitateActor = nullptr;
      m_switchHesitateUntil = 0;
    }
  }

  // Sticky target: пока тики не вышли, держим текущую цель, но игрок,
  // оказавшийся прямо под прицелом, перехватывает цель сразу.
  const int graceDraw =
      settings.targetGraceFrames > 0
          ? std::max(1, std::min(20, m_targetGraceDraw > 0
                                         ? m_targetGraceDraw
                                         : settings.targetGraceFrames))
          : 0;
  if (currentStillValid && m_stickyLeft > 0 && !better) {
    m_target = current;
    m_target.valid = true;
    m_targetGrace = graceDraw;
    return;
  }

  if (currentStillValid && !better) {
    m_target = current;
    m_target.valid = true;
    m_targetGrace = graceDraw;
    return;
  }

  if (chosen.valid) {
    const bool switched = chosen.actor != m_target.actor;
    if (switched && aimbot::diagLogActive()) {
      const char *why =
          triggerOverride
              ? "trigger"
              : (focusOverride
                     ? (focusPriority == 2 ? "manual" : "crosshair")
                     : (lockBroken ? "lock_break" : "select"));
      aimbot::diagLog(kTag,
                      "target switch actor=%p from=%p reason=%s angle=%.2f "
                      "dist=%.2f",
                      chosen.actor, m_target.actor, why,
                      static_cast<double>(chosen.angle),
                      static_cast<double>(chosen.distance));
    }
    m_target = chosen;
    if (switched) {
      // Не переносим скорость с прошлой цели: иначе рывок на переключении.
      m_velYaw = 0.0f;
      m_velPitch = 0.0f;
      m_targetHistory.clear();
      m_historyActor = chosen.actor;
      m_aimEngageAtMs = 0;
      m_lastAimActor = nullptr;
      m_lastSwitchMs = nowMs();
      m_currentSwitchDelayMs = std::max(
          25, static_cast<int>((settings.switchDelayMs + randomInt(-30, 60)) *
                               m_sessSwitchScale));
      m_aimPointActor = nullptr;
      m_nextAimPointMs = 0;
      m_serverViewSinceMs = 0;
      m_hesitateActor = nullptr;
      m_switchHesitateUntil = 0;
      m_lockReevalAt = 0;
      m_targetGraceDraw =
          settings.targetGraceFrames > 0
              ? std::max(1, std::min(16, settings.targetGraceFrames +
                                              randomInt(-2, 5)))
              : 0;
      resetHumanProfile();
    }
    m_stickyLeft = std::max(0, settings.stickyTicks);
    m_target.valid = true;
    m_targetGrace =
        settings.targetGraceFrames > 0
            ? std::max(1, m_targetGraceDraw > 0
                              ? m_targetGraceDraw
                              : settings.targetGraceFrames)
            : 0;
  } else if (currentStillValid) {
    m_target = current;
    m_target.valid = true;
    m_targetGrace = graceDraw;
  } else if (!settings.antiCheatMode && m_target.valid &&
             m_targetGrace > 0) {
    // Актёр мог выпасть из nearby-списка на кадр при проходе рядом/сзади.
    // Держим последнюю цель ещё несколько кадров, но только пока она
    // реально в пределах настроенной дистанции и видима.
    const Vec3 stillPoint =
        getTargetPoint(m_target.actor, settings.targetBone, settings.triggerBot);
    Vec3 localPos{};
    if (!m_bridge.getPosition(player, localPos)) {
      localPos = {eye.x, eye.y - 1.62f, eye.z};
    }
    Vec3 stillPos{};
    const bool haveStillPos =
        m_bridge.getPosition(m_target.actor, stillPos);
    const float stillDist =
        haveStillPos ? horizontalRangeXZ(stillPos, localPos)
                     : FLT_MAX;
    if (stillDist <= settings.range &&
        m_bridge.hasLineOfSight(player, eye, stillPoint)) {
      --m_targetGrace;
      m_target.valid = true;
    } else {
      clearTarget();
    }
  } else {
    clearTarget();
  }
}

// ============================================================
// Триггер: луч прицела против хитбоксов
// ============================================================
void AimAssist::kaReset() {
  {
    std::lock_guard<std::mutex> lock(m_kaAttackMutex);
    m_kaAttackRequest = {};
  }
  m_kv = KaV2State{};
  m_kaLastCritSampleMs = 0;
  m_kaCritUpdated = false;
  m_kaPending = {};
  m_kaPattern = {};
  m_kaLockedTarget = nullptr;
  m_kaLastSentYaw = 0.0f;
  m_kaLastSentPitch = 0.0f;
  m_kaLastSentYawInit = false;
  m_kaSprintResetTicks = 0;
  m_kaSprintPacketSuppressUntil = 0;
  m_kaSprintRestoreUntil = 0;
  m_kaTickRotationSaved = false;
  m_kaTickSavedRotation = {};
  m_kaTickSprintCaptured = false;
  m_kaTickSprintWas = false;
  m_kaTickSprintRestorePending = false;
  m_kaNextAtkAt = 0;
  m_kaNextCritAt = 0;
  m_kaCritFireAt = 0;
  m_kaLastCritAt = 0;
  m_kaJumpPulseTicks = 0;
  m_kaJumpReleasePending = false;
  m_kaJumpCooldownUntil = 0;
  m_kaGroundHitAt = 0;
  m_kaIdleUntil = 0;
  m_kaAttackHoldUntil = 0;
  m_kaHoldScheduled = false;
  m_kaBiasYaw = 0.0f;
  m_kaBiasPitch = 0.0f;
  m_kaAimOffsetYaw = 0.0f;
  m_kaAimOffsetPitch = 0.0f;
  m_kaAimOffsetUntil = 0;
  m_kaPoseYaw = 0.0f;
  m_kaPosePitch = 0.0f;
  m_kaPoseHeadYaw = 0.0f;
  m_kaPoseInit = false;
  m_kaHeadInit = false;
  m_kaPoseAtMs = 0;
  m_kaTurnDegPerSec = randomFloat(1100.0f, 2300.0f);
  m_kaWanderAmpYaw = randomFloat(0.6f, 3.0f);
  m_kaWanderAmpPitch = randomFloat(0.4f, 2.0f);
  m_kaWanderFreqYaw = randomFloat(0.30f, 1.10f);
  m_kaWanderFreqPitch = randomFloat(0.22f, 0.90f);
  m_kaWanderPhaseYaw = randomFloat(0.0f, 6.2831853f);
  m_kaWanderPhaseYaw2 = randomFloat(0.0f, 6.2831853f);
  m_kaWanderPhasePitch = randomFloat(0.0f, 6.2831853f);
  m_kaOrbitPhaseX = randomFloat(0.0f, 6.2831853f);
  m_kaOrbitPhaseY = randomFloat(0.0f, 6.2831853f);
  m_kaOrbitPhaseZ = randomFloat(0.0f, 6.2831853f);
  m_kaOrbitFreqX = randomFloat(0.25f, 0.95f);
  m_kaOrbitFreqY = randomFloat(0.18f, 0.75f);
  m_kaOrbitFreqZ = randomFloat(0.22f, 0.85f);
  m_kaOrbitRadius = randomFloat(0.018f, 0.060f);
  m_kaOrbitOffset = {};
  m_kaOrbitAtMs = 0;
  m_kaMoveRotateDeg = randomFloat(1.2f, 3.5f);
  m_kaCritWindowBaseMs = static_cast<int64_t>(randomFloat(465.0f, 520.0f));
  m_kaCritWindowJitterMs = static_cast<int64_t>(randomFloat(90.0f, 175.0f));
  m_kaJumpCooldownBaseMs = static_cast<int64_t>(randomFloat(260.0f, 340.0f));
  m_kaJumpCooldownJitterMs = static_cast<int64_t>(randomFloat(60.0f, 140.0f));
  m_kaMissChance = randomFloat(1.5f, 3.5f);
  m_kaMissForceAfter = 35 + static_cast<int>(randomFloat(0.0f, 26.0f));
  m_kaHitsSinceMiss = 0;
  m_kaMissRolled = false;
  m_kaMissThisAttempt = false;
  m_kaFieldJitterScale = randomFloat(0.60f, 1.80f);
  m_kaHoldChance = randomFloat(0.30f, 0.60f);
  m_kaPattern = {};
  m_kaRecentHitPoints.clear();
  m_kaFreshHit = {};
  m_kaFreshHitActor = nullptr;
  m_kaFreshHitValid = false;
  m_kaFreshHitAt = 0;
  m_kaHitOffsetValid = false;
  m_kaDecoyPending = 0;
  m_kaNextDecoyAt = 0;
  m_kaNextWanderReinit = 0;
  m_kaArmed = false;
  m_kaOffLead = -1;
  m_kaCritDoneInAir = false;
  m_kaCritOnGround = true;
  m_kaCritMotionY = 0.0f;
  m_kaCritInWater = false;
  m_kaCritOnLadder = false;
  m_kaCritUpdated = false;
  m_kaCritSprinting = false;
  m_kaCritHasFallDistance = false;
  m_kaCritFallDistance = 0.0f;
  m_kaCritFallGate = -0.15f;
  m_kaCritMinFall = 0.08f;
  m_kaGroundValid = false;
  m_kaGroundY = 0.0f;
  m_kaLastFeetY = 0.0f;
  m_kaLastFeetValid = false;
  m_kaLastCritSampleMs = 0;
  m_kaLastTickMs = 0;
  m_kaLastPacketMs = 0;
  kaHumanReset();
}


float AimAssist::kaHlProfile(float u) const {
  // Asymmetric saccade velocity profile: fast acceleration, slower decay.
  constexpr float up = 0.32f;
  if (u <= 0.0f || u >= 1.0f) return 0.0f;
  if (u < up) return std::pow(u / up, 1.7f);
  return std::exp(-std::pow((u - up) / 0.24f, 2.0f));
}

void AimAssist::kaHumanReset() {
  m_kaHlTargetHist.clear();
  m_kaHlInit = false;
  m_kaHlActor = nullptr;
  m_kaHlState = 0;
  m_kaHlStateUntil = 0;
  m_kaHlReactUntil = 0;
  m_kaHlPauseUntil = 0;
  m_kaHlNextPauseAt = 0;
  m_kaHlLastMs = 0;
  m_kaHlEngageStart = 0;
  m_kaHlEngageSec = 0.0f;
  m_kaHlYaw = 0.0f;
  m_kaHlPitch = 0.0f;
  m_kaHlYawVel = 0.0f;
  m_kaHlPitchVel = 0.0f;
  m_kaHlMicroYaw = 0.0f;
  m_kaHlMicroPitch = 0.0f;
  m_kaHlSacStart = 0;
  m_kaHlSacDur = 0.06f;
  m_kaHlSacPeak = 400.0f;
  m_kaHlSacArea = 0.42f;
  m_kaHlSacDirYaw = 1.0f;
  m_kaHlSacDirPitch = 0.0f;
  m_kaHlSacCurve = 0.0f;
  m_kaHlSacAmp = 0.0f;
  m_kaHlSacStartErrYaw = 0.0f;
  m_kaHlSacStartErrPitch = 0.0f;
  m_kaHlD0 = 0.022f;
  m_kaHlKD = 0.0023f;
  m_kaHlPeakCap = 1100.0f;
  m_kaHlPursuitGain = 0.85f;
  m_kaHlPredLead = 0.10f;
  m_kaHlLatencyS = 0.06f;
  m_kaHlCatchThresh = 3.5f;
  m_kaHlSettleThresh = 1.2f;
  m_kaHlOvershootProb = 0.20f;
  m_kaHlOvershootAmp = 0.07f;
  m_kaHlArcScale = 0.10f;
  m_kaHlTremorScale = 1.0f;
  m_kaHlDriftScale = 1.0f;
  m_kaHlMicroScale = 1.0f;
  m_kaHlAdapt = 1.0f;
  m_kaHlTgtVelYaw = 0.0f;
  m_kaHlTgtVelPitch = 0.0f;
  m_kaHlDriftYaw = 0.0f;
  m_kaHlDriftPitch = 0.0f;
  m_kaHlTremYaw = 0.0f;
  m_kaHlTremPitch = 0.0f;
  m_kaHlJitYaw = 0.0f;
  m_kaHlJitPitch = 0.0f;
  m_kaHlNextMicroAt = 0;
  m_kaHlMicroLeft = 0;
  m_kaHlNextReinit = 0;
  m_kaHlAimOffYaw = 0.0f;
  m_kaHlAimOffPitch = 0.0f;
  m_kaHlGainMod = 1.0f;
  m_kaNextGainReinit = 0;
  m_kaHlTickCapDeg = randomFloat(21.0f, 31.0f);
  m_kaNextTickCapReinit = 0;
  m_kaHlLastPktAirMs = 0;
  m_humEnergy = 1.0f;
  m_humWarmup = 0.0f;
  m_humStress = 0.0f;
  m_humLastCombatMs = 0;
  m_humClickKickYaw = 0.0f;
  m_humClickKickPitch = 0.0f;
  m_humSlipYaw = 0.0f;
  m_humSlipPitch = 0.0f;
  m_humWanderYaw = 0.0f;
  m_humWanderPitch = 0.0f;
  m_humPostureYaw = 0.0f;
  m_humPosturePitch = 0.0f;
  m_humPredErrYaw = 0.0f;
  m_humPredErrPitch = 0.0f;
  m_humAimBiasYaw = 0.0f;
  m_humAimBiasPitch = 0.0f;
  m_humNextAimBiasAt = 0;
  m_humPrevVelYaw = 0.0f;
  m_humPrevVelPitch = 0.0f;
  m_humRevUntil = 0;
  m_humNextFixAt = 0;
  m_humGroundValid = false;
  m_humPrevOnGround = true;
  m_humLandKickYaw = 0.0f;
  m_humLandKickPitch = 0.0f;
  m_humConsecutiveCrits = 0;
  m_humNextJumpTryAt = 0;
  if (m_humMouseStep <= 0.0f) {
    // Derive the count step from a plausible in-game sensitivity instead of a
    // free-floating constant: 8 * (0.6*s + 0.2)^3 * 0.15 deg per mouse count.
    // The resulting GCD between successive rotations is a real sensitivity
    // value, not an arbitrary grid a turn check can reject.
    const float sens = randomFloat(0.30f, 0.55f);
    const float f = 0.6f * sens + 0.2f;
    m_humMouseStep = std::max(0.04f, 8.0f * f * f * f * 0.15f);
  }
  if (m_humTremHzY <= 0.0f) {
    m_humTremHzY = randomFloat(7.5f, 12.0f);
    m_humTremHzP = randomFloat(6.5f, 10.5f);
    m_humTremPhY = randomFloat(0.0f, 6.283f);
    m_humTremPhP = randomFloat(0.0f, 6.283f);
    m_humTremAmpY = randomFloat(0.028f, 0.055f);
    m_humTremAmpP = randomFloat(0.022f, 0.045f);
  }
  m_humNextSlipAt = 0;
  m_humNextBlinkAt = 0;
  m_humBlinkUntil = 0;
  m_humOwnSwayYaw = 0.0f;
  m_humOwnSwayPitch = 0.0f;
  m_humPrevX = 0.0f;
  m_humPrevZ = 0.0f;
  m_humPrevValid = false;
  m_humSpeed = 0.0f;
  m_humBurstLeft = 0;
  m_humBurstUntil = 0;
  m_humBurstIntervalMs = 0.0f;
  m_kaSentYaw.store(0.0f, std::memory_order_relaxed);
  m_kaSentPitch.store(0.0f, std::memory_order_relaxed);
  m_kaSentAt.store(0, std::memory_order_relaxed);
  m_kaPrevSentYaw.store(0.0f, std::memory_order_relaxed);
  m_kaPrevSentPitch.store(0.0f, std::memory_order_relaxed);
  m_kaPrevSentAt.store(0, std::memory_order_relaxed);
  m_authCommitSeq.store(0, std::memory_order_relaxed);
  m_authCommitSynthetic.store(false, std::memory_order_relaxed);
  m_swingWasActive = false;
  m_swingLastTicks = 0;
  m_lastModuleAttackMs = 0;
  m_manualAttackMs.store(0, std::memory_order_release);
  m_manualActor.store(nullptr, std::memory_order_release);
  m_manualHoldUntilMs = 0;
  m_manualHoldActive = false;
}

void AimAssist::kaHlStartSaccade(float errYaw, float errPitch,
                                 float ampScale, bool corrective) {
  const float mag = std::sqrt(errYaw * errYaw + errPitch * errPitch);
  if (mag < 0.04f) return;
  const int64_t now = nowMs();

  float amp = mag * ampScale;
  // Motor noise: humans are usually slightly hypometric, sometimes overshoot.
  if (!corrective && randomFloat(0.0f, 1.0f) < 0.35f) {
    amp *= randomFloat(0.90f, 0.985f);
  }
  if (randomFloat(0.0f, 1.0f) < m_kaHlOvershootProb) {
    amp *= 1.0f + randomFloat(0.30f, 1.0f) * m_kaHlOvershootAmp;
  }
  amp *= m_kaHlAdapt;

  const float inv = 1.0f / std::max(mag, 0.001f);
  m_kaHlSacDirYaw = errYaw * inv;
  m_kaHlSacDirPitch = errPitch * inv;
  m_kaHlSacAmp = amp;
  m_kaHlSacDur = (m_kaHlD0 + m_kaHlKD * amp) * randomFloat(0.88f, 1.15f);
  if (m_kaHlSacDur < 0.02f) m_kaHlSacDur = 0.02f;

  float area = 0.0f;
  const int n = 200;
  for (int i = 0; i < n; ++i) {
    area += kaHlProfile((static_cast<float>(i) + 0.5f) / n) /
            static_cast<float>(n);
  }
  m_kaHlSacArea = std::max(area, 0.15f);

  const float fatigueSpeed =
      1.0f - std::min(0.10f, 0.0025f * m_kaHlEngageSec);
  m_kaHlSacPeak = std::min(
      m_kaHlPeakCap,
      amp / (m_kaHlSacDur * m_kaHlSacArea) * fatigueSpeed);
  m_kaHlSacCurve =
      m_kaHlArcScale * std::min(amp, 35.0f) * randomFloat(-1.0f, 1.0f) * 0.06f;
  m_kaHlSacStartErrYaw = errYaw;
  m_kaHlSacStartErrPitch = errPitch;
  m_kaHlSacStart = now;
  m_kaHlState = 1;
}

// Visible, packetless killaura rotation driven by an oculomotor model:
// reaction time, delayed target perception, predictive smooth pursuit,
// main-sequence saccades with asymmetric velocity, post-saccadic glissade,
// corrective micro-saccades, motor learning, fatigue and correlated hand
// noise. The result is written straight to the real view, so every outgoing
// PlayerAuthInput carries exactly what the player sees.
void AimAssist::kaHumanStep(float dt, const Settings &settings, void *player,
                            void *target, float targetYaw, float targetPitch) {
  if (!player) return;
  const int64_t now = nowMs();
  dt = clampf(dt, 0.0005f, 0.05f);

  ViewAngles cur{};
  if (!m_bridge.getViewAngles(player, cur)) return;
  if (!std::isfinite(cur.yaw) || !std::isfinite(cur.pitch)) return;

  if (!m_kaHlInit) {
    m_kaHlInit = true;
    m_kaHlYaw = cur.yaw;
    m_kaHlPitch = cur.pitch;
    m_kaHlLastMs = now;
  }

  constexpr float kTau = 6.2831853f;

  if (target != m_kaHlActor) {
    m_kaHlActor = target;
    m_kaHlEngageStart = now;
    m_kaHlEngageSec = 0.0f;
    m_kaHlTargetHist.clear();
    // Hand keeps a bit of momentum from the previous target instead of
    // stopping dead on a switch.
    m_kaHlYawVel *= 0.75f;
    m_kaHlPitchVel *= 0.75f;
    m_kaHlMicroYaw = 0.0f;
    m_kaHlMicroPitch = 0.0f;
    m_kaHlTgtVelYaw = 0.0f;
    m_kaHlTgtVelPitch = 0.0f;
    m_kaHlAdapt = 1.0f;
    m_kaHlDriftYaw = 0.0f;
    m_kaHlDriftPitch = 0.0f;
    m_kaHlTremYaw = 0.0f;
    m_kaHlTremPitch = 0.0f;
    m_kaHlJitYaw = 0.0f;
    m_kaHlJitPitch = 0.0f;
    m_kaHlState = 0;
    m_kaHlPauseUntil = 0;
    m_kaHlNextPauseAt = now + randomInt(1500, 4800);
    m_kaHlNextMicroAt = now + randomInt(200, 900);
    m_kaHlMicroLeft = 0;
    m_kaHlAimOffYaw = randomFloat(-0.45f, 0.45f);
    m_kaHlAimOffPitch = randomFloat(-0.35f, 0.35f);
    m_kaHlGainMod = randomFloat(0.80f, 1.16f);
    m_kaNextGainReinit = now + randomInt(700, 2200);
    m_kaHlTickCapDeg = randomFloat(21.0f, 31.0f);
    m_kaNextTickCapReinit = now + randomInt(900, 2600);
    m_humNextSlipAt = now + randomInt(1800, 5400);
    m_humWanderYaw = 0.0f;
    m_humWanderPitch = 0.0f;
    m_humPredErrYaw = 0.0f;
    m_humPredErrPitch = 0.0f;
    m_humAimBiasYaw = 0.0f;
    m_humAimBiasPitch = 0.0f;
    m_humNextAimBiasAt = now + randomInt(900, 2800);
    m_humPrevVelYaw = 0.0f;
    m_humPrevVelPitch = 0.0f;
    m_humRevUntil = 0;
    m_humNextFixAt = now + randomInt(240, 900);
    m_humNextBlinkAt = now + randomInt(1800, 5200);
    m_humBlinkUntil = 0;

    // Fresh motor profile for every engagement; a fixed profile for a whole
    // session is a fingerprint.
    m_kaHlD0 = randomFloat(0.016f, 0.024f);
    m_kaHlKD = randomFloat(0.0017f, 0.0024f);
    m_kaHlPeakCap = clampf(randomFloat(640.0f, 920.0f) * m_sessSpeedScale,
                           540.0f, 1040.0f);
    m_kaHlPursuitGain = randomFloat(0.76f, 1.02f);
    m_kaHlPredLead = randomFloat(0.04f, 0.14f);
    m_kaHlLatencyS = randomFloat(0.038f, 0.078f);
    m_kaHlCatchThresh = randomFloat(2.4f, 4.6f);
    m_kaHlSettleThresh = randomFloat(0.8f, 1.6f);
    m_kaHlOvershootProb = randomFloat(0.10f, 0.30f);
    m_kaHlOvershootAmp = randomFloat(0.04f, 0.11f);
    m_kaHlArcScale = randomFloat(-1.0f, 1.2f);
    m_kaHlTremorScale = randomFloat(0.7f, 1.5f);
    m_kaHlDriftScale = randomFloat(0.6f, 1.4f);
    m_kaHlMicroScale = randomFloat(0.7f, 1.5f);

    // Reaction time scales with eccentricity (Hick/Fitts) plus jitter. The
    // floor is intentionally above human-reflex territory: FunTime plants
    // captcha/fake-bot targets and reacts to an instant first lock-on.
    const float dy = shortestDelta(cur.yaw, targetYaw);
    const float dp = targetPitch - cur.pitch;
    const float ecc = std::sqrt(dy * dy + dp * dp);
    float rt = drawReactionMs(
        (m_sessReactBase * 1.15f + m_sessReactEccCoef * 0.8f *
                                       std::log2(1.0f + ecc / 6.0f)) *
            m_sessReactionScale,
        m_sessReactSigma, m_sessReactionFloor, m_sessReactionCeil);
    if (randomFloat(0.0f, 1.0f) < m_sessInattProb) {
      rt += randomFloat(m_sessInattLoMs, m_sessInattHiMs);
    }
    const float warm = clampf(m_humWarmup, 0.0f, 1.0f);
    const float eng = clampf(m_humEnergy, 0.6f, 1.0f);
    const float strs = clampf(m_humStress, 0.0f, 1.0f);
    const float rtMod =
        clampf(1.28f - 0.42f * warm + 0.22f * (1.0f - eng) -
                   0.18f * strs + randomFloat(-0.08f, 0.10f),
               0.60f, 1.55f);
    rt = clampf(rt * rtMod, m_sessReactionFloor * 0.85f, 650.0f);
    m_kaHlReactUntil = now + static_cast<int64_t>(rt);
    return;
  }

  m_kaHlEngageSec = static_cast<float>(now - m_kaHlEngageStart) * 0.001f;
  const float fatigue = 1.0f + std::min(0.12f, m_kaHlEngageSec * 0.004f);

  // Correlated (OU) drift, tremor and micro-jitter. Unlike white noise these
  // produce smooth hand motion and a non-constant velocity spectrum.
  auto ou = [&](float &v, float tau, float sigma) {
    const float a = std::exp(-dt / tau);
    const float n =
        (randomFloat(-1.0f, 1.0f) + randomFloat(-1.0f, 1.0f)) * 0.7071f;
    v = a * v + std::sqrt(std::max(0.0f, 1.0f - a * a)) * sigma * n;
  };
  const float stressNow = clampf(m_humStress, 0.0f, 1.0f);
  const float energyNow = clampf(m_humEnergy, 0.6f, 1.0f);
  const float tremorFactor =
      m_kaHlTremorScale *
      (1.0f + 0.55f * stressNow + 0.60f * (1.0f - energyNow));
  ou(m_kaHlDriftYaw, 1.9f, 0.42f * m_kaHlDriftScale);
  ou(m_kaHlDriftPitch, 1.5f, 0.30f * m_kaHlDriftScale);
  // Slower, larger aim wander: real players never hold the exact centre.
  ou(m_humWanderYaw, 0.85f, 0.75f * (0.8f + 0.5f * stressNow));
  ou(m_humWanderPitch, 0.70f, 0.55f * (0.8f + 0.5f * stressNow));
  // Slow postural drift and imperfect prediction error (two more time scales
  // of hand motion so the spectrum is not a single OU process).
  ou(m_humPostureYaw, 4.5f, 1.05f);
  ou(m_humPosturePitch, 3.8f, 0.75f);
  ou(m_humPredErrYaw, 0.9f, 0.9f * (0.8f + 0.4f * stressNow));
  ou(m_humPredErrPitch, 0.8f, 0.65f * (0.8f + 0.4f * stressNow));
  ou(m_kaHlTremYaw, 0.055f, 0.055f * tremorFactor);
  ou(m_kaHlTremPitch, 0.050f, 0.045f * tremorFactor);
  ou(m_kaHlJitYaw, 0.022f, 0.035f * (0.8f + 0.5f * stressNow));
  ou(m_kaHlJitPitch, 0.022f, 0.030f * (0.8f + 0.5f * stressNow));
  // Personal aim error: a stable-yet-wandering few tenths of a degree that
  // keeps the resting crosshair off dead centre. It is deliberately included
  // in the tracking target (not in the view output only), so the player
  // genuinely looks at a slightly imperfect point on the body.
  ou(m_kaHlAimOffYaw, 1.35f, 0.34f * (0.8f + 0.5f * stressNow));
  ou(m_kaHlAimOffPitch, 1.15f, 0.24f * (0.8f + 0.5f * stressNow));
  if (now >= m_kaNextGainReinit) {
    m_kaNextGainReinit = now + randomInt(700, 2200);
    m_kaHlGainMod = randomFloat(0.78f, 1.18f);
  }
  if (now >= m_kaNextTickCapReinit) {
    m_kaNextTickCapReinit = now + randomInt(900, 2600);
    m_kaHlTickCapDeg = randomFloat(21.0f, 31.0f);
  }

  // Hand slips (mistakes while tracking), click kick and movement sway.
  if (now >= m_humNextSlipAt) {
    m_humNextSlipAt = now + randomInt(2400, 7200);
    const float slipMag = randomFloat(0.35f, 2.1f) *
                          (0.75f + 0.75f * stressNow) / energyNow;
    const float slipAng = randomFloat(0.0f, kTau);
    m_humSlipYaw = std::cos(slipAng) * slipMag;
    m_humSlipPitch = std::sin(slipAng) * slipMag * 0.75f;
  }
  m_humSlipYaw *= std::exp(-dt / 0.22f);
  m_humSlipPitch *= std::exp(-dt / 0.22f);
  m_humClickKickYaw *= std::exp(-dt / 0.06f);
  m_humClickKickPitch *= std::exp(-dt / 0.06f);

  // Slowly changing aim point: players drift between head, upper chest and
  // sometimes aim a little low instead of locking the exact centre.
  if (now >= m_humNextAimBiasAt) {
    m_humNextAimBiasAt = now + randomInt(1400, 4800);
    m_humAimBiasYaw = randomFloat(-2.2f, 2.2f);
    if (randomFloat(0.0f, 1.0f) < 0.22f) {
      m_humAimBiasPitch = randomFloat(1.4f, 4.2f);
    } else {
      m_humAimBiasPitch = randomFloat(-1.6f, 1.1f);
    }
  }

  // Camera bumps from jumping and landing.
  {
    const bool onGroundNow = gameecs::hasOnGround(player);
    if (m_humGroundValid) {
      if (onGroundNow && !m_humPrevOnGround) {
        m_humLandKickPitch += randomFloat(-2.4f, -0.6f);
        m_humLandKickYaw += randomFloat(-0.7f, 0.7f);
      } else if (!onGroundNow && m_humPrevOnGround) {
        m_humLandKickPitch += randomFloat(0.25f, 0.95f);
        m_humLandKickYaw += randomFloat(-0.35f, 0.35f);
      }
    }
    m_humGroundValid = true;
    m_humPrevOnGround = onGroundNow;
    m_humLandKickPitch *= std::exp(-dt / 0.13f);
    m_humLandKickYaw *= std::exp(-dt / 0.13f);
  }

  float desiredYawVel = 0.0f;
  float desiredPitchVel = 0.0f;
  float errYaw = 0.0f;
  float errPitch = 0.0f;
  float errMag = 0.0f;
  float revScale = 1.0f;

  if (target) {
    m_kaHlTargetHist.push_back({now, targetYaw, targetPitch});
    while (m_kaHlTargetHist.size() > 96 &&
           now - m_kaHlTargetHist.front().t > 450) {
      m_kaHlTargetHist.pop_front();
    }

    // Perceived target position: what the eyes actually saw ~latency ago.
    const int64_t wantT =
        now - static_cast<int64_t>(m_kaHlLatencyS * 1000.0f);
    float dYaw = targetYaw;
    float dPitch = targetPitch;
    for (auto it = m_kaHlTargetHist.rbegin();
         it != m_kaHlTargetHist.rend(); ++it) {
      if (it->t <= wantT) {
        dYaw = it->yaw;
        dPitch = it->pitch;
        break;
      }
    }

    // Angular velocity estimate via least squares over the buffer.
    float rawVy = 0.0f;
    float rawVp = 0.0f;
    const size_t n = m_kaHlTargetHist.size();
    if (n >= 4) {
      const int64_t t0 = m_kaHlTargetHist.front().t;
      const float baseYaw = m_kaHlTargetHist.front().yaw;
      const float basePitch = m_kaHlTargetHist.front().pitch;
      double st = 0.0, sy = 0.0, sp = 0.0, stt = 0.0, sty = 0.0, stp = 0.0;
      for (const auto &smp : m_kaHlTargetHist) {
        const double t = static_cast<double>(smp.t - t0) * 0.001;
        const double y = shortestDelta(baseYaw, smp.yaw);
        const double p = smp.pitch - basePitch;
        st += t;
        sy += y;
        sp += p;
        stt += t * t;
        sty += t * y;
        stp += t * p;
      }
      const double den = static_cast<double>(n) * stt - st * st;
      if (den > 1.0e-6) {
        rawVy = static_cast<float>((static_cast<double>(n) * sty - st * sy) /
                                   den);
        rawVp = static_cast<float>((static_cast<double>(n) * stp - st * sp) /
                                   den);
      }
    }
    rawVy = clampf(rawVy, -900.0f, 900.0f);
    rawVp = clampf(rawVp, -600.0f, 600.0f);
    const float vk = 1.0f - std::exp(-dt / 0.09f);
    m_kaHlTgtVelYaw += (rawVy - m_kaHlTgtVelYaw) * vk;
    m_kaHlTgtVelPitch += (rawVp - m_kaHlTgtVelPitch) * vk;

    // Direction reversal in a strafe makes a human hesitate for a moment and
    // under-estimate the new velocity before catching up.
    const bool revYaw = (m_kaHlTgtVelYaw * m_humPrevVelYaw < 0.0f) &&
                        (std::fabs(m_kaHlTgtVelYaw) > 35.0f ||
                         std::fabs(m_humPrevVelYaw) > 35.0f);
    const bool revPitch = (m_kaHlTgtVelPitch * m_humPrevVelPitch < 0.0f) &&
                          (std::fabs(m_kaHlTgtVelPitch) > 35.0f ||
                           std::fabs(m_humPrevVelPitch) > 35.0f);
    if (revYaw || revPitch) {
      m_humRevUntil = now + randomInt(55, 145);
      m_kaHlTgtVelYaw *= 0.45f;
      m_kaHlTgtVelPitch *= 0.45f;
    }
    m_humPrevVelYaw = m_kaHlTgtVelYaw;
    m_humPrevVelPitch = m_kaHlTgtVelPitch;
    revScale = (now < m_humRevUntil) ? 0.15f : 1.0f;

    // Predictive pursuit with imperfect, delayed velocity prediction.
    const float lead = m_kaHlPredLead * 0.55f * revScale;
    float chaseYaw = normalizeYaw(
        dYaw + m_kaHlTgtVelYaw * lead + m_kaHlDriftYaw + m_humWanderYaw +
        m_humPostureYaw + m_humPredErrYaw + m_humAimBiasYaw + m_humSlipYaw +
        m_humClickKickYaw + m_humOwnSwayYaw + m_humLandKickYaw +
        m_kaHlAimOffYaw);
    float chasePitch = clampf(
        dPitch + m_kaHlTgtVelPitch * lead + m_kaHlDriftPitch +
            m_humWanderPitch + m_humPosturePitch + m_humPredErrPitch +
            m_humAimBiasPitch + m_humSlipPitch + m_humClickKickPitch +
            m_humOwnSwayPitch + m_humLandKickPitch + m_kaHlAimOffPitch,
        -89.9f, 89.9f);

    errYaw = shortestDelta(cur.yaw, chaseYaw);
    errPitch = chasePitch - cur.pitch;
    errMag = std::sqrt(errYaw * errYaw + errPitch * errPitch);

    if (m_kaHlState == 0) {
      if (now < m_kaHlReactUntil) {
        m_kaHlYawVel *= std::exp(-dt * 4.5f);
        m_kaHlPitchVel *= std::exp(-dt * 4.5f);
      } else if (errMag > m_kaHlSettleThresh) {
        kaHlStartSaccade(errYaw, errPitch, 1.0f, false);
      } else {
        m_kaHlState = 3;
      }
    }
    if (m_kaHlState == 1) {
      const float u = clampf(
          static_cast<float>(now - m_kaHlSacStart) * 0.001f / m_kaHlSacDur,
          0.0f, 1.0f);
      const float v = m_kaHlSacPeak * kaHlProfile(u);
      const float rot =
          m_kaHlSacCurve * std::sin(3.14159265f * u) * kDegToRad;
      const float ca = std::cos(rot);
      const float sa = std::sin(rot);
      const float dx = m_kaHlSacDirYaw * ca - m_kaHlSacDirPitch * sa;
      const float dy = m_kaHlSacDirYaw * sa + m_kaHlSacDirPitch * ca;
      desiredYawVel = dx * v;
      desiredPitchVel = dy * v;
      if (u >= 1.0f) {
        // Slow motor learning from the post-saccadic residual error.
        const float proj =
            errYaw * m_kaHlSacDirYaw + errPitch * m_kaHlSacDirPitch;
        if (m_kaHlSacAmp > 2.0f) {
          if (proj < -0.45f) {
            m_kaHlAdapt = std::max(0.82f, m_kaHlAdapt * 0.97f);
          } else if (proj > 0.9f) {
            m_kaHlAdapt = std::min(1.18f, m_kaHlAdapt * 1.015f);
          }
        }
        m_kaHlState = 2;
        m_kaHlStateUntil = now + randomInt(40, 150);
        m_kaHlMicroLeft = randomInt(0, 2);
      }
    } else if (m_kaHlState == 2) {
      // Post-saccadic glissade plus corrective micro-saccades.
      m_kaHlYawVel *= std::exp(-dt / 0.05f);
      m_kaHlPitchVel *= std::exp(-dt / 0.05f);
      desiredYawVel = m_kaHlYawVel + errYaw * 2.0f;
      desiredPitchVel = m_kaHlPitchVel + errPitch * 2.0f;
      const bool timeUp = now >= m_kaHlStateUntil;
      if (timeUp && errMag > m_kaHlSettleThresh) {
        kaHlStartSaccade(errYaw, errPitch, 1.0f, true);
      } else if (timeUp && m_kaHlMicroLeft > 0 && errMag > 0.18f) {
        --m_kaHlMicroLeft;
        kaHlStartSaccade(errYaw, errPitch, randomFloat(0.55f, 0.95f), true);
      } else if (timeUp) {
        m_kaHlState = 3;
        m_kaHlNextPauseAt = now + randomInt(1600, 5000);
      }
    } else if (m_kaHlState == 3) {
      const float fatigueGain =
          1.0f - std::min(0.10f, m_kaHlEngageSec * 0.003f);
      const float tSpeed = std::sqrt(m_kaHlTgtVelYaw * m_kaHlTgtVelYaw +
                                     m_kaHlTgtVelPitch * m_kaHlTgtVelPitch);
      const float gainNow = m_kaHlPursuitGain * m_kaHlGainMod * fatigueGain *
                            (0.90f + 0.15f * energyNow) *
                            (1.0f - 0.12f * stressNow);
      // Intermittent control: slow continuous tracking plus discrete
      // corrective saccades (humans do not servo continuously).
      desiredYawVel = gainNow * revScale * m_kaHlTgtVelYaw + errYaw * 1.0f;
      desiredPitchVel =
          gainNow * revScale * m_kaHlTgtVelPitch + errPitch * 1.0f;
      const float vmag = std::sqrt(desiredYawVel * desiredYawVel +
                                   desiredPitchVel * desiredPitchVel);
      const float pmax = 165.0f * fatigueGain * clampf(m_sessSpeedScale, 0.85f, 1.25f);
      if (vmag > pmax) {
        desiredYawVel *= pmax / vmag;
        desiredPitchVel *= pmax / vmag;
      }
      if (now >= m_humNextBlinkAt) {
        m_humNextBlinkAt = now + randomInt(2600, 6800);
        m_humBlinkUntil = now + randomInt(55, 135);
      }
      if (now < m_humBlinkUntil) {
        // Eye blink: tracking briefly coasts without correction.
        m_kaHlYawVel *= std::exp(-dt * 8.0f);
        m_kaHlPitchVel *= std::exp(-dt * 8.0f);
        desiredYawVel = m_kaHlYawVel;
        desiredPitchVel = m_kaHlPitchVel;
      } else {
        const float speedFactor = clampf(tSpeed / 230.0f, 0.0f, 1.3f);
        const float dynThresh =
            m_kaHlCatchThresh * (0.80f + 0.70f * speedFactor) *
            (1.0f + 0.22f * stressNow) * (1.18f - 0.18f * energyNow);
        if (now >= m_humNextFixAt) {
          m_humNextFixAt = now + randomInt(170, 700);
          if (tSpeed < 70.0f && errMag > 0.30f) {
            // Fixation drift correction: small frequent micro-saccades while
            // the target stands still.
            kaHlStartSaccade(errYaw, errPitch, randomFloat(0.5f, 0.95f), true);
          } else if (errMag > dynThresh) {
            kaHlStartSaccade(errYaw, errPitch, randomFloat(0.85f, 1.0f), true);
          } else if (now >= m_kaHlNextPauseAt &&
                     randomFloat(0.0f, 1.0f) < 0.55f) {
            m_kaHlState = 4;
            m_kaHlPauseUntil = now + randomInt(32, 88);
            m_kaHlNextPauseAt = now + randomInt(1800, 5600);
          }
        } else if (errMag > dynThresh) {
          kaHlStartSaccade(errYaw, errPitch, randomFloat(0.85f, 1.0f), true);
        } else if (now >= m_kaHlNextPauseAt &&
                   randomFloat(0.0f, 1.0f) < 0.50f) {
          m_kaHlState = 4;
          m_kaHlPauseUntil = now + randomInt(32, 88);
          m_kaHlNextPauseAt = now + randomInt(1800, 5600);
        }
      }
    } else if (m_kaHlState == 4) {
      // Brief hesitation: hand keeps a residual drift, no correction.
      m_kaHlYawVel *= std::exp(-dt * 11.0f);
      m_kaHlPitchVel *= std::exp(-dt * 11.0f);
      desiredYawVel = m_kaHlYawVel;
      desiredPitchVel = m_kaHlPitchVel;
      if (now >= m_kaHlPauseUntil) m_kaHlState = 3;
    }
  } else {
    m_kaHlState = 0;
    m_kaHlYawVel *= std::exp(-dt * 6.0f);
    m_kaHlPitchVel *= std::exp(-dt * 6.0f);
    desiredYawVel = 0.0f;
    desiredPitchVel = 0.0f;
  }

  const float accelCap = (m_kaHlState == 1) ? 9500.0f : 3200.0f;
  const float dvYaw =
      clampf(desiredYawVel - m_kaHlYawVel, -accelCap * dt, accelCap * dt);
  const float dvPitch =
      clampf(desiredPitchVel - m_kaHlPitchVel, -accelCap * dt, accelCap * dt);
  m_kaHlYawVel =
      clampf(m_kaHlYawVel + dvYaw, -m_kaHlPeakCap, m_kaHlPeakCap);
  m_kaHlPitchVel = clampf(m_kaHlPitchVel + dvPitch, -m_kaHlPeakCap * 0.65f,
                          m_kaHlPeakCap * 0.65f);

  float stepYaw = m_kaHlYawVel * dt;
  float stepPitch = m_kaHlPitchVel * dt;
  // Hard per-frame cap: even on a slow render frame the view never jumps more
  // than ~11 deg in one tick-quantum, so there is no snap signature.
  const float capYaw = std::min(9.5f, std::max(0.5f, m_kaHlPeakCap * dt));
  const float capPitch = std::min(7.0f, std::max(0.4f, m_kaHlPeakCap * 0.8f * dt));
  stepYaw = clampf(stepYaw, -capYaw, capYaw);
  stepPitch = clampf(stepPitch, -capPitch, capPitch);

  // v8: the 7.5-12 Hz sine tremor (amplitude-modulated by two more sines)
  // is gone. A few narrow spectral lines are the easiest feature for a
  // frequency-domain model to learn. Residual hand tremor is the broadband
  // OU velocity already integrated in m_kaHlTremYaw/Pitch, scaled by stress
  // and energy like before.
  const float tremAmpY = m_humTremAmpY *
                         (0.75f + 0.45f * stressNow +
                          0.50f * (1.0f - energyNow));
  const float tremAmpP = m_humTremAmpP *
                         (0.75f + 0.45f * stressNow +
                          0.50f * (1.0f - energyNow));
  const float tremorYaw = m_kaHlTremYaw * (0.6f + tremAmpY * 6.0f);
  const float tremorPitch = m_kaHlTremPitch * (0.6f + tremAmpP * 6.0f);

  const float frameNoiseYaw = randomFloat(-0.04f, 0.04f);
  const float frameNoisePitch = randomFloat(-0.035f, 0.035f);
  // Mouse counts: real camera deltas are integer multiples of the player's
  // sensitivity step, not arbitrary floats. Emit the same way.
  const float mouseStep = m_humMouseStep > 0.0f ? m_humMouseStep : 0.075f;
  const float rawStepYaw =
      stepYaw + tremorYaw + m_kaHlJitYaw + frameNoiseYaw;
  const float rawStepPitch =
      stepPitch + tremorPitch + m_kaHlJitPitch + frameNoisePitch;
  const float qStepYaw = std::round(rawStepYaw / mouseStep) * mouseStep;
  const float qStepPitch = std::round(rawStepPitch / mouseStep) * mouseStep;
  float newYaw = normalizeYaw(cur.yaw + qStepYaw);
  float newPitch = clampf(cur.pitch + qStepPitch, -89.9f, 89.9f);

  // Per-packet rotation budget: the server never sees a single PlayerAuthInput
  // rotate more than a jittered human flick allows. Clamp in whole mouse-step
  // units so the sensitivity GCD between packets stays intact; the anchor is
  // the last packet's rotation, which is itself on the grid.
  {
    const float lastPktYaw = m_kaSentYaw.load(std::memory_order_relaxed);
    const float lastPktPitch = m_kaSentPitch.load(std::memory_order_relaxed);
    const int64_t lastPktAt = m_kaSentAt.load(std::memory_order_relaxed);
    if (lastPktAt != 0 && now - lastPktAt <= 180 &&
        std::isfinite(lastPktYaw) && std::isfinite(lastPktPitch)) {
      const float allowYaw =
          std::max(mouseStep,
                   std::floor(m_kaHlTickCapDeg / mouseStep) * mouseStep);
      const float allowPitch =
          std::max(mouseStep,
                   std::floor(m_kaHlTickCapDeg * 0.62f / mouseStep) * mouseStep);
      const float dY = shortestDelta(lastPktYaw, newYaw);
      if (std::fabs(dY) > allowYaw) {
        newYaw = normalizeYaw(lastPktYaw +
                              (dY > 0.0f ? allowYaw : -allowYaw));
      }
      const float dP = newPitch - lastPktPitch;
      if (std::fabs(dP) > allowPitch) {
        newPitch = clampf(lastPktPitch +
                              (dP > 0.0f ? allowPitch : -allowPitch),
                          -89.9f, 89.9f);
      }
    }
  }

  if (std::isfinite(newYaw) && std::isfinite(newPitch)) {
    if (m_bridge.setViewAngles(player, newPitch, newYaw)) {
      m_kaHlYaw = newYaw;
      m_kaHlPitch = newPitch;
      m_kaLastSentYaw = newYaw;
      m_kaLastSentPitch = newPitch;
      m_kaLastSentYawInit = true;
      m_localYaw.store(newYaw, std::memory_order_relaxed);
      m_localPitch.store(newPitch, std::memory_order_relaxed);
    }
  }
  m_kaHlLastMs = now;
}

float AimAssist::kaReach(const Vec3 &eye, const Aabb &box) const {
  const float cx = clampf(eye.x, box.min.x, box.max.x);
  const float cy = clampf(eye.y, box.min.y, box.max.y);
  const float cz = clampf(eye.z, box.min.z, box.max.z);
  const float dx = eye.x - cx;
  const float dy = eye.y - cy;
  const float dz = eye.z - cz;
  return std::sqrt(dx * dx + dy * dy + dz * dz);
}

float AimAssist::kaRayAabb(const Vec3 &eye, float yaw, float pitch,
                           const Aabb &box, float expand) const {
  const float yr = yaw * kDegToRad;
  const float pr = pitch * kDegToRad;
  const float cp = std::cos(pr);
  const float d[3] = {-std::sin(yr) * cp, -std::sin(pr),
                      std::cos(yr) * cp};
  const float o[3] = {eye.x, eye.y, eye.z};
  const float mn[3] = {box.min.x - expand, box.min.y - expand,
                       box.min.z - expand};
  const float mx[3] = {box.max.x + expand, box.max.y + expand,
                       box.max.z + expand};
  float t0 = 0.0f;
  float t1 = 1.0e9f;
  for (int k = 0; k < 3; ++k) {
    if (std::fabs(d[k]) < 1e-9f) {
      if (o[k] < mn[k] || o[k] > mx[k]) return 1.0e9f;
      continue;
    }
    float a = (mn[k] - o[k]) / d[k];
    float b = (mx[k] - o[k]) / d[k];
    if (a > b) std::swap(a, b);
    t0 = std::max(t0, a);
    t1 = std::min(t1, b);
    if (t0 > t1) return 1.0e9f;
  }
  return t0;
}

bool AimAssist::kaWallBeforeHit(void *player, const Vec3 &eye, float yaw,
                                float pitch, const Aabb &box,
                                float expand) const {
  const float tHit = kaRayAabb(eye, yaw, pitch, box, expand);
  if (tHit >= 1.0e8f) return true;
  if (tHit < 0.1f) return false;
  const float yr = yaw * kDegToRad;
  const float pr = pitch * kDegToRad;
  const float cp = std::cos(pr);
  Vec3 hit{};
  hit.x = eye.x - std::sin(yr) * cp * tHit;
  hit.y = eye.y - std::sin(pr) * tHit;
  hit.z = eye.z + std::cos(yr) * cp * tHit;
  if (!m_bridge.hasLineOfSight(player, eye, hit)) return true;
  // Also require line of sight to the body centre. Without this, the 4-7
  // degree edge offset can peek around a corner/wall while the body is fully
  // covered and still register a hit.
  const Vec3 center{(box.min.x + box.max.x) * 0.5f,
                    (box.min.y + box.max.y) * 0.5f,
                    (box.min.z + box.max.z) * 0.5f};
  return !m_bridge.hasLineOfSight(player, eye, center);
}

void AimAssist::kaUpdateCritState(void *player, const Settings &settings,
                                  int64_t now) {
  (void)settings;
  if (!player) return;
  Vec3 pos{};
  Aabb box{};
  const bool havePos = m_bridge.getPosition(player, pos);
  const bool haveBox = m_bridge.getActorBounds(player, box);
  const float feetY = haveBox ? box.min.y : (havePos ? pos.y : 0.0f);

  const bool onGround = gameecs::hasOnGround(player);
  m_kaCritOnGround = onGround;

  // Use position delta between 20 Hz crit samples instead of per-frame raw
  // velocity: feet position only changes on game ticks, so the raw value is
  // zero on most render frames and makes the crit gate fire only by accident.
  float motionY = std::isfinite(m_vertVelRaw) ? m_vertVelRaw / 20.0f : 0.0f;
  if (m_kaLastFeetValid && m_kaLastCritSampleMs != 0) {
    const float elapsed = clampf(
        static_cast<float>(now - m_kaLastCritSampleMs) / 1000.0f,
        0.001f, 0.2f);
    const float sampled = (feetY - m_kaLastFeetY) / elapsed / 20.0f;
    if (std::isfinite(sampled) && std::fabs(sampled) <= 2.0f) {
      motionY = sampled;
    }
  }
  m_kaCritMotionY = motionY;
  m_kaLastFeetY = feetY;
  m_kaLastFeetValid = true;

  gameecs::MoveInputState input{};
  m_kaCritSprinting =
      gameecs::readMoveInput(player, input) && input.sprinting;

  if (onGround) {
    m_kaGroundY = feetY;
    m_kaGroundValid = true;
    m_kaCritFallDistance = 0.0f;
    m_kaCritHasFallDistance = true;
  } else if (m_kaLastCritSampleMs != 0) {
    const float elapsed = clampf(
        static_cast<float>(now - m_kaLastCritSampleMs) / 1000.0f,
        0.0f, 0.2f);
    const float ticks = elapsed / 0.05f;
    if (m_kaCritMotionY < 0.0f) {
      m_kaCritFallDistance += -m_kaCritMotionY * ticks;
    }
    m_kaCritHasFallDistance = true;
  } else {
    m_kaCritHasFallDistance = false;
  }

  // The script probes the block at the player's feet for water/lava and
  // ladders/vines. The native bridge has no block-name API; these flags stay
  // false until such a probe is available.
  m_kaCritInWater = false;
  m_kaCritOnLadder = false;
  m_kaCritUpdated = true;
  m_kaLastCritSampleMs = now;
}

bool AimAssist::kaCritReady(const Settings &settings) const {
  // The old precise gate waited ~3 ticks after the apex. On a normal jump
  // that moved the hit onto the landing edge and was the main source of
  // "sometimes it does not hit". One negative tick is enough for Bedrock.
  const float vyLimit =
      settings.killauraCritPrecise ? std::max(m_kaCritFallGate, -0.01f)
                                   : 0.01f;
  const float fall = (m_kaCritHasFallDistance ? m_kaCritFallDistance : 0.0f) +
                     (m_kaCritMotionY < 0.0f ? -m_kaCritMotionY : 0.0f);
  const bool fellEnough = !m_kaCritHasFallDistance ||
                          fall >= std::min(m_kaCritMinFall, 0.02f);
  // Local sprint state can lag or be re-applied by the game between ticks.
  // The outgoing packet clears every sprint bit right before the attack, so
  // don't let a stale local flag swallow the crit.
  return m_kaCritUpdated && !m_kaCritOnGround &&
         m_kaCritMotionY <= vyLimit && fellEnough &&
         !m_kaCritInWater && !m_kaCritOnLadder;
}

int AimAssist::kaCritLead(const Settings &settings) const {
  if (!m_kaCritUpdated || m_kaCritOnGround || m_kaCritInWater ||
      m_kaCritOnLadder) {
    return 1000000;
  }
  const float vyLimit =
      settings.killauraCritPrecise ? std::max(m_kaCritFallGate, -0.01f)
                                   : 0.01f;
  float vy = m_kaCritMotionY;
  float fall = m_kaCritHasFallDistance ? m_kaCritFallDistance : 0.0f;
  for (int k = 0; k <= 9; ++k) {
    const float post = fall + (vy < 0.0f ? -vy : 0.0f);
    if (vy <= vyLimit &&
        (!m_kaCritHasFallDistance || post >= m_kaCritMinFall)) {
      return k;
    }
    fall = post;
    vy = (vy - 0.08f) * 0.98f;
    if (fall > 8.0f) break;
  }
  return 1000000;
}

float AimAssist::kaFallRoom(void *player) const {
  if (!m_kaGroundValid || !player) return 0.0f;
  // StateVector position can be eye-level for players; use the hitbox bottom
  // so the room is measured from the feet, exactly like the script's
  // downward ray from p.position.
  Aabb box{};
  if (!m_bridge.getActorBounds(player, box)) return 0.0f;
  return std::max(0.0f, box.min.y - m_kaGroundY);
}

bool AimAssist::kaCritWillLand(float room) const {
  if (!(room > 0.0f)) return false;
  float vy = m_kaCritMotionY;
  float drop = 0.0f;
  for (int i = 0; i < 4; ++i) {
    drop += vy < 0.0f ? -vy : 0.0f;
    vy = (vy - 0.08f) * 0.98f;
  }
  return drop >= room;
}

Vec3 AimAssist::kaGenerateHitPoint(void *actor, const Aabb &box,
                                   bool perHit) {
  (void)actor;
  const float w = std::max(0.20f, box.max.x - box.min.x);
  const float h = std::max(0.40f, box.max.y - box.min.y);
  const float d = std::max(0.20f, box.max.z - box.min.z);

  Vec3 best{};
  float bestScore = -1.0f;
  bool haveBest = false;

  // Stratified height bands + edge-biased horizontal placement. Sampling a
  // plain uniform box makes the same handful of spots repeat; bands force
  // shins/waist/chest/neck/head to all appear over time, and the history
  // check rejects a point close to any of the previous swings.
  for (int attempt = 0; attempt < 18; ++attempt) {
    float ny = 0.5f;
    switch (randomInt(0, 5)) {
      case 0: ny = randomFloat(0.04f, 0.22f); break; // feet / shins
      case 1: ny = randomFloat(0.20f, 0.38f); break; // legs
      case 2: ny = randomFloat(0.34f, 0.52f); break; // waist
      case 3: ny = randomFloat(0.50f, 0.68f); break; // chest
      case 4: ny = randomFloat(0.66f, 0.80f); break; // upper chest
      default: ny = randomFloat(0.78f, 0.93f); break; // neck / head
    }

    const bool edgeYaw = randomFloat(0.0f, 1.0f) < 0.30f;
    const bool edgeDepth = randomFloat(0.0f, 1.0f) < 0.30f;
    const float ax = edgeYaw ? randomFloat(0.34f, 0.47f)
                             : randomFloat(0.05f, 0.36f);
    const float az = edgeDepth ? randomFloat(0.34f, 0.47f)
                               : randomFloat(0.05f, 0.36f);
    const float nx = 0.5f + (randomFloat(0.0f, 1.0f) < 0.5f ? -ax : ax);
    const float nz = 0.5f + (randomFloat(0.0f, 1.0f) < 0.5f ? -az : az);

    float minDist = 4.0f;
    for (const Vec3 &prev : m_kaRecentHitPoints) {
      const float dx = (nx - prev.x) * 1.35f;
      const float dy = (ny - prev.y) * 1.00f;
      const float dz = (nz - prev.z) * 1.35f;
      minDist = std::min(minDist,
                         std::sqrt(dx * dx + dy * dy + dz * dz));
    }

    // A little random score keeps equally-far candidates from always picking
    // the same band, so even the rejection order does not form a pattern.
    const float score = minDist + randomFloat(0.0f, 0.055f);
    if (!haveBest || score > bestScore) {
      bestScore = score;
      best = Vec3{box.min.x + nx * w, box.min.y + ny * h,
                  box.min.z + nz * d};
      haveBest = true;
    }
    if (minDist >= 0.24f) break;
  }

  if (perHit) {
    const Vec3 norm{(best.x - box.min.x) / w, (best.y - box.min.y) / h,
                    (best.z - box.min.z) / d};
    m_kaRecentHitPoints.push_back(norm);
    while (m_kaRecentHitPoints.size() > 12) {
      m_kaRecentHitPoints.pop_front();
    }
  }
  return best;
}

Vec3 AimAssist::kaPatternPoint(void *actor, const Settings &settings,
                               int64_t now) {
  Aabb box{};
  if (!m_bridge.getActorBounds(actor, box)) {
    Vec3 pos{};
    if (m_bridge.getPosition(actor, pos)) return pos;
    return Vec3{};
  }
  const float cx = (box.min.x + box.max.x) * 0.5f;
  const float cz = (box.min.z + box.max.z) * 0.5f;
  const bool actorChanged = m_kaPattern.actor != actor;
  if (!actorChanged && m_kaPattern.sampleAt != 0 && now > m_kaPattern.sampleAt) {
    const float sdt = clampf(
        static_cast<float>(now - m_kaPattern.sampleAt) / 1000.0f, 0.01f,
        0.20f);
    const float ivx = (cx - m_kaPattern.lastX) / sdt;
    const float ivz = (cz - m_kaPattern.lastZ) / sdt;
    m_kaPattern.velX = m_kaPattern.velX * 0.65f + ivx * 0.35f;
    m_kaPattern.velZ = m_kaPattern.velZ * 0.65f + ivz * 0.35f;
  } else {
    m_kaPattern.velX = 0.0f;
    m_kaPattern.velZ = 0.0f;
  }
  m_kaPattern.lastX = cx;
  m_kaPattern.lastZ = cz;
  m_kaPattern.sampleAt = now;
  bool rebuild = actorChanged;
  if (!rebuild) {
    const float dx = cx - m_kaPattern.anchorX;
    const float dz = cz - m_kaPattern.anchorZ;
    rebuild = std::sqrt(dx * dx + dz * dz) > m_kaPattern.slack ||
              now - m_kaPattern.madeAt > m_kaPattern.duration;
  }
  if (rebuild) {
    m_kaPattern.actor = actor;
    m_kaPattern.anchorX = cx;
    m_kaPattern.anchorZ = cz;
    m_kaPattern.x =
        cx + randomFloat(-0.5f, 0.5f) * (box.max.x - box.min.x) * 0.8f;
    m_kaPattern.y =
        box.min.y + (box.max.y - box.min.y) * randomFloat(0.3f, 0.85f);
    m_kaPattern.z =
        cz + randomFloat(-0.5f, 0.5f) * (box.max.z - box.min.z) * 0.8f;
    m_kaPattern.madeAt = now;
    m_kaPattern.duration = static_cast<int64_t>(randomFloat(450.0f, 1900.0f));
    m_kaPattern.slack = randomFloat(0.12f, 0.42f);
    m_kaPattern.leadSec = randomFloat(-0.05f, 0.10f);
  }
  float tremor = 0.0f;
  if (settings.killauraAttackHumanize) {
    tremor = settings.killauraAimTremor * randomFloat(0.5f, 1.9f);
    if (randomFloat(0.0f, 1.0f) < 0.12f) {
      tremor += randomFloat(0.02f, 0.10f);
    }
  }
  Vec3 point{};
  point.x = m_kaPattern.x + randomFloat(-tremor, tremor);
  point.y = m_kaPattern.y + randomFloat(-tremor, tremor);
  point.z = m_kaPattern.z + randomFloat(-tremor, tremor);
  if (settings.killauraAttackHumanize) {
    // v7: broadband OU offset instead of a fixed-frequency sinusoidal orbit
    // (three pure cosines were a repeating loop over a long session).
    if (m_kaOrbitAtMs == 0 || now <= m_kaOrbitAtMs) {
      m_kaOrbitAtMs = now;
    }
    const float dt = clampf(static_cast<float>(now - m_kaOrbitAtMs) * 0.001f,
                            0.001f, 0.05f);
    m_kaOrbitAtMs = now;
    auto ou3 = [&](float &v, float amp, float tau) {
      const float a = std::exp(-dt / tau);
      const float n = (randomFloat(-1.0f, 1.0f) + randomFloat(-1.0f, 1.0f) +
                       randomFloat(-1.0f, 1.0f)) * 0.57735027f;
      v = a * v + std::sqrt(std::max(0.0f, 1.0f - a * a)) * amp * n;
      v = clampf(v, -amp * 2.2f, amp * 2.2f);
    };
    ou3(m_kaOrbitOffset.x, m_kaOrbitRadius, 0.85f);
    ou3(m_kaOrbitOffset.y, m_kaOrbitRadius * 0.65f, 1.05f);
    ou3(m_kaOrbitOffset.z, m_kaOrbitRadius, 0.95f);
    point.x += m_kaOrbitOffset.x;
    point.y += m_kaOrbitOffset.y;
    point.z += m_kaOrbitOffset.z;
    point.x += clampf(m_kaPattern.velX * m_kaPattern.leadSec, -0.12f, 0.12f);
    point.z += clampf(m_kaPattern.velZ * m_kaPattern.leadSec, -0.12f, 0.12f);
  }
  return point;
}

bool AimAssist::kaV2TargetValid(void *actor, const Vec3 &eye,
                                const Settings &settings, Aabb *outBox) const {
  if (!actor) return false;
  if (m_bridge.isPlayer(actor) == false) return false;
  if (Esp::instance().isFriend(actor)) return false;
  if (settings.antiBot && AntiBot::instance().isBot(actor)) return false;
  if (gameecs::readHealth(actor) <= 0.05f) return false;
  Aabb box{};
  if (!m_bridge.getActorBounds(actor, box)) return false;
  const float maxRange = std::max(settings.killauraTargetRange,
                                  settings.killauraLockBreakDistance);
  if (kaReach(eye, box) > maxRange) return false;
  if (outBox) *outBox = box;
  return true;
}

void AimAssist::prepareKillauraTick(void *player) {
  m_kaTickRotationSaved = false;
  if (!player) return;

  const Settings settings = getSettings();
  auto &kv = m_kv;
  if (!settings.killaura || !m_enabled.load(std::memory_order_acquire)) {
    if (kv.critPhase != 0) {
      gameecs::setMoveJumping(player, false);
      if (kv.critSprintWas) {
        gameecs::setMoveSprinting(player, true);
        gameecs::setSprintingFlag(player, true);
      }
      kv.critPhase = 0;
      kv.critSprintWas = false;
      kv.critJumpRelease = false;
    }
    return;
  }

  // Re-apply the commanded visible view at the start of the player tick, but
  // only as a small, bounded drift correction. The previous code re-applied the
  // full error in one call; when the engine rebuilt ActorRotationComponent from
  // raw input during the tick, that became an instant (impossible) rotation
  // jump which is exactly what a server-side rotation check flags. A large gap
  // now means the engine accepted the user's view, so we adopt it and let the
  // smooth controller re-aim instead of snapping the camera back.
  // A manual click already owns this tick's view: never nudge the camera
  // after the hit, or the auth input/attack rotation pair drifts apart.
  if (kv.target && !manualAttackHold(nowMs())) {
    ViewAngles current{};
    if (m_bridge.getViewAngles(player, current) &&
        std::isfinite(current.yaw) && std::isfinite(current.pitch)) {
      const float wantYaw = m_localYaw.load(std::memory_order_relaxed);
      const float wantPitch = m_localPitch.load(std::memory_order_relaxed);
      const float dy = shortestDelta(current.yaw, wantYaw);
      const float dp = wantPitch - current.pitch;
      const float gap = std::sqrt(dy * dy + dp * dp);
      if (gap > 12.0f) {
        // Adopt the real view; do not fight it with a one-tick teleport.
        m_localYaw.store(normalizeYaw(current.yaw), std::memory_order_relaxed);
        m_localPitch.store(clampf(current.pitch, -89.9f, 89.9f),
                           std::memory_order_relaxed);
        kv.yawVel = 0.0f;
        kv.pitchVel = 0.0f;
      } else if (gap > 0.01f) {
        // Quantize the correction to the same sensitivity grid the per-frame
        // controller emits, so a tick correction cannot introduce an off-grid
        // delta the server would read as a different rotation source.
        const float ms = kv.mouseStep > 0.0f ? kv.mouseStep : 0.09f;
        const float corrYaw =
            std::round(clampf(dy, -8.0f, 8.0f) / ms) * ms;
        const float corrPitch =
            std::round(clampf(dp, -5.0f, 5.0f) / ms) * ms;
        if (std::fabs(corrYaw) > 1.0e-5f || std::fabs(corrPitch) > 1.0e-5f) {
          if (!m_bridge.applyTurnDelta(player, -corrPitch, corrYaw)) {
            m_bridge.setViewAngles(player, current.pitch + corrPitch,
                                   normalizeYaw(current.yaw + corrYaw));
          }
        }
        ViewAngles applied{};
        if (m_bridge.getViewAngles(player, applied) &&
            std::isfinite(applied.yaw) && std::isfinite(applied.pitch)) {
          m_localYaw.store(normalizeYaw(applied.yaw),
                           std::memory_order_relaxed);
          m_localPitch.store(clampf(applied.pitch, -89.9f, 89.9f),
                             std::memory_order_relaxed);
        }
      }
    }
  }

  const int64_t now = nowMs();
  if (!settings.onlyCrit) {
    if (kv.critPhase != 0) {
      if (kv.critSprintWas) {
        gameecs::setMoveSprinting(player, true);
        gameecs::setSprintingFlag(player, true);
      }
      gameecs::setMoveJumping(player, false);
      kv.critPhase = 0;
      kv.critSprintWas = false;
      kv.critJumpRelease = false;
    }
    return;
  }

  const bool onGround = gameecs::hasOnGround(player);
  gameecs::MoveInputState input{};
  const bool haveInput = gameecs::readMoveInput(player, input);

  auto targetInReach = [&]() -> bool {
    void *t = kv.target;
    if (!t) return false;
    Vec3 eye{};
    if (!m_bridge.getEyePosition(player, eye)) return false;
    Aabb box{};
    if (!kaV2TargetValid(t, eye, settings, &box)) return false;
    const float maxReach =
        settings.antiCheatMode ? std::min(settings.killauraDistance, 3.0f)
                               : settings.killauraDistance;
    return kaReach(eye, box) <= maxReach;
  };

  if (kv.critPhase == 0) {
    if (settings.killauraAutoJump && onGround && now >= kv.critNextJumpAt &&
        now >= kv.reactUntil && targetInReach() && kv.errMag < 11.0f) {
      // Sometimes a player simply keeps fighting on the ground instead of
      // crit-jumping every single cycle.
      if (randomFloat(0.0f, 1.0f) < 0.16f) {
        kv.critNextJumpAt = now + randomInt(450, 900);
        return;
      }
      kv.critSprintWas = haveInput && input.sprinting;
      gameecs::setMoveSprinting(player, false);
      gameecs::setSprintingFlag(player, false);
      kv.critPhase = 1;
      kv.critTicks = 0;
      kv.critPhaseAt = now;
    }
    return;
  }

  if (kv.critPhase == 1) {
    // Keep the real local sprint state off until the tick after the packet,
    // exactly like a player releasing sprint before a jump.
    gameecs::setMoveSprinting(player, false);
    gameecs::setSprintingFlag(player, false);
    if (!onGround) {
      kv.critPhase = 2;
      kv.critPhaseAt = now;
      kv.critJumpRelease = true;
      kv.critJumpedThisAir = true;
      kv.critDoneInAir = false;
      return;
    }
    if (!targetInReach()) {
      if (kv.critSprintWas) {
        gameecs::setMoveSprinting(player, true);
        gameecs::setSprintingFlag(player, true);
      }
      kv.critPhase = 0;
      kv.critSprintWas = false;
      kv.critNextJumpAt = now + randomInt(260, 600);
      return;
    }
    ++kv.critTicks;
    if (kv.critTicks >= 2) {
      gameecs::setMoveJumping(player, true);
      kv.critJumpRelease = true;
      kv.critJumpedThisAir = true;
      kv.critDoneInAir = false;
      kv.critPhase = 2;
      kv.critPhaseAt = now;
    }
    return;
  }

  if (kv.critPhase == 2) {
    gameecs::setMoveSprinting(player, false);
    gameecs::setSprintingFlag(player, false);
    if (kv.critJumpRelease) {
      gameecs::setMoveJumping(player, false);
      kv.critJumpRelease = false;
      // The jump impulse is applied on this tick; the next prepare call will
      // see the player airborne.
      return;
    }
    if (onGround && now - kv.critPhaseAt > 120) {
      kv.critPhase = 3;
      kv.critPhaseAt = now;
      kv.critDoneInAir = false;
      kv.critNextJumpAt = now + randomInt(560, 1150);
    }
    return;
  }

  // Phase 3: resume sprinting after landing, like re-pressing sprint.
  if (now - kv.critPhaseAt >= 130) {
    if (kv.critSprintWas) {
      gameecs::setMoveSprinting(player, true);
      gameecs::setSprintingFlag(player, true);
    }
    kv.critPhase = 0;
    kv.critSprintWas = false;
    kv.critJumpedThisAir = false;
  }
}

void AimAssist::finishKillauraTick(void *player) {
  (void)player;
  m_kaTickRotationSaved = false;

  // No camera restore: the killaura rotation is the real visible view and is
  // never committed/rolled back. Sprint restore stays delayed to the next
  // prepareTick so the current tick's packet still reports sprint off (crit).
}

void AimAssist::updateKillaura(void *player, const Settings &settings,
                               float dt) {
  if (!player) return;
  const int64_t now = nowMs();
  auto &kv = m_kv;
  if (manualAttackHold(now)) {
    // Manual swing in flight: do not keep steering the camera through the
    // click. Sync local angles to the real camera and let the committed
    // rotation stay the rotation of the hit.
    kv.yawVel = 0.0f;
    kv.pitchVel = 0.0f;
    ViewAngles holdView{};
    if (m_bridge.getViewAngles(player, holdView) &&
        std::isfinite(holdView.yaw) && std::isfinite(holdView.pitch)) {
      m_localYaw.store(normalizeYaw(holdView.yaw),
                       std::memory_order_relaxed);
      m_localPitch.store(clampf(holdView.pitch, -89.9f, 89.9f),
                         std::memory_order_relaxed);
    }
    return;
  }
  const float frameDt = clampf(dt > 0.0002f ? dt : 0.016f, 0.0005f, 0.05f);

  if (!kv.init) {
    kv.init = true;
    kv.lastFrameMs = now;
    // Sub-degree, low-frequency hand sway only. Kept well under 2 Hz and a
    // tenth of a degree so it breaks perfect constancy without ever reading as
    // high-frequency trembling.
    kv.tremorHz = randomFloat(0.55f, 1.35f);
    kv.tremorPhase = randomFloat(0.0f, 6.2831853f);
    kv.tremorAmpYaw = randomFloat(0.020f, 0.050f);
    kv.tremorAmpPitch = randomFloat(0.015f, 0.038f);
    kv.tremorTauY = randomFloat(0.45f, 1.35f);
    kv.tremorTauP = randomFloat(0.40f, 1.20f);
    kv.tremorYaw = 0.0f;
    kv.tremorPitch = 0.0f;
    kv.nextAimOffAt = now + randomInt(900, 2400);
    kv.nextPauseAt = now + randomInt(2200, 6000);
    kv.nextMotorTuneAt = now + randomInt(1000, 2600);
    kv.missForceAfter = std::max(
        10, m_sessMissForceLo + randomInt(0, std::max(0, m_sessMissForceSpan)));
    const float omega = randomFloat(11.0f, 14.5f);
    kv.motorZeta = randomFloat(0.85f, 1.02f);
    kv.motorKp = omega * omega;
    kv.motorKd = 2.0f * kv.motorZeta * omega;
    kv.motorMaxSpeed = clampf(
        settings.killauraRotationSpeed * randomFloat(0.62f, 0.84f), 300.0f,
        700.0f);
    // Synthesize a plausible mouse sensitivity once per session. Every emitted
    // camera delta is a whole number of these counts, so the GCD between
    // successive rotations matches a real client instead of an arbitrary grid.
    {
      const float sens = randomFloat(0.30f, 0.55f);
      const float f = 0.6f * sens + 0.2f;
      kv.mouseStep = clampf(8.0f * f * f * f * 0.15f, 0.022f, 0.070f);
    }
    kv.wantStepModYaw = randomFloat(0.84f, 1.16f);
    kv.wantStepModPitch = randomFloat(0.82f, 1.14f);
    kv.stepModYaw = kv.wantStepModYaw;
    kv.stepModPitch = kv.wantStepModPitch;
    kv.nextStepModAt = now + randomInt(700, 1600);
    kv.dwellMs = randomInt(50, 92);
  }
  if (now - kv.lastFrameMs > 250) {
    kv.yawVel = 0.0f;
    kv.pitchVel = 0.0f;
    kv.hasPrevView = false;
  }
  kv.lastFrameMs = now;

  // Crit / falling sampler (~20 Hz).
  if (m_kaLastCritSampleMs == 0 || now - m_kaLastCritSampleMs >= 45) {
    kaUpdateCritState(player, settings, now);
  }

  ViewAngles cur{};
  if (!m_bridge.getViewAngles(player, cur) || !std::isfinite(cur.yaw) ||
      !std::isfinite(cur.pitch)) {
    return;
  }
  Vec3 eye{};
  if (!m_bridge.getEyePosition(player, eye)) {
    Vec3 pos{};
    if (!m_bridge.getPosition(player, pos)) return;
    eye = {pos.x, pos.y + 1.62f, pos.z};
  }
  m_eye = eye;

  auto anglesTo = [&](const Vec3 &pt) -> Angles {
    Angles a{};
    const float dx = pt.x - eye.x;
    const float dy = pt.y - eye.y;
    const float dz = pt.z - eye.z;
    if (dx * dx + dy * dy + dz * dz < 1.0e-6f) {
      a.yaw = cur.yaw;
      a.pitch = cur.pitch;
      return a;
    }
    const float h = std::max(0.0001f, std::sqrt(dx * dx + dz * dz));
    a.yaw = normalizeYaw(std::atan2(-dx, dz) * kRadToDeg);
    a.pitch = clampf(-std::atan2(dy, h) * kRadToDeg, -89.9f, 89.9f);
    return a;
  };
  auto boxAnglesErr = [&](const Aabb &b) -> float {
    const Vec3 c{(b.min.x + b.max.x) * 0.5f, (b.min.y + b.max.y) * 0.5f,
                 (b.min.z + b.max.z) * 0.5f};
    const Angles a = anglesTo(c);
    const float dy = shortestDelta(cur.yaw, a.yaw);
    const float dp = a.pitch - cur.pitch;
    return std::sqrt(dy * dy + dp * dp);
  };

  // ---- target selection: full 360 degrees, hysteresis on the current lock ----
  // The old FOV cone made the module ignore anyone outside the crosshair and
  // looked like a triggerbot. Any player inside the configured range is now a
  // valid target; the crosshair turns to them visibly through shortest arc.
  void *best = nullptr;
  Aabb bestBox{};
  float bestScore = 1.0e9f;
  for (void *actor : m_actors) {
    if (!actor || actor == player || !m_bridge.isPlayer(actor)) continue;
    if (Esp::instance().isFriend(actor)) continue;
    if (settings.antiBot && AntiBot::instance().isBot(actor)) continue;
    if (gameecs::readHealth(actor) <= 0.05f) continue;
    Aabb box{};
    if (!m_bridge.getActorBounds(actor, box)) continue;
    const float dist = kaReach(eye, box);
    const bool wasLocked = (actor == kv.target);
    const float rangeLimit = wasLocked ? settings.killauraLockBreakDistance
                                       : settings.killauraTargetRange;
    if (dist > rangeLimit) continue;
    const float ang = boxAnglesErr(box);
    // Closest in angle, mildly weighted by distance; the locked target gets
    // a hysteresis bonus so the crosshair does not flip between two fights.
    // Angular error is not gated: targets at any bearing 0..360 are eligible.
    float score = ang * clampf(m_sessKaAngleWeight, 0.55f, 1.15f) +
                  dist * clampf(m_sessKaDistWeight, 2.4f, 6.5f);
    // v15: noisy salience weights and a list-order-independent tie key are
    // drawn per session, not fixed constants.
    uint64_t tie = reinterpret_cast<uintptr_t>(actor) ^ m_sessTieSalt;
    score += selectionGauss(tie ^ 0x9e3779b97f4a7c15ULL) *
             m_sessAttnNoise *
             clampf(m_sessKaAttentionWeight, 0.9f, 3.0f) *
             clampf(m_sessScoreNoiseScale, 0.55f, 1.85f);
    tie ^= tie >> 33;
    tie *= 0xff51afd7ed558ccdULL;
    tie ^= tie >> 33;
    score += static_cast<float>((tie >> 40) & 0xFFFFu) * (0.04f / 65535.0f);
    if (wasLocked) {
      const float holdBase = clampf(m_sessKaHoldBase, 6.0f, 22.0f);
      const float hold = holdBase * (1.0f + 0.65f * m_sessStickiness);
      score -= (now < kv.switchBlockUntil) ? hold * 1.85f : hold;
    }
    if (score < bestScore) {
      bestScore = score;
      best = actor;
      bestBox = box;
    }
  }

  if (!best) {
    if (kv.target) {
      kv.target = nullptr;
      kv.aimPointValid = false;
      kv.dwellSince = 0;
      kv.tgtYawVel = 0.0f;
      kv.tgtPitchVel = 0.0f;
      kv.reactUntil = 0;
    }
    kv.errMag = 180.0f;
    kv.speedDeg = 0.0f;
    kv.yawVel *= std::exp(-frameDt * 8.0f);
    kv.pitchVel *= std::exp(-frameDt * 8.0f);
    kv.hasPrevView = true;
    kv.prevViewYaw = cur.yaw;
    kv.prevViewPitch = cur.pitch;
    return;
  }

  if (kv.target != best) {
    kv.target = best;
    kv.aimPointValid = false;
    kv.dwellSince = 0;
    kv.prevAimAt = 0;
    kv.tgtYawVel = 0.0f;
    kv.tgtPitchVel = 0.0f;
    kv.yawVel *= 0.35f;
    kv.pitchVel *= 0.35f;
    kv.driftYaw = 0.0f;
    kv.driftPitch = 0.0f;
    {
      const float offRange = clampf(m_sessKaAimOffRange, 0.12f, 0.30f);
      auto signedGauss = [&]() {
        const float m = std::min(1.0f, std::fabs(gaussRandom()) * 0.48f);
        return (randomFloat(0.0f, 1.0f) < 0.5f ? -1.0f : 1.0f) * m * offRange;
      };
      kv.aimOffX = signedGauss();
      kv.aimOffZ = signedGauss();
    }
    // v15: zone probabilities are session draws, not fixed 28/56% cut points.
    {
      const float zoneRoll = randomFloat(0.0f, 1.0f);
      const float headProb = clampf(m_sessKaHeadProb, 0.12f, 0.42f);
      const float chestProb =
          clampf(m_sessKaChestProb, headProb + 0.30f, 0.94f);
      if (zoneRoll < headProb) {
        kv.aimFracY = 0.78f + 0.15f * std::fabs(gaussRandom());
      } else if (zoneRoll < chestProb) {
        kv.aimFracY = 0.52f + 0.24f * randomFloat(0.25f, 1.0f);
      } else {
        kv.aimFracY = 0.24f + 0.22f * std::fabs(gaussRandom());
      }
      kv.aimFracY = clampf(kv.aimFracY, 0.20f, 0.96f);
    }
    m_faGainNoise = clampf(std::exp(0.10f * gaussRandom()), 0.82f, 1.20f);
    kv.wantOffX = kv.aimOffX;
    kv.wantOffZ = kv.aimOffZ;
    kv.wantFracY = kv.aimFracY;
    kv.nextAimOffAt = now + randomInt(900, 2600);
    kv.missForceAfter = std::max(
        10, m_sessMissForceLo + randomInt(0, std::max(0, m_sessMissForceSpan)));
    kv.switchBlockUntil = now + static_cast<int64_t>(
                                      randomInt(200, 420) * m_sessSwitchScale);
    kv.dwellMs = static_cast<int>(
        randomInt(50, 92) / clampf(m_sessSpeedScale, 0.8f, 1.2f));
    // Visuomotor reaction time before the hand starts moving: session-scaled
    // log-normal with a rare attention lapse (v7).
    const float eccAng = boxAnglesErr(bestBox);
    int reaction = static_cast<int>(drawReactionMs(
        (m_sessReactBase * 1.05f +
         m_sessReactEccCoef * 0.55f * std::log2(1.0f + eccAng / 8.0f)) *
            m_sessReactionScale,
        m_sessReactSigma, m_sessReactionFloor, m_sessReactionCeil));
    if (settings.killauraReactionMs > 0.0f) {
      reaction =
          static_cast<int>(settings.killauraReactionMs) + randomInt(-25, 55);
    }
    if (randomFloat(0.0f, 1.0f) <
        clampf(m_sessReactLapseProb, 0.02f, 0.16f)) {
      reaction += static_cast<int>(
          clampf((22.0f + std::fabs(gaussRandom()) * 50.0f) *
                     m_sessReactionScale,
                 18.0f, 190.0f));
    }
    if (randomFloat(0.0f, 1.0f) < m_sessInattProb) {
      reaction += static_cast<int>(randomFloat(m_sessInattLoMs, m_sessInattHiMs));
    }
    if (eccAng > clampf(m_sessPeriphAngle, 20.0f, 62.0f)) {
      reaction += static_cast<int>(
          clampf((12.0f + std::fabs(gaussRandom()) * 42.0f) *
                     m_sessReactionScale,
                 10.0f, 175.0f));
    }
    kv.reactUntil =
        now + std::max(static_cast<int>(m_sessReactionFloor * 0.92f), reaction);
  }

  // Slow motor profile variation: never a fixed loop gain for a session.
  if (now >= kv.nextMotorTuneAt) {
    kv.nextMotorTuneAt = now + randomInt(1000, 2800);
    const float omega = randomFloat(11.0f, 14.5f);
    kv.motorZeta = randomFloat(0.85f, 1.02f);
    kv.motorKp = omega * omega;
    kv.motorKd = 2.0f * kv.motorZeta * omega;
    kv.motorMaxSpeed = clampf(
        settings.killauraRotationSpeed * randomFloat(0.60f, 0.82f) *
            m_sessSpeedScale,
        300.0f, 700.0f);
    kv.tremorHz = randomFloat(0.55f, 1.35f);
    kv.tremorAmpYaw = randomFloat(0.020f, 0.055f);
    kv.tremorAmpPitch = randomFloat(0.015f, 0.040f);
    kv.tremorTauY = randomFloat(0.45f, 1.35f);
    kv.tremorTauP = randomFloat(0.40f, 1.20f);
  }

  // Slow gain modulation: the approach/acceleration never repeats the same
  // curve twice. The target multiplier is smoothed, so this adds variation
  // without any discontinuity.
  if (now >= kv.nextStepModAt) {
    kv.nextStepModAt = now + randomInt(650, 1900);
    kv.wantStepModYaw = randomFloat(0.84f, 1.16f);
    kv.wantStepModPitch = randomFloat(0.82f, 1.14f);
  }
  {
    const float modSmooth = 1.0f - std::exp(-frameDt / 0.35f);
    kv.stepModYaw += (kv.wantStepModYaw - kv.stepModYaw) * modSmooth;
    kv.stepModPitch += (kv.wantStepModPitch - kv.stepModPitch) * modSmooth;
  }

  const float boxW = std::max(0.15f, bestBox.max.x - bestBox.min.x);
  const float boxH = std::max(0.30f, bestBox.max.y - bestBox.min.y);
  const float boxD = std::max(0.15f, bestBox.max.z - bestBox.min.z);

  // Aim point glides slowly across the body; it never pins a geometric centre
  // and never jumps between frames. Vertical re-rolls stay close to the
  // engagement zone, so a head aim does not suddenly dive to the feet.
  if (now >= kv.nextAimOffAt) {
    kv.nextAimOffAt = now + randomInt(1100, 3200);
    kv.wantOffX = randomFloat(-0.24f, 0.24f);
    kv.wantOffZ = randomFloat(-0.24f, 0.24f);
    kv.wantFracY = clampf(kv.aimFracY + randomFloat(-0.10f, 0.10f), 0.26f,
                          0.94f);
  }
  const float offSmooth = 1.0f - std::exp(-frameDt / 0.55f);
  kv.aimOffX += (kv.wantOffX - kv.aimOffX) * offSmooth;
  kv.aimOffZ += (kv.wantOffZ - kv.aimOffZ) * offSmooth;
  kv.aimFracY += (kv.wantFracY - kv.aimFracY) * offSmooth;

  Vec3 aimPt{};
  aimPt.x = (bestBox.min.x + bestBox.max.x) * 0.5f + kv.aimOffX * boxW;
  aimPt.z = (bestBox.min.z + bestBox.max.z) * 0.5f + kv.aimOffZ * boxD;
  aimPt.y = clampf(bestBox.min.y + kv.aimFracY * boxH,
                   bestBox.min.y + 0.05f, bestBox.max.y - 0.04f);

  // Target angular velocity from aim point motion (smoothed).
  if (kv.aimPointValid && kv.prevAimAt != 0 && now > kv.prevAimAt) {
    const float tsec = static_cast<float>(now - kv.prevAimAt) * 0.001f;
    if (tsec > 0.001f && tsec < 0.35f) {
      const Angles pAng = anglesTo(kv.prevAimPoint);
      const Angles nAng = anglesTo(aimPt);
      const float vy = shortestDelta(pAng.yaw, nAng.yaw) / tsec;
      const float vp = (nAng.pitch - pAng.pitch) / tsec;
      const float vk = 1.0f - std::exp(-tsec / 0.12f);
      if (std::fabs(vy) < 650.0f) kv.tgtYawVel += (vy - kv.tgtYawVel) * vk;
      if (std::fabs(vp) < 450.0f) {
        kv.tgtPitchVel += (vp - kv.tgtPitchVel) * vk;
      }
    }
  }
  kv.prevAimPoint = aimPt;
  kv.prevAimAt = now;
  kv.aimPoint = aimPt;
  kv.aimPointValid = true;

  // Correlated slow hand sway (OU), clamped to a plausible subtended drift.
  {
    const float a = std::exp(-frameDt / 1.6f);
    const float sigma = 0.55f;
    const float n =
        (randomFloat(-1.0f, 1.0f) + randomFloat(-1.0f, 1.0f)) * 0.7071f *
        sigma;
    kv.driftYaw = a * kv.driftYaw +
                  std::sqrt(std::max(0.0f, 1.0f - a * a)) * n;
    kv.driftPitch = a * kv.driftPitch +
                    std::sqrt(std::max(0.0f, 1.0f - a * a)) * n * 0.75f;
    kv.driftYaw = clampf(kv.driftYaw, -1.8f, 1.8f);
    kv.driftPitch = clampf(kv.driftPitch, -1.3f, 1.3f);
  }

  const Angles baseAim = anglesTo(aimPt);
  // Lead time equal to the controller's steady-state lag (2*zeta/omega) so
  // a moving target does not leave the crosshair trailing behind, while
  // still carrying realistic prediction error when the target reverses.
  const float lead =
      clampf(kv.motorKd / std::max(1.0f, kv.motorKp), 0.08f, 0.20f) *
      clampf(0.55f + 0.30f * m_sessStickiness + 0.18f * m_faGainNoise, 0.45f,
             1.10f);
  const float wantYaw =
      normalizeYaw(baseAim.yaw + kv.tgtYawVel * lead + kv.driftYaw);
  const float wantPitch =
      clampf(baseAim.pitch + kv.tgtPitchVel * lead + kv.driftPitch, -89.0f,
             89.0f);
  kv.errYaw = shortestDelta(cur.yaw, wantYaw);
  kv.errPitch = wantPitch - cur.pitch;
  kv.errMag = std::sqrt(kv.errYaw * kv.errYaw + kv.errPitch * kv.errPitch);

  const bool reacting = now < kv.reactUntil;
  if (reacting) {
    kv.yawVel *= std::exp(-frameDt * 10.0f);
    kv.pitchVel *= std::exp(-frameDt * 10.0f);
  } else {
    if (now >= kv.nextPauseAt) {
      kv.nextPauseAt = now + randomInt(2400, 7000);
      if (randomFloat(0.0f, 1.0f) < 0.35f) {
        kv.pauseUntil = now + randomInt(35, 90);
      }
    }
    if (now < kv.pauseUntil) {
      kv.yawVel *= std::exp(-frameDt * 14.0f);
      kv.pitchVel *= std::exp(-frameDt * 14.0f);
    }
  }

  if (!reacting && now >= kv.pauseUntil) {
    // Near-critically damped spring: smooth acceleration, natural lag, and
    // the occasional tiny corrective settle. No snap and no fixed gain.
    float ay = kv.motorKp * kv.errYaw - kv.motorKd * kv.yawVel;
    float ap = kv.motorKp * kv.errPitch - kv.motorKd * kv.pitchVel;
    const float accCap = 5200.0f;
    ay = clampf(ay, -accCap, accCap);
    ap = clampf(ap, -accCap, accCap);
    kv.yawVel += ay * frameDt;
    kv.pitchVel += ap * frameDt;
    kv.yawVel = clampf(kv.yawVel, -kv.motorMaxSpeed, kv.motorMaxSpeed);
    const float maxPitch = kv.motorMaxSpeed * 0.72f;
    kv.pitchVel = clampf(kv.pitchVel, -maxPitch, maxPitch);
  }

  // Sub-degree, low-frequency hand sway as broadband OU velocity (v7): the
  // previous pure cosine at a fixed per-fight frequency was a narrow spectral
  // line. Velocity is tiny and clamped, so it stays smooth and never trembles.
  const float tremScale = reacting ? 0.4f : 1.0f;
  {
    const float taY = std::exp(-frameDt / std::max(0.05f, kv.tremorTauY));
    const float taP = std::exp(-frameDt / std::max(0.05f, kv.tremorTauP));
    const float nY = (randomFloat(-1.0f, 1.0f) + randomFloat(-1.0f, 1.0f) +
                      randomFloat(-1.0f, 1.0f)) * 0.57735027f;
    const float nP = (randomFloat(-1.0f, 1.0f) + randomFloat(-1.0f, 1.0f) +
                      randomFloat(-1.0f, 1.0f)) * 0.57735027f;
    const float sigY =
        kv.tremorAmpYaw * kv.tremorHz * 6.2831853f * 0.35f * tremScale;
    const float sigP =
        kv.tremorAmpPitch * kv.tremorHz * 6.2831853f * 0.30f * tremScale;
    kv.tremorYaw = taY * kv.tremorYaw +
                   std::sqrt(std::max(0.0f, 1.0f - taY * taY)) * sigY * nY;
    kv.tremorPitch = taP * kv.tremorPitch +
                     std::sqrt(std::max(0.0f, 1.0f - taP * taP)) * sigP * nP;
  }
  const float tremVelYaw = clampf(kv.tremorYaw, -1.2f, 1.2f);
  const float tremVelPitch = clampf(kv.tremorPitch, -0.9f, 0.9f);

  // Raw commanded step for this frame, with the slow gain modulation applied.
  float stepYaw = (kv.yawVel * frameDt + tremVelYaw * frameDt) * kv.stepModYaw;
  float stepPitch =
      (kv.pitchVel * frameDt + tremVelPitch * frameDt) * kv.stepModPitch;
  stepYaw = clampf(stepYaw, -10.0f, 10.0f);
  stepPitch = clampf(stepPitch, -7.5f, 7.5f);

  // Emit whole mouse counts, like a real client. The synthetic grid is fixed
  // for the session so the GCD between successive rotations stays plausible.
  const float mouseStep =
      clampf(kv.mouseStep > 0.0f ? kv.mouseStep : 0.06f, 0.02f, 0.07f);
  float qYaw = std::round(stepYaw / mouseStep) * mouseStep;
  float qPitch = std::round(stepPitch / mouseStep) * mouseStep;
  // v10: soft deadzone instead of dropping sub-count steps abruptly. The
  // step fades smoothly to zero near settle, avoiding stop/start stutter.
  if (kv.errMag < 1.2f) {
    const float t = clampf(kv.errMag / 1.2f, 0.0f, 1.0f);
    const float fade = t * t * (3.0f - 2.0f * t);
    qYaw = std::round((stepYaw * fade) / mouseStep) * mouseStep;
    qPitch = std::round((stepPitch * fade) / mouseStep) * mouseStep;
  }
  // v10: no random one-count nudge (visible micro-jitter). Grid drift and
  // smooth spring motion carry the variation instead.
  kv.lastEmitStepYaw = qYaw;
  kv.lastEmitStepPitch = qPitch;
  kv.lastEmitAt = now;

  const float newYaw = normalizeYaw(cur.yaw + qYaw);
  const float newPitch = clampf(cur.pitch + qPitch, -89.0f, 89.0f);
  // Actual delta after wrap/clamp; this is what the camera and the packet see.
  const float applyYaw = shortestDelta(cur.yaw, newYaw);
  const float applyPitch = newPitch - cur.pitch;
  if (std::isfinite(newYaw) && std::isfinite(newPitch) &&
      (std::fabs(applyYaw) > 1.0e-5f || std::fabs(applyPitch) > 1.0e-5f)) {
    // Use the game's own camera-turn entry point. Directly overwriting only
    // the first two floats of ActorRotationComponent is re-derived during
    // input/tick, so the visible camera never actually turned and the module
    // degraded into a triggerbot. applyTurnDelta updates the full native
    // rotation state before the next packet/render.
    bool turned = m_bridge.applyTurnDelta(player, -applyPitch, applyYaw);
    if (!turned) turned = m_bridge.setViewAngles(player, newPitch, newYaw);
    if (turned) {
      ViewAngles applied{};
      if (m_bridge.getViewAngles(player, applied) &&
          std::isfinite(applied.yaw) && std::isfinite(applied.pitch)) {
        const float realYaw = shortestDelta(cur.yaw, applied.yaw);
        const float realPitch = applied.pitch - cur.pitch;
        kv.speedDeg = std::sqrt((realYaw / frameDt) * (realYaw / frameDt) +
                                (realPitch / frameDt) * (realPitch / frameDt));
        m_localYaw.store(normalizeYaw(applied.yaw), std::memory_order_relaxed);
        m_localPitch.store(clampf(applied.pitch, -89.9f, 89.9f),
                           std::memory_order_relaxed);
      } else {
        kv.speedDeg = std::sqrt((applyYaw / frameDt) * (applyYaw / frameDt) +
                                (applyPitch / frameDt) * (applyPitch / frameDt));
        m_localYaw.store(newYaw, std::memory_order_relaxed);
        m_localPitch.store(newPitch, std::memory_order_relaxed);
      }
    }
  } else {
    kv.speedDeg = 0.0f;
  }

  // Dwell on target at low angular speed: a human clicks after the crosshair
  // settles, not on the first frame it touches the hitbox. Use the resulting
  // (post-step) view so the dwell clock only starts when the crosshair is
  // actually on the target after this frame's rotation.
  const bool onTargetNow = !reacting && kv.errMag < 8.0f &&
                           kaRayAabb(eye, newYaw, newPitch, bestBox,
                                     0.0f) < 1.0e8f &&
                           kv.speedDeg < 150.0f;
  if (onTargetNow) {
    if (kv.dwellSince == 0) kv.dwellSince = now;
  } else {
    kv.dwellSince = 0;
  }
  kv.hasPrevView = true;
  kv.prevViewYaw = cur.yaw;
  kv.prevViewPitch = cur.pitch;
}

void AimAssist::commitAuthRotation(float yaw, float pitch, bool synthetic) {
  if (!std::isfinite(yaw) || !std::isfinite(pitch)) return;
  recordAuthCommit(normalizeYaw(yaw), clampf(pitch, -89.9f, 89.9f),
                   synthetic);
}

void AimAssist::recordAuthCommit(float yaw, float pitch, bool synthetic) {
  m_kaPrevSentYaw.store(m_kaSentYaw.load(std::memory_order_relaxed),
                        std::memory_order_relaxed);
  m_kaPrevSentPitch.store(m_kaSentPitch.load(std::memory_order_relaxed),
                          std::memory_order_relaxed);
  m_kaPrevSentAt.store(m_kaSentAt.load(std::memory_order_relaxed),
                       std::memory_order_relaxed);
  m_kaSentYaw.store(yaw, std::memory_order_relaxed);
  m_kaSentPitch.store(pitch, std::memory_order_relaxed);
  const int64_t now = nowMs();
  m_kaSentAt.store(now, std::memory_order_relaxed);
  m_kaLastPacketMs = now;
  m_authCommitSynthetic.store(synthetic, std::memory_order_relaxed);
  m_authCommitSeq.fetch_add(1, std::memory_order_acq_rel);
}

bool AimAssist::readLocalSwing(bool &active, int32_t &ticks) const {
  active = false;
  ticks = 0;
  void *player = m_bridge.getLocalPlayer();
  if (!player) return false;
  const uintptr_t p = reinterpret_cast<uintptr_t>(player);
  uint16_t state = 0;
  if (!mem::read(p + offsets::kPlayerSwingState, state)) return false;
  mem::read(p + offsets::kPlayerSwingTicks, ticks);
  active = (state & 0x100u) != 0;
  return true;
}

bool AimAssist::allowManualAttack(void *actor) {
  if (!actor) return true;
  const Settings settings = getSettings();
  if (!settings.antiCheatMode) return true;
  if (!m_enabled.load(std::memory_order_acquire) && !settings.triggerBot &&
      !settings.killaura) {
    return true;
  }
  void *player = m_bridge.getLocalPlayer();
  if (!player || actor == player) return true;
  const bool playerActor = m_bridge.isPlayer(actor);
  if (playerActor ? !settings.targetPlayers : !settings.targetMobs) {
    return true;
  }
  if (playerActor && Esp::instance().isFriend(actor)) return true;
  Vec3 eye{};
  if (!m_bridge.getEyePosition(player, eye)) return true;
  Aabb box{};
  if (!m_bridge.getActorBounds(actor, box)) return true;
  const float reach = kaReach(eye, box);
  const float cx = (box.min.x + box.max.x) * 0.5f - eye.x;
  const float cz = (box.min.z + box.max.z) * 0.5f - eye.z;
  const float centerXZ = std::sqrt(cx * cx + cz * cz);
  if (reach > kSafeAttackReach || centerXZ > kSafeAttackCenterXZ) {
    static uint64_t s_blockLog = 0;
    if ((++s_blockLog % 8) == 1) {
      aimbot::diagLog(kTag,
                      "manual attack blocked: reach=%.3f centerXZ=%.3f "
                      "actor=%p",
                      static_cast<double>(reach),
                      static_cast<double>(centerXZ), actor);
    }
    return false;
  }
  const int64_t now = nowMs();
  const int64_t autoAt =
      m_lastAutoRotateMs.load(std::memory_order_acquire);
  if (autoAt != 0 && now >= autoAt && now - autoAt <= 150) {
    ViewAngles view{};
    if (m_bridge.getViewAngles(player, view)) {
      // The click was preceded by an automatic rotation in this frame or in
      // the previous server tick. The server validates the hit against the
      // last committed PlayerAuthInput rotation; if the outgoing packet is
      // stale or the current view differs from it, cancel the click instead
      // of producing an attack/rotation desync.
      if (!triggerAuthViewValid(box, eye, view, now, settings, nullptr,
                                nullptr, nullptr)) {
        static uint64_t s_authBlockLog = 0;
        if ((++s_authBlockLog % 8) == 1) {
          const int64_t sentAt =
              m_kaSentAt.load(std::memory_order_relaxed);
          aimbot::diagLog(
              kTag,
              "manual attack blocked: auth-sync actor=%p sentAge=%lld",
              actor,
              static_cast<long long>(sentAt != 0 ? now - sentAt : -1));
        }
        return false;
      }
    }
  }
  static uint64_t s_allowLog = 0;
  if ((++s_allowLog % 8) == 1) {
    aimbot::diagLog(kTag,
                    "manual attack allowed: reach=%.3f centerXZ=%.3f "
                    "actor=%p",
                    static_cast<double>(reach),
                    static_cast<double>(centerXZ), actor);
  }
  return true;
}

void AimAssist::noteManualAttack(void *actor) {
  const int64_t now = nowMs();
  // One manual attack can pass through more than one native attack wrapper;
  // coalesce same-tick callbacks without suppressing genuine repeated clicks.
  const int64_t prevManualMs =
      m_manualAttackMs.load(std::memory_order_acquire);
  if (prevManualMs != 0 && now >= prevManualMs &&
      now - prevManualMs < 12) {
    return;
  }
  if (!m_triggerRngReady) triggerSeedRng();
  m_manualActor.store(actor, std::memory_order_release);
  m_manualAttackMs.store(now, std::memory_order_release);
  m_lastCombatMs = now;
  // v50: no 85-180 ms camera freeze after every click. That pause was a
  // regular behavioral marker and is unnecessary once the attack is gated
  // on a fresh committed rotation in allowManualAttack().
  m_manualHoldUntilMs = 0;
  // Cancel a queued module hit and keep the trigger/killaura off the manual
  // swing's damage-immunity window: two attack transactions around one
  // click are the classic "double hit / attack rate" anticheat marker.
  m_triggerSinceActor = nullptr;
  m_triggerSinceMs = 0;
  // Do not duplicate the user's own click in the following tick. The resume
  // point is jittered so a user click never produces a fixed 50 ms follow-up.
  const int64_t triggerResume = now + triggerRandomInt(55, 100);
  if (m_nextAttackAtMs < triggerResume) m_nextAttackAtMs = triggerResume;
  // Killaura keeps its existing hurt-immunity spacing.
  const int64_t resume = now + randomInt(520, 620);
  if (m_kv.nextAttackAt < resume) m_kv.nextAttackAt = resume;
  m_kv.dwellSince = 0;
  static uint64_t s_manualLog = 0;
  if ((++s_manualLog % 4) == 1) {
    aimbot::diagLog(kTag,
                    "manual attack detected; sync guard on "
                    "(lastModule=%lldms)",
                    static_cast<long long>(m_lastModuleAttackMs != 0
                                               ? now - m_lastModuleAttackMs
                                               : -1));
  }
}

void AimAssist::updateManualAttackState(void *player, int64_t now) {
  (void)player;
  (void)now;
  bool active = false;
  int32_t ticks = 0;
  if (!readLocalSwing(active, ticks)) {
    m_swingWasActive = false;
    return;
  }
  // Diagnostic mirror only. Manual attacks are detected exactly at the native
  // GameMode::attack boundary; a rising swing edge is not reliable at high CPS
  // where module swings keep the player continuously swinging.
  m_swingWasActive = active;
  m_swingLastTicks = ticks;
}

bool AimAssist::manualAttackHold(int64_t now) const {
  return m_manualHoldUntilMs != 0 && now < m_manualHoldUntilMs;
}

bool AimAssist::handleKillauraPacket(void *packet) {
  if (!packet) return false;
  const Settings settings = getSettings();
  if (!settings.killaura || !m_enabled.load(std::memory_order_acquire)) {
    return false;
  }

  // The killaura rotates the REAL camera (ActorRotationComponent), so this is
  // not silent aim: we only make the outgoing packet carry exactly the view
  // the player currently sees. If the packet builder ran before the latest
  // visible rotation write, synchronising it here prevents FunAC from seeing
  // a head/rotation mismatch between attacks and PlayerAuthInput.
  void *player = m_bridge.getLocalPlayer();
  if (!player) return true;
  ViewAngles view{};
  if (!m_bridge.getViewAngles(player, view)) return true;
  if (!std::isfinite(view.yaw) || !std::isfinite(view.pitch)) return true;
  const float yaw = normalizeYaw(view.yaw);
  const float pitch = clampf(view.pitch, -89.9f, 89.9f);

  auto *rot = reinterpret_cast<float *>(
      static_cast<char *>(packet) + offsets::kPlayerAuthInputRot);
  const float packetYaw = rot[1];
  const float packetPitch = rot[0];
  const float *head =
      reinterpret_cast<const float *>(static_cast<const char *>(packet) +
                                      offsets::kPlayerAuthInputYHeadRot);
  const float *interactNow =
      reinterpret_cast<const float *>(static_cast<const char *>(packet) +
                                      offsets::kPlayerAuthInputInteractRotation);
  const float *cameraNow =
      reinterpret_cast<const float *>(static_cast<const char *>(packet) +
                                      offsets::kPlayerAuthInputCameraOrientation);
  constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
  const float yawRadNow = yaw * kDegToRad;
  const float pitchRadNow = pitch * kDegToRad;
  const float cosPitchNow = std::cos(pitchRadNow);
  const float wantCamX = -std::sin(yawRadNow) * cosPitchNow;
  const float wantCamY = -std::sin(pitchRadNow);
  const float wantCamZ = std::cos(yawRadNow) * cosPitchNow;
  const bool alreadyMatches =
      std::isfinite(packetPitch) && std::isfinite(packetYaw) &&
      std::fabs(shortestDelta(packetYaw, yaw)) <= 1.0e-4f &&
      std::fabs(packetPitch - pitch) <= 1.0e-4f &&
      std::fabs(*head - yaw) <= 1.0e-4f &&
      std::fabs(interactNow[0] - pitch) <= 1.0e-4f &&
      std::fabs(interactNow[1] - yaw) <= 1.0e-4f &&
      std::fabs(cameraNow[0] - wantCamX) <= 1.0e-4f &&
      std::fabs(cameraNow[1] - wantCamY) <= 1.0e-4f &&
      std::fabs(cameraNow[2] - wantCamZ) <= 1.0e-4f;
  if (alreadyMatches) return true;

  // Rotate the vanilla horizontal move vectors if the sent yaw changes so
  // strafing/forward stays aligned with the reported look direction.
  float yawDelta = std::fmod(packetYaw - yaw + 180.0f, 360.0f);
  if (yawDelta < 0.0f) yawDelta += 360.0f;
  yawDelta -= 180.0f;
  if (std::fabs(yawDelta) > 1.0e-4f) {
    constexpr float kDegToRad2 = 3.14159265358979323846f / 180.0f;
    const float d = yawDelta * kDegToRad2;
    const float c = std::cos(d);
    const float s = std::sin(d);
    const uintptr_t moveOffsets[] = {
        offsets::kPlayerAuthInputMove,
        offsets::kPlayerAuthInputRawMoveVector,
        offsets::kPlayerAuthInputAnalogMoveVector};
    for (uintptr_t off : moveOffsets) {
      auto *v = reinterpret_cast<float *>(static_cast<char *>(packet) + off);
      const float x = v[0];
      const float z = v[1];
      v[0] = x * c - z * s;
      v[1] = x * s + z * c;
    }
  }

  rot[0] = pitch;
  rot[1] = yaw;
  *reinterpret_cast<float *>(static_cast<char *>(packet) +
                             offsets::kPlayerAuthInputYHeadRot) = yaw;
  auto *interact = reinterpret_cast<float *>(
      static_cast<char *>(packet) +
      offsets::kPlayerAuthInputInteractRotation);
  interact[0] = pitch;
  interact[1] = yaw;
  auto *camera = reinterpret_cast<float *>(
      static_cast<char *>(packet) +
      offsets::kPlayerAuthInputCameraOrientation);
  camera[0] = wantCamX;
  camera[1] = wantCamY;
  camera[2] = wantCamZ;

  return true;
}

void AimAssist::triggerSeedRng() {
  std::random_device rd;
  uint64_t seed =
      static_cast<uint64_t>(
          std::chrono::high_resolution_clock::now().time_since_epoch().count()) ^
      (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd()) ^
      (reinterpret_cast<uintptr_t>(this) * 0x9E3779B97F4A7C15ULL);
  int stackProbe = 0;
  seed ^= reinterpret_cast<uintptr_t>(&stackProbe) * 0xBF58476D1CE4E5B9ULL;
  m_triggerRng.seed(seed);
  m_triggerRngReady = true;
  // Per-process rhythm profile. The distribution itself differs between
  // launches, while every individual hit still redraws inside the CPS range.
  m_triggerCpsBias = triggerRandomFloat(-0.14f, 0.14f);
  m_triggerJitterScale = triggerRandomFloat(0.80f, 1.24f);
  m_triggerReactionScale = triggerRandomFloat(0.82f, 1.22f);
  // Per-launch placement profile: offset spread and preferred depth inside
  // the real hitbox. Keeps the long-run distribution from being identical
  // between sessions even when the same CPS window is selected.
  m_triggerOffsetScale = triggerRandomFloat(0.86f, 1.18f);
  m_triggerDepthBias = triggerRandomFloat(0.30f, 0.72f);
}

float AimAssist::triggerRandomFloat(float lo, float hi) {
  if (!(hi > lo)) return lo;
  std::uniform_real_distribution<float> dist(lo, hi);
  return dist(m_triggerRng);
}

int AimAssist::triggerRandomInt(int lo, int hi) {
  if (hi <= lo) return lo;
  std::uniform_int_distribution<int> dist(lo, hi);
  return dist(m_triggerRng);
}

void AimAssist::triggerResetTransient() {
  m_triggerSinceActor = nullptr;
  m_triggerSinceMs = 0;
  m_triggerLastSeenMs = 0;
  m_triggerDelayForTargetMs = 0;
  m_triggerReactionUntilMs = 0;
  m_triggerTargetLockUntilMs = 0;
  m_nextAttackAtMs = 0.0;
  m_triggerLastGapTicks = 0;
}

void AimAssist::triggerReleaseJump(void *player) {
  const bool held = m_triggerJumpUntilMs != 0;
  m_triggerJumpUntilMs = 0;
  m_triggerJumpGroundAtMs = 0;
  m_triggerJumpDelayMs = 0;
  if (held && player) gameecs::setMoveJumping(player, false);
}

void AimAssist::triggerResetHistory() {
  m_triggerRecentHitPoints.clear();
  m_triggerOffsetSector = -1;
  m_triggerLastYawOff = 0.0f;
  m_triggerLastPitchOff = 0.0f;
}

bool AimAssist::triggerAuthViewValid(const Aabb &box, const Vec3 &eye,
                                     const ViewAngles &view, int64_t now,
                                     const Settings &settings,
                                     ViewAngles *sentViewOut,
                                     float *sentEnterOut,
                                     float *sentExitOut) const {
  const uint64_t authSeq =
      m_authCommitSeq.load(std::memory_order_acquire);
  const float sentYaw = m_kaSentYaw.load(std::memory_order_relaxed);
  const float sentPitch = m_kaSentPitch.load(std::memory_order_relaxed);
  const int64_t sentAt = m_kaSentAt.load(std::memory_order_relaxed);
  // v49: a committed packet that is older than 1.5 server ticks is stale.
  // Attacking against it was the client/server rotation desync case: the
  // server may already have processed a newer tick and reject or flag the
  // hit vector. Waiting for the next PlayerAuthInput is cheaper than a ban.
  const int64_t maxAgeMs =
      settings.serverViewGuard ? 75 : 110;
  if (authSeq == 0 || sentAt == 0 || now < sentAt ||
      now - sentAt > maxAgeMs || !std::isfinite(sentYaw) ||
      !std::isfinite(sentPitch) ||
      m_authCommitSynthetic.load(std::memory_order_relaxed)) {
    return false;
  }
  // v37: do not reject just because the camera moved since the last auth
  // commit. v41: however, both the committed ray used for the hit point and
  // the live camera ray must still enter the real hitbox within the safe
  // reach. If the camera drifted away from a now-distant target, the attack
  // would be evaluated on the server against a view that does not match the
  // hit vector (desync / out-of-sight reject).
  ViewAngles sentView{};
  sentView.pitch = clampf(sentPitch, -89.9f, 89.9f);
  sentView.yaw = normalizeYaw(sentYaw);
  if (settings.serverViewGuard) {
    // Both rays can cross opposite corners of a wide hitbox while still
    // describing different rotations; the server only validates the packet
    // rotation. Reject that mismatch instead of firing on a stale aim.
    const float dy = shortestDelta(sentView.yaw, view.yaw);
    const float dp = view.pitch - sentView.pitch;
    const float tol =
        clampf(settings.serverViewToleranceDeg, 1.0f, 30.0f);
    if (std::sqrt(dy * dy + dp * dp) > tol) return false;
  }
  float tIn = 0.0f;
  float tOut = 0.0f;
  if (!rayBoxInterval(eye, directionFromAngles(sentView), box, tIn, tOut)) {
    return false;
  }
  const float enter = std::max(tIn, 0.0f);
  const float exit = std::min(tOut, kSafeAttackReach);
  if (exit <= enter) return false;
  float curIn = 0.0f;
  float curOut = 0.0f;
  if (!rayBoxInterval(eye, directionFromAngles(view), box, curIn, curOut)) {
    return false;
  }
  if (std::min(curOut, kSafeAttackReach) <= std::max(curIn, 0.0f)) {
    return false;
  }
  if (sentViewOut) *sentViewOut = sentView;
  if (sentEnterOut) *sentEnterOut = enter;
  if (sentExitOut) *sentExitOut = exit;
  return true;
}

AimAssist::TriggerHitSample AimAssist::triggerSampleHitPoint(
    const Aabb &box, const Vec3 &eye, const ViewAngles &view,
    float baseEnter, float baseExit, bool randomize) {
  const float w = std::max(1.0e-4f, box.max.x - box.min.x);
  const float h = std::max(1.0e-4f, box.max.y - box.min.y);
  const float d = std::max(1.0e-4f, box.max.z - box.min.z);
  auto normOf = [&](const Vec3 &p) {
    return Vec3{(p.x - box.min.x) / w, (p.y - box.min.y) / h,
                (p.z - box.min.z) / d};
  };
  auto clearanceOf = [&](const Vec3 &norm) {
    float minDist = 4.0f;
    for (const Vec3 &prev : m_triggerRecentHitPoints) {
      const float dx = (norm.x - prev.x) * 1.25f;
      const float dy = norm.y - prev.y;
      const float dz = (norm.z - prev.z) * 1.25f;
      minDist = std::min(minDist, std::sqrt(dx * dx + dy * dy + dz * dz));
    }
    return minDist;
  };
  const float ex = std::min(1.0e-3f, w * 0.25f);
  const float ey = std::min(1.0e-3f, h * 0.25f);
  const float ez = std::min(1.0e-3f, d * 0.25f);
  auto clampInside = [&](Vec3 &p) {
    p.x = clampf(p.x, box.min.x + ex, box.max.x - ex);
    p.y = clampf(p.y, box.min.y + ey, box.max.y - ey);
    p.z = clampf(p.z, box.min.z + ez, box.max.z - ez);
  };

  const Vec3 viewDir = directionFromAngles(view);
  const float baseSpan = std::max(0.0f, baseExit - baseEnter);
  float baseT = (baseEnter + baseExit) * 0.5f;
  if (randomize && baseSpan > 0.02f) {
    const float frac = clampf(m_triggerDepthBias +
                                  triggerRandomFloat(-0.34f, 0.34f),
                              0.08f, 0.92f);
    baseT = baseEnter + baseSpan * frac;
  }
  TriggerHitSample sample{};
  sample.point = {eye.x + viewDir.x * baseT, eye.y + viewDir.y * baseT,
                  eye.z + viewDir.z * baseT};
  clampInside(sample.point);
  sample.norm = normOf(sample.point);
  sample.clearance = clearanceOf(sample.norm);
  if (!randomize) return sample;

  auto pickSector = [&]() {
    const int start = triggerRandomInt(0, 7);
    if (m_triggerOffsetSector < 0) return start;
    for (int k = 0; k < 8; ++k) {
      const int s = (start + k) & 7;
      int delta = std::abs(s - m_triggerOffsetSector);
      delta = std::min(delta, 8 - delta);
      if (delta >= 2) return s;
    }
    return (m_triggerOffsetSector + 4) & 7;
  };

  TriggerHitSample best = sample;
  float bestScore = -1.0f;
  bool haveBest = false;
  const float cosPitch = std::max(0.35f, std::cos(view.pitch * kDegToRad));
  const float offsetScale = clampf(m_triggerOffsetScale, 0.78f, 1.25f);
  for (int attempt = 0; attempt < 32; ++attempt) {
    Vec3 point{};
    if ((attempt % 5) == 4) {
      // Occasional uniform point inside the true hitbox: breaks the radial
      // clustering around the crosshair ray while staying inside the AABB.
      point.x = triggerRandomFloat(box.min.x + ex, box.max.x - ex);
      point.y = triggerRandomFloat(box.min.y + ey, box.max.y - ey);
      point.z = triggerRandomFloat(box.min.z + ez, box.max.z - ez);
    } else {
      const int sector = pickSector();
      // Uniform area density inside the angular cap (sqrt radius) instead of
      // a fixed radius ring: no repeated distance and no hole at the center.
      // A few attempts stay near the crosshair to represent direct hits.
      const float capDeg = attempt < 6 ? 0.85f : 2.45f;
      const float rawMag =
          capDeg * std::sqrt(triggerRandomFloat(0.0f, 1.0f));
      const float mag = clampf(rawMag * offsetScale, 0.03f, 2.55f);
      const float phi =
          (static_cast<float>(sector) + triggerRandomFloat(-0.30f, 0.30f)) *
          (kPi * 0.25f);
      const float yawOff = std::cos(phi) * mag / cosPitch;
      const float pitchOff = std::sin(phi) * mag;
      ViewAngles shifted{};
      shifted.pitch = clampf(view.pitch + pitchOff, -89.5f, 89.5f);
      shifted.yaw = normalizeYaw(view.yaw + yawOff);
      const Vec3 dir = directionFromAngles(shifted);

      float tIn = 0.0f;
      float tOut = 0.0f;
      if (!rayBoxInterval(eye, dir, box, tIn, tOut)) continue;
      const float enter = std::max(tIn, 0.0f);
      const float exit = std::min(tOut, kSafeAttackReach);
      if (exit <= enter + 0.015f) continue;
      const float margin = std::min(0.08f, (exit - enter) * 0.25f);
      const float depthFrac = clampf(m_triggerDepthBias +
                                         triggerRandomFloat(-0.40f, 0.40f),
                                     0.04f, 0.96f);
      const float tHit =
          enter + margin + depthFrac * (exit - enter - margin * 2.0f);
      point = {eye.x + dir.x * tHit, eye.y + dir.y * tHit,
               eye.z + dir.z * tHit};
    }

    clampInside(point);
    const float px = point.x - eye.x;
    const float py = point.y - eye.y;
    const float pz = point.z - eye.z;
    const float dist = std::sqrt(px * px + py * py + pz * pz);
    if (!std::isfinite(dist) || dist < 0.02f ||
        dist > kSafeAttackReach) {
      continue;
    }
    const float invDist = 1.0f / dist;
    const float dot = clampf((px * viewDir.x + py * viewDir.y +
                              pz * viewDir.z) * invDist,
                             -1.0f, 1.0f);
    const float angle = std::acos(dot) * kRadToDeg;
    if (angle > 2.5f) continue;

    const float hy = std::sqrt(px * px + pz * pz);
    const float pointYaw = normalizeYaw(
        std::atan2(-px, pz) * kRadToDeg);
    const float pointPitch = clampf(
        -std::atan2(py, std::max(1.0e-4f, hy)) * kRadToDeg, -89.5f, 89.5f);
    const float yawOff = shortestDelta(view.yaw, pointYaw);
    const float pitchOff = pointPitch - view.pitch;
    int sector = static_cast<int>(
        std::floor((std::atan2(pitchOff, yawOff * cosPitch) + kPi) /
                   (kPi * 0.25f)));
    sector = ((sector % 8) + 8) % 8;

    const Vec3 norm = normOf(point);
    const float clearance = clearanceOf(norm);
    const float score = clearance + triggerRandomFloat(0.0f, 0.05f);
    if (!haveBest || score > bestScore) {
      bestScore = score;
      best.point = point;
      best.norm = norm;
      best.clearance = clearance;
      best.yawOffDeg = yawOff;
      best.pitchOffDeg = pitchOff;
      best.sector = sector;
      haveBest = true;
    }
  }
  return haveBest ? best : sample;
}

void AimAssist::triggerCommitHitPoint(const TriggerHitSample &sample) {
  m_triggerRecentHitPoints.push_back(sample.norm);
  while (m_triggerRecentHitPoints.size() > 512) {
    m_triggerRecentHitPoints.pop_front();
  }
  if (sample.sector >= 0) m_triggerOffsetSector = sample.sector;
  m_triggerLastYawOff = sample.yawOffDeg;
  m_triggerLastPitchOff = sample.pitchOffDeg;
}

double AimAssist::triggerNextIntervalMs(const Settings &settings) {
  const int cpsLo = std::max(1, std::min(20, settings.triggerCpsMin));
  const int cpsHi = std::max(cpsLo, std::min(20, settings.triggerCpsMax));
  if (!settings.triggerRandomize) {
    m_triggerLastGapTicks = 0;
    return 1000.0 / static_cast<double>(cpsLo);
  }

  constexpr double kTickMs = 50.0;
  float cps = static_cast<float>(cpsLo);
  if (cpsHi > cpsLo) {
    const float u =
        (triggerRandomFloat(0.0f, 1.0f) + triggerRandomFloat(0.0f, 1.0f)) *
        0.5f;
    const float span = static_cast<float>(cpsHi - cpsLo);
    cps += (u + m_triggerCpsBias) * span;
    cps = clampf(cps, static_cast<float>(cpsLo), static_cast<float>(cpsHi));
  }
  const double meanInterval =
      1000.0 / static_cast<double>(std::max(1.0f, cps));
  // Symmetric spread around the target interval. Near 20 CPS the lower room
  // shrinks to zero so the mean stays intact and the physical tick ceiling
  // cannot be exceeded; at ordinary rates the full 12% x session scale is
  // available even when minCps == maxCps.
  const double roomDown =
      std::max(0.0, (meanInterval - kTickMs) / meanInterval);
  const double jitterAmp = std::min(
      0.12 * static_cast<double>(m_triggerJitterScale), roomDown * 0.98);
  const double interval =
      meanInterval *
      (1.0 + static_cast<double>(triggerRandomFloat(-1.0f, 1.0f)) *
                 jitterAmp);

  // The local tick is 20 Hz, so an attack can only land on a 50 ms grid.
  // Round the continuous interval stochastically instead of accumulating a
  // deadline: the mean rate stays in the configured CPS window while gaps
  // are drawn independently and never lock into a 50/100 ms alternation.
  const double ticksF = interval / kTickMs;
  const int lo = std::max(1, static_cast<int>(std::floor(ticksF)));
  const int hi = std::max(lo, static_cast<int>(std::ceil(ticksF)));
  int gap = lo;
  if (hi > lo && triggerRandomFloat(0.0f, 1.0f) <
                     static_cast<float>(ticksF - static_cast<double>(lo))) {
    gap = hi;
  }

  // Do not force a longer gap after several 50 ms ticks: at 14-17 CPS
  // consecutive tick-gaps are the only way to reach the configured rate, and
  // independent rounding already avoids any periodic 50/100 alternation.
  m_triggerLastGapTicks = gap;
  return static_cast<double>(gap) * kTickMs;
}

void AimAssist::processTriggerTick(void *player) {
  const Settings settings = getSettings();
  if (!player || !settings.triggerBot) {
    triggerResetTransient();
    triggerReleaseJump(player);
    m_triggerActor.store(nullptr, std::memory_order_release);
    m_triggerDistance.store(0.0f, std::memory_order_relaxed);
    m_onTarget.store(false, std::memory_order_release);
    return;
  }
  if (settings.killaura && m_enabled.load(std::memory_order_acquire)) {
    triggerResetTransient();
    triggerReleaseJump(player);
    m_triggerActor.store(nullptr, std::memory_order_release);
    m_triggerDistance.store(0.0f, std::memory_order_relaxed);
    m_onTarget.store(false, std::memory_order_release);
    return;
  }
  if (gameecs::readHealth(player) <= 0.05f) {
    triggerResetTransient();
    triggerReleaseJump(player);
    m_triggerActor.store(nullptr, std::memory_order_release);
    m_triggerDistance.store(0.0f, std::memory_order_relaxed);
    m_onTarget.store(false, std::memory_order_release);
    return;
  }
  if (!m_triggerRngReady) {
    triggerSeedRng();
  }
  if (m_triggerHistoryPlayer != player) {
    m_triggerHistoryPlayer = player;
    triggerReleaseJump(nullptr);
    triggerResetTransient();
    triggerResetHistory();
  }
  ViewAngles view{};
  Vec3 eye{};
  if (!m_bridge.getViewAngles(player, view) ||
      !m_bridge.getEyePosition(player, eye)) {
    triggerResetTransient();
    triggerReleaseJump(player);
    m_triggerActor.store(nullptr, std::memory_order_release);
    m_triggerDistance.store(0.0f, std::memory_order_relaxed);
    m_onTarget.store(false, std::memory_order_release);
    return;
  }
  // Search slightly beyond vanilla reach so a target whose center is outside
  // 3.0 blocks but whose real hitbox intersects the crosshair inside 3.0 is
  // still considered; updateTrigger applies the exact 3.0 block limit.
  m_bridge.fillNearbyActors(player, 4.0f, m_actors);
  if (settings.antiBot) AntiBot::instance().update(m_actors, player);
  updateTrigger(player, settings, view, eye, 0.0f);
}

void AimAssist::processKillauraAttack() {
  const Settings settings = getSettings();
  if (!settings.killaura || !m_enabled.load(std::memory_order_acquire)) {
    return;
  }
  auto &kv = m_kv;
  const int64_t now = nowMs();

  // Never add a module transaction while the user is mid-swing or while an
  // external attack is in flight, and never fire two module hits close
  // together (killaura + triggerbot both enabled).
  if (manualAttackHold(now)) return;
  if (m_externalAttack.load(std::memory_order_acquire) ||
      m_externalTapInFlight.load(std::memory_order_acquire)) {
    return;
  }
  if (m_lastModuleAttackMs != 0 && now - m_lastModuleAttackMs < 55) return;

  void *player = m_bridge.getLocalPlayer();
  if (!player) return;
  void *target = kv.target;
  if (!target) return;

  Vec3 eye{};
  if (!m_bridge.getEyePosition(player, eye)) {
    Vec3 pos{};
    if (!m_bridge.getPosition(player, pos)) return;
    eye = {pos.x, pos.y + 1.62f, pos.z};
  }
  Aabb box{};
  if (!kaV2TargetValid(target, eye, settings, &box)) {
    if (kv.target == target) {
      kv.target = nullptr;
      kv.aimPointValid = false;
      kv.dwellSince = 0;
    }
    return;
  }
  const float maxReach =
      settings.antiCheatMode
          ? std::min(settings.killauraDistance, kSafeAttackReach)
          : settings.killauraDistance;
  const float dist = kaReach(eye, box);
  if (dist > maxReach) return;
  if (settings.antiCheatMode) {
    const float ccx = (box.min.x + box.max.x) * 0.5f - eye.x;
    const float ccz = (box.min.z + box.max.z) * 0.5f - eye.z;
    if (std::sqrt(ccx * ccx + ccz * ccz) > kSafeAttackCenterXZ) return;
  }

  const bool onGround = gameecs::hasOnGround(player);
  if (onGround) {
    if (kv.critDoneInAir && kv.critPhase == 0) kv.critDoneInAir = false;
  }

  if (now < kv.reactUntil) return;
  if (now < kv.nextAttackAt) return;
  if (kv.dwellSince == 0 || now - kv.dwellSince < kv.dwellMs) return;

  ViewAngles cur{};
  if (!m_bridge.getViewAngles(player, cur) || !std::isfinite(cur.yaw) ||
      !std::isfinite(cur.pitch)) {
    return;
  }
  if (kv.errMag > clampf(m_sessKaAimErrGate, 6.0f, 12.0f) ||
      kv.speedDeg > clampf(m_sessKaSpeedGate, 125.0f, 225.0f)) {
    return;
  }

  // The visible ray and the last server-sent ray must both hit the real
  // hitbox. Whether the attack arrives before or after the next auth input,
  // the server validates it against a ray that actually crosses the target.
  // A short staleness window keeps the attack tied to a packet that still
  // reflects where the crosshair actually is (no attack after a big turn).
  const float sentYaw = m_kaSentYaw.load(std::memory_order_relaxed);
  const float sentPitch = m_kaSentPitch.load(std::memory_order_relaxed);
  const int64_t sentAt = m_kaSentAt.load(std::memory_order_relaxed);
  const uint64_t authSeq =
      m_authCommitSeq.load(std::memory_order_acquire);
  if (authSeq == 0 || sentAt == 0 ||
      now - sentAt > static_cast<int64_t>(clampf(m_sessKaAuthMaxAgeMs, 65.0f, 98.0f)) ||
      !std::isfinite(sentYaw) || !std::isfinite(sentPitch)) {
    return;
  }
  const float tIn = kaRayAabb(eye, sentYaw, sentPitch, box, 0.0f);
  if (tIn >= 1.0e8f) return;
  if (kaRayAabb(eye, cur.yaw, cur.pitch, box, 0.0f) >= 1.0e8f) return;
  if (kaWallBeforeHit(player, eye, sentYaw, sentPitch, box,
                      clampf(m_sessKaWallMargin, 0.008f, 0.055f))) {
    return;
  }
  // The visible camera and the already-written PlayerAuthInput rotation must
  // agree. If the camera is still leading the committed packet, the hit would
  // be built on a view the server has not acknowledged yet.
  const float driftYaw = shortestDelta(sentYaw, cur.yaw);
  const float driftPitch = cur.pitch - sentPitch;
  const float drift =
      std::sqrt(driftYaw * driftYaw + driftPitch * driftPitch);
  if (drift > clampf(m_sessKaAuthDriftDeg, 1.2f, 3.4f)) return;

  const bool critMode = settings.onlyCrit;
  if (critMode) {
    gameecs::MoveInputState in{};
    if (gameecs::readMoveInput(player, in) && in.sprinting) return;
    if (settings.killauraAutoJump) {
      if (!(kv.critPhase == 2 && kv.critJumpedThisAir && !kv.critDoneInAir)) {
        return;
      }
      if (!kaCritReady(settings)) return;
    } else {
      if (onGround) {
        kv.critDoneInAir = false;
        return;
      }
      if (kv.critDoneInAir || !kaCritReady(settings)) return;
    }
  }

  const float cpsLo = clampf(settings.killauraCpsMin, 1.0f, 12.0f);
  const float cpsHi = clampf(settings.killauraCpsMax, cpsLo, 14.0f);
  float cps = randomFloat(cpsLo, cpsHi);
  cps = clampf(std::min(cps, clampf(m_sessKaCpsCeil, 7.2f, 9.2f)) +
                   m_sessCpsBias * 0.4f,
               2.2f, 9.4f);
  float interval = 1000.0f / cps;
  interval *= randomFloat(0.86f, 1.22f);
  if (randomFloat(0.0f, 1.0f) < 0.10f) {
    interval += randomFloat(180.0f, 520.0f);
  }
  // v7 burst rhythm: short series of clicks with a micro-pause between them.
  if (m_clickBurstLeft <= 0) {
    m_clickBurstLeft = randomInt(2, 6);
    if (randomFloat(0.0f, 1.0f) < m_sessBurstiness) {
      interval = static_cast<float>(randomInt(170, 520));
    }
  } else {
    --m_clickBurstLeft;
  }
  auto scheduleNext = [&]() {
    // Re-roll the settle gate too, so the click never lands at a fixed delay
    // after the crosshair arrives. v15: the old dead auth-fire phase draw is
    // now used as a bounded sub-tick phase offset, so consecutive sent auth
    // packets never see the same fixed post-packet click phase.
    kv.dwellMs = static_cast<int>(
        randomInt(48, 95) / clampf(m_sessSpeedScale, 0.8f, 1.2f));
    const int authPhase = std::max(
        1, std::min(28, (drawAuthFireDelay() + 1) / 2));
    const float phaseMs =
        static_cast<float>(authPhase) *
        clampf(0.68f + 0.42f * m_sessStickiness, 0.68f, 1.05f);
    if (critMode) {
      kv.nextAttackAt = now + randomInt(110, 205) +
                        static_cast<int64_t>(phaseMs);
    } else {
      kv.nextAttackAt =
          now + static_cast<int64_t>(std::max(interval, 60.0f) + phaseMs);
    }
  };

  // Human misclicks: occasional empty swing and a forced one after a streak.
  // v7: probability is session-scaled rather than a fixed 5%.
  const float kaMissChance =
      clampf(0.032f * m_sessMissScale, 0.014f, 0.075f);
  if (kv.hitsSinceMiss >= kv.missForceAfter ||
      randomFloat(0.0f, 1.0f) < kaMissChance) {
    kv.hitsSinceMiss = 0;
    kv.missForceAfter = std::max(
        10, m_sessMissForceLo + randomInt(0, std::max(0, m_sessMissForceSpan)));
    if (critMode) kv.critDoneInAir = true;
    m_bridge.swingHand();
    m_lastModuleAttackMs = now;
    kv.dwellSince = 0;
    scheduleNext();
    return;
  }

  // Hit point just past the entry face along the sent crosshair ray.
  const float yr = sentYaw * kDegToRad;
  const float pr = sentPitch * kDegToRad;
  const float cp = std::cos(pr);
  const float dir[3] = {-std::sin(yr) * cp, -std::sin(pr), std::cos(yr) * cp};
  const float o[3] = {eye.x, eye.y, eye.z};
  const float mn[3] = {box.min.x, box.min.y, box.min.z};
  const float mx[3] = {box.max.x, box.max.y, box.max.z};
  float tOut = 1.0e9f;
  for (int i = 0; i < 3; ++i) {
    if (std::fabs(dir[i]) > 1.0e-6f) {
      const float t1 = (mn[i] - o[i]) / dir[i];
      const float t2 = (mx[i] - o[i]) / dir[i];
      const float hi = std::max(t1, t2);
      if (hi < tOut) tOut = hi;
    }
  }
  const float entryOff =
      randomFloat(0.012f, 0.070f) *
      clampf(m_sessPointTravelScale, 0.8f, 1.25f);
  float tHit = tIn + entryOff;
  if (tOut > tIn + entryOff) {
    const float depthCap = clampf(0.20f + 0.26f * m_sessStickiness, 0.18f,
                                  0.42f);
    const float depth = std::min(tOut - tIn - 0.01f, depthCap);
    tHit = tIn + randomFloat(std::min(entryOff, depth * 0.85f),
                             std::max(entryOff, depth));
  }
  Vec3 hitPoint{};
  hitPoint.x = clampf(eye.x + dir[0] * tHit, box.min.x + 1.0e-4f,
                      box.max.x - 1.0e-4f);
  hitPoint.y = clampf(eye.y + dir[1] * tHit, box.min.y + 1.0e-4f,
                      box.max.y - 1.0e-4f);
  hitPoint.z = clampf(eye.z + dir[2] * tHit, box.min.z + 1.0e-4f,
                      box.max.z - 1.0e-4f);
  const float hx = hitPoint.x - eye.x;
  const float hy = hitPoint.y - eye.y;
  const float hz = hitPoint.z - eye.z;
  if (std::sqrt(hx * hx + hy * hy + hz * hz) > maxReach) return;

  const bool attacked = m_bridge.attackActor(target, hitPoint);
  kv.lastAttackAt = now;
  if (critMode) kv.critDoneInAir = true;
  if (!attacked) {
    kv.nextAttackAt = now + randomInt(90, 180);
    return;
  }
  m_lastModuleAttackMs = now;
  ++kv.hitsSinceMiss;
  if (critMode && aimbot::diagLogActive()) {
    aimbot::diagLog(kTag, "ka crit hit dist=%.2f fall=%.2f",
                    static_cast<double>(dist),
                    static_cast<double>(m_kaCritFallDistance));
  }
  kv.dwellSince = 0;
  scheduleNext();
}

void AimAssist::updateTrigger(void *player, const Settings &settings,
                              const ViewAngles &view, const Vec3 &eye,
                              float dt) {
  (void)dt;
  if (!player || !settings.triggerBot) {
    triggerReleaseJump(player);
    m_triggerActor.store(nullptr, std::memory_order_release);
    m_triggerDistance.store(0.0f, std::memory_order_relaxed);
    m_onTarget.store(false, std::memory_order_release);
    return;
  }

  const int64_t now = monotonicMs();
  const Vec3 dir = directionFromAngles(view);
  // No tolerance, padding or angular expansion: the crosshair ray must enter
  // the real AABB within 3.0 blocks and the target's horizontal center must
  // also be within 3.0. v42: exact vanilla reach, never less and never more;
  // raising the AimAssist tracking range cannot extend the attack distance.
  constexpr float kReach = kSafeAttackReach;

  void *bestActor = nullptr;
  Aabb bestBounds{};
  float bestEntry = kReach;
  float bestExit = 0.0f;
  float bestScore = 1.0e9f;
  void *lockedActor = nullptr;
  Aabb lockedBounds{};
  float lockedEntry = 0.0f;
  float lockedExit = 0.0f;
  int tested = 0;
  float minAngle = 1e9f;

  for (void *actor : m_actors) {
    if (!actor || actor == player) continue;
    const bool playerActor = m_bridge.isPlayer(actor);
    if (playerActor ? !settings.triggerTargetPlayers
                    : !settings.triggerTargetMobs) {
      continue;
    }
    if (settings.ignoreInvisible && isInvisible(actor)) continue;
    if (settings.teamCheck && isSameTeam(player, actor)) continue;
    if (playerActor && Esp::instance().isFriend(actor)) continue;
    if (playerActor && settings.antiBot &&
        AntiBot::instance().isBot(actor)) {
      continue;
    }
    if (gameecs::readHealth(actor) <= 0.05f) continue;
    Aabb bounds{};
    if (!m_bridge.getActorBounds(actor, bounds)) continue;
    ++tested;

    const Vec3 center{(bounds.min.x + bounds.max.x) * 0.5f,
                      (bounds.min.y + bounds.max.y) * 0.5f,
                      (bounds.min.z + bounds.max.z) * 0.5f};
    const float cdx = center.x - eye.x;
    const float cdy = center.y - eye.y;
    const float cdz = center.z - eye.z;
    const float clen = std::sqrt(cdx * cdx + cdy * cdy + cdz * cdz);
    const float cXZ = std::sqrt(cdx * cdx + cdz * cdz);
    if (cXZ > kSafeAttackCenterXZ) continue;
    if (clen > 1e-4f) {
      const float dot =
          clampf((dir.x * cdx + dir.y * cdy + dir.z * cdz) / clen, -1.0f, 1.0f);
      minAngle = std::min(minAngle, std::acos(dot) * kRadToDeg);
    }

    float tIn = 0.0f;
    float tOut = 0.0f;
    if (!rayBoxInterval(eye, dir, bounds, tIn, tOut)) continue;
    if (tOut <= 0.0f) continue;
    const float enter = std::max(tIn, 0.0f);
    const float exit = std::min(tOut, kReach);
    if (exit <= enter) continue;
    if (actor == m_triggerSinceActor) {
      lockedActor = actor;
      lockedBounds = bounds;
      lockedEntry = enter;
      lockedExit = exit;
    }
    // Near-tie randomness only: a 2.5 cm score wobble cannot make a target
    // behind a wall win, but stops two overlapping hitboxes from resolving by
    // actor-list order on every acquisition.
    const float score =
        enter + (settings.triggerRandomize ? triggerRandomFloat(0.0f, 0.025f)
                                           : 0.0f);
    if (bestActor == nullptr || score < bestScore) {
      bestScore = score;
      bestActor = actor;
      bestBounds = bounds;
      bestEntry = enter;
      bestExit = exit;
    }
  }

  // Target attention hysteresis: while the current target still intersects
  // the exact ray, keep it for a short randomized window unless another actor
  // is clearly in front. Prevents tick-to-tick target flapping between two
  // near-overlapping hitboxes without ever attacking through a nearer body.
  if (lockedActor && lockedActor != bestActor &&
      now < m_triggerTargetLockUntilMs &&
      lockedEntry <= bestEntry + 0.16f) {
    const float lx = dir.x;
    const float ly = dir.y;
    const float lz = dir.z;
    const float lt = (lockedEntry + lockedExit) * 0.5f;
    const Vec3 lpoint{eye.x + lx * lt, eye.y + ly * lt, eye.z + lz * lt};
    const Vec3 lcenter{(lockedBounds.min.x + lockedBounds.max.x) * 0.5f,
                       (lockedBounds.min.y + lockedBounds.max.y) * 0.5f,
                       (lockedBounds.min.z + lockedBounds.max.z) * 0.5f};
    if (m_bridge.hasLineOfSight(player, eye, lpoint) &&
        m_bridge.hasLineOfSight(player, eye, lcenter)) {
      bestActor = lockedActor;
      bestBounds = lockedBounds;
      bestEntry = lockedEntry;
      bestExit = lockedExit;
    }
  }

  Vec3 baseHitPoint{};
  Vec3 bestCenter{};
  bool hasHitPoint = false;
  if (bestActor) {
    // Midpoint of the exact ray-AABB overlap: on the crosshair ray, strictly
    // inside the real hitbox (even for a 1 mm penetration) and within reach.
    const float tHit = (bestEntry + bestExit) * 0.5f;
    baseHitPoint = {eye.x + dir.x * tHit, eye.y + dir.y * tHit,
                    eye.z + dir.z * tHit};
    bestCenter = {(bestBounds.min.x + bestBounds.max.x) * 0.5f,
                  (bestBounds.min.y + bestBounds.max.y) * 0.5f,
                  (bestBounds.min.z + bestBounds.max.z) * 0.5f};
    // Both the attacked point and the body center must be visible: the edge
    // of a hitbox peeking around a wall must not produce a through-wall hit.
    if (!m_bridge.hasLineOfSight(player, eye, baseHitPoint) ||
        !m_bridge.hasLineOfSight(player, eye, bestCenter)) {
      bestActor = nullptr;
      hasHitPoint = false;
    } else {
      hasHitPoint = true;
    }
  }

  static uint64_t s_triggerLog = 0;
  if ((++s_triggerLog % 160) == 1) {
    const long long nextIn = m_nextAttackAtMs > now
                                 ? static_cast<long long>(m_nextAttackAtMs - now)
                                 : 0;
    const long long reactIn =
        m_triggerReactionUntilMs > now
            ? static_cast<long long>(m_triggerReactionUntilMs - now)
            : 0;
    const long long lockIn =
        m_triggerTargetLockUntilMs > now
            ? static_cast<long long>(m_triggerTargetLockUntilMs - now)
            : 0;
    aimbot::diagLog(
        kTag,
        "trigger v14 actors=%zu tested=%d best=%p entry=%.3f exit=%.3f "
        "reach=%.2f minAng=%.1f nextIn=%lld reactIn=%lld lockIn=%lld "
        "gap=%d lastOff=(%.2f,%.2f) onlyCrit=%d gm=%p",
        m_actors.size(), tested, bestActor, static_cast<double>(bestEntry),
        static_cast<double>(bestExit), static_cast<double>(kReach),
        static_cast<double>(minAngle), nextIn, reactIn, lockIn,
        m_triggerLastGapTicks,
        static_cast<double>(m_triggerLastYawOff),
        static_cast<double>(m_triggerLastPitchOff),
        settings.onlyCrit ? 1 : 0, m_bridge.getGameMode());
  }

  m_triggerActor.store(hasHitPoint ? bestActor : nullptr,
                       std::memory_order_release);
  m_triggerDistance.store(hasHitPoint ? bestEntry : 0.0f,
                          std::memory_order_relaxed);
  m_onTarget.store(hasHitPoint, std::memory_order_release);
  if (!hasHitPoint) {
    m_nextAttackAtMs = 0.0;
    if (m_triggerSinceActor != nullptr &&
        (m_triggerLastSeenMs == 0 || now - m_triggerLastSeenMs > 110)) {
      m_triggerSinceActor = nullptr;
      m_triggerSinceMs = 0;
      m_triggerReactionUntilMs = 0;
      m_triggerTargetLockUntilMs = 0;
    }
    if (m_triggerLastSeenMs != 0 && now - m_triggerLastSeenMs > 260) {
      m_triggerLastGapTicks = 0;
    }
    triggerReleaseJump(player);
    return;
  }

  if (m_triggerSinceActor != bestActor) {
    m_triggerSinceActor = bestActor;
    m_triggerSinceMs = now;
    m_triggerTargetLockUntilMs =
        now + (settings.triggerRandomize ? triggerRandomInt(90, 230) : 120);
    // v37: the first hit on a target (or on re-entry) lands on this tick.
    // No reaction delay and no leftover CPS deadline from another target.
    m_triggerReactionUntilMs = 0;
    m_nextAttackAtMs = 0.0;
  }
  m_triggerLastSeenMs = now;

  // A manual swing is the user's own hit; do not stack a second attack on it.
  if (manualAttackHold(now)) {
    triggerReleaseJump(player);
    return;
  }

  if (settings.triggerAutoJump) {
    if (m_triggerJumpUntilMs != 0 && now < m_triggerJumpUntilMs) {
      gameecs::setMoveJumping(player, true);
    } else {
      if (m_triggerJumpUntilMs != 0) {
        m_triggerJumpUntilMs = 0;
        gameecs::setMoveJumping(player, false);
      }
      if (gameecs::hasOnGround(player)) {
        if (m_triggerJumpGroundAtMs == 0) {
          m_triggerJumpGroundAtMs = now;
          m_triggerJumpDelayMs =
              settings.triggerRandomize ? triggerRandomInt(0, 95) : 0;
        }
        if (now - m_triggerJumpGroundAtMs >= m_triggerJumpDelayMs) {
          const int holdMs =
              settings.triggerRandomize ? triggerRandomInt(55, 115) : 70;
          m_triggerJumpGroundAtMs = 0;
          m_triggerJumpDelayMs = 0;
          m_triggerJumpUntilMs = now + holdMs;
          gameecs::setMoveJumping(player, true);
        }
      } else {
        m_triggerJumpGroundAtMs = 0;
        m_triggerJumpDelayMs = 0;
      }
    }
  } else if (m_triggerJumpUntilMs != 0 || m_triggerJumpGroundAtMs != 0) {
    triggerReleaseJump(player);
  }

  // OnlyCrit never forces sprint or fabricates a fall. It simply waits until
  // the native falling state is genuinely eligible.
  if (settings.onlyCrit && !isFallingForCrit(player, settings, now)) return;

  if (now < m_triggerReactionUntilMs) return;

  // Hard anti-duplicate floor: one native attack per 20 Hz tick, even if a
  // detour ever invokes the local tick twice.
  if (m_triggerLastAttackAtMs != 0 &&
      now - m_triggerLastAttackAtMs < 45) {
    return;
  }

  // Tick-aligned CPS 1..20 schedule. A deadline within half a tick is due;
  // randomized gaps are already 50 ms multiples, the tolerance only absorbs
  // local tick timer jitter.
  constexpr int64_t kHalfTickMs = 25;
  if (m_nextAttackAtMs != 0 && now + kHalfTickMs < m_nextAttackAtMs) return;

  ViewAngles sentView{};
  float sentEnter = 0.0f;
  float sentExit = 0.0f;
  if (!triggerAuthViewValid(bestBounds, eye, view, now, settings, &sentView,
                            &sentEnter, &sentExit)) {
    static uint64_t s_authReject = 0;
    if ((++s_authReject % 120) == 1) {
      const int64_t sentAt = m_kaSentAt.load(std::memory_order_relaxed);
      aimbot::diagLog(
          kTag,
          "trigger v14 auth gate actor=%p sentAge=%lld seq=%llu "
          "synthetic=%d",
          bestActor,
          static_cast<long long>(sentAt != 0 ? now - sentAt : -1),
          static_cast<unsigned long long>(
              m_authCommitSeq.load(std::memory_order_relaxed)),
          m_authCommitSynthetic.load(std::memory_order_relaxed) ? 1 : 0);
    }
    return;
  }

  // Build the hit point from the view already committed to the outgoing
  // PlayerAuthInput, not merely the local camera view. The server validates
  // the attack against the committed rotation, and a point sampled around a
  // lagging camera would sit outside that ray.
  // v33: keep the click on the committed ray-AABB midpoint. The old off-ray
  // random sample (up to ~2.5 deg around the committed ray) could click empty
  // air even though the crosshair itself was inside the hitbox. Trigger
  // reaction/CPS humanization stays exactly v31.
  TriggerHitSample sample = triggerSampleHitPoint(
      bestBounds, eye, sentView, sentEnter, sentExit, false);
  if (!m_bridge.hasLineOfSight(player, eye, sample.point) ||
      !m_bridge.hasLineOfSight(player, eye, bestCenter)) {
    return;
  }
  const Vec3 hitPoint = sample.point;

  {
    static uint64_t s_fireLog = 0;
    const uint64_t n = ++s_fireLog;
    if (n <= 5 || (n % 60) == 0) {
      aimbot::diagLog(kTag,
                      "trigger v14 fire #%llu actor=%p entry=%.3f exit=%.3f "
                      "sentEntry=%.3f sentExit=%.3f off=(%.2f,%.2f) "
                      "sector=%d clear=%.3f gap=%d onlyCrit=%d fallMs=%lld",
                      static_cast<unsigned long long>(n), bestActor,
                      static_cast<double>(bestEntry),
                      static_cast<double>(bestExit),
                      static_cast<double>(sentEnter),
                      static_cast<double>(sentExit),
                      static_cast<double>(sample.yawOffDeg),
                      static_cast<double>(sample.pitchOffDeg), sample.sector,
                      static_cast<double>(sample.clearance),
                      m_triggerLastGapTicks,
                      settings.onlyCrit ? 1 : 0,
                      m_fallingSinceMs != 0
                          ? static_cast<long long>(now - m_fallingSinceMs)
                          : -1LL);
    }
  }

  const bool attacked = m_bridge.attackActor(bestActor, hitPoint, player);
  if (!attacked) {
    // A rejected/missing GameMode must not turn into a 20 Hz retry stream.
    // Back off briefly with a jittered retry, like a click that did nothing.
    m_nextAttackAtMs =
        static_cast<double>(now) +
        static_cast<double>(settings.triggerRandomize
                                ? triggerRandomInt(60, 150)
                                : 100);
    return;
  }

  m_lastModuleAttackMs = now;
  m_lastCombatMs = now;
  m_triggerLastAttackAtMs = now;
  if (settings.randomAimPoint) triggerCommitHitPoint(sample);
  Esp::instance().markTargetEspHit(bestActor);
  m_bridge.armSwing();

  const double intervalMs = triggerNextIntervalMs(settings);
  if (settings.triggerRandomize) {
    // Independent renewal intervals: each gap is drawn from the current
    // attack, not accumulated on a fixed phase, so no periodic cadence exists.
    m_nextAttackAtMs = static_cast<double>(now) + intervalMs;
  } else if (m_nextAttackAtMs == 0.0 ||
             m_nextAttackAtMs < static_cast<double>(now) - 120.0) {
    m_nextAttackAtMs = static_cast<double>(now) + intervalMs;
  } else {
    m_nextAttackAtMs += intervalMs;
    if (m_nextAttackAtMs <= static_cast<double>(now)) {
      m_nextAttackAtMs = static_cast<double>(now) + intervalMs;
    }
  }
}

Angles AimAssist::calculateAngles(void *entity) const {
  Angles angles{};
  void *player = m_bridge.getLocalPlayer();
  if (!player || !entity) return angles;

  Vec3 eye{};
  if (!m_bridge.getEyePosition(player, eye)) return angles;

  const Settings settings = getSettings();
  const Vec3 point = getTargetPoint(entity, settings.targetBone, settings.triggerBot);
  const float dx = point.x - eye.x;
  const float dy = point.y - eye.y;
  const float dz = point.z - eye.z;
  const float horizontal = std::max(0.0001f, std::sqrt(dx * dx + dz * dz));

  angles.yaw = normalizeYaw(std::atan2(-dx, dz) * kRadToDeg);
  angles.pitch =
      clampf(-std::atan2(dy, horizontal) * kRadToDeg, -89.9f, 89.9f);
  return angles;
}

Angles AimAssist::calculateAnglesToPoint(const Vec3 &point) const {
  Angles angles{};
  const float dx = point.x - m_eye.x;
  const float dy = point.y - m_eye.y;
  const float dz = point.z - m_eye.z;
  // Overlapping players can make the aim point coincide with the eye. Without
  // this guard atan2(0,0) returned yaw=0/pitch=0 and the camera snapped.
  if (dx * dx + dy * dy + dz * dz < 1.0e-6f) {
    angles.pitch = m_localPitch.load(std::memory_order_relaxed);
    angles.yaw = m_localYaw.load(std::memory_order_relaxed);
    return angles;
  }
  const float horizontal = std::max(0.0001f, std::sqrt(dx * dx + dz * dz));

  angles.yaw = normalizeYaw(std::atan2(-dx, dz) * kRadToDeg);
  angles.pitch =
      clampf(-std::atan2(dy, horizontal) * kRadToDeg, -89.9f, 89.9f);
  return angles;
}

void AimAssist::stabilizeFastAimAngles(float dt) {
  if (!m_haveStableAim || m_stableAimActor != m_target.actor) {
    m_haveStableAim = true;
    m_stableAimActor = m_target.actor;
    m_stableAimYaw = m_target.yaw;
    m_stableAimPitch = m_target.pitch;
    return;
  }

  const float errYaw = shortestDelta(m_stableAimYaw, m_target.yaw);
  const float errPitch = m_target.pitch - m_stableAimPitch;
  const float err = std::sqrt(errYaw * errYaw + errPitch * errPitch);

  // v10: no separate catch-up branch. The old >6 deg branch left the target
  // angle unsmoothed while moving the stable point slowly at 90 deg/s, then
  // snapped the aim backward when the error fell under 6 deg. Small jitter is
  // filtered, and any motion above 0.6 deg passes through at full rate, so a
  // big move cannot create a delayed jump.
  // v15: the crosshair-target smoothing rate and its low-motion gate are
  // drawn per engagement, not fixed 12/20 Hz and 0.6 deg constants.
  const float rate = clampf(m_faStabRate, 8.0f, 24.0f);
  const float baseAlpha =
      1.0f - std::exp(-clampf(dt, 0.0f, 0.05f) * rate);
  const float gateDeg = clampf(m_faStabGate, 0.45f, 1.10f);
  const float m = clampf(err / gateDeg, 0.0f, 1.0f);
  const float motion = m * m * (3.0f - 2.0f * m);
  const float alpha = baseAlpha + (1.0f - baseAlpha) * motion;
  m_stableAimYaw = normalizeYaw(m_stableAimYaw + errYaw * alpha);
  m_stableAimPitch =
      clampf(m_stableAimPitch + errPitch * alpha, -89.9f, 89.9f);
  m_target.yaw = m_stableAimYaw;
  m_target.pitch = m_stableAimPitch;
}

void AimAssist::updateFastAimStealth(const Settings &settings, float dt) {
  m_noiseYaw = 0.0f;
  m_noisePitch = 0.0f;
  m_restYaw = 0.0f;
  m_restPitch = 0.0f;
  m_restTargetYaw = 0.0f;
  m_restTargetPitch = 0.0f;

  if (!settings.antiCheatMode) {
    m_fastStealthScale = 1.0f;
    return;
  }

  // v14: the old slow OU here still modulated the speed budget every frame.
  // The per-engagement draw is kept; it no longer changes while tracking, so
  // the camera speed envelope is constant for the whole engagement.
  m_fastPauseUntilMs = 0;
  m_faBlinkUntil = 0;
}

// ============================================================
// Плавный довод
// ============================================================
void AimAssist::applySmoothRotation(float targetYaw, float targetPitch,
                                    float dt) {
  const Settings settings = getSettings();
  applySmoothRotationInternal(targetYaw, targetPitch, dt, settings);
}

void AimAssist::applySmoothRotationInternal(float targetYaw, float targetPitch,
                                            float dt,
                                            const Settings &settings) {
  dt = clampf(dt, 0.0f, kMaxDt);
  if (dt <= 0.0f) {
    return;
  }

  // Один шаг на кадр: applyTurnDelta нельзя вызывать несколько раз за кадр,
  // иначе камера получает несколько мелких рывков и дрожит.
  const float h = dt;

  // ------------------------------------------------------------
  // Fast aim.
  //
  // antiCheatMode=false: прежняя чистая экспонента (быстро, но палевно).
  // antiCheatMode=true: быстрый довод внутри человеческого конверта —
  // случайный профиль на каждый бой, разгон с ограничением ускорения,
  // OU-шум/смещение точки, бюджет поворота на серверный тик и пауза
  // реакции. Это не «гарантия обхода» ML: серверные модели ловят саму
  // статистику идеального трекинга, поэтому профиль рандомизирован.
  // ------------------------------------------------------------
  if (settings.fastAim) {
    const float curYaw = m_localYaw.load(std::memory_order_relaxed);
    const float curPitch = m_localPitch.load(std::memory_order_relaxed);
    const float fastDt = clampf(dt, 0.001f, 0.05f);
    const int64_t corrNow = nowMs();
    const bool ac = settings.antiCheatMode;
    const float farT = farRangeT(m_target.distance);
    const float farMoveScale = 1.0f - 0.28f * farT;
    const float strengthScale =
        clampf(settings.strength / 100.0f, 0.15f, 1.0f);
    const float timeMs =
        clampf(settings.fastAimTimeMs / strengthScale * m_fastTimeScale,
               12.0f, 200.0f);
    const float alpha = 1.0f - std::exp(-fastDt * 1000.0f / timeMs);

    float errYaw = shortestDelta(curYaw, targetYaw);
    float errPitch = targetPitch - curPitch;
    const float errMag =
        std::sqrt(errYaw * errYaw + errPitch * errPitch);

    // v24: no packet rewriting and no feedback from the committed server
    // rotation. The ceiling is a smooth per-engagement envelope computed for
    // a 62.5 ms effective packet spacing: tickCap (<=38 deg) * 0.925..0.97 /
    // 0.0625, with a small random speed modulation, so a 50 ms packet peaks
    // near 30 deg and a fast flick does not sit on one constant-speed plateau.
    const float fatigue = clampf(m_faFatigue, 0.78f, 1.14f);
    const float speedCeiling =
        ac ? clampf(m_faSpeedCeiling, 660.0f, 980.0f) : 4000.0f;
    const float speedFloor =
        ac ? clampf(m_faSpeedFloor, 90.0f, 190.0f) : 260.0f;
    const float speedScale =
        clampf(m_fastSpeedScale * m_faEngTempo, 0.55f, 1.90f);
    const float maxSpeed =
        clampf(settings.fastAimMaxSpeed * strengthScale * speedScale *
                   m_motorScale * m_fastStealthScale * fatigue *
                   clampf(m_faGainMod, 0.55f, 1.35f),
               speedFloor, speedCeiling) *
        farMoveScale;

    const float tickCapNow =
        ac ? clampf(m_sessTickCapDeg * m_faTickCapScale * m_faEngTickScale,
                    24.0f, 38.0f) *
                 (1.0f - 0.25f * farT)
           : 1000.0f;
    const float tickSafety = clampf(m_faTickSafety, 0.925f, 0.970f);
    const float tickSpeedCap =
        ac ? tickCapNow * tickSafety / 0.0625f : 4000.0f;

    auto limitVec = [](float &yaw, float &pitch, float limit) {
      if (limit <= 1.0e-6f) {
        yaw = 0.0f;
        pitch = 0.0f;
        return;
      }
      const float mag = std::sqrt(yaw * yaw + pitch * pitch);
      if (mag <= 1.0e-6f) return;
      const float limited = softLimitPositive(mag, limit, 0.86f);
      const float k = limited / mag;
      yaw *= k;
      pitch *= k;
    };

    float stepYaw = 0.0f;
    float stepPitch = 0.0f;
    bool residualOverride = false;
    if (settings.legit) {
      if (ac) {
        // v12 desired-velocity servo: same unconditionally stable structure as
        // v11 (no PD overshoot mode), now with higher gain/feed-forward, a
        // tighter resting band, no explicit lag and curvature only while
        // closing a real error. Frame-level noise layers are gone, so the
        // crosshair does not chase a fake moving point and rock in place.
        const float tempo = clampf(m_faEngTempo, 0.80f, 1.25f);
        const float gain = clampf(m_faOmega * tempo, 12.0f, 38.0f);
        const float accCap = clampf(
            m_faAccelCap * clampf(m_faGainMod, 0.90f, 1.10f) * tempo,
            5600.0f, 11000.0f);
        // The braking curve is a deceleration envelope for the closing
        // velocity, not the actual acceleration servo. Its fraction is drawn
        // per engagement so no fixed braking constant repeats.
        // A full 180-degree flick starts braking before it reaches the speed
        // ceiling; otherwise the cap produces several identical peak ticks.
        // The 0.72 factor leaves at most two peak ticks at 180 degrees.
        const float brakeAcc = clampf(
            accCap * clampf(m_faZeta, 0.36f, 0.56f) *
                clampf(m_faBrakeScale, 0.60f, 0.88f) * 0.72f,
            1100.0f, 2800.0f);
        const float accTau = clampf(m_faAccTau, 0.022f, 0.055f);

        float dist = errMag;
        float dirYaw = 0.0f;
        float dirPitch = 0.0f;
        if (dist > 1e-6f) {
          dirYaw = errYaw / dist;
          dirPitch = errPitch / dist;
        }

        // Smooth rest boundary: no hard zero and no stick-slip. Inside the
        // resting band only the feed-forward runs; v27 keeps that below 100%
        // (roughly 0.82-0.90) so the crosshair trails a moving target instead
        // of matching it with zero phase error, then the error term catches up.
        const float restErr = clampf(m_faRestErr, 0.22f, 1.15f);
        const float restBlendW =
            restErr * clampf(m_faRestBlend, 1.15f, 3.0f);
        const float restT =
            clampf((dist - restErr) / std::max(1.0e-5f, restBlendW), 0.0f,
                   1.0f);
        const float restBlend = restT * restT * (3.0f - 2.0f * restT);
        const float effDist =
            dist > restErr ? (dist - restErr) * restBlend : 0.0f;
        const float relMag =
            effDist > 1.0e-6f
                ? std::min(effDist * gain,
                           std::sqrt(2.0f * brakeAcc * effDist))
                : 0.0f;

        // Smooth path curvature only while closing a real error (acquisition
        // or catch-up). At steady tracking it fades to zero, so the slow OU
        // curvature cannot rock the crosshair left and right on the target.
        const float curveSpan = clampf(m_faCurveSpan, 4.5f, 15.0f);
        const float cg = clampf(effDist / curveSpan, 0.0f, 1.0f);
        const float curveGate = cg * cg * (3.0f - 2.0f * cg);
        const float approach = 1.0f - cg;
        const float arcShape =
            clampf(m_faArcShape, 0.50f, 1.40f) *
            (0.72f + 0.28f *
                         std::sin(m_faArcPhase * approach + m_faArcPhase * 0.5f));
        const float curv =
            clampf(m_faPursuitArc * arcShape, -m_faCurvMax, m_faCurvMax) *
            curveGate;
        const float ca = std::cos(curv);
        const float sa = std::sin(curv);
        const float relYaw = dirYaw * ca - dirPitch * sa;
        const float relPitch = dirYaw * sa + dirPitch * ca;

        const float ffBase =
            clampf(m_faPursuitGain, 0.40f, 0.70f) *
            clampf(m_faGainMod, 0.90f, 1.10f);
        const float ffRest =
            std::max(ffBase, clampf(m_faRestFF, 0.60f, 0.94f));
        // v31: between submovements the controller holds target velocity
        // only through feed-forward; error is closed by discrete bursts.
        const float ffGain = ffRest;
        // v25: vertical tracking is deliberately slower and better damped
        // than yaw. A jump makes the target pitch change quickly in both
        // directions; matching that arc with the yaw tuning made the camera
        // nod up and down. Pitch gets a lower error gain, a lower ceiling and
        // much less velocity feed-forward, and while the local player is
        // airborne those reductions grow further. The crosshair still stays
        // inside the hitbox, it just trails a jump smoothly like a hand.
        const float airF = std::max(
            m_localOnGround ? 0.0f : 1.0f,
            clampf(std::fabs(m_vertVel) / 2.5f, 0.0f, 1.0f));
        const float pitchGainScale =
            m_faPitchGainScale * (1.0f - 0.18f * airF);
        const float pitchSpeedMul =
            m_faPitchSpeedScale * (1.0f - 0.14f * airF);
        const float pitchFF =
            m_faPitchFFScale * (1.0f - 0.50f * airF);
        // v30: feed-forward is part of the assistance. During a tracking
        // lapse it is scaled with the authority too; otherwise the camera
        // would keep matching target velocity even with zero position error,
        // and the lapse would not produce the intended real tracking error.
        const float trackAuth =
            ac ? clampf(m_faTrackAuth, 0.0f, 1.0f) : 1.0f;

        // v31: unlike the old continuous desired-velocity servo, the error
        // term is emitted as separate smooth submovements. Each burst captures
        // a random fraction of the current angular error with its own duration,
        // rise/fall envelope, skew and peak speed; the direction is frozen at
        // burst start like a ballistic saccade. Between bursts only a weak
        // creep and target feed-forward remain. Burst cadence is exponential
        // and is suppressed while a tracking lapse is releasing assistance.
        const float burstGate =
            clampf((trackAuth - 0.28f) / 0.55f, 0.0f, 1.0f);
        const float burstThresh =
            restErr * clampf(m_faBurstThreshMul, 1.0f, 1.4f);
        if (m_faBurstStartAt > 0 && corrNow >= m_faBurstUntil) {
          m_faBurstStartAt = 0;
          m_faBurstUntil = 0;
          const int64_t gap = static_cast<int64_t>(
              (dist > burstThresh * 2.5f ? randomInt(12, 34)
                                         : randomInt(22, 72)) *
              (1.0f + 0.35f * farT));
          m_faNextBurstAt = corrNow + gap;
        }
        if (m_faBurstStartAt <= 0 && corrNow >= m_faNextBurstAt) {
          if (dist > burstThresh && trackAuth > 0.42f) {
            float frac = randomFloat(0.96f, 1.08f);
            if (randomFloat(0.0f, 1.0f) < 0.12f) {
              frac *= randomFloat(1.02f, 1.12f);
            }
            float durMs = 0.0f;
            if (dist > 5.0f) {
              // Acquisition bursts are shorter and more saturated: the speed
              // cap clips the peak, so the flick reaches the target in one or
              // two smooth submovements instead of a long servo ramp.
              m_faBurstRise = randomFloat(0.18f, 0.28f);
              m_faBurstFall = randomFloat(0.22f, 0.36f);
              durMs =
                  clampf(55.0f + 1.5f * dist, 80.0f, 220.0f) *
                  clampf(std::exp(0.12f * gaussRandom()), 0.85f, 1.20f);
            } else {
              m_faBurstRise = randomFloat(0.16f, 0.32f);
              m_faBurstFall = randomFloat(0.20f, 0.40f);
              durMs =
                  clampf(55.0f + 2.2f * dist, 65.0f, 130.0f) *
                  clampf(std::exp(0.14f * gaussRandom()), 0.80f, 1.25f);
              durMs = clampf(durMs, 60.0f, 150.0f);
            }
            const float area =
                std::max(0.40f, 1.0f - 0.50f * (m_faBurstRise + m_faBurstFall));
            m_faBurstPeak = clampf(
                frac * dist / (area * durMs * 0.001f), 6.0f, 4000.0f);
            m_faBurstDirYaw = relYaw;
            m_faBurstDirPitch = relPitch;
            m_faBurstStartAt = corrNow;
            m_faBurstUntil = corrNow + static_cast<int64_t>(durMs + 0.5f);
          } else {
            m_faNextBurstAt =
                corrNow + static_cast<int64_t>(randomInt(20, 65) *
                                               (1.0f + 0.35f * farT));
          }
        }
        float burstYaw = 0.0f;
        float burstPitch = 0.0f;
        if (m_faBurstStartAt > 0 && corrNow < m_faBurstUntil &&
            m_faBurstUntil > m_faBurstStartAt) {
          const float p = clampf(
              static_cast<float>(corrNow - m_faBurstStartAt) /
                  static_cast<float>(m_faBurstUntil - m_faBurstStartAt),
              0.0f, 1.0f);
          auto smooth01 = [](float x) {
            x = clampf(x, 0.0f, 1.0f);
            return x * x * (3.0f - 2.0f * x);
          };
          const float env =
              smooth01(p / std::max(0.05f, m_faBurstRise)) *
              smooth01((1.0f - p) / std::max(0.05f, m_faBurstFall));
          burstYaw = m_faBurstDirYaw * m_faBurstPeak * env * burstGate;
          burstPitch = m_faBurstDirPitch * m_faBurstPeak * env * burstGate *
                       pitchGainScale;
        }
        // A partial continuous creep keeps a slow target reliably inside the
        // hitbox between bursts; bursts still supply most of each correction
        // and give the rotation its ballistic, segmented shape.
        const float creep = 0.48f * relMag;
        float vDesYaw = m_faCoreVelYaw * ffGain * trackAuth +
                        dirYaw * creep + burstYaw;
        float vDesPitch = m_faCoreVelPitch * ffGain * trackAuth * pitchFF +
                          dirPitch * creep * pitchGainScale + burstPitch;
        const double axisAge =
            m_faPointOriginMs != 0
                ? std::max(0.0, static_cast<double>(corrNow -
                                                     m_faPointOriginMs) *
                                    0.001)
                : 0.0;
        const float pointAgeMs =
            static_cast<float>(axisAge * 1000.0);
        const float axisYaw =
            clampf(m_faAxisYaw * (1.0f + m_faAxisYawModState), 0.90f, 1.10f);
        const float axisPitch =
            clampf(m_faAxisPitch * (1.0f + m_faAxisPitchModState), 0.90f,
                   1.10f);
        vDesYaw *= axisYaw;
        vDesPitch *= axisPitch;

        if (settings.humanize) {
          // Subtle high-frequency hand motion, faded in after the flick and
          // attenuated while closing a large error. The oscillation moves
          // the camera only a few tenths of a degree but makes each 50 ms
          // server tick's angular delta differ from the last.
          float tremGate = 0.35f;
          if (pointAgeMs > 60.0f) {
            const float gt =
                clampf((pointAgeMs - 60.0f) / 340.0f, 0.0f, 1.0f);
            tremGate = 0.35f + 0.65f * gt * gt * (3.0f - 2.0f * gt);
          }
          const float errAtten =
              1.0f - 0.70f * clampf(errMag / 18.0f, 0.0f, 1.0f);
          vDesYaw += m_faTremorVYaw * tremGate * errAtten;
          vDesPitch += m_faTremorVPitch * tremGate * errAtten;

          // Short 35-110 ms drop in tracking authority once the target has
          // been held for a moment. It is too short to feel sluggish, but
          // breaks up a perfectly steady pursuit curve.
          if (m_faNextDipAt == 0) {
            m_faNextDipAt =
                corrNow + static_cast<int64_t>(randomInt(3800, 12500) /
                                               (1.0f + 0.80f * farT));
          }
          if (corrNow >= m_faNextDipAt && errMag < 9.0f &&
              pointAgeMs > 650.0f) {
            m_faDipUntil = corrNow + randomInt(35, 110);
            m_faNextDipAt = corrNow + static_cast<int64_t>(
                                          randomInt(4200, 14000) /
                                          (1.0f + 0.80f * farT));
            m_faDipKeep =
                randomFloat(0.78f, 0.90f) - 0.08f * farT;
          }
          if (corrNow < m_faDipUntil) {
            vDesYaw *= m_faDipKeep;
            vDesPitch *= m_faDipKeep;
          }
        }

        const float speedMod =
            clampf(1.0f + m_faSpeedModState, 0.87f, 1.13f);
        const float vmax =
            std::min(maxSpeed, tickSpeedCap) * speedMod;
        const float vmaxPitch = vmax * pitchSpeedMul;
        limitVec(vDesYaw, vDesPitch, vmax);
        vDesPitch = clampf(vDesPitch, -vmaxPitch, vmaxPitch);

        const float velAlpha = 1.0f - std::exp(-fastDt / accTau);
        float accYaw = clampf((vDesYaw - m_faVelYaw) * velAlpha / fastDt,
                              -accCap, accCap);
        const float pitchAccCap = accCap * (0.76f - 0.10f * airF);
        float accPitch =
            clampf((vDesPitch - m_faVelPitch) * velAlpha / fastDt,
                   -pitchAccCap, pitchAccCap);
        const float jerkLim =
            clampf(m_faJerkCap * clampf(m_faGainMod, 0.88f, 1.12f),
                   90000.0f, 220000.0f) *
            fastDt;
        m_faAccYaw += clampf(accYaw - m_faAccYaw, -jerkLim, jerkLim);
        m_faAccPitch += clampf(accPitch - m_faAccPitch, -jerkLim, jerkLim);
        m_faVelYaw += m_faAccYaw * fastDt;
        m_faVelPitch += m_faAccPitch * fastDt;
        limitVec(m_faVelYaw, m_faVelPitch, vmax);
        m_faVelPitch = clampf(m_faVelPitch, -vmaxPitch, vmaxPitch);

        stepYaw = m_faVelYaw * fastDt;
        stepPitch = m_faVelPitch * fastDt;
        m_smoothStep =
            std::sqrt(m_faVelYaw * m_faVelYaw + m_faVelPitch * m_faVelPitch);
        m_deadzoneHit = false;
        residualOverride = false;
      } else {
        stepYaw = errYaw * alpha;
        stepPitch = errPitch * alpha;
        const float vmax = ac ? std::min(maxSpeed, tickSpeedCap) : maxSpeed;
        float stepMag =
            std::sqrt(stepYaw * stepYaw + stepPitch * stepPitch);
        const float maxStep = vmax * fastDt;
        if (stepMag > 1e-6f) {
          const float limited = softLimitPositive(stepMag, maxStep, 0.86f);
          const float scale = limited / stepMag;
          stepYaw *= scale;
          stepPitch *= scale;
        }
        residualOverride = !ac;
      }
    } else {
      stepYaw = errYaw * alpha;
      stepPitch = errPitch * alpha;
      const float vmax = ac ? std::min(maxSpeed, tickSpeedCap) : maxSpeed;
      float stepMag =
          std::sqrt(stepYaw * stepYaw + stepPitch * stepPitch);
      const float maxStep = vmax * fastDt;
      if (stepMag > 1e-6f) {
        const float limited = softLimitPositive(stepMag, maxStep, 0.86f);
        const float scale = limited / stepMag;
        stepYaw *= scale;
        stepPitch *= scale;
      }
      residualOverride = !ac;
    }
    m_lastTargetYaw = targetYaw;
    m_lastTargetPitch = targetPitch;
    m_haveTargetSample = true;
    if (residualOverride && errMag < 0.01f) {
      // Sub-centidegree remainder: this cannot be seen as a tremor, it only
      // prevents a permanent 0.01 deg offset the deadzone would otherwise
      // leave; keep most of it (0.65) so resting error is not exactly zero.
      const float residual = ac ? 0.65f : 1.0f;
      stepYaw = errYaw * residual;
      stepPitch = errPitch * residual;
    }

    // v24: the camera path emits the continuous controller step directly.
    // No per-tick accumulator, mouse grid, or packet guard touches it. Server
    // tick safety is the smooth velocity ceiling above; the game itself builds
    // every PlayerAuthInput field from this real camera rotation.
    if (stepYaw != 0.0f || stepPitch != 0.0f) {
      m_faLastEmitYaw = stepYaw;
      m_faLastEmitPitch = stepPitch;
      m_faLastEmitAt = corrNow;
    }
    m_faMouseResidYaw = m_faMouseResidPitch = 0.0f;

    m_localYaw.store(normalizeYaw(curYaw + stepYaw),
                     std::memory_order_relaxed);
    m_localPitch.store(clampf(curPitch + stepPitch, -89.9f, 89.9f),
                       std::memory_order_relaxed);
    m_lastDelta = errMag;
    m_lastFactor = 1.0f;
    m_lastDt = fastDt;

    void *rawPlayer = m_bridge.getLocalPlayer();
    if (rawPlayer && (std::fabs(stepYaw) > 0.00005f ||
                      std::fabs(stepPitch) > 0.00005f)) {
      m_bridge.applyTurnDelta(rawPlayer, -stepPitch, stepYaw);
      m_fastAimTurnApplied = true;
      m_lastAutoRotateMs.store(corrNow, std::memory_order_release);
    }
    return;
  }

  const float strengthScale = clampf(settings.strength / 100.0f, 0.15f, 1.0f);
  const float curYaw = m_localYaw.load(std::memory_order_relaxed);
  const float curPitch = m_localPitch.load(std::memory_order_relaxed);
  float errYaw = shortestDelta(curYaw, targetYaw);
  float errPitch = targetPitch - curPitch;
  const float errMag =
      std::sqrt(errYaw * errYaw + errPitch * errPitch);

  const float timeMs = clampf(
      1800.0f / std::max(1.0f, settings.smoothingSpeed) / strengthScale,
      10.0f, 200.0f);
  const float alpha = 1.0f - std::exp(-h * 1000.0f / timeMs);
  float stepYaw = errYaw * alpha;
  float stepPitch = errPitch * alpha;

  // Same per-frame degree ceiling as the fast path: the old smoothing could
  // move 40%+ of the remaining error in a single frame at low FPS.
  const float frameCap =
      clampf(200.0f * h, 4.0f, 9.0f) +
      2.5f * clampf((errMag - 10.0f) / 50.0f, 0.0f, 1.0f);
  float maxStep = std::min(
      settings.maxDegPerSecond * (0.5f + 0.5f * strengthScale) * m_motorScale * h,
      frameCap);
  if (settings.antiCheatMode) {
    // The non-fast path shares the same per-engagement server-tick envelope,
    // so changing the fastAim switch cannot bypass the rotation limit.
    const float acTickCap =
        clampf(m_sessTickCapDeg * m_faTickCapScale * m_faEngTickScale,
               24.0f, 38.0f) *
        clampf(m_faTickSafety, 0.925f, 0.970f) / 0.0625f;
    maxStep = std::min(maxStep, acTickCap * h);
  }
  const float stepMag =
      std::sqrt(stepYaw * stepYaw + stepPitch * stepPitch);
  if (stepMag > maxStep && stepMag > 1e-6f) {
    const float scale = maxStep / stepMag;
    stepYaw *= scale;
    stepPitch *= scale;
  }
  if (errMag < 0.01f) {
    stepYaw = errYaw;
    stepPitch = errPitch;
  }

  m_localYaw.store(normalizeYaw(curYaw + stepYaw),
                   std::memory_order_relaxed);
  m_localPitch.store(clampf(curPitch + stepPitch, -89.9f, 89.9f),
                     std::memory_order_relaxed);
  m_velYaw = stepYaw / std::max(h, 0.001f);
  m_velPitch = stepPitch / std::max(h, 0.001f);
  m_lastDelta = errMag;
  m_lastFactor = clampf(
      std::sqrt(stepYaw * stepYaw + stepPitch * stepPitch) /
          std::max(0.001f, settings.maxDegPerSecond * h),
      0.0f, 1.0f);
  m_deadzoneHit = false;
}

// ============================================================
// Человеческий моторный профиль
// ============================================================
float AimAssist::randomFloat(float lo, float hi) {
  if (hi <= lo) return lo;
  std::uniform_real_distribution<float> dist(lo, hi);
  return dist(m_rng);
}

int AimAssist::randomInt(int lo, int hi) {
  if (hi <= lo) return lo;
  std::uniform_int_distribution<int> dist(lo, hi);
  return dist(m_rng);
}

float AimAssist::gaussRandom() {
  // Box-Muller, one sample per call (discard the paired sine); used for
  // log-normal reaction times and non-uniform distributions where a uniform
  // support boundary would be a statistical fingerprint.
  float u1 = 0.0f;
  do {
    u1 = randomFloat(0.0f, 1.0f);
  } while (u1 < 1.0e-6f);
  const float u2 = randomFloat(0.0f, 1.0f);
  return std::sqrt(-2.0f * std::log(u1)) * std::cos(6.2831853f * u2);
}

float AimAssist::drawReactionMs(float medianMs, float sigma, float minMs,
                                float maxMs) {
  const float r = medianMs * std::exp(sigma * gaussRandom());
  return clampf(r, minMs, std::max(minMs, maxMs));
}

int AimAssist::drawAuthFireDelay() {
  // Post-auth-input fire phase. The bucket weights and cut points are drawn
  // per session (v8): a long session shows the same firing-phase shape every
  // hit, so the shape itself has to vary between sessions.
  const float r = randomFloat(0.0f, 1.0f);
  int d;
  if (r < m_sessAuthW1) {
    d = randomInt(m_sessAuthT1Lo, std::max(m_sessAuthT1Lo, m_sessAuthT1Hi));
  } else if (r < m_sessAuthW2) {
    d = randomInt(m_sessAuthT2Lo, std::max(m_sessAuthT2Lo, m_sessAuthT2Hi));
  } else {
    d = randomInt(m_sessAuthT3Lo, std::max(m_sessAuthT3Lo, m_sessAuthT3Hi));
  }
  // A wider, right-skewed tail for occasional late clicks.
  if (randomFloat(0.0f, 1.0f) < 0.08f * m_sessAuthTail) {
    d += randomInt(6, 22);
  }
  return std::max(1, std::min(m_sessAuthMaxAge - 2, d));
}

void AimAssist::resetSessionProfile() {
  // v8: the session is one random draw of a correlated player profile
  // (arousal axis drives speed/reaction, separate axes drive error, sway,
  // pause cadence), and the *shape* parameters of every distribution below
  // are re-drawn per enable. Bounded uniforms over a fixed support would
  // give flat histograms with hard cutoffs that a long-session model can
  // learn; logs of a normal give skewed, tailed support instead.
  auto lscale = [&](float mu, float sigma, float lo, float hi) {
    return clampf(mu * std::exp(sigma * gaussRandom()), lo, hi);
  };
  const float zArousal = gaussRandom();
  const float zErr = gaussRandom();
  const float zSway = gaussRandom();
  m_sessSpeedScale = lscale(1.0f + 0.07f * zArousal, 0.075f, 0.86f, 1.24f);
  m_sessReactionScale =
      lscale(1.0f - 0.07f * zArousal, 0.075f, 0.76f, 1.26f);
  m_sessErrorScale = lscale(1.0f + 0.05f * zArousal + 0.10f * zErr, 0.14f,
                            0.68f, 1.58f);
  m_sessSwayScale = lscale(1.0f + 0.15f * zSway, 0.20f, 0.60f, 1.70f);
  m_sessMissScale = lscale(1.0f, 0.24f, 0.48f, 2.05f);
  m_sessPauseScale = lscale(1.0f - 0.08f * zArousal, 0.19f, 0.60f, 1.62f);
  m_sessBurstiness = clampf(0.50f + 0.19f * gaussRandom(), 0.18f, 0.82f);
  m_sessCpsBias = clampf(1.0f * gaussRandom(), -1.6f, 1.6f);
  m_sessSwitchScale = lscale(1.0f, 0.16f, 0.74f, 1.48f);
  // v9: reaction is no longer superhuman. Visual-motor latency to a new
  // target is drawn around a human median (105-210 ms), with a log-normal
  // right tail, eccentricity cost and a floor that is above reflex range.
  // (v8 used a ~84 ms median with a 44-68 ms floor and a 0.48x anticipatory
  // branch, which produced 30-60 ms reactions - a textbook aim-assist tell.)
  // v20: a real visual-motor response to a new target is roughly 180-280 ms.
  // The old 64-105 ms fast-acquisition branch was below human reaction and a
  // direct behavioral marker. Keep a broad, right-skewed distribution with
  // eccentricity cost and occasional lapses; no sub-130 ms floor.
  m_sessReactBase = clampf(188.0f * std::exp(0.18f * gaussRandom()), 140.0f,
                           268.0f);
  m_sessReactSigma = randomFloat(0.24f, 0.44f);
  m_sessReactMixProb = randomFloat(0.06f, 0.20f);
  m_sessReactEccCoef = randomFloat(12.0f, 30.0f);
  m_sessReactionFloor = randomFloat(126.0f, 146.0f);
  m_sessReactionCeil = randomFloat(500.0f, 800.0f);
  m_sessAuthW1 = randomFloat(0.34f, 0.68f);
  m_sessAuthW2 = clampf(m_sessAuthW1 + randomFloat(0.12f, 0.36f), 0.5f, 0.93f);
  m_sessAuthT1Lo = randomInt(1, 4);
  m_sessAuthT1Hi = m_sessAuthT1Lo + randomInt(4, 13);
  m_sessAuthT2Lo = m_sessAuthT1Hi + 1;
  m_sessAuthT2Hi = m_sessAuthT2Lo + randomInt(5, 17);
  m_sessAuthT3Lo = m_sessAuthT2Hi + 1;
  m_sessAuthT3Hi = m_sessAuthT3Lo + randomInt(8, 26);
  m_sessAuthMaxAge = randomInt(58, 84);
  m_sessAuthTail = randomFloat(0.55f, 1.55f);
  m_sessPlacementAmp = randomFloat(0.42f, 0.95f);
  m_sessPlaceBase = randomFloat(0.40f, 0.70f);
  m_sessApproachCurve = randomFloat(0.015f, 0.11f);
  m_sessFrameCapRate = randomFloat(320.0f, 520.0f);
  m_sessFrameCapBonus = randomFloat(2.0f, 5.2f);
  m_sessDzEnterLo = randomFloat(0.075f, 0.16f);
  m_sessDzEnterHi = m_sessDzEnterLo + randomFloat(0.07f, 0.20f);
  m_sessDzEnterClampHi = randomFloat(0.62f, 0.95f);
  m_sessDzExitLo = randomFloat(0.50f, 0.70f);
  m_sessDzExitHi = m_sessDzExitLo + randomFloat(0.22f, 0.62f);
  m_sessJerkTauLo = randomFloat(0.008f, 0.015f);
  m_sessJerkTauHi = m_sessJerkTauLo + randomFloat(0.006f, 0.018f);
  m_sessNearTieProb = randomFloat(0.10f, 0.28f);
  m_sessNearTieBand = randomFloat(1.18f, 1.55f);
  m_sessSpeedJitter = randomFloat(0.05f, 0.12f);
  m_sessFatigueStart = randomFloat(0.99f, 1.09f);
  m_sessFatigueHalfSec = randomFloat(240.0f, 1100.0f);
  m_sessPauseGapLo = randomFloat(750.0f, 1500.0f);
  m_sessPauseGapHi = m_sessPauseGapLo + randomFloat(1600.0f, 3200.0f);
  m_sessInattProb = randomFloat(0.010f, 0.035f);
  m_sessInattLoMs = randomFloat(200.0f, 320.0f);
  m_sessInattHiMs = m_sessInattLoMs + randomFloat(150.0f, 340.0f);
  m_sessTickCapDeg = clampf(
      36.0f * std::exp(0.045f * gaussRandom()), 34.0f, 38.0f);
  m_faTickCapScale = randomFloat(0.94f, 0.995f);
  m_faTremorVYaw = m_faTremorVPitch = 0.0f;
  m_faTremorModState = 0.0f;
  m_faSpeedModState = 0.0f;
  m_faAxisYawModState = 0.0f;
  m_faAxisPitchModState = 0.0f;
  m_faGazeYaw = m_faGazePitch = 0.0f;
  m_faNextDipAt = 0;
  m_faDipUntil = 0;
  m_faBrakeScale = 0.78f;
  m_faRestFF = 0.985f;
  m_faRestBlend = 1.8f;
  m_faEngTickScale = 0.96f;
  m_faPacketCapMul = 0.9675f;
  m_faPacketSpeedMul = 0.9675f;
  m_faPacketSpeedTarget = 0.9675f;
  m_faPacketSmoothTau = 0.24f;
  m_faPacketPeriod = 0.05f;
  m_faAxisYaw = 1.0f;
  m_faAxisPitch = 1.0f;
  m_faAxisYawModAmp = 0.0f;
  m_faAxisYawModW = 0.0f;
  m_faAxisYawModP = 0.0f;
  m_faAxisPitchModAmp = 0.0f;
  m_faAxisPitchModW = 0.0f;
  m_faAxisPitchModP = 0.0f;
  m_faFrameCapMin = 4.2f;
  m_faFrameCapMax = 16.5f;
  m_sessKaAuthMaxAgeMs = clampf(
      83.0f * std::exp(0.10f * gaussRandom()), 66.0f, 98.0f);
  m_sessKaAuthDriftDeg = clampf(
      2.1f * std::exp(0.22f * gaussRandom()), 1.3f, 3.2f);
  m_sessKaAimErrGate = clampf(
      8.5f * std::exp(0.18f * gaussRandom()), 6.2f, 11.5f);
  m_sessKaSpeedGate = clampf(
      170.0f * std::exp(0.16f * gaussRandom()), 130.0f, 220.0f);
  m_sessKaWallMargin = randomFloat(0.010f, 0.050f);
  m_sessKaAngleWeight = clampf(
      0.85f * std::exp(0.17f * gaussRandom()), 0.60f, 1.12f);
  m_sessKaDistWeight = clampf(
      4.0f * std::exp(0.20f * gaussRandom()), 2.6f, 6.2f);
  m_sessKaAttentionWeight = clampf(
      1.8f * std::exp(0.24f * gaussRandom()), 1.0f, 2.9f);
  m_sessKaHoldBase = clampf(
      13.0f * std::exp(0.24f * gaussRandom()), 7.0f, 20.0f);
  m_sessKaAimOffRange = randomFloat(0.13f, 0.29f);
  m_sessKaHeadProb = randomFloat(0.15f, 0.40f);
  m_sessKaChestProb = clampf(
      m_sessKaHeadProb + randomFloat(0.36f, 0.60f), 0.66f, 0.93f);
  m_sessKaCpsCeil = clampf(
      8.2f * std::exp(0.10f * gaussRandom()), 7.3f, 9.15f);
  m_sessMissForceLo = randomInt(12, 40);
  m_sessMissForceSpan = randomInt(12, 55);
  m_sessCandidateCap = randomInt(10, 22);
  m_sessDirectHitDeg = clampf(
      1.4f * std::exp(0.24f * gaussRandom()), 0.8f, 2.7f);
  m_sessHysteresisScale = clampf(
      std::exp(0.16f * gaussRandom()), 0.72f, 1.38f);
  m_sessLockMinAngle = clampf(
      4.5f * std::exp(0.22f * gaussRandom()), 2.8f, 7.8f);
  m_sessNearRangeFrac = randomFloat(0.68f, 0.91f);
  m_sessLowHealth = clampf(
      6.0f * std::exp(0.25f * gaussRandom()), 3.8f, 11.0f);
  m_sessReactLapseProb = randomFloat(0.035f, 0.15f);
  m_sessPeriphAngle = randomFloat(24.0f, 58.0f);
  m_sessHeadInset = randomFloat(0.16f, 0.30f);
  m_sessHeadFrac = randomFloat(0.07f, 0.17f);
  m_sessUpperChestFrac = randomFloat(0.78f, 0.89f);
  m_sessLowerChestFrac = randomFloat(0.56f, 0.69f);
  m_sessLegsFrac = randomFloat(0.16f, 0.34f);
  // v9 target attention / lock flexibility. Human target choice is noisy and
  // sticky: they do not instantly swap to the mathematically best candidate,
  // and they do not stare at one target forever while another is much better.
  m_sessAttnNoise = randomFloat(0.55f, 2.20f);
  m_sessStickiness = randomFloat(0.25f, 0.78f);
  m_sessLockReevalLoMs = randomFloat(750.0f, 1900.0f);
  m_sessLockReevalHiMs = m_sessLockReevalLoMs + randomFloat(1500.0f, 3600.0f);
  m_sessLockAdvLo = randomFloat(3.5f, 6.5f);
  m_sessLockAdvHi = m_sessLockAdvLo + randomFloat(3.0f, 7.5f);
  m_sessConeScale = randomFloat(0.80f, 1.10f);
  m_sessConeSoftFrac = randomFloat(0.66f, 0.86f);
  m_sessConePenalty = randomFloat(1.2f, 3.8f);
  m_sessPointVelTau =
      clampf(0.085f * std::exp(0.28f * gaussRandom()), 0.045f, 0.15f);
  m_sessPointVelGate = randomFloat(18.0f, 46.0f);
  m_sessLeadClamp = randomFloat(0.075f, 0.17f);
  m_sessLeadScale = randomFloat(0.78f, 1.24f);
  m_sessTieSalt =
      (static_cast<uint64_t>(static_cast<uint32_t>(randomInt(1, 0x7fffffff)))
       << 32) ^
      static_cast<uint64_t>(static_cast<uint32_t>(randomInt(1, 0x7fffffff)));
  m_sessAngleDistBonus =
      clampf(0.22f * std::exp(0.50f * gaussRandom()), 0.06f, 0.55f);
  m_sessDistWeight =
      clampf(6.0f * std::exp(0.35f * gaussRandom()), 3.0f, 10.5f);
  m_sessEccWeight =
      clampf(0.35f * std::exp(0.40f * gaussRandom()), 0.12f, 0.90f);
  m_sessPriorityMarginScale =
      clampf(std::exp(0.25f * gaussRandom()), 0.62f, 1.50f);
  m_sessScoreNoiseScale =
      clampf(std::exp(0.32f * gaussRandom()), 0.55f, 1.85f);
  // v30: accuracy and mistake cadence are session-level random variables.
  // A long session therefore changes how often tracking is released, how
  // long the lapse lasts, how far an off-target slip goes and how often a
  // fast flick lands off the hitbox. These feed the fast-aim hand model only.
  m_sessLapseGapLoMs = randomFloat(900.0f, 1900.0f);
  m_sessLapseGapSpanMs = randomFloat(1100.0f, 3000.0f);
  m_sessLapseDurLoMs = randomFloat(180.0f, 320.0f);
  m_sessLapseDurHiMs = m_sessLapseDurLoMs + randomFloat(180.0f, 440.0f);
  m_sessLapseKeepLo = randomFloat(0.84f, 0.90f);
  m_sessLapseKeepHi = m_sessLapseKeepLo + randomFloat(0.04f, 0.08f);
  m_sessLapseLongProb = randomFloat(0.03f, 0.08f);
  m_sessOffTargetProb = randomFloat(0.04f, 0.10f);
  m_sessOffTargetScale =
      clampf(std::exp(0.22f * gaussRandom()), 0.70f, 1.45f);
  m_sessFlickMissProb = randomFloat(0.04f, 0.11f);
  m_sessFlickMissScale =
      clampf(std::exp(0.22f * gaussRandom()), 0.70f, 1.45f);
  m_sessAimGainScale = clampf(lscale(1.0f, 0.06f, 0.88f, 1.12f), 0.88f, 1.12f);
  m_sessFFBias = randomFloat(0.85f, 0.90f);
  m_sessAccTauScale = clampf(lscale(1.0f, 0.07f, 0.88f, 1.14f), 0.88f, 1.14f);
  m_sessMicroTempo = clampf(lscale(1.0f, 0.11f, 0.80f, 1.25f), 0.80f, 1.25f);
  m_sessPointTravelScale =
      clampf(lscale(1.0f, 0.11f, 0.80f, 1.25f), 0.80f, 1.25f);
  m_faWantFatigue = m_sessFatigueStart;
  m_faFatigue = m_faWantFatigue;
  m_faNextFatigueAt = 0;
  m_faSessionSec = 0.0f;
  m_faSaccadeActive = false;
  m_faGainNoise = 1.0f;
  m_clickBurstLeft = 0;
  m_hesitateActor = nullptr;
  m_switchHesitateUntil = 0;
  m_lockReevalAt = 0;
  m_hitDepthActor = nullptr;
  m_lastMissSkipAt = 0;
  m_faResting = false;
  m_faRestUntil = 0;
  m_faTrackAuth = 1.0f;
  m_faTrackAuthDownTau = randomFloat(0.022f, 0.045f);
  m_faTrackAuthUpTau = randomFloat(0.110f, 0.230f);
  m_faNextLapseAt = 0;
  m_faLapseUntil = 0;
  m_faLapseKeep = 0.15f;
  m_faBurstStartAt = 0;
  m_faBurstUntil = 0;
  m_faNextBurstAt = 0;
  m_faBurstDirYaw = m_faBurstDirPitch = 0.0f;
  m_faBurstPeak = 0.0f;
  m_faBurstRise = 0.22f;
  m_faBurstFall = 0.30f;
  m_faBurstThreshMul = 1.2f;
  m_faBlinkUntil = 0;
  m_faBlinkYaw = m_faBlinkPitch = 0.0f;
  m_faBlinkWantYaw = m_faBlinkWantPitch = 0.0f;
  m_faOverYaw = m_faOverPitch = 0.0f;
  m_faOverUntil = 0;
  m_faSlipYaw = m_faSlipPitch = 0.0f;
  m_faSlipWantYaw = m_faSlipWantPitch = 0.0f;
  m_faSlipWantUntil = 0;
  m_faMouseResidYaw = m_faMouseResidPitch = 0.0f;
  m_faGainMod = 1.0f;
  m_faNextGainAt = 0;
  m_faNextRestAt = 0;
  m_faNextBlinkAt = 0;
  m_faNextRetuneAt = 0;
  m_faDzEnter = 0.30f;
  m_faDzExit = 0.90f;
  m_faNextCorrAt = 0;
  m_faCorrThresh = 0.55f;
  m_faPursuitGain = 0.75f;
  m_faPursuitArc = 0.0f;
  m_faTrackLagS = 0.03f;
  m_faCorePrevYaw = m_faCorePrevPitch = 0.0f;
  m_faCorePrevMs = 0;
  m_faCoreVelYaw = m_faCoreVelPitch = 0.0f;
  m_faVelYaw = m_faVelPitch = 0.0f;
  m_faAccYaw = m_faAccPitch = 0.0f;
  m_faOmega = 46.0f;
  m_faZeta = 0.45f;
  m_faAccelCap = 16000.0f;
  m_faJerkCap = 400000.0f;
  m_faAccTau = 0.024f;
  m_faCoreTau = 0.055f;
  m_faPursuitGain = 0.91f;
  m_faSpeedCeiling = 820.0f;
  m_faSpeedFloor = 140.0f;
  m_faRestErr = 0.017f;
  m_faStabRate = 22.0f;
  m_faStabGate = 0.65f;
  m_faCurvMax = 0.180f;
  m_faVelDeadLo = 0.75f;
  m_faTickSafety = 0.9475f;
  m_faEngTickScale = 0.96f;
  m_faPacketCapMul = 0.9675f;
  m_faPacketSpeedMul = 0.9675f;
  m_faPacketSpeedTarget = 0.9675f;
  m_faPacketSmoothTau = 0.24f;
  m_faPacketPeriod = 0.05f;
  m_faFrameCapMin = 4.2f;
  m_faFrameCapMax = 16.5f;
  m_faFrameCapRate = 440.0f;
  m_faFrameCapBonus = 3.8f;
  m_faLastEmitYaw = m_faLastEmitPitch = 0.0f;
  m_faLastEmitAt = 0;
  m_faNextDriftAt = 0;
  m_bodyOffActor = nullptr;
  m_bodyOffX = m_bodyOffY = m_bodyOffZ = 0.0f;
  m_faPointOriginMs = 0;
  m_faNextPointShiftAt = 0;
  m_faPointShiftTau = 0.70f;
  m_faPointZoneFracTarget = 0.68f;
  m_faPointBodyXTarget = m_faPointBodyYTarget = m_faPointBodyZTarget = 0.0f;
  m_faPointRadiusXTarget = m_faPointRadiusYTarget =
      m_faPointRadiusZTarget = 0.0f;
  for (float &v : m_faPointWX) v = 0.0f;
  for (float &v : m_faPointWZ) v = 0.0f;
  for (float &v : m_faPointPX) v = 0.0f;
  for (float &v : m_faPointPZ) v = 0.0f;
  for (float &v : m_faPointAX) v = 0.0f;
  for (float &v : m_faPointAZ) v = 0.0f;
  for (float &v : m_faPointWY) v = 0.0f;
  for (float &v : m_faPointPY) v = 0.0f;
  for (float &v : m_faPointAY) v = 0.0f;
  m_faPointWarpBetaX = 0.0f;
  m_faPointWarpWX = 0.0f;
  m_faPointWarpPX = 0.0f;
  m_faPointWarpBetaZ = 0.0f;
  m_faPointWarpWZ = 0.0f;
  m_faPointWarpPZ = 0.0f;
  m_faPointRadiusX = 0.0f;
  m_faPointRadiusZ = 0.0f;
  m_faPointRadiusY = 0.0f;
  m_faAxisYawModAmp = 0.0f;
  m_faAxisYawModW = 0.0f;
  m_faAxisYawModP = 0.0f;
  m_faAxisPitchModAmp = 0.0f;
  m_faAxisPitchModW = 0.0f;
  m_faAxisPitchModP = 0.0f;
}

void AimAssist::driftAimSession() {
  // v9: a session is not one frozen draw. Every 20-70 s the aiming profile
  // drifts part-way toward a fresh sample of the same distribution, so the
  // within-session histogram is wide and non-stationary instead of being a
  // narrow cluster around one enable-time draw. Trigger-owned parameters
  // (click cadence, auth delay, miss base) are deliberately not touched.
  auto lscale = [&](float mu, float sigma, float lo, float hi) {
    return clampf(mu * std::exp(sigma * gaussRandom()), lo, hi);
  };
  auto toward = [&](float &v, float fresh, float lo, float hi,
                    float amin, float amax) {
    const float a = randomFloat(amin, amax);
    v = clampf(v + (fresh - v) * a, lo, hi);
  };
  toward(m_sessSpeedScale, lscale(1.0f, 0.10f, 0.86f, 1.24f), 0.86f, 1.24f,
         0.20f, 0.42f);
  toward(m_sessErrorScale, lscale(1.0f, 0.18f, 0.68f, 1.58f), 0.68f, 1.58f,
         0.20f, 0.44f);
  toward(m_sessSwayScale, lscale(1.0f, 0.24f, 0.60f, 1.70f), 0.60f, 1.70f,
         0.18f, 0.40f);
  toward(m_sessPauseScale, lscale(1.0f, 0.22f, 0.60f, 1.62f), 0.60f, 1.62f,
         0.18f, 0.40f);
  toward(m_sessSwitchScale, lscale(1.0f, 0.18f, 0.74f, 1.48f), 0.74f, 1.48f,
         0.20f, 0.42f);
  toward(m_sessPlacementAmp, randomFloat(0.42f, 0.95f), 0.36f, 1.02f, 0.20f,
         0.44f);
  toward(m_sessPlaceBase, randomFloat(0.40f, 0.70f), 0.36f, 0.76f, 0.20f,
         0.42f);
  toward(m_sessApproachCurve, randomFloat(0.015f, 0.11f), 0.010f, 0.13f,
         0.20f, 0.42f);
  toward(m_sessFrameCapRate, randomFloat(320.0f, 520.0f), 300.0f, 540.0f,
         0.20f, 0.42f);
  toward(m_sessFrameCapBonus, randomFloat(2.0f, 5.2f), 1.8f, 5.5f, 0.20f,
         0.42f);
  toward(m_sessJerkTauLo, randomFloat(0.008f, 0.015f), 0.006f, 0.018f, 0.20f,
         0.42f);
  toward(m_sessJerkTauHi, randomFloat(0.014f, 0.033f), 0.012f, 0.040f, 0.20f,
         0.42f);
  if (m_sessJerkTauHi < m_sessJerkTauLo + 0.004f)
    m_sessJerkTauHi = m_sessJerkTauLo + 0.004f;
  toward(m_sessPauseGapLo, randomFloat(750.0f, 1500.0f), 650.0f, 1700.0f,
         0.20f, 0.42f);
  toward(m_sessPauseGapHi, randomFloat(2350.0f, 4700.0f), 2100.0f, 5200.0f,
         0.20f, 0.42f);
  if (m_sessPauseGapHi < m_sessPauseGapLo + 800.0f)
    m_sessPauseGapHi = m_sessPauseGapLo + 800.0f;
  toward(m_sessInattProb, randomFloat(0.010f, 0.035f), 0.008f, 0.045f, 0.18f,
         0.40f);
  toward(m_sessInattLoMs, randomFloat(200.0f, 320.0f), 180.0f, 360.0f, 0.20f,
         0.42f);
  toward(m_sessInattHiMs, randomFloat(350.0f, 680.0f), 320.0f, 760.0f, 0.20f,
         0.42f);
  if (m_sessInattHiMs < m_sessInattLoMs + 100.0f)
    m_sessInattHiMs = m_sessInattLoMs + 100.0f;
  toward(m_sessNearTieProb, randomFloat(0.10f, 0.28f), 0.07f, 0.34f, 0.18f,
         0.40f);
  toward(m_sessNearTieBand, randomFloat(1.18f, 1.55f), 1.14f, 1.62f, 0.18f,
         0.40f);
  toward(m_sessTickCapDeg, randomFloat(34.2f, 37.9f), 34.0f, 38.0f, 0.18f,
         0.38f);
  toward(m_faTickCapScale, randomFloat(0.94f, 0.995f), 0.92f, 1.00f, 0.18f,
         0.38f);
  toward(m_sessReactBase, clampf(188.0f * std::exp(0.18f * gaussRandom()),
                                 138.0f, 270.0f),
         134.0f, 276.0f, 0.18f, 0.38f);
  toward(m_sessReactSigma, randomFloat(0.24f, 0.44f), 0.20f, 0.50f, 0.18f,
         0.38f);
  toward(m_sessReactMixProb, randomFloat(0.06f, 0.20f), 0.04f, 0.24f, 0.18f,
         0.38f);
  toward(m_sessReactEccCoef, randomFloat(12.0f, 30.0f), 10.0f, 34.0f, 0.18f,
         0.38f);
  toward(m_sessReactionFloor, randomFloat(126.0f, 146.0f), 122.0f, 152.0f,
         0.18f, 0.38f);
  toward(m_sessReactionCeil, randomFloat(500.0f, 800.0f), 470.0f, 860.0f,
         0.18f, 0.38f);
  toward(m_sessAttnNoise, randomFloat(0.55f, 2.20f), 0.45f, 2.60f, 0.18f,
         0.40f);
  toward(m_sessStickiness, randomFloat(0.25f, 0.78f), 0.20f, 0.84f, 0.18f,
         0.40f);
  toward(m_sessLockReevalLoMs, randomFloat(750.0f, 1900.0f), 620.0f, 2200.0f,
         0.18f, 0.40f);
  toward(m_sessLockReevalHiMs, randomFloat(2250.0f, 5500.0f), 1800.0f,
         6200.0f, 0.18f, 0.40f);
  if (m_sessLockReevalHiMs < m_sessLockReevalLoMs + 700.0f)
    m_sessLockReevalHiMs = m_sessLockReevalLoMs + 700.0f;
  toward(m_sessLockAdvLo, randomFloat(3.5f, 6.5f), 3.0f, 7.5f, 0.18f, 0.40f);
  toward(m_sessLockAdvHi, randomFloat(6.5f, 14.0f), 5.5f, 16.0f, 0.18f, 0.40f);
  if (m_sessLockAdvHi < m_sessLockAdvLo + 2.0f)
    m_sessLockAdvHi = m_sessLockAdvLo + 2.0f;
  toward(m_sessConeScale, randomFloat(0.80f, 1.10f), 0.74f, 1.16f, 0.18f,
         0.40f);
  toward(m_sessConeSoftFrac, randomFloat(0.66f, 0.86f), 0.60f, 0.90f, 0.18f,
         0.40f);
  toward(m_sessConePenalty, randomFloat(1.2f, 3.8f), 0.9f, 4.5f, 0.18f,
         0.40f);
  toward(m_sessPointVelTau, clampf(0.085f * std::exp(0.28f * gaussRandom()),
                                   0.045f, 0.15f),
         0.040f, 0.17f, 0.18f, 0.38f);
  toward(m_sessPointVelGate, randomFloat(18.0f, 46.0f), 15.0f, 52.0f, 0.18f,
         0.40f);
  toward(m_sessLeadClamp, randomFloat(0.075f, 0.17f), 0.060f, 0.19f, 0.18f,
         0.40f);
  toward(m_sessLeadScale, randomFloat(0.78f, 1.24f), 0.72f, 1.30f, 0.18f,
         0.40f);
  toward(m_sessFatigueHalfSec, randomFloat(240.0f, 1100.0f), 200.0f, 1300.0f,
         0.18f, 0.38f);
  // v12: drift the fast controller's slow envelope too, so a long-lived
  // engagement (and the session histogram) keeps moving without adding any
  // frame-level noise. Small steps and long intervals keep the motion smooth.
  toward(m_sessAimGainScale, lscale(1.0f, 0.07f, 0.88f, 1.14f), 0.88f, 1.14f,
         0.20f, 0.42f);
  toward(m_sessFFBias, randomFloat(0.84f, 0.92f), 0.82f, 0.94f, 0.20f,
         0.42f);
  toward(m_sessAccTauScale, lscale(1.0f, 0.08f, 0.86f, 1.18f), 0.86f, 1.18f,
         0.20f, 0.42f);
  toward(m_sessMicroTempo, lscale(1.0f, 0.12f, 0.78f, 1.28f), 0.78f, 1.28f,
         0.20f, 0.42f);
  toward(m_sessPointTravelScale, lscale(1.0f, 0.12f, 0.78f, 1.28f), 0.78f,
         1.28f, 0.20f, 0.42f);
  // v30 tracking-error profile drifts too, so the within-session accuracy
  // histogram is not a narrow cluster around the enable-time draw.
  toward(m_sessLapseGapLoMs, randomFloat(900.0f, 1900.0f), 750.0f, 2200.0f,
         0.18f, 0.40f);
  toward(m_sessLapseGapSpanMs, randomFloat(1100.0f, 3000.0f), 900.0f, 3600.0f,
         0.18f, 0.40f);
  toward(m_sessLapseDurLoMs, randomFloat(180.0f, 320.0f), 150.0f, 380.0f,
         0.18f, 0.40f);
  toward(m_sessLapseDurHiMs, randomFloat(360.0f, 760.0f), 300.0f, 900.0f,
         0.18f, 0.40f);
  if (m_sessLapseDurHiMs < m_sessLapseDurLoMs + 150.0f)
    m_sessLapseDurHiMs = m_sessLapseDurLoMs + 150.0f;
  toward(m_sessLapseKeepLo, randomFloat(0.84f, 0.90f), 0.80f, 0.94f, 0.18f,
         0.40f);
  toward(m_sessLapseKeepHi, randomFloat(0.88f, 0.96f), 0.86f, 0.97f, 0.18f,
         0.40f);
  if (m_sessLapseKeepHi < m_sessLapseKeepLo + 0.02f)
    m_sessLapseKeepHi = m_sessLapseKeepLo + 0.02f;
  toward(m_sessLapseLongProb, randomFloat(0.03f, 0.08f), 0.02f, 0.12f,
         0.18f, 0.40f);
  toward(m_sessOffTargetProb, randomFloat(0.04f, 0.10f), 0.025f, 0.14f,
         0.18f, 0.40f);
  toward(m_sessOffTargetScale,
         clampf(std::exp(0.22f * gaussRandom()), 0.70f, 1.45f), 0.62f,
         1.55f, 0.18f, 0.40f);
  toward(m_sessFlickMissProb, randomFloat(0.04f, 0.11f), 0.03f, 0.15f,
         0.18f, 0.40f);
  toward(m_sessFlickMissScale,
         clampf(std::exp(0.22f * gaussRandom()), 0.70f, 1.45f), 0.62f,
         1.55f, 0.18f, 0.40f);
}

void AimAssist::initFastAimHand(const Settings &settings, int64_t now,
                                int64_t engageAtMs, float curYaw,
                                float curPitch, float targetYaw,
                                float targetPitch) {
  (void)engageAtMs;
  (void)curYaw;
  (void)curPitch;
  (void)targetYaw;
  (void)targetPitch;
  // v12: every engagement draws a tempo/controller/hand profile from the
  // slowly drifting session envelope. All motion stays continuous; no
  // overshoot kick, slip, blink, rest or pause is armed here.
  const float microTempo = clampf(m_sessMicroTempo, 0.80f, 1.28f);
  const float farT = farRangeT(m_target.distance);
  const float farAmp = 1.0f + 0.50f * farT;
  const float placeAmp = clampf(
      (settings.antiCheatMode ? m_sessPlaceBase : settings.restOffsetDeg) *
          m_sessPlacementAmp * m_sessErrorScale * farAmp *
          clampf(std::exp(0.24f * gaussRandom()), 0.52f, 1.55f) *
          clampf(m_sessPointTravelScale, 0.80f, 1.25f),
      0.08f, 1.15f + 0.45f * farT);
  const float yawMag =
      clampf(std::fabs(gaussRandom()) * 0.50f, 0.0f, 1.0f);
  const float pitchMag =
      clampf(std::fabs(gaussRandom()) * 0.34f, 0.0f, 1.0f);
  const float yawSign = randomFloat(0.0f, 1.0f) < 0.5f ? -1.0f : 1.0f;
  const float pitchSign = randomFloat(0.0f, 1.0f) < 0.5f ? -1.0f : 1.0f;
  m_faBiasYaw = yawSign * yawMag * placeAmp;
  m_faBiasPitch = pitchSign * pitchMag * placeAmp;
  m_faBiasTau = randomFloat(0.55f, 1.40f);
  // v30: a human flick endpoint is not always inside the hitbox. A small
  // fraction of engagements lands with a larger, decaying yaw error, which
  // the controller then corrects. It is a transient placement error, not a
  // permanent offset for the whole engagement.
  if (settings.antiCheatMode &&
      randomFloat(0.0f, 1.0f) <
          clampf(m_sessFlickMissProb * (1.0f + 0.80f * farT), 0.0f, 0.45f)) {
    const float missScale =
        clampf(m_sessFlickMissScale * (1.0f + 0.25f * farT), 0.65f, 1.90f);
    const float missSign = randomFloat(0.0f, 1.0f) < 0.5f ? -1.0f : 1.0f;
    const float missPitchSign =
        randomFloat(0.0f, 1.0f) < 0.5f ? -1.0f : 1.0f;
    m_faBiasYaw = missSign * randomFloat(1.6f, 3.8f) * missScale;
    m_faBiasPitch =
        missPitchSign * randomFloat(0.12f, 0.90f) * missScale;
    m_faBiasTau = randomFloat(0.16f, 0.40f);
  }

  const float noiseScale =
      clampf(0.75f + 3.0f * settings.trackingNoiseDeg, 0.5f, 2.5f) *
      (1.0f + 0.30f * farT);
  m_faWanderTau = randomFloat(2.2f, 5.5f);
  m_faPostureTau = randomFloat(10.0f, 24.0f);
  m_faJitTau = randomFloat(0.60f, 1.40f);
  m_faWanderSigma = randomFloat(0.18f, 0.40f) * m_sessSwayScale * noiseScale;
  m_faPostureSigma = randomFloat(0.25f, 0.55f) * m_sessSwayScale * noiseScale;
  m_faJitSigma = randomFloat(0.025f, 0.065f) * noiseScale;
  m_faWanderYaw = m_faWanderPitch = 0.0f;
  m_faPostureYaw = m_faPosturePitch = 0.0f;
  m_faJitYaw = m_faJitPitch = 0.0f;
  m_faGazeTau = randomFloat(1.1f, 3.4f);
  const float gazeScale =
      clampf(m_sessErrorScale, 0.75f, 1.35f) * (1.0f + 0.40f * farT);
  m_faGazeSigmaYaw = randomFloat(0.55f, 1.20f) * gazeScale;
  m_faGazeSigmaPitch = randomFloat(0.30f, 0.70f) * gazeScale;
  m_faGazeYaw = m_faGazePitch = 0.0f;
  m_faNextRetuneAt =
      now + static_cast<int64_t>(randomInt(7000, 17000) / microTempo);

  m_faSlipYaw = m_faSlipPitch = 0.0f;
  m_faSlipWantYaw = m_faSlipWantPitch = 0.0f;
  m_faSlipStartAt = 0;
  m_faSlipWantUntil = 0;
  m_faNextSlipAt = now + randomInt(1900, 5600);

  // Fixed per engagement; no mid-fight controller-gain scheduling. v20
  // lowers the position loop bandwidth and feed-forward so tracking is a
  // human lag/catch-up instead of a stiff zero-phase servo. The camera still
  // uses the full safe velocity ceiling on long flicks, but small corrections
  // are slower and never ring.
  m_faGainMod = clampf(std::exp(0.065f * gaussRandom()), 0.88f, 1.14f);
  m_faSpeedCeiling =
      clampf(840.0f * std::exp(0.10f * gaussRandom()), 680.0f, 960.0f);
  m_faSpeedFloor =
      clampf(140.0f * std::exp(0.20f * gaussRandom()), 95.0f, 190.0f);
  // v46: at distance the resting error grows to a few degrees. A distant
  // crosshair that stays exactly inside the hitbox on every frame reads as a
  // tracking bot; a human parks near the target and corrects in bursts.
  m_faRestErr = clampf(0.62f * std::exp(0.35f * gaussRandom()) *
                           (1.0f + 1.80f * farT),
                       0.35f, 1.75f + 2.60f * farT);
  m_faStabRate =
      clampf(15.0f * std::exp(0.24f * gaussRandom()), 9.0f, 22.0f);
  m_faStabGate =
      clampf(0.65f * std::exp(0.22f * gaussRandom()), 0.40f, 1.05f);
  m_faCurvMax =
      clampf(0.180f * std::exp(0.20f * gaussRandom()), 0.100f, 0.260f);
  m_faVelDeadLo =
      clampf(0.72f * std::exp(0.28f * gaussRandom()), 0.45f, 0.95f);
  m_faTickSafety = clampf(0.9475f + 0.015f * gaussRandom(), 0.925f, 0.97f);
  m_faBrakeScale = clampf(0.74f * std::exp(0.09f * gaussRandom()),
                          0.62f, 0.86f);
  // v30: slightly less than full target velocity at rest, with a wider
  // session-dependent spread. The crosshair trails a strafing target and
  // catches up through the position loop instead of matching it in phase.
  m_faRestFF = clampf(0.850f + 0.060f * gaussRandom() - 0.30f * farT,
                      0.520f, 0.930f);
  m_faRestBlend = clampf(1.7f * std::exp(0.28f * gaussRandom()), 1.2f, 2.9f);
  m_faEngTickScale =
      clampf(0.96f * std::exp(0.04f * gaussRandom()), 0.92f, 1.00f);
  m_faAxisYaw = clampf(1.0f + 0.025f * gaussRandom(), 0.950f, 1.050f);
  m_faAxisPitch = clampf(1.0f + 0.025f * gaussRandom(), 0.950f, 1.050f);
  m_faAxisYawModAmp = randomFloat(0.030f, 0.065f);
  m_faAxisYawModW = randomFloat(0.70f, 1.70f);
  m_faAxisYawModP = 0.0f;
  m_faAxisPitchModAmp = randomFloat(0.030f, 0.065f);
  m_faAxisPitchModW = randomFloat(0.70f, 1.70f);
  m_faAxisPitchModP = 0.0f;
  m_faAxisYawModState = 0.0f;
  m_faAxisPitchModState = 0.0f;
  m_faPacketPeriod = 0.050f;
  m_faPacketSmoothTau = randomFloat(0.16f, 0.36f);
  m_faPacketSpeedTarget = 1.0f;
  m_faPacketSpeedMul = 1.0f;
  m_faPacketCapMul = 1.0f;
  m_faFrameCapMin =
      clampf(4.2f * std::exp(0.08f * gaussRandom()), 3.5f, 5.2f);
  m_faFrameCapMax =
      clampf(16.5f * std::exp(0.06f * gaussRandom()), 14.5f, 19.0f);
  m_faNextGainAt = 0x7fffffffffffffffLL;
  m_faGainNoise = 1.0f;

  // Only the tiny resting band uses DzEnter now; there is no latch/retrigger.
  m_faDzEnter = clampf(
      randomFloat(m_sessDzEnterLo, m_sessDzEnterHi) * m_sessErrorScale,
      0.06f, m_sessDzEnterClampHi);
  m_faDzExit = clampf(m_faDzEnter + randomFloat(m_sessDzExitLo, m_sessDzExitHi) *
                                         m_sessErrorScale,
                      0.40f, 1.55f);
  m_faJerkTau =
      randomFloat(m_sessJerkTauLo, std::max(m_sessJerkTauLo + 0.004f,
                                            m_sessJerkTauHi));
  m_faMouseResidYaw = m_faMouseResidPitch = 0.0f;

  // Engagement tempo: a faster/slower fight, bounded so no fight stalls.
  m_faEngTempo = clampf(randomFloat(0.94f, 1.22f), 0.88f, 1.28f);
  m_faFrameCapRate = m_sessFrameCapRate * randomFloat(0.90f, 1.15f);
  m_faFrameCapBonus = m_sessFrameCapBonus * randomFloat(0.85f, 1.20f);

  m_faRestUntil = 0;
  m_faResting = false;
  m_faNextRestAt = 0;
  m_faTrackAuth = 1.0f;
  m_faTrackAuthDownTau = randomFloat(0.022f, 0.045f);
  m_faTrackAuthUpTau = randomFloat(0.110f, 0.230f);
  m_faNextLapseAt = 0;
  m_faLapseUntil = 0;
  m_faLapseKeep = 0.15f;
  m_faBurstStartAt = 0;
  m_faBurstUntil = 0;
  m_faNextBurstAt = 0;
  m_faBurstDirYaw = m_faBurstDirPitch = 0.0f;
  m_faBurstPeak = 0.0f;
  m_faBurstRise = randomFloat(0.16f, 0.32f);
  m_faBurstFall = randomFloat(0.20f, 0.40f);
  m_faBurstThreshMul = randomFloat(1.05f, 1.35f);
  m_faBlinkUntil = 0;
  m_faBlinkYaw = m_faBlinkPitch = 0.0f;
  m_faBlinkWantYaw = m_faBlinkWantPitch = 0.0f;
  m_faNextBlinkAt = 0;
  m_faTremorVYaw = m_faTremorVPitch = 0.0f;
  m_faTremorAYaw = randomFloat(2.5f, 7.0f) *
                   clampf(0.90f + 0.20f * m_sessErrorScale, 0.78f, 1.22f);
  m_faTremorAPitch = randomFloat(1.5f, 4.5f) *
                     clampf(0.90f + 0.18f * m_sessErrorScale, 0.78f, 1.20f);
  m_faTremorTauYaw = randomFloat(0.021f, 0.036f);
  m_faTremorTauPitch = randomFloat(0.022f, 0.038f);
  m_faTremorModState = 0.0f;
  m_faTremorModTau = randomFloat(0.35f, 0.95f);
  m_faTremorModSigma = randomFloat(0.12f, 0.30f);
  m_faSpeedModState = 0.0f;
  m_faSpeedModTau = randomFloat(0.22f, 0.60f);
  m_faSpeedModSigma = randomFloat(0.040f, 0.070f);
  m_faPitchGainScale = randomFloat(0.80f, 0.90f);
  m_faPitchSpeedScale = randomFloat(0.72f, 0.84f);
  m_faPitchFFScale = randomFloat(0.65f, 0.85f);
  m_faAirBiasPitch = 0.0f;
  m_faAirBiasTarget = 0.0f;
  m_faAirBiasTau = randomFloat(0.10f, 0.22f);
  m_faWasAirborne = false;
  m_faNextDipAt = now + randomInt(7000, 21000);
  m_faDipUntil = 0;
  m_faDipKeep = 0.55f;
  m_faOverYaw = m_faOverPitch = 0.0f;
  m_faOverUntil = 0;
  m_faSaccadeActive = false;
  m_faSaccadeElapsedMs = 0.0f;
  m_faSaccadeAmp = 0.0f;
  m_faSaccadeDirYaw = m_faSaccadeDirPitch = 0.0f;
  m_faNextCorrAt = engageAtMs;
  m_faCorrThresh = clampf(
      randomFloat(0.32f, 0.95f) * m_sessErrorScale, 0.22f, 1.25f);

  // v12 desired-velocity servo: faster, higher feed-forward and tighter
  // response, with a conservative braking fraction so stopping never rings.
  // Snapshot the session controller scales into this engagement. Drifting
  // session values are applied at the next engagement, never mid-tracking.
  m_faOmega = clampf(
      21.5f * std::exp(0.13f * gaussRandom()) *
          clampf(m_sessAimGainScale, 0.88f, 1.12f) *
          (1.0f - 0.16f * farT),
      13.0f, 29.0f);
  m_faZeta = clampf(0.44f * std::exp(0.10f * gaussRandom()), 0.36f, 0.52f);
  m_faAccelCap =
      clampf(8100.0f * std::exp(0.15f * gaussRandom()) *
                 (1.0f - 0.20f * farT),
             5600.0f, 10400.0f);
  m_faJerkCap = clampf(
      155000.0f * std::exp(0.15f * gaussRandom()), 105000.0f, 220000.0f);
  m_faAccTau = clampf(0.033f * std::exp(0.16f * gaussRandom()) *
                          clampf(m_sessAccTauScale, 0.86f, 1.16f),
                      0.024f, 0.050f);
  m_faCoreTau = clampf(0.060f * std::exp(0.20f * gaussRandom()) *
                           clampf(m_sessMicroTempo, 0.88f, 1.16f) *
                           (1.0f + 0.45f * farT),
                       0.042f, 0.140f);
  m_faVelYaw = m_faVelPitch = 0.0f;
  m_faAccYaw = m_faAccPitch = 0.0f;
  m_faPursuitGain =
      clampf(0.54f * std::exp(0.080f * gaussRandom()) *
                 (m_sessFFBias / 0.88f) * (1.0f - 0.20f * farT),
             0.36f, 0.70f);
  m_faPursuitArc = (randomFloat(0.0f, 1.0f) < 0.5f ? -1.0f : 1.0f) *
                   clampf(m_sessApproachCurve * 1.35f, 0.02f, 0.16f) *
                   clampf(std::exp(0.45f * gaussRandom()), 0.35f, 1.8f);
  m_faCurveSpan = clampf(
      6.5f * std::exp(0.22f * gaussRandom()) *
          clampf(0.80f + 0.35f * m_sessStickiness, 0.72f, 1.22f),
      4.2f, 10.5f);
  m_faArcShape = randomFloat(0.55f, 1.35f);
  m_faArcPhase = randomFloat(0.75f, 2.35f);
  m_faTrackLagS = 0.0f;  // explicit lag removed in v12
  m_faLastEmitYaw = m_faLastEmitPitch = 0.0f;
  m_faLastEmitAt = 0;
}

void AimAssist::updateFastAimHand(const Settings &settings, float dt,
                                  int64_t now, float &offYaw,
                                  float &offPitch) {
  const float h = clampf(dt, 0.001f, 0.05f);
  const bool ac = settings.antiCheatMode;
  (void)ac;
  m_faSessionSec += h;
  const float farT = farRangeT(m_target.distance);

  // v30: real tracking lapses. For a few hundred milliseconds the assistance
  // authority is slewed down (not the camera speed), so the aim point is
  // blended toward the current camera and the target is no longer held.
  // A moving target therefore opens a genuine tracking error which the user
  // may miss; when the window ends the controller catches up with the normal
  // acceleration and jerk limits. Both the gap (exponential tail) and the
  // duration/authority are redrawn every time, and the session scales above
  // make the whole accuracy profile differ between enables.
  if (!settings.antiCheatMode || m_faPointOriginMs == 0) {
    m_faTrackAuth = 1.0f;
    m_faLapseUntil = 0;
    m_faNextLapseAt = 0;
    m_faBurstStartAt = 0;
    m_faBurstUntil = 0;
    m_faNextBurstAt = 0;
  } else {
    const float pointAgeMs =
        static_cast<float>(now - m_faPointOriginMs);
    if (pointAgeMs < 500.0f) {
      m_faTrackAuth = 1.0f;
      m_faLapseUntil = 0;
      m_faNextLapseAt = 0;
      m_faBurstStartAt = 0;
      m_faBurstUntil = 0;
      m_faNextBurstAt = 0;
    } else {
      auto drawLapseGap = [&]() -> float {
        const float u = std::max(1.0e-4f, randomFloat(0.0f, 1.0f));
        const float gap =
            (m_sessLapseGapLoMs + (-std::log(u)) * m_sessLapseGapSpanMs) /
            clampf(m_sessPauseScale, 0.75f, 1.25f) /
            (1.0f + 0.90f * farT);
        return clampf(gap, 700.0f, 14000.0f);
      };
      if (m_faNextLapseAt == 0) {
        m_faNextLapseAt = now + static_cast<int64_t>(drawLapseGap());
      }
      if (now >= m_faNextLapseAt) {
        float dur = randomFloat(
            clampf(m_sessLapseDurLoMs, 150.0f, 380.0f),
            clampf(m_sessLapseDurHiMs, 320.0f, 900.0f));
        if (randomFloat(0.0f, 1.0f) <
            clampf(m_sessLapseLongProb, 0.0f, 0.12f)) {
          dur += randomFloat(180.0f, 420.0f);
        }
        dur *= (1.0f + 0.30f * farT);
        m_faLapseUntil =
            now + static_cast<int64_t>(clampf(dur, 150.0f, 1500.0f));
        // v46: far lapses genuinely release the target (authority ~0.35-0.45)
        // instead of keeping feed-forward at 70% and gluing the crosshair to
        // a distant player. A moving target leaves the narrow far cone, the
        // lock breaks, and re-acquisition is a fresh human glance.
        float keepLo =
            clampf(m_sessLapseKeepLo - 0.50f * farT, 0.30f, 0.94f);
        float keepHi =
            clampf(m_sessLapseKeepHi - 0.50f * farT, 0.36f, 0.96f);
        if (keepHi < keepLo + 0.02f) keepHi = keepLo + 0.02f;
        m_faLapseKeep = randomFloat(keepLo, keepHi);
        m_faNextLapseAt =
            m_faLapseUntil + static_cast<int64_t>(drawLapseGap());
      }
      const float targetAuth = now < m_faLapseUntil ? m_faLapseKeep : 1.0f;
      // Release quickly so the lapse actually stops holding the target;
      // recover more slowly so the catch-up is a smooth human re-acquisition.
      const float authTau =
          targetAuth < m_faTrackAuth
              ? clampf(m_faTrackAuthDownTau, 0.015f, 0.070f)
              : clampf(m_faTrackAuthUpTau, 0.060f, 0.240f);
      const float authAlpha = 1.0f - std::exp(-h / authTau);
      m_faTrackAuth += (targetAuth - m_faTrackAuth) * authAlpha;
      m_faTrackAuth = clampf(m_faTrackAuth, 0.0f, 1.0f);
    }
  }

  // v15: all session drift/fatigue changes are event-driven and frame-rate
  // independent; there is no per-frame OU random draw on the camera path.
  if (m_faNextFatigueAt == 0) {
    const float u = std::max(1.0e-4f, randomFloat(0.0f, 1.0f));
    m_faNextFatigueAt =
        now + static_cast<int64_t>(
                  clampf(12000.0f + (-std::log(u)) * 48000.0f, 12000.0f,
                         260000.0f));
  } else if (now >= m_faNextFatigueAt) {
    const float u = std::max(1.0e-4f, randomFloat(0.0f, 1.0f));
    m_faNextFatigueAt =
        now + static_cast<int64_t>(
                  clampf(12000.0f + (-std::log(u)) * 48000.0f, 12000.0f,
                         260000.0f));
    const float slow =
        clampf(m_sessFatigueStart *
                   std::pow(0.5f, m_faSessionSec /
                                    std::max(60.0f, m_sessFatigueHalfSec)),
               0.78f, 1.16f);
    const float warm = clampf(0.94f + m_faSessionSec / 30.0f, 0.94f, 1.0f);
    m_faWantFatigue = clampf(
        slow * warm * clampf(std::exp(0.06f * gaussRandom()), 0.94f, 1.06f),
        0.78f, 1.16f);
  }
  const float fatigueTau = 4.2f + 6.0f * clampf(m_sessStickiness, 0.2f, 0.8f);
  m_faFatigue += (m_faWantFatigue - m_faFatigue) *
                 (1.0f - std::exp(-h / fatigueTau));

  // v20: smooth, band-limited hand layers. The old "no hand motion" version
  // held the exact same offset for a whole engagement (after a fixed bias),
  // which is a perfect low-noise track for an ML model. These layers are
  // slow Ornstein-Uhlenbeck wander/posture plus a few hundredths of a degree
  // of fast (but still low-pass) micro-motion, and a smooth occasional slip
  // that rises and falls once. No layer is a square wave or per-frame kick.
  auto ou = [&](float &v, float tau, float sigma) {
    const float a = std::exp(-h / std::max(0.05f, tau));
    const float drive =
        std::sqrt(std::max(0.0f, 1.0f - a * a)) * sigma * gaussRandom();
    v = a * v + drive;
  };
  ou(m_faWanderYaw, m_faWanderTau, m_faWanderSigma);
  ou(m_faWanderPitch, m_faWanderTau, m_faWanderSigma * 0.82f);
  ou(m_faPostureYaw, m_faPostureTau, m_faPostureSigma);
  ou(m_faPosturePitch, m_faPostureTau, m_faPostureSigma * 0.80f);
  ou(m_faJitYaw, m_faJitTau, m_faJitSigma);
  ou(m_faJitPitch, m_faJitTau, m_faJitSigma);
  ou(m_faGazeYaw, m_faGazeTau, m_faGazeSigmaYaw);
  ou(m_faGazePitch, m_faGazeTau, m_faGazeSigmaPitch);

  if (now >= m_faNextSlipAt) {
    const float pointAgeMs =
        m_faPointOriginMs != 0
            ? static_cast<float>(now - m_faPointOriginMs)
            : 0.0f;
    // v30: a slip is not always cosmetic. Occasionally it is a genuine
    // off-target placement: a larger horizontal error held for 160-480 ms.
    // At typical PvP range it puts the ray outside the hitbox, so a manual
    // click in that window is a natural miss rather than a guaranteed hit.
    // It only starts after the target has been tracked for a moment and is
    // mixed with frequent small readjustments.
    // v38: human tracking is not always perfectly on target. A small
    // fraction of slips is a genuine placement error held briefly, mixed
    // with smaller readjustments. Neither freezes the camera or drops the
    // target, so tracking stays smooth.
    const bool offTarget =
        settings.antiCheatMode && pointAgeMs > 850.0f &&
        randomFloat(0.0f, 1.0f) <
            clampf(m_sessOffTargetProb * (1.0f + 0.50f * farT), 0.02f, 0.20f);
    if (offTarget) {
      const float scale =
          clampf(m_sessOffTargetScale * (1.0f + 0.25f * farT), 0.65f, 1.90f);
      const float slipAmp = 1.0f + 0.30f * farT;
      const float yawSign =
          randomFloat(0.0f, 1.0f) < 0.5f ? -1.0f : 1.0f;
      const float pitchSign =
          randomFloat(0.0f, 1.0f) < 0.5f ? -1.0f : 1.0f;
      m_faSlipWantYaw =
          yawSign * randomFloat(0.8f, 1.8f) * scale * slipAmp;
      m_faSlipWantPitch =
          pitchSign * randomFloat(0.10f, 0.45f) * scale * slipAmp;
      m_faSlipStartAt = now;
      m_faSlipWantUntil = now + randomInt(100, 260);
      const float u = std::max(1.0e-4f, randomFloat(0.0f, 1.0f));
      const float gap =
          clampf((900.0f + (-std::log(u)) * 2400.0f) /
                     clampf(m_sessPauseScale, 0.75f, 1.25f) /
                     (1.0f + 0.80f * farT),
                 450.0f, 8000.0f);
      m_faNextSlipAt = m_faSlipWantUntil + static_cast<int64_t>(gap);
    } else {
      const float mag =
          randomFloat(0.30f, 0.95f) *
          clampf(0.85f + 0.20f * m_sessErrorScale, 0.75f, 1.20f) *
          (1.0f + 0.30f * farT);
      const float ang = randomFloat(0.0f, 6.2831853f);
      m_faSlipWantYaw = std::cos(ang) * mag;
      m_faSlipWantPitch = std::sin(ang) * mag * 0.55f;
      m_faSlipStartAt = now;
      m_faSlipWantUntil = now + randomInt(90, 280);
      m_faNextSlipAt = now +
                       static_cast<int64_t>(randomInt(750, 2800) /
                                            (1.0f + 0.60f * farT));
    }
  }
  float slipEnv = 0.0f;
  if (m_faSlipWantUntil > m_faSlipStartAt && now >= m_faSlipStartAt &&
      now < m_faSlipWantUntil) {
    const float t = static_cast<float>(now - m_faSlipStartAt) /
                    static_cast<float>(m_faSlipWantUntil - m_faSlipStartAt);
    const float s = std::sin(3.14159265f * clampf(t, 0.0f, 1.0f));
    slipEnv = s * s;
  }
  m_faSlipYaw = m_faSlipWantYaw * slipEnv;
  m_faSlipPitch = m_faSlipWantPitch * slipEnv;

  // v25: all hand layers are stochastic OU processes. The old fixed-frequency
  // tremor and speed sines had narrow spectral lines that survived for the
  // whole engagement; band-limited noise is both smoother and harder to model.
  ou(m_faSpeedModState, m_faSpeedModTau, m_faSpeedModSigma);
  m_faSpeedModState = clampf(m_faSpeedModState, -0.130f, 0.130f);
  ou(m_faAxisYawModState, m_faAxisYawModW, m_faAxisYawModAmp);
  ou(m_faAxisPitchModState, m_faAxisPitchModW, m_faAxisPitchModAmp);
  m_faAxisYawModState = clampf(m_faAxisYawModState, -0.120f, 0.120f);
  m_faAxisPitchModState = clampf(m_faAxisPitchModState, -0.120f, 0.120f);
  ou(m_faTremorVYaw, m_faTremorTauYaw, m_faTremorAYaw);
  ou(m_faTremorVPitch, m_faTremorTauPitch, m_faTremorAPitch);
  ou(m_faTremorModState, m_faTremorModTau, m_faTremorModSigma);
  const float tremMod = clampf(1.0f + m_faTremorModState, 0.60f, 1.42f);
  m_faTremorVYaw = clampf(m_faTremorVYaw * tremMod,
                          -m_faTremorAYaw * 2.6f,
                          m_faTremorAYaw * 2.6f);
  m_faTremorVPitch = clampf(m_faTremorVPitch * tremMod,
                            -m_faTremorAPitch * 2.6f,
                            m_faTremorAPitch * 2.6f);

  ou(m_faPointNoiseX, m_faPointNoiseTauX, m_faPointNoiseSigmaX);
  ou(m_faPointNoiseY, m_faPointNoiseTauY, m_faPointNoiseSigmaY);
  ou(m_faPointNoiseZ, m_faPointNoiseTauZ, m_faPointNoiseSigmaZ);
  m_faPointNoiseX = clampf(m_faPointNoiseX, -1.25f, 1.25f);
  m_faPointNoiseY = clampf(m_faPointNoiseY, -1.25f, 1.25f);
  m_faPointNoiseZ = clampf(m_faPointNoiseZ, -1.25f, 1.25f);

  // v26: continuous in-engagement placement evolution. A target held for a
  // long time used to keep one chest fraction, one body offset and one radius
  // until it was lost, so a long track sampled the same small region. Every
  // random interval all of them are redrawn and glide there over 0.45-1.0 s;
  // the OU parameters are redrawn too, so the next few seconds have a
  // different texture. Intervals are heavy-tailed, not a fixed timer.
  if (m_zoneActor != nullptr && m_faPointOriginMs != 0) {
    if (m_faNextPointShiftAt == 0) {
      m_faNextPointShiftAt = now + randomInt(2400, 6800);
    } else if (now >= m_faNextPointShiftAt) {
      const float travel = clampf(m_sessPointTravelScale, 0.78f, 1.28f);
      m_faPointZoneFracTarget = clampf(
          0.68f * std::exp(0.07f * gaussRandom()), 0.58f, 0.80f);
      auto drawTarget = [&](float cap) -> float {
        const float sign = randomFloat(0.0f, 1.0f) < 0.5f ? -1.0f : 1.0f;
        const float mag =
            std::min(1.0f, std::fabs(gaussRandom()) * 0.42f) * cap * travel;
        return sign * mag;
      };
      m_faPointBodyXTarget = clampf(drawTarget(0.115f), -0.135f, 0.135f);
      m_faPointBodyYTarget = clampf(drawTarget(0.032f), -0.040f, 0.040f);
      m_faPointBodyZTarget = clampf(drawTarget(0.115f), -0.135f, 0.135f);
      m_faPointRadiusXTarget = clampf(
          0.130f * std::exp(0.32f * gaussRandom()) * travel, 0.050f, 0.225f);
      m_faPointRadiusZTarget = clampf(
          0.130f * std::exp(0.32f * gaussRandom()) * travel, 0.050f, 0.225f);
      m_faPointRadiusYTarget = clampf(
          0.014f * std::exp(0.32f * gaussRandom()) * travel, 0.005f, 0.030f);
      m_faPointNoiseTauX = randomFloat(0.55f, 1.80f);
      m_faPointNoiseTauY = randomFloat(0.90f, 2.40f);
      m_faPointNoiseTauZ = randomFloat(0.55f, 1.80f);
      m_faPointNoiseSigmaX = randomFloat(0.34f, 0.62f);
      m_faPointNoiseSigmaY = randomFloat(0.18f, 0.38f);
      m_faPointNoiseSigmaZ = randomFloat(0.34f, 0.62f);
      m_faPointShiftTau = randomFloat(0.45f, 1.00f);
      const float u = std::max(1.0e-4f, randomFloat(0.0f, 1.0f));
      m_faNextPointShiftAt =
          now + static_cast<int64_t>(
                    clampf(2400.0f + (-std::log(u)) * 4800.0f, 2400.0f,
                           18000.0f));
    }
    const float pa =
        1.0f - std::exp(-h / std::max(0.10f, m_faPointShiftTau));
    m_zoneFrac += (m_faPointZoneFracTarget - m_zoneFrac) * pa;
    m_bodyOffX += (m_faPointBodyXTarget - m_bodyOffX) * pa;
    m_bodyOffY += (m_faPointBodyYTarget - m_bodyOffY) * pa;
    m_bodyOffZ += (m_faPointBodyZTarget - m_bodyOffZ) * pa;
    m_faPointRadiusX += (m_faPointRadiusXTarget - m_faPointRadiusX) * pa;
    m_faPointRadiusY += (m_faPointRadiusYTarget - m_faPointRadiusY) * pa;
    m_faPointRadiusZ += (m_faPointRadiusZTarget - m_faPointRadiusZ) * pa;
  }

  // While the local player is in the air, let the pitch aim ride slightly
  // above/below the target instead of matching its arc exactly. This is a
  // slow first-order settle, not a bounce: each jump gets a different small
  // vertical bias, and it fades smoothly after landing.
  if (settings.antiCheatMode && settings.humanize) {
    if (!m_localOnGround) {
      if (!m_faWasAirborne) {
        m_faWasAirborne = true;
        const float sign = randomFloat(0.0f, 1.0f) < 0.5f ? -1.0f : 1.0f;
        m_faAirBiasTarget = sign * randomFloat(0.22f, 0.85f);
      }
      m_faAirBiasPitch +=
          (m_faAirBiasTarget - m_faAirBiasPitch) *
          (1.0f - std::exp(-h / std::max(0.05f, m_faAirBiasTau)));
    } else {
      m_faWasAirborne = false;
      m_faAirBiasTarget = 0.0f;
      m_faAirBiasPitch += (0.0f - m_faAirBiasPitch) *
                          (1.0f - std::exp(-h / 0.17f));
    }
  } else {
    m_faWasAirborne = false;
    m_faAirBiasTarget = 0.0f;
    m_faAirBiasPitch = 0.0f;
  }

  // v30: initial placement error is transient. A flick may land off-centre
  // (or, rarely, outside the hitbox), after which the endpoint bias decays
  // and the tracking loop corrects it. The old constant per-engagement bias
  // made every shot of an engagement sit at the same offset.
  const float biasDecay =
      std::exp(-h / clampf(m_faBiasTau, 0.08f, 2.0f));
  m_faBiasYaw *= biasDecay;
  m_faBiasPitch *= biasDecay;

  offYaw = clampf(m_faBiasYaw + m_faWanderYaw + m_faPostureYaw +
                      m_faGazeYaw + m_faJitYaw + m_faSlipYaw,
                  -9.5f, 9.5f);
  offPitch = clampf(m_faBiasPitch + m_faWanderPitch + m_faPosturePitch +
                        m_faGazePitch + m_faJitPitch + m_faSlipPitch +
                        m_faAirBiasPitch,
                    -5.5f, 5.5f);
}

void AimAssist::resetHumanProfile() {
  m_noiseYaw = 0.0f;
  m_noisePitch = 0.0f;
  m_restYaw = 0.0f;
  m_restPitch = 0.0f;
  m_restTargetYaw = 0.0f;
  m_restTargetPitch = 0.0f;
  m_overYaw = 0.0f;
  m_overPitch = 0.0f;
  m_motorScale = 1.0f;
  m_nextMotorMs = 0;
  m_nextRestMs = 0;
  m_targetLockMs = 0;
  m_faTremorVYaw = 0.0f;
  m_faTremorVPitch = 0.0f;
  m_faTremorModState = 0.0f;
  m_faSpeedModState = 0.0f;
  m_faAxisYawModState = 0.0f;
  m_faAxisPitchModState = 0.0f;
  m_faGazeYaw = m_faGazePitch = 0.0f;
  m_faAirBiasPitch = 0.0f;
  m_faAirBiasTarget = 0.0f;
  m_faWasAirborne = false;
  m_faDipUntil = 0;
  m_faTrackAuth = 1.0f;
  m_faNextLapseAt = 0;
  m_faLapseUntil = 0;
  m_faLapseKeep = 0.15f;
  m_faBurstStartAt = 0;
  m_faBurstUntil = 0;
  m_faNextBurstAt = 0;
  m_faBurstDirYaw = m_faBurstDirPitch = 0.0f;
  m_faBurstPeak = 0.0f;
  m_faBiasYaw = 0.0f;
  m_faBiasPitch = 0.0f;
  // A new engagement must not inherit the previous target's angular velocity.
  m_catchupRate = 0.0f;
  m_haveTargetSample = false;
  m_smoothStep = 0.0f;
  m_reachFrames = 0;
}

void AimAssist::updateHumanProfile(const Settings &settings, float, int64_t now) {
  // Only the smooth motor-speed variation stays; all per-frame noise, rest
  // offset and overshoot were removed so the aim never trembles.
  if (now >= m_nextMotorMs) {
    const float var = clampf(settings.motorVariation, 0.0f, 0.45f);
    m_motorScale = randomFloat(1.0f - var, 1.0f + var);
    m_nextMotorMs = now + randomInt(180, 480);
  }
  m_noiseYaw = 0.0f;
  m_noisePitch = 0.0f;
  m_restYaw = 0.0f;
  m_restPitch = 0.0f;
  m_overYaw = 0.0f;
  m_overPitch = 0.0f;
}

void AimAssist::updateFatigue(const Settings &settings, int64_t now) {
  if (!settings.humanize) {
    m_fatigueScale = 1.0f;
    return;
  }
  if (m_nextFatigueMs == 0) {
    m_nextFatigueMs = now + randomInt(2500, 6000);
    m_fatigueUntilMs = 0;
  }
  if (now >= m_nextFatigueMs && now >= m_fatigueUntilMs) {
    m_fatigueScale = randomFloat(0.78f, 0.95f);
    m_fatigueUntilMs = now + randomInt(300, 900);
    m_nextFatigueMs = now + randomInt(2500, 6000);
  } else if (now >= m_fatigueUntilMs) {
    m_fatigueScale += (1.0f - m_fatigueScale) * 0.08f;
    if (m_fatigueScale > 0.999f) m_fatigueScale = 1.0f;
  }
}

// Бюджет поворота на один тик сервера (50 мс). Ограничивает то, что
// реально уйдёт в PlayerAuthInput: устойчивую скорость, прирост скорости
// между тиками и суммарную дельту. Короткий флик разрешён отдельно.
void AimAssist::applyTickBudget(float &stepYaw, float &stepPitch,
                                const Settings &settings, float) {
  const float cap = (m_flickTicksLeft > 0)
                        ? std::max(1.0f, settings.maxTickDeltaDeg)
                        : std::min(std::max(1.0f, settings.maxTickDeltaDeg),
                                   std::max(1.0f, settings.sustainedTickDeltaDeg));
  const float growth = std::max(0.0f, settings.maxTickAccelDeg);
  const float allowed = std::min(cap, std::fabs(m_prevTickDeltaDeg) + growth);

  bool clampedYaw = false;
  bool clampedPitch = false;
  auto limitAxis = [&](float &step, float accum, bool &clamped) {
    const float target = accum + step;
    if (std::fabs(target) > allowed) {
      const float limited = std::copysign(allowed, target);
      const float next = limited - accum;
      // Не разворачиваем камеру бюджетом резко в противоположную сторону,
      // но и не обнуляем шаг (обнуление даёт дрожание на высокой скорости).
      if (next * step < 0.0f) {
        step = next * 0.35f;
      } else {
        step = next;
      }
      clamped = true;
    }
  };
  limitAxis(stepYaw, m_tickAccumYaw, clampedYaw);
  limitAxis(stepPitch, m_tickAccumPitch, clampedPitch);

  // Суммарная дельта по обеим осям тоже не должна превышать бюджет.
  const float ny = m_tickAccumYaw + stepYaw;
  const float np = m_tickAccumPitch + stepPitch;
  const float mag = std::sqrt(ny * ny + np * np);
  if (mag > allowed && mag > 1e-5f) {
    const float k = allowed / mag;
    stepYaw = ny * k - m_tickAccumYaw;
    stepPitch = np * k - m_tickAccumPitch;
    clampedYaw = true;
    clampedPitch = true;
  }

  if (clampedYaw) m_velYaw *= 0.5f;
  if (clampedPitch) m_velPitch *= 0.5f;

  m_tickAccumYaw += stepYaw;
  m_tickAccumPitch += stepPitch;
}

void AimAssist::updateVerticalMotion(float feetY, int64_t now) {
  if (!m_haveEyeSample) {
    m_lastEyeY = feetY;
    m_lastEyeMs = now;
    m_haveEyeSample = true;
    m_vertVel = 0.0f;
    return;
  }
  const float dt = clampf(
      static_cast<float>(now - m_lastEyeMs) / 1000.0f, 0.001f, 0.10f);
  const float instant = (feetY - m_lastEyeY) / dt;
  m_vertVelRaw = instant;
  // Респавн/телепорт/смена измерения — сбрасываем, иначе получим ложное
  // «падение» с огромной скоростью.
  if (std::fabs(instant) > 40.0f) {
    m_vertVel = 0.0f;
    m_vertVelRaw = 0.0f;
    m_fallingSinceMs = 0;
  } else {
    const float alpha = clampf(dt / 0.07f, 0.0f, 1.0f);
    m_vertVel += (instant - m_vertVel) * alpha;
  }
  m_lastEyeY = feetY;
  m_lastEyeMs = now;
}

// Крит в Bedrock засчитывается в падении (не на земле, вертикальная
// скорость отрицательная). Ждём несколько миллисекунд непрерывного
// падения, чтобы не поймать шум на вершине прыжка.
bool AimAssist::isFallingForCrit(void *player, const Settings &settings,
                                 int64_t now) {
  if (!player) return false;
  // Vanilla crit: strictly airborne, not sprinting, descending. Do not
  // descend on a sample where the local ground flag is still set: the client
  // may lag a tick, and the server's view of the tick is what decides the
  // crit. Keep the jump input out of the check: holding jump while airborne
  // does not prevent a crit, and requiring it to be released made onlyCrit
  // stop firing for bunny-hopping players.
  if (gameecs::hasOnGround(player)) {
    m_fallingSinceMs = 0;
    return false;
  }
  gameecs::MoveInputState input{};
  if (gameecs::readMoveInput(player, input) && input.sprinting) {
    m_fallingSinceMs = 0;
    return false;
  }
  const float gate = -std::max(0.10f, settings.critMinFallSpeed);
  if (!std::isfinite(m_vertVel) || m_vertVel > gate) {
    if (!std::isfinite(m_vertVel) || m_vertVel > 0.0f) m_fallingSinceMs = 0;
    return false;
  }
  if (m_fallingSinceMs == 0) m_fallingSinceMs = now;
  // Wait at least one 20 Hz server tick after the descent starts so the
  // server has a PlayerAuthInput with airborne + non-sprinting before the
  // attack packet. Then only attack while still descending.
  const int64_t settleMs =
      std::max<int64_t>(50, settings.critSettleMs);
  return now - m_fallingSinceMs >= settleMs;
}

// ============================================================
// Вспомогательное
// ============================================================
Vec3 AimAssist::getTargetPoint(void *actor, TargetBone bone,
                               bool preferCenter) const {
  (void)preferCenter;
  Aabb bounds{};
  if (!m_bridge.getActorBounds(actor, bounds)) {
    Vec3 position{};
    m_bridge.getPosition(actor, position);
    return position;
  }
  const float height = std::max(0.1f, bounds.max.y - bounds.min.y);
  // One fixed body-part point per frame. The old "already on the hitbox ->
  // return a point on the live ray" shortcut made the goal jump between the
  // ray point (error 0) and the body point (10-20 deg) whenever the target
  // crossed the hitbox edge, which read as a teleporting crosshair. A fixed
  // bone gives the smoothing a continuous goal, like PC aimbots.
  float pointY = (bounds.min.y + bounds.max.y) *
                 (0.5f + 0.04f * (m_sessStickiness - 0.5f));
  switch (bone) {
    case TargetBone::Head:
      pointY = bounds.max.y -
               std::min(clampf(m_sessHeadInset, 0.12f, 0.32f),
                        height * clampf(m_sessHeadFrac, 0.06f, 0.18f));
      break;
    case TargetBone::UpperChest:
      pointY = bounds.min.y +
               height * clampf(m_sessUpperChestFrac, 0.76f, 0.90f);
      break;
    case TargetBone::Chest:
      pointY = bounds.min.y + height *
               ((m_zoneFrac > 0.0f)
                    ? m_zoneFrac
                    : clampf(0.795f *
                                 std::exp(0.055f * (m_sessStickiness - 0.5f)),
                             0.73f, 0.83f));
      break;
    case TargetBone::LowerChest:
      pointY = bounds.min.y +
               height * clampf(m_sessLowerChestFrac, 0.54f, 0.70f);
      break;
    case TargetBone::Legs:
      pointY = bounds.min.y +
               height * clampf(m_sessLegsFrac, 0.14f, 0.36f);
      break;
  }
  return {(bounds.min.x + bounds.max.x) * 0.5f, pointY,
          (bounds.min.z + bounds.max.z) * 0.5f};
}

Vec3 AimAssist::smoothedPoint(const Target &target,
                              const Settings &settings) {
  if (m_historyActor != target.actor) {
    m_historyActor = target.actor;
    m_targetHistory.clear();
  }

  // EMA позиции цели по времени, а не окно из N кадров: стабильно при любом FPS.
  const float lag = clampf(static_cast<float>(settings.targetSmoothFrames) / 120.0f,
                           0.0f, 0.25f);
  const float dt = clampf(m_lastDt, 0.0f, kMaxDt);
  if (m_targetHistory.empty() || dt <= 0.0f) {
    if (m_targetHistory.empty()) {
      m_targetHistory.push_back(target.point);
    } else {
      m_targetHistory.back() = target.point;
    }
  } else if (lag > 0.0001f) {
    const float alpha = 1.0f - std::exp(-dt / lag);
    Vec3 &smoothed = m_targetHistory.back();
    smoothed.x += (target.point.x - smoothed.x) * alpha;
    smoothed.y += (target.point.y - smoothed.y) * alpha;
    smoothed.z += (target.point.z - smoothed.z) * alpha;
  } else {
    m_targetHistory.back() = target.point;
  }
  return m_targetHistory.back();
}

bool AimAssist::isInvisible(void *actor) const {
  return gameecs::isInvisible(actor);
}

bool AimAssist::isSameTeam(void *, void *) const {
  // В этой версии team-оффсет не заполнен. Подставь свой team id.
  return false;
}

void AimAssist::clearTarget() {
  m_target = {};
  m_targetHistory.clear();
  m_historyActor = nullptr;
  m_stickyLeft = 0;
  m_targetGrace = 0;
  m_targetGraceDraw = 0;
  m_velYaw = 0.0f;
  m_velPitch = 0.0f;
  m_lastAimActor = nullptr;
  m_aimEngageAtMs = 0;
  m_targetLockMs = 0;
  m_serverViewSinceMs = 0;
  m_haveStableAim = false;
  m_stableAimActor = nullptr;
  m_fastStealthActor = nullptr;
  m_nextFastRestMs = 0;
  m_fastTimeScale = 1.0f;
  m_fastSpeedScale = 1.0f;
  m_fastStealthScale = 1.0f;
  m_nextFastPauseMs = 0;
  m_fastPauseUntilMs = 0;
  m_faRestUntil = 0;
  m_faResting = false;
  m_faBlinkUntil = 0;
  m_faBlinkYaw = m_faBlinkPitch = 0.0f;
  m_faBlinkWantYaw = m_faBlinkWantPitch = 0.0f;
  m_faOverYaw = m_faOverPitch = 0.0f;
  m_faOverUntil = 0;
  m_faSlipYaw = m_faSlipPitch = 0.0f;
  m_faSlipWantYaw = m_faSlipWantPitch = 0.0f;
  m_faSlipWantUntil = 0;
  m_faMouseResidYaw = m_faMouseResidPitch = 0.0f;
  m_faSaccadeActive = false;
  m_hesitateActor = nullptr;
  m_switchHesitateUntil = 0;
  m_lockReevalAt = 0;
  m_hitDepthActor = nullptr;
  m_aimPointActor = nullptr;
  m_aimPointOffset = {};
  m_nextAimPointMs = 0;
  m_pointActor = nullptr;
  m_pointPrevY = 0.0f;
  m_pointVy = 0.0f;
  m_pointPrevMs = 0;
  m_currentSwitchDelayMs = 0;
  m_zoneActor = nullptr;
  m_bodyOffActor = nullptr;
  m_bodyOffX = m_bodyOffY = m_bodyOffZ = 0.0f;
  m_faPointOriginMs = 0;
  m_faNextPointShiftAt = 0;
  m_faPointShiftTau = 0.70f;
  m_faPointZoneFracTarget = 0.68f;
  m_faPointBodyXTarget = m_faPointBodyYTarget = m_faPointBodyZTarget = 0.0f;
  m_faPointRadiusXTarget = m_faPointRadiusYTarget =
      m_faPointRadiusZTarget = 0.0f;
  for (float &v : m_faPointWX) v = 0.0f;
  for (float &v : m_faPointWZ) v = 0.0f;
  for (float &v : m_faPointPX) v = 0.0f;
  for (float &v : m_faPointPZ) v = 0.0f;
  for (float &v : m_faPointAX) v = 0.0f;
  for (float &v : m_faPointAZ) v = 0.0f;
  for (float &v : m_faPointWY) v = 0.0f;
  for (float &v : m_faPointPY) v = 0.0f;
  for (float &v : m_faPointAY) v = 0.0f;
  m_faPointRadiusX = 0.0f;
  m_faPointRadiusZ = 0.0f;
  m_faPointRadiusY = 0.0f;
  m_faCorePrevMs = 0;
  m_faCoreVelYaw = m_faCoreVelPitch = 0.0f;
  resetHumanProfile();
  // m_onTarget принадлежит триггеру: очистка цели aim assist не должна
  // гасить триггер посреди кадра.
}

void AimAssist::syncLocalFromView(void *player) {
  ViewAngles current{};
  if (!m_bridge.getViewAngles(player, current)) {
    return;
  }
  m_localPitch.store(current.pitch, std::memory_order_relaxed);
  m_localYaw.store(current.yaw, std::memory_order_relaxed);
  m_hasLocal = true;
}

void AimAssist::renderDebug() {
  // На Android нет общего draw-контекста. Отдай DebugState в Java-оверлей
  // клиента и нарисуй там. Этот метод оставлен точкой входа для твоего draw.
}

} // namespace aimbot
