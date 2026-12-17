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
#include "Offsets.hpp"
#include "CombatState.hpp"

namespace aimbot {
namespace {

constexpr const char *kTag = "AimAssist";
constexpr float kPi = 3.14159265358979323846f;
constexpr float kRadToDeg = 180.0f / kPi;
constexpr float kDegToRad = kPi / 180.0f;
constexpr float kMaxDt = 0.05f;

float clampf(float value, float minValue, float maxValue) {
  return std::max(minValue, std::min(maxValue, value));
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
  m_frameCounter = 0;
  m_lastStepYaw = 0.0f;
  m_lastStepPitch = 0.0f;
  m_lastDelta = 0.0f;
  m_lastFactor = 0.0f;
  m_deadzoneHit = false;
  m_aimEngageAtMs = 0;
  m_targetLockMs = 0;
  m_lastAimActor = nullptr;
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
  // Per-session reseed: a fixed seed gives an identical noise trace every
  // launch, which is easy for server-side ML to fingerprint.
  m_rng.seed(static_cast<std::minstd_rand::result_type>(
      std::chrono::steady_clock::now().time_since_epoch().count() ^
      reinterpret_cast<uintptr_t>(this)));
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
  if (!enabled) {
    m_onTarget.store(false, std::memory_order_release);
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
  m_settings.triggerIntervalMs = std::max(150, std::min(2000, intervalMs));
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

void AimAssist::notifyCameraLook() {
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
  if (settings.triggerBot && haveEye) {
    updateTrigger(player, settings, current, eyeNow, dt);
  } else {
    m_onTarget.store(false, std::memory_order_release);
    m_triggerActor.store(nullptr, std::memory_order_release);
    m_triggerDistance.store(0.0f, std::memory_order_relaxed);
  }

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
        "actors=%zu trigger=%d range=%.2f target=%p onTarget=%d gm=%p "
        "dt=%.4f fps=%.1f fast=%d legit=%d smooth=%.1f fastTime=%.1f "
        "maxSpeed=%.0f strength=%.0f",
        static_cast<long long>(nowMs()), player,
        static_cast<double>(current.pitch),
        static_cast<double>(current.yaw), static_cast<double>(eyeNow.x),
        static_cast<double>(eyeNow.y), static_cast<double>(eyeNow.z),
        m_actors.size(), settings.triggerBot ? 1 : 0,
        static_cast<double>(settings.triggerRange),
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
    m_zoneFrac = randomFloat(0.58f, 0.74f);
    // New engagement: start the deadzone unlatch so the first correction is
    // not swallowed by the previous target's latch.
    m_deadzoneHit = false;
    m_smoothStep = 0.0f;
  }
  Vec3 goalPoint = getTargetPoint(m_target.actor, settings.targetBone,
                                  settings.triggerBot);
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
      if (std::fabs(inst) < 30.0f) {
        m_pointVy += (inst - m_pointVy) * clampf(pdt / 0.08f, 0.0f, 1.0f);
      } else {
        m_pointVy = 0.0f;
      }
    } else {
      m_pointVy = 0.0f;
    }
    m_pointActor = m_target.actor;
    m_pointPrevMs = pointNow;
    m_pointPrevY = goalPoint.y;
    // Компенсируем ровно ту задержку, которую вносит EMA позиции
    // (targetSmoothFrames/120 c). Без сглаживания упреждение не нужно.
    const float leadT = clampf(
        static_cast<float>(settings.targetSmoothFrames) / 120.0f, 0.0f, 0.12f);
    goalPoint.y += clampf(m_pointVy * leadT, -0.12f, 0.12f);
  }
  m_target.point = goalPoint;
  const Angles latest = calculateAnglesToPoint(m_target.point);
  m_target.yaw = latest.yaw;
  m_target.pitch = latest.pitch;
  const float dxTarget = m_target.point.x - m_eye.x;
  const float dyTarget = m_target.point.y - m_eye.y;
  const float dzTarget = m_target.point.z - m_eye.z;
  m_target.distance = std::sqrt(dxTarget * dxTarget + dyTarget * dyTarget +
                                dzTarget * dzTarget);
  if (m_target.distance > settings.range + 1.5f) {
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
      // PvP: engage almost immediately. The old 45-165 ms reaction plus
      // random pauses lost the first hit of every fight.
      // Живой игрок не начинает вести цель в тот же кадр. Без этого
      // ML-модель Polar видит нулевую реакцию на каждое появление цели.
      // Треугольное распределение ближе к человеческой реакции, чем
      // равномерное: чаще ~100 мс, редко 200+ мс.
      const int reaction =
          settings.antiCheatMode
              ? 70 + randomInt(0, 55) + randomInt(0, 85)
              : randomInt(0, 25);
      m_aimEngageAtMs = aimNow + reaction;
      m_fastTimeScale = randomFloat(0.85f, 1.12f);
      m_fastSpeedScale = randomFloat(0.9f, 1.1f);
      m_fastStealthScale = randomFloat(0.65f, 1.35f);
      m_nextFastPauseMs = aimNow +
                          (settings.antiCheatMode ? randomInt(1100, 2600)
                                                  : 60000);
      m_fastPauseIsDrop = false;
      m_fastPauseUntilMs = 0;
      resetHumanProfile();
      // New fight, new small placement: a human never holds the exact same
      // spot on the hitbox. Amplitude is well under 0.2 deg, so it does not
      // change the perceived speed or add tremor.
      const float placeAmp =
          settings.antiCheatMode
              ? std::max(settings.restOffsetDeg, 0.55f)
              : settings.restOffsetDeg;
      m_placeYaw = randomFloat(-1.0f, 1.0f) * placeAmp;
      m_placePitch = randomFloat(-0.7f, 0.7f) * placeAmp;
      m_sinePhase1 = randomFloat(0.0f, 6.2831853f);
      m_sinePhase2 = randomFloat(0.0f, 6.2831853f);
      m_sineFreq1 = randomFloat(0.55f, 1.6f);
      m_sineFreq2 = randomFloat(1.2f, 2.8f);
      m_reachFrames = 0;
      m_reachStartMs = 0;
      m_reachMaxStep = 0.0f;
    }
    if (aimNow < m_aimEngageAtMs) {
      m_fastAimTurnApplied = false;
      return;
    }
    m_targetLockMs = aimNow;
    m_fastAimTurnApplied = false;
    stabilizeFastAimAngles(dt);
    updateFastAimStealth(settings, dt);
    // Slow sinusoidal sway (sub-0.1 deg) plus the per-fight placement offset.
    // It is smooth by construction, so it breaks perfect-tracking statistics
    // without introducing the high-frequency tremor of random noise.
    const float fastDt = clampf(dt, 0.001f, 0.05f);
    m_sinePhase1 += fastDt * 6.2831853f * m_sineFreq1;
    m_sinePhase2 += fastDt * 6.2831853f * m_sineFreq2;
    if (m_sinePhase1 > 6.2831853f) m_sinePhase1 -= 6.2831853f;
    if (m_sinePhase2 > 6.2831853f) m_sinePhase2 -= 6.2831853f;
    // Не нулевая ошибка сопровождения: 0.22° незаметны глазу, но ломают
    // статистику "прицел всегда точно в одной точке хитбокса".
    const float swayFloor =
        settings.antiCheatMode ? 0.22f : 0.0f;
    const float swayAmp = clampf(
        std::max(settings.trackingNoiseDeg, swayFloor), 0.0f, 0.5f);
    const float swayYaw =
        (std::sin(m_sinePhase1) + 0.5f * std::sin(m_sinePhase2)) * swayAmp;
    const float swayPitch =
        (std::sin(m_sinePhase1 * 1.13f + 1.7f) +
         0.5f * std::sin(m_sinePhase2 * 0.87f)) * swayAmp * 0.75f;
    const float aimYaw = m_target.yaw + m_placeYaw + swayYaw;
    const float aimPitch = m_target.pitch + m_placePitch + swayPitch;
    const float beforeYaw = m_localYaw.load(std::memory_order_relaxed);
    const float beforePitch = m_localPitch.load(std::memory_order_relaxed);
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
      int reactionJitter = 0;
      if (settings.reactionJitterMs > 0.0f) {
        reactionJitter =
            randomInt(0, static_cast<int>(settings.reactionJitterMs));
      }
      const float reactionFloor =
          settings.antiCheatMode ? 85.0f : 0.0f;
      m_aimEngageAtMs = aimNow +
                        static_cast<int64_t>(std::max(
                            reactionFloor, settings.reactionDelayMs)) +
                        reactionJitter +
                        (settings.antiCheatMode ? randomInt(0, 70) : 0);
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

  const Vec3 point = smoothedPoint(m_target, settings);
  Angles aim = calculateAnglesToPoint(point);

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
  const float assistFov =
      settings.killaura
          ? std::min(settings.fovDeg, settings.killauraConeDeg)
          : (settings.antiCheatMode
                 ? std::min(settings.fovDeg, settings.assistConeDeg)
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
  void *hitActor = settings.triggerBot
                       ? m_triggerActor.load(std::memory_order_acquire)
                       : nullptr;
  Target triggerTarget{};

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
    const float dx = point.x - eye.x;
    const float dy = point.y - eye.y;
    const float dz = point.z - eye.z;
    const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);

    if (distance > settings.range) continue;
    if (assistFov < 359.5f && angular > assistFov) continue;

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

    if (hitActor && actor == hitActor) {
      triggerTarget = candidate;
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
  // inside targetLockRange, keep aiming at it even if it left the FOV cone
  // (e.g. ran behind the player) and even if another actor is under the
  // crosshair. This both stops accidental target stealing and makes the
  // camera turn around when an opponent runs behind the back.
  // currentInList обязателен: если цель умерла/выгрузилась, m_target.actor —
  // висячий указатель, и readHealth() уходил в освобождённый ECS-реестр
  // (SIGSEGV ровно в момент добивания цели).
  if (settings.targetLock && m_target.valid && m_target.actor &&
      currentInList) {
    const bool playerActor = m_bridge.isPlayer(m_target.actor);
    const bool allowed =
        playerActor ? settings.targetPlayers : settings.targetMobs;
    const float lockRange = clampf(settings.targetLockRange, 3.0f, 20.0f);
    const Vec3 lockPoint =
        getTargetPoint(m_target.actor, settings.targetBone, true);
    Vec3 lockPos{};
    const bool havePos = m_bridge.getPosition(m_target.actor, lockPos);
    if (allowed && havePos) {
      const float dx = lockPoint.x - eye.x;
      const float dy = lockPoint.y - eye.y;
      const float dz = lockPoint.z - eye.z;
      const float lockDist = std::sqrt(dx * dx + dy * dy + dz * dz);
      const bool alive = gameecs::readHealth(m_target.actor) > 0.05f;
      const bool los = m_bridge.hasLineOfSight(player, eye, lockPoint);
      if (alive && lockDist <= lockRange && los) {
        const Angles a = calculateAnglesToPoint(lockPoint);
        const float ly = shortestDelta(localYaw, a.yaw);
        const float lp = a.pitch - localPitch;
        Target locked{};
        locked.actor = m_target.actor;
        locked.point = lockPoint;
        locked.distance = lockDist;
        locked.yaw = a.yaw;
        locked.pitch = a.pitch;
        locked.angle = std::sqrt(ly * ly + lp * lp);
        locked.valid = true;
        m_target = locked;
        m_target.valid = true;
        m_targetGrace = settings.targetGraceFrames;
        return;
      }
    }
  }

  Target chosen = settings.targetPriority == TargetPriority::Angle
                      ? bestAngle
                      : bestDistance;

  // Приоритет цели триггера: не даём aim assist увести прицел с хитбокса.
  const bool triggerOverride = triggerTarget.valid;
  if (triggerOverride) {
    chosen = triggerTarget;
  }

  // Target lock: удерживаем выбранную цель, пока она валидна. Быстрое
  // переключение остаётся только когда прицел стоит точно на другой цели.
  if (settings.targetLock && currentStillValid && !triggerOverride) {
    // Hard lock while the target is alive and visible. The only legitimate
    // switch is the TriggerBot ray picking a different actor (handled above),
    // or the current target becoming invalid. Angle-based switching between
    // two nearby enemies moved the goal tens of degrees and looked like a
    // teleport even when the per-frame step was small.
    chosen = current;
  }

  bool better = triggerOverride;
  bool directHit = false;
  if (!triggerOverride && currentStillValid && chosen.valid) {
    directHit = chosen.actor != current.actor && chosen.angle <= 1.5f;
    if (settings.targetPriority == TargetPriority::Angle) {
      better = directHit ||
               chosen.angle + settings.switchHysteresisDeg < current.angle;
    } else {
      better = directHit ||
               (chosen.distance + 1.0f < current.distance &&
                chosen.angle <= current.angle + 10.0f);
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
  }

  // Sticky target: пока тики не вышли, держим текущую цель, но игрок,
  // оказавшийся прямо под прицелом, перехватывает цель сразу.
  if (currentStillValid && m_stickyLeft > 0 && !better) {
    m_target = current;
    m_target.valid = true;
    m_targetGrace = settings.targetGraceFrames;
    return;
  }

  if (currentStillValid && !better) {
    m_target = current;
    m_target.valid = true;
    m_targetGrace = settings.targetGraceFrames;
    return;
  }

  if (chosen.valid) {
    const bool switched = chosen.actor != m_target.actor;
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
      m_currentSwitchDelayMs =
          std::max(25, settings.switchDelayMs + randomInt(-30, 60));
      m_aimPointActor = nullptr;
      m_nextAimPointMs = 0;
      m_serverViewSinceMs = 0;
      resetHumanProfile();
    }
    m_stickyLeft = std::max(0, settings.stickyTicks);
    m_target.valid = true;
    m_targetGrace = settings.targetGraceFrames;
  } else if (currentStillValid) {
    m_target = current;
    m_target.valid = true;
    m_targetGrace = settings.targetGraceFrames;
  } else if (m_target.valid && m_targetGrace > 0) {
    // Актёр мог выпасть из nearby-списка на кадр при проходе рядом/сзади.
    // Держим последнюю цель ещё несколько кадров, пока позиция читается.
    Vec3 stillThere{};
    if (m_bridge.getPosition(m_target.actor, stillThere)) {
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
  const float ts = static_cast<float>(now) * 0.001f;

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
    m_kaHlD0 = randomFloat(0.019f, 0.026f);
    m_kaHlKD = randomFloat(0.0020f, 0.0027f);
    m_kaHlPeakCap = randomFloat(500.0f, 760.0f);
    m_kaHlPursuitGain = randomFloat(0.68f, 0.93f);
    m_kaHlPredLead = randomFloat(0.04f, 0.14f);
    m_kaHlLatencyS = randomFloat(0.045f, 0.090f);
    m_kaHlCatchThresh = randomFloat(2.4f, 4.6f);
    m_kaHlSettleThresh = randomFloat(0.9f, 1.8f);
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
    float rt = 255.0f + 88.0f * std::log2(1.0f + ecc / 6.0f) +
               randomFloat(-35.0f, 110.0f);
    rt = clampf(rt, 255.0f, 690.0f);
    const float warm = clampf(m_humWarmup, 0.0f, 1.0f);
    const float eng = clampf(m_humEnergy, 0.6f, 1.0f);
    const float strs = clampf(m_humStress, 0.0f, 1.0f);
    const float rtMod =
        clampf(1.22f - 0.38f * warm + 0.25f * (1.0f - eng) -
                   0.20f * strs + randomFloat(-0.08f, 0.10f),
               0.62f, 1.62f);
    rt *= rtMod;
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
        m_kaHlStateUntil = now + randomInt(60, 210);
        m_kaHlMicroLeft = randomInt(0, 3);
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
      const float pmax = 135.0f * fatigueGain;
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
          m_humNextFixAt = now + randomInt(240, 900);
          if (tSpeed < 70.0f && errMag > 0.30f) {
            // Fixation drift correction: small frequent micro-saccades while
            // the target stands still.
            kaHlStartSaccade(errYaw, errPitch, randomFloat(0.5f, 0.95f), true);
          } else if (errMag > dynThresh) {
            kaHlStartSaccade(errYaw, errPitch, randomFloat(0.85f, 1.0f), true);
          } else if (now >= m_kaHlNextPauseAt &&
                     randomFloat(0.0f, 1.0f) < 0.55f) {
            m_kaHlState = 4;
            m_kaHlPauseUntil = now + randomInt(45, 120);
            m_kaHlNextPauseAt = now + randomInt(1600, 5200);
          }
        } else if (errMag > dynThresh) {
          kaHlStartSaccade(errYaw, errPitch, randomFloat(0.85f, 1.0f), true);
        } else if (now >= m_kaHlNextPauseAt &&
                   randomFloat(0.0f, 1.0f) < 0.55f) {
          m_kaHlState = 4;
          m_kaHlPauseUntil = now + randomInt(45, 120);
          m_kaHlNextPauseAt = now + randomInt(1600, 5200);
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

  m_humTremPhY += dt * m_humTremHzY * kTau;
  m_humTremPhP += dt * m_humTremHzP * kTau;
  const float tremAmpY = m_humTremAmpY *
                         (0.75f + 0.45f * stressNow +
                          0.50f * (1.0f - energyNow));
  const float tremAmpP = m_humTremAmpP *
                         (0.75f + 0.45f * stressNow +
                          0.50f * (1.0f - energyNow));
  const float tremorYaw =
      m_kaHlTremYaw + tremAmpY * std::sin(m_humTremPhY) *
                          (0.8f + 0.2f * std::sin(ts * 0.43f * kTau + 0.7f));
  const float tremorPitch =
      m_kaHlTremPitch + tremAmpP * std::sin(m_humTremPhP) *
                            (0.8f + 0.2f * std::sin(ts * 0.31f * kTau + 2.3f));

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
    constexpr float kTau = 6.2831853f;
    const float ts = static_cast<float>(now) * 0.001f;
    point.x += m_kaOrbitRadius *
               std::sin(ts * m_kaOrbitFreqX * kTau + m_kaOrbitPhaseX);
    point.y += m_kaOrbitRadius * 0.65f *
               std::cos(ts * m_kaOrbitFreqY * kTau + m_kaOrbitPhaseY);
    point.z += m_kaOrbitRadius *
               std::cos(ts * m_kaOrbitFreqZ * kTau + m_kaOrbitPhaseZ);
    point.x += clampf(m_kaPattern.velX * m_kaPattern.leadSec, -0.12f, 0.12f);
    point.z += clampf(m_kaPattern.velZ * m_kaPattern.leadSec, -0.12f, 0.12f);
  }
  return point;
}

void AimAssist::prepareKillauraTick(void *player) {
  m_kaTickRotationSaved = false;

  if (!player) return;

  const Settings settings = getSettings();
  if (!settings.killaura || !m_enabled.load(std::memory_order_acquire)) {
    if (m_kaTickSprintCaptured && m_kaTickSprintWas) {
      gameecs::setMoveSprinting(player, true);
      gameecs::setSprintingFlag(player, true);
    }
    m_kaTickSprintCaptured = false;
    m_kaTickSprintRestorePending = false;
    m_kaSprintResetTicks = 0;
    return;
  }

  // ProtoHax input_tick SprintIntent.NotSprint: two full ticks without sprint
  // before a crit. Restore on the following tick, after this tick's packet has
  // gone out, otherwise the packet would still carry sprint.
  if (m_kaTickSprintRestorePending) {
    if (m_kaTickSprintCaptured && m_kaTickSprintWas) {
      gameecs::setMoveSprinting(player, true);
      gameecs::setSprintingFlag(player, true);
    }
    m_kaTickSprintCaptured = false;
    m_kaTickSprintRestorePending = false;
  }

  if (m_kaSprintResetTicks > 0) {
    if (!m_kaTickSprintCaptured) {
      gameecs::MoveInputState input{};
      m_kaTickSprintWas =
          gameecs::readMoveInput(player, input) && input.sprinting;
      m_kaTickSprintCaptured = true;
    }
    gameecs::setMoveSprinting(player, false);
    gameecs::setSprintingFlag(player, false);
    --m_kaSprintResetTicks;
    if (m_kaSprintResetTicks == 0) {
      m_kaTickSprintRestorePending = true;
    }
  }

  // Re-assert sprint for a short window after a crit. Setting it once in the
  // attack tick is not always enough: the movement system can clear it on the
  // next tick, which looked like "sprint never comes back".
  if (m_kaSprintRestoreUntil != 0 && nowMs() < m_kaSprintRestoreUntil) {
    gameecs::setMoveSprinting(player, true);
    gameecs::setSprintingFlag(player, true);
  }

  // Script forceJump: one-tick jump pulse when a crit target is close and
  // the player is standing on the ground.
  if (m_kaJumpPulseTicks > 0) {
    gameecs::setMoveJumping(player, true);
    --m_kaJumpPulseTicks;
    if (m_kaJumpPulseTicks == 0) m_kaJumpReleasePending = true;
  } else if (m_kaJumpReleasePending) {
    gameecs::setMoveJumping(player, false);
    m_kaJumpReleasePending = false;
  }

  // Visible rotation is driven per frame by kaHumanStep(); there is no
  // silent rotation to commit before the tick or restore afterwards.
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

  // ---- Human session state: low-HP stress, energy/fatigue, warmup ----
  {
    const float dtS = clampf(dt, 0.001f, 0.05f);
    const float hpNow = gameecs::readHealth(player);
    if (hpNow > 0.5f && hpNow <= 20.5f) {
      const float targetStress =
          clampf((9.0f - hpNow) / 8.0f, 0.0f, 1.0f) * 0.85f;
      m_humStress += (targetStress - m_humStress) *
                     clampf(dtS * 2.5f, 0.0f, 1.0f);
    } else {
      m_humStress *= std::exp(-dtS * 0.8f);
    }
    if (m_kaPending.valid && m_kaPending.actor) {
      m_humLastCombatMs = now;
      m_humEnergy = std::max(0.62f, m_humEnergy - dtS * 0.0045f);
    } else if (now - m_humLastCombatMs > 2200) {
      m_humEnergy = std::min(1.0f, m_humEnergy + dtS * 0.025f);
    }
    if (now - m_humLastCombatMs > 7000) {
      m_humWarmup = std::max(0.0f, m_humWarmup - dtS * 0.08f);
    }
    Vec3 ownPos{};
    if (m_bridge.getPosition(player, ownPos)) {
      if (m_humPrevValid) {
        const float dx = ownPos.x - m_humPrevX;
        const float dz = ownPos.z - m_humPrevZ;
        const float sp = std::sqrt(dx * dx + dz * dz) / dtS;
        m_humSpeed += (clampf(sp, 0.0f, 8.0f) - m_humSpeed) *
                      clampf(dtS * 10.0f, 0.0f, 1.0f);
      }
      m_humPrevX = ownPos.x;
      m_humPrevZ = ownPos.z;
      m_humPrevValid = true;
      const float mv = clampf(m_humSpeed / 4.3f, 0.0f, 1.25f);
      const float tf = static_cast<float>(now) * 0.001f;
      m_humOwnSwayYaw =
          mv * 0.16f * std::sin(tf * 6.2831853f * 1.1f + 0.7f);
      m_humOwnSwayPitch =
          mv * 0.11f * std::sin(tf * 6.2831853f * 2.3f + 1.9f);
    } else {
      m_humPrevValid = false;
      m_humOwnSwayYaw *= 0.9f;
      m_humOwnSwayPitch *= 0.9f;
    }
  }

  // Keep target selection and pose updates at render cadence. Only the crit
  // state sampling is tied to the game's 20 Hz movement cadence; the old
  // early return here delayed target acquisition and made fast turns feel
  // like the aim was stuck on the previous target.
  const bool critDue =
      m_kaLastCritSampleMs == 0 || now - m_kaLastCritSampleMs >= 45;
  m_kaLastTickMs = now;

  if (critDue) {
    if (settings.killauraAttackHumanize) {
      m_kaBiasYaw = clampf(
          m_kaBiasYaw * 0.82f + randomFloat(-0.70f, 0.70f), -4.0f, 4.0f);
      m_kaBiasPitch = clampf(
          m_kaBiasPitch * 0.82f + randomFloat(-0.45f, 0.45f), -2.5f, 2.5f);
      // Rare visible correction/flick, like a hand readjusting.
      if (randomFloat(0.0f, 1.0f) < 0.05f) {
        m_kaBiasYaw = clampf(
            m_kaBiasYaw + randomFloat(-5.0f, 5.0f), -7.0f, 7.0f);
        m_kaBiasPitch = clampf(
            m_kaBiasPitch + randomFloat(-3.0f, 3.0f), -4.5f, 4.5f);
      }
    } else {
      m_kaBiasYaw = 0.0f;
      m_kaBiasPitch = 0.0f;
    }

    const float gj = settings.killauraAttackHumanize
                         ? settings.killauraCritGateJitter
                         : 0.0f;
    m_kaCritFallGate = clampf(
        settings.killauraCritFallGate + randomFloat(-gj, gj),
        -0.5f, -0.005f);
    m_kaCritMinFall = settings.killauraCritMinFall;
    kaUpdateCritState(player, settings, now);
  }

  if (m_kaArmed) {
    ++m_kaOffLead;
  } else if (settings.onlyCrit && !m_kaCritOnGround &&
             m_kaPending.valid && m_kaPending.actor) {
    Vec3 eye{};
    const bool haveEye = m_bridge.getEyePosition(player, eye);
    Aabb box{};
    const bool haveBox =
        m_bridge.getActorBounds(m_kaPending.actor, box);
    const bool near = haveEye && haveBox &&
                      kaReach(eye, box) <= settings.killauraDistance;
    const int lead = near ? kaCritLead(settings) : -1;
    const float room = near ? kaFallRoom(player) : 0.0f;
    if (near && lead >= 0 && lead <= 3) {
      m_kaArmed = true;
      m_kaOffLead = -1;
      aimbot::diagLog(kTag,
                      "ka arm lead=%d vy=%.3f fall=%.3f room=%.2f "
                      "sprint=%d", lead, static_cast<double>(m_kaCritMotionY),
                      static_cast<double>(m_kaCritFallDistance),
                      static_cast<double>(room), m_kaCritSprinting ? 1 : 0);
    }
  }

  // Reset the one-crit-per-airtime latch on landing, and also as soon as the
  // player starts rising again. Some builds report OnGround a tick late; the
  // ascent check keeps the next jump from being permanently blocked.
  if (m_kaCritOnGround || m_kaCritMotionY >= 0.0f) {
    m_kaCritDoneInAir = false;
    if (m_kaCritOnGround && m_kaArmed) {
      m_kaArmed = false;
      m_kaOffLead = -1;
    }
  }


  // tick: target selection.
  Vec3 eye{};
  if (!m_bridge.getEyePosition(player, eye)) {
    Vec3 pos{};
    if (!m_bridge.getPosition(player, pos)) return;
    eye = {pos.x, pos.y + 1.62f, pos.z};
  }
  m_eye = eye;
  const float curYaw = m_localYaw.load(std::memory_order_relaxed);
  if (!m_kaLastSentYawInit) {
    m_kaLastSentYaw = curYaw;
    m_kaLastSentYawInit = true;
  }

  Aabb lockedBox{};
  bool lockedValid = false;
  if (m_kaLockedTarget) {
    Aabb box{};
    if (m_bridge.getActorBounds(m_kaLockedTarget, box) &&
        gameecs::readHealth(m_kaLockedTarget) > 0.05f &&
        !Esp::instance().isFriend(m_kaLockedTarget) &&
        !(settings.antiBot && AntiBot::instance().isBot(m_kaLockedTarget)) &&
        kaReach(eye, box) <= settings.killauraLockBreakDistance) {
      lockedValid = true;
      lockedBox = box;
    } else {
      m_kaLockedTarget = nullptr;
    }
  }

  const float halfFov = settings.killauraConeDeg * 0.5f;
  const auto boxCenterYaw = [&](const Aabb &box) {
    const float cx = (box.min.x + box.max.x) * 0.5f;
    const float cz = (box.min.z + box.max.z) * 0.5f;
    return normalizeYaw(std::atan2(-(cx - eye.x), cz - eye.z) * kRadToDeg);
  };

  void *best = nullptr;
  float bestDist = 1.0e9f;
  Aabb bestBox{};
  float lockedAngle = 1.0e9f;
  if (lockedValid) {
    best = m_kaLockedTarget;
    bestDist = kaReach(eye, lockedBox);
    bestBox = lockedBox;
    lockedAngle =
        std::fabs(shortestDelta(curYaw, boxCenterYaw(lockedBox)));
  }

  // If the locked target is far off the crosshair after a fast flick, look
  // for a target that is actually in front of the player and switch to it.
  // While the lock is on-screen, keep it to avoid target ping-pong.
  const bool scanForSwitch =
      !lockedValid || lockedAngle > std::max(55.0f, halfFov + 18.0f);
  if (scanForSwitch) {
    void *alt = nullptr;
    float altDist = 1.0e9f;
    float altAngle = 1.0e9f;
    Aabb altBox{};
    for (void *actor : m_actors) {
      if (!actor || actor == player) continue;
      if (!m_bridge.isPlayer(actor)) continue;
      if (Esp::instance().isFriend(actor)) continue;
      if (settings.antiBot && AntiBot::instance().isBot(actor)) continue;
      if (gameecs::readHealth(actor) <= 0.05f) continue;
      Aabb box{};
      if (!m_bridge.getActorBounds(actor, box)) continue;
      const float d = kaReach(eye, box);
      if (d > settings.killauraTargetRange) continue;
      const float angle =
          std::fabs(shortestDelta(curYaw, boxCenterYaw(box)));
      if (angle > halfFov) continue;
      if (d < altDist) {
        altDist = d;
        alt = actor;
        altAngle = angle;
        altBox = box;
      }
    }
    if (alt && (!lockedValid || altAngle + 8.0f < lockedAngle)) {
      best = alt;
      bestDist = altDist;
      bestBox = altBox;
      m_kaLockedTarget = alt;
    }
  }
  if (best) m_kaLockedTarget = best;

  if (!best) {
    if (m_kaPending.valid && m_kaPending.actor) {
      Aabb box{};
      const bool ok = m_bridge.getActorBounds(m_kaPending.actor, box) &&
                      gameecs::readHealth(m_kaPending.actor) > 0.05f &&
                      kaReach(eye, box) <= settings.killauraLockBreakDistance;
      if (!ok) m_kaPending.valid = false;
    }
    kaHumanStep(dt, settings, player, nullptr, 0.0f, 0.0f);
    return;
  }

  // Re-seed the slow wander/orbit every few seconds. A fixed phase for a
  // whole session is a stable rotation fingerprint even if the instantaneous
  // numbers look random.
  if (m_kaNextWanderReinit == 0 || now >= m_kaNextWanderReinit) {
    m_kaWanderAmpYaw = randomFloat(0.45f, 3.20f);
    m_kaWanderAmpPitch = randomFloat(0.30f, 2.20f);
    m_kaWanderFreqYaw = randomFloat(0.22f, 1.25f);
    m_kaWanderFreqPitch = randomFloat(0.18f, 1.05f);
    m_kaWanderPhaseYaw = randomFloat(0.0f, 6.2831853f);
    m_kaWanderPhaseYaw2 = randomFloat(0.0f, 6.2831853f);
    m_kaWanderPhasePitch = randomFloat(0.0f, 6.2831853f);
    m_kaOrbitPhaseX = randomFloat(0.0f, 6.2831853f);
    m_kaOrbitPhaseY = randomFloat(0.0f, 6.2831853f);
    m_kaOrbitPhaseZ = randomFloat(0.0f, 6.2831853f);
    m_kaOrbitFreqX = randomFloat(0.20f, 1.05f);
    m_kaOrbitFreqY = randomFloat(0.15f, 0.85f);
    m_kaOrbitFreqZ = randomFloat(0.18f, 0.95f);
    m_kaOrbitRadius = randomFloat(0.012f, 0.070f);
    m_kaTurnDegPerSec = randomFloat(1050.0f, 2400.0f);
    m_kaFieldJitterScale = randomFloat(0.50f, 2.00f);
    m_kaNextWanderReinit = now + randomInt(4200, 11000);
  }

  const Vec3 centerPoint{(bestBox.min.x + bestBox.max.x) * 0.5f,
                         (bestBox.min.y + bestBox.max.y) * 0.5f,
                         (bestBox.min.z + bestBox.max.z) * 0.5f};
  // Visible mode: the tracked point wanders slowly over the body (head /
  // upper chest, a little left/right of centre) instead of pinning the exact
  // geometric centre. This keeps the crosshair alive on a still target and
  // distributes hit vectors across the real hitbox instead of a single spot.
  Vec3 aimPoint = centerPoint;
  if (settings.killauraAttackHumanize) {
    const float bx = bestBox.max.x - bestBox.min.x;
    const float by = bestBox.max.y - bestBox.min.y;
    const float bz = bestBox.max.z - bestBox.min.z;
    const float tsec = static_cast<float>(now) * 0.001f;
    const float ox = std::sin(tsec * 0.62f + m_kaWanderPhaseYaw) * 0.10f +
                     std::sin(tsec * 0.23f + m_kaOrbitPhaseX) * 0.05f;
    const float oz = std::sin(tsec * 0.55f + m_kaWanderPhasePitch) * 0.10f +
                     std::sin(tsec * 0.29f + m_kaOrbitPhaseZ) * 0.05f;
    const float hf = 0.46f + 0.10f * std::sin(tsec * 0.41f + m_kaOrbitPhaseY);
    aimPoint.x = centerPoint.x + clampf(ox, -0.14f, 0.14f) * bx;
    aimPoint.z = centerPoint.z + clampf(oz, -0.14f, 0.14f) * bz;
    aimPoint.y = clampf(bestBox.min.y + by * hf,
                        bestBox.min.y + 0.08f, bestBox.max.y - 0.06f);
  }
  m_eye = eye;
  const Angles aim = calculateAnglesToPoint(aimPoint);
  const float targetYaw =
      normalizeYaw(m_kaLastSentYaw + shortestDelta(m_kaLastSentYaw, aim.yaw));
  const float targetPitch = aim.pitch;

  // Killaura20 forceJump: only Smart/OnlyCrit needs it, full killaura reach,
  // and never while in water/ladder.
  {
    const bool wantJump =
        settings.killauraAutoJump && settings.onlyCrit && m_kaCritOnGround &&
        !m_kaCritInWater && !m_kaCritOnLadder && m_humConsecutiveCrits < 2 &&
        bestDist <= settings.killauraDistance &&
        now >= m_kaJumpCooldownUntil && m_kaJumpPulseTicks == 0;
    if (wantJump) {
      if (m_humNextJumpTryAt == 0) {
        m_humNextJumpTryAt = now + randomInt(60, 210);
      } else if (now >= m_humNextJumpTryAt &&
                 randomFloat(0.0f, 1.0f) < 0.72f) {
        m_kaJumpPulseTicks = 1;
        m_humNextJumpTryAt = 0;
        m_kaJumpCooldownUntil =
            now + m_kaJumpCooldownBaseMs +
            static_cast<int64_t>(randomFloat(
                0.0f, static_cast<float>(m_kaJumpCooldownJitterMs)));
      }
    } else if (!wantJump) {
      m_humNextJumpTryAt = 0;
    }
  }

  if (m_kaPending.actor != best) {
    m_kaMissRolled = false;
    m_kaMissThisAttempt = false;
    m_kaFreshHitValid = false;
    m_kaFreshHitActor = nullptr;
    m_kaHitOffsetValid = false;
  }
  m_kaPending.actor = best;
  m_kaPending.aimPoint = aimPoint;
  m_kaPending.centerPoint = centerPoint;
  m_kaPending.yaw = targetYaw;
  m_kaPending.pitch = targetPitch;
  m_kaPending.valid = true;

  // Steer the real visible view toward the humanized aim point. The outgoing
  // packets carry this rotation as-is: no packet rewriting, no silent aim,
  // no applyTurnDelta.
  kaHumanStep(dt, settings, player, best, targetYaw, targetPitch);
}

bool AimAssist::handleKillauraPacket(void *packet) {
  if (!packet) return false;
  const Settings settings = getSettings();
  if (!settings.killaura ||
      !m_enabled.load(std::memory_order_acquire)) {
    return false;
  }

  auto *rot = reinterpret_cast<float *>(
      static_cast<char *>(packet) + offsets::kPlayerAuthInputRot);

  // Rotation the game itself had built into this packet (and therefore the
  // basis its movement vectors were computed with). Kept so the substituted
  // visible rotation can be carried consistently into every other rotation
  // field of the same packet.
  const float pktYawBefore = rot[1];

  // Substitute the outgoing rotation with the exact visible human rotation.
  // Even if the game's camera/input code wrote a different value into the
  // packet, the server now receives the rotation that is rendered and that
  // all movement input was computed with (no silent desync).
  if (m_kaLastSentYawInit && std::isfinite(m_kaLastSentYaw) &&
      std::isfinite(m_kaLastSentPitch)) {
    rot[0] = m_kaLastSentPitch;
    rot[1] = m_kaLastSentYaw;
  }
  // Keep every rotation field in the auth input coherent with the visible
  // view: head yaw, interaction rotation and the camera orientation vector.
  // Leaving them on the old angle while rot says the new one is an
  // instant, trivially detectable internal inconsistency (and makes the
  // server validate the attack against a stale interaction direction).
  {
    const float viewPitch = rot[0];
    const float viewYaw = rot[1];
    constexpr float kDegToRadPkt = 3.14159265358979323846f / 180.0f;
    *reinterpret_cast<float *>(static_cast<char *>(packet) +
                               offsets::kPlayerAuthInputYHeadRot) = viewYaw;
    auto *interact = reinterpret_cast<float *>(
        static_cast<char *>(packet) +
        offsets::kPlayerAuthInputInteractRotation);
    interact[0] = viewPitch;
    interact[1] = viewYaw;
    const float yawRad = viewYaw * kDegToRadPkt;
    const float pitchRad = viewPitch * kDegToRadPkt;
    const float cosPitch = std::cos(pitchRad);
    auto *camera = reinterpret_cast<float *>(
        static_cast<char *>(packet) +
        offsets::kPlayerAuthInputCameraOrientation);
    camera[0] = -std::sin(yawRad) * cosPitch;
    camera[1] = -std::sin(pitchRad);
    camera[2] = std::cos(yawRad) * cosPitch;
    // If the packet originally carried a different yaw (the game computed
    // movement/world intent before the latest visible frame), rotate the
    // horizontal move vectors by the same delta. World-space intent is
    // preserved, so server movement matches the client simulation even
    // though the reported look direction now points at the humanized aim.
    if (std::isfinite(pktYawBefore)) {
      float yawDelta = std::fmod(pktYawBefore - viewYaw + 180.0f, 360.0f);
      if (yawDelta < 0.0f) yawDelta += 360.0f;
      yawDelta -= 180.0f;
      if (std::fabs(yawDelta) > 0.35f) {
        const float d = yawDelta * kDegToRadPkt;
        const float c = std::cos(d);
        const float sn = std::sin(d);
        const uintptr_t moveOffsets[] = {
            offsets::kPlayerAuthInputMove,
            offsets::kPlayerAuthInputRawMoveVector,
            offsets::kPlayerAuthInputAnalogMoveVector};
        for (uintptr_t off : moveOffsets) {
          auto *v =
              reinterpret_cast<float *>(static_cast<char *>(packet) + off);
          const float x = v[0];
          const float z = v[1];
          v[0] = x * c - z * sn;
          v[1] = x * sn + z * c;
        }
      }
    }
  }
  // Remember the exact rotation that leaves the client in this packet, plus
  // the previous packet's rotation (the server may still be on it when the
  // attack transaction is processed).
  const float prevYaw = m_kaSentYaw.load(std::memory_order_relaxed);
  const float prevPitch = m_kaSentPitch.load(std::memory_order_relaxed);
  const int64_t prevAt = m_kaSentAt.load(std::memory_order_relaxed);
  m_kaPrevSentYaw.store(prevYaw, std::memory_order_relaxed);
  m_kaPrevSentPitch.store(prevPitch, std::memory_order_relaxed);
  m_kaPrevSentAt.store(prevAt, std::memory_order_relaxed);
  m_kaSentYaw.store(rot[1], std::memory_order_relaxed);
  m_kaSentPitch.store(rot[0], std::memory_order_relaxed);
  m_kaSentAt.store(nowMs(), std::memory_order_relaxed);

  // Keep sprint off for a short server-visible window around the crit hit.
  if (settings.onlyCrit && nowMs() < m_kaSprintPacketSuppressUntil) {
    auto *bits = reinterpret_cast<uint64_t *>(
        static_cast<char *>(packet) + offsets::kPlayerAuthInputInputData);
    bits[4 >> 6] &= ~(1ULL << (4 & 63));   // SPRINT_DOWN
    bits[20 >> 6] &= ~(1ULL << (20 & 63)); // SPRINTING
    bits[25 >> 6] &= ~(1ULL << (25 & 63)); // START_SPRINTING
    bits[26 >> 6] |= 1ULL << (26 & 63);    // STOP_SPRINTING
  }

  // Rotation/input fields are now kept coherent with the visible view; this
  // hook validates the hit against that exact rotation and queues the attack.
  if (!m_kaPending.valid || !m_kaPending.actor) return true;

  void *player = m_bridge.getLocalPlayer();
  if (!player) return true;
  const int64_t now = nowMs();
  void *target = m_kaPending.actor;

  Aabb box{};
  if (!m_bridge.getActorBounds(target, box) ||
      gameecs::readHealth(target) <= 0.05f ||
      Esp::instance().isFriend(target) ||
      (settings.antiBot && AntiBot::instance().isBot(target))) {
    m_kaPending.valid = false;
    return true;
  }

  Vec3 eye{};
  if (!m_bridge.getEyePosition(player, eye)) {
    Vec3 pos{};
    if (!m_bridge.getPosition(player, pos)) return true;
    eye = {pos.x, pos.y + 1.62f, pos.z};
  }
  m_eye = eye;
  m_kaLastPacketMs = now;

  const float viewPitch = rot[0];
  const float viewYaw = rot[1];
  if (!std::isfinite(viewPitch) || !std::isfinite(viewYaw)) return true;

  const float maxReach =
      settings.antiCheatMode ? std::min(settings.killauraDistance, 3.0f)
                             : settings.killauraDistance;
  const float distNow = kaReach(eye, box);
  if (distNow > maxReach + 0.3f) return true;

  const bool landed = gameecs::hasOnGround(player);
  if (landed) {
    m_kaCritDoneInAir = false;
    m_kaCritFireAt = 0;
    m_kaHoldScheduled = false;
    m_kaAttackHoldUntil = 0;
    m_kaMissRolled = false;
    m_kaMissThisAttempt = false;
    if (m_kaArmed) {
      m_kaArmed = false;
      m_kaOffLead = -1;
    }
  }

  bool tryCrit = settings.onlyCrit;
  if (settings.onlyCrit) {
    // One crit per airtime, hit early in the fall.
    if (!kaCritReady(settings) || landed || m_kaCritDoneInAir) return true;
    const float room = m_kaGroundValid ? kaFallRoom(player) : 99.0f;
    if (m_kaCritFireAt == 0) {
      m_kaCritFireAt = now + randomInt(0, 55);
    }
    if (room >= 0.60f && now < m_kaCritFireAt) return true;
    const bool earlyFall = !m_kaGroundValid || room >= 0.40f;
    if (!earlyFall) {
      if (now < m_kaNextCritAt) return true;
      if (m_kaGroundValid && room < 0.30f) return true;
    }
    // Real players do not land every single jump-crit. After two crits in a
    // row, and on ~28% of the other swings, mistime the sprint reset and
    // deliver a normal hit instead.
    if (m_humConsecutiveCrits >= 2 || randomFloat(0.0f, 1.0f) < 0.28f) {
      tryCrit = false;
      if (now < m_kaNextAtkAt) return true;
    }
  } else {
    if (now < m_kaNextAtkAt) return true;
  }

  // Click model: queue a swing whenever the human click timer fires and the
  // target is in reach. Whether it lands is decided at execution time on the
  // exact rotation the server received; otherwise it becomes a real empty
  // swing (whiff), which produces a natural swing/hit ratio instead of
  // attacking only on perfectly aligned ticks.
  {
    std::lock_guard<std::mutex> lock(m_kaAttackMutex);
    if (m_kaAttackRequest.actor && now - m_kaAttackRequest.atMs < 60) {
      return true;
    }
    if (tryCrit) {
      auto *bits = reinterpret_cast<uint64_t *>(
          static_cast<char *>(packet) + offsets::kPlayerAuthInputInputData);
      auto clearBit = [bits](int bit) {
        bits[bit >> 6] &= ~(1ULL << (bit & 63));
      };
      clearBit(4);   // SPRINT_DOWN
      clearBit(20);  // SPRINTING
      clearBit(25);  // START_SPRINTING
      bits[26 >> 6] |= 1ULL << (26 & 63); // STOP_SPRINTING
    } else {
      m_kaNextAtkAt = now + randomInt(25, 50);
    }
    m_kaAttackRequest.actor = target;
    m_kaAttackRequest.player = player;
    m_kaAttackRequest.hit = m_kaPending.centerPoint;
    m_kaAttackRequest.yaw = viewYaw;
    m_kaAttackRequest.pitch = viewPitch;
    m_kaAttackRequest.atMs = now;
    m_kaAttackRequest.crit = tryCrit;
    m_kaAttackRequest.delayTicks = 0;
    m_kaAttackRequest.whiff = false;
    if (tryCrit) {
      m_kaSprintPacketSuppressUntil =
          now + static_cast<int64_t>(randomFloat(65.0f, 110.0f));
    }
    m_kaHoldScheduled = false;
    m_kaAttackHoldUntil = 0;
    m_kaAimOffsetUntil = 0;
    m_kaFreshHitValid = false;
    m_kaFreshHitActor = nullptr;
    m_kaMissRolled = false;
    m_kaMissThisAttempt = false;
    m_kaDecoyPending = 0;
    m_kaNextDecoyAt = 0;
  }
  return true;
}

void AimAssist::processKillauraAttack() {
  KaAttackRequest request;
  {
    std::lock_guard<std::mutex> lock(m_kaAttackMutex);
    request = m_kaAttackRequest;
    m_kaAttackRequest = {};
  }
  if (!request.actor) return;

  const int64_t now = nowMs();
  const Settings settings = getSettings();
  if (!settings.killaura) return;

  if (now - request.atMs > 150) {
    m_kaNextAtkAt = 0;
    return;
  }

  void *player = m_bridge.getLocalPlayer();
  if (!player) return;
  if (request.player != player || request.actor == player) {
    m_kaNextAtkAt = 0;
    return;
  }

  auto deferSwing = [&](int loMs, int hiMs) {
    m_kaNextAtkAt = now + randomInt(loMs, hiMs);
  };

  const bool isPlayer = m_bridge.isPlayer(request.actor);
  const bool live = m_bridge.isActorLive(request.actor);
  const float health = gameecs::readHealth(request.actor);
  if (!isPlayer || !live || health <= 0.05f ||
      Esp::instance().isFriend(request.actor) ||
      (settings.antiBot && AntiBot::instance().isBot(request.actor))) {
    if (m_kaPending.actor == request.actor) m_kaPending.valid = false;
    if (m_kaLockedTarget == request.actor) m_kaLockedTarget = nullptr;
    deferSwing(120, 340);
    return;
  }

  Aabb box{};
  if (!m_bridge.getActorBounds(request.actor, box)) {
    if (m_kaPending.actor == request.actor) m_kaPending.valid = false;
    deferSwing(120, 320);
    return;
  }

  Vec3 eye{};
  if (!m_bridge.getEyePosition(player, eye)) {
    Vec3 pos{};
    if (!m_bridge.getPosition(player, pos)) return;
    eye = {pos.x, pos.y + 1.62f, pos.z};
  }
  const float maxReach =
      settings.antiCheatMode ? std::min(settings.killauraDistance, 3.0f)
                             : settings.killauraDistance;
  const float hitDistance = kaReach(eye, box);
  if (hitDistance > maxReach) {
    deferSwing(90, 260);
    return;
  }

  // Roll the next human click interval before the swing so a whiff still
  // consumes the interval exactly like a real click does.
  {
    if (settings.onlyCrit) {
      m_kaNextAtkAt =
          now + static_cast<int64_t>(randomFloat(340.0f, 680.0f));
    } else {
      const float cpsLo = clampf(settings.killauraCpsMin, 1.0f, 15.0f);
      const float cpsHi = clampf(settings.killauraCpsMax, cpsLo, 20.0f);
      const float stress = clampf(m_humStress, 0.0f, 1.0f);
      const float energy = clampf(m_humEnergy, 0.6f, 1.0f);
      float cps = randomFloat(cpsLo, cpsHi);
      cps *= (1.0f + 0.16f * stress) * (0.86f + 0.14f * energy);
      cps = clampf(cps, 1.0f, 20.0f);
      float interval = 1000.0f / cps;
      if (m_humBurstLeft > 0 && now < m_humBurstUntil) {
        --m_humBurstLeft;
        interval = m_humBurstIntervalMs * randomFloat(0.88f, 1.10f);
      } else if (randomFloat(0.0f, 1.0f) < 0.28f) {
        m_humBurstLeft = randomInt(1, 4);
        m_humBurstIntervalMs =
            1000.0f / clampf(cpsHi * randomFloat(1.0f, 1.12f), 1.0f, 20.0f);
        m_humBurstUntil =
            now + static_cast<int64_t>(m_humBurstIntervalMs *
                                       static_cast<float>(m_humBurstLeft + 1) *
                                       1.35f);
        interval *= randomFloat(0.90f, 1.05f);
      } else {
        interval *= randomFloat(0.90f, 1.16f);
        if (randomFloat(0.0f, 1.0f) < 0.09f) {
          interval += randomFloat(120.0f, 420.0f);
        }
        if (randomFloat(0.0f, 1.0f) < 0.06f) interval *= 0.55f;
      }
      m_kaNextAtkAt =
          now + static_cast<int64_t>(std::max(interval, 55.0f));
    }
  }

  // The hit must lie on the exact rotation the server last received.
  const float sentYaw = m_kaSentYaw.load(std::memory_order_relaxed);
  const float sentPitch = m_kaSentPitch.load(std::memory_order_relaxed);
  const int64_t sentAt = m_kaSentAt.load(std::memory_order_relaxed);
  bool canHit = std::isfinite(sentYaw) && std::isfinite(sentPitch) &&
                sentAt != 0 && now - sentAt <= 250;

  // Strict: the ray must intersect the REAL hitbox (no expand). An expanded
  // hitbox produces a hit vector that is not on the sent rotation ray, which
  // is exactly what hit-validation anticheats flag.
  const float hitExpand = 0.0f;
  const float execWallExpand = 0.02f;

  if (canHit &&
      kaRayAabb(eye, sentYaw, sentPitch, box, hitExpand) >= 1.0e8f) {
    canHit = false;
  }
  // If the rotation moved fast between the last two packets, the server may
  // still hold the previous rotation when the attack arrives; require that
  // rotation to hit as well so the hit is valid regardless of packet order.
  if (canHit) {
    const float prevYaw = m_kaPrevSentYaw.load(std::memory_order_relaxed);
    const float prevPitch = m_kaPrevSentPitch.load(std::memory_order_relaxed);
    const int64_t prevAt = m_kaPrevSentAt.load(std::memory_order_relaxed);
    if (prevAt != 0 && now - prevAt <= 450 && std::isfinite(prevYaw) &&
        std::isfinite(prevPitch)) {
      const float dyaw = std::fabs(shortestDelta(prevYaw, sentYaw));
      const float dpitch = std::fabs(sentPitch - prevPitch);
      // A hit on a big-turn tick is both where turn checks fire and where
      // packet-order ambiguity makes the server validate against the old
      // angle. Never click while the crosshair is still sweeping.
      if (dyaw + dpitch > 14.0f) canHit = false;
      if (canHit && dyaw + dpitch > 0.35f &&
          kaRayAabb(eye, prevYaw, prevPitch, box, 0.0f) >= 1.0e8f) {
        canHit = false;
      }
    }
  }
  // Do not click mid-flick: a human clicks on a steady crosshair, and a
  // stationary rotation also removes any packet-order ambiguity.
  {
    const float angSpeed =
        std::sqrt(m_kaHlYawVel * m_kaHlYawVel +
                  m_kaHlPitchVel * m_kaHlPitchVel);
    if (angSpeed > 200.0f) canHit = false;
  }
  if (canHit &&
      kaWallBeforeHit(player, eye, sentYaw, sentPitch, box, execWallExpand)) {
    canHit = false;
  }
  if (request.crit &&
      (gameecs::hasOnGround(player) || m_kaCritMotionY >= 0.0f)) {
    canHit = false;
  }

  // Ordinary human misclicks: a small share of swings land on empty air even
  // when the ray is on the box, plus a forced one after a long clean streak
  // so accuracy never looks like a perfect 100% pattern.
  bool humanMiss = false;
  if (canHit) {
    const float missChance =
        0.035f + 0.025f * clampf(m_humStress, 0.0f, 1.0f);
    if (m_kaHitsSinceMiss >= m_kaMissForceAfter ||
        randomFloat(0.0f, 1.0f) < missChance) {
      canHit = false;
      humanMiss = true;
    }
  }

  if (!canHit) {
    // Real empty swing: animation only, no attack transaction, no damage.
    // This is what a human looks like clicking during a flick, a target
    // switch, or when the enemy slips out of the crosshair.
    if (humanMiss) {
      m_kaHitsSinceMiss = 0;
      m_kaMissForceAfter = 22 + randomInt(0, 38);
    }
    if (request.crit) {
      m_kaCritFireAt = now + randomInt(70, 160);
      m_kaNextCritAt = now + randomInt(80, 190);
    }
    const bool swung = m_bridge.swingHand();
    m_humClickKickYaw += randomFloat(-0.32f, 0.32f);
    m_humClickKickPitch += randomFloat(-0.24f, 0.24f);
    static std::atomic<int> s_whiffLog{0};
    if (swung && s_whiffLog.fetch_add(1, std::memory_order_relaxed) < 8) {
      aimbot::diagLog(kTag, "ka whiff dist=%.2f",
                      static_cast<double>(hitDistance));
    }
    return;
  }

  Vec3 hitPoint = request.hit;
  {
    const float tIn = kaRayAabb(eye, sentYaw, sentPitch, box, 0.0f);
    if (tIn < 1.0e8f) {
      const float yr = sentYaw * kDegToRad;
      const float pr = sentPitch * kDegToRad;
      const float cp = std::cos(pr);
      const float dir[3] = {-std::sin(yr) * cp, -std::sin(pr),
                            std::cos(yr) * cp};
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
      float tMid = tIn + 0.05f;
      if (tOut > tIn && tOut < 1.0e8f) {
        const float depth = std::min(tOut - tIn, 1.2f);
        // Vary the hit point along the ray chord instead of always taking the
        // midpoint, so the client-side hit vector is not a constant geometric
        // signature while still lying exactly on the sent rotation ray.
        tMid = tIn + depth * randomFloat(0.25f, 0.75f);
      }
      hitPoint.x = clampf(eye.x + dir[0] * tMid, box.min.x, box.max.x);
      hitPoint.y = clampf(eye.y + dir[1] * tMid, box.min.y, box.max.y);
      hitPoint.z = clampf(eye.z + dir[2] * tMid, box.min.z, box.max.z);
    }
  }

  bool sprintWasOn = false;
  if (request.crit) {
    gameecs::MoveInputState input{};
    sprintWasOn =
        (gameecs::readMoveInput(player, input) && input.sprinting) ||
        m_kaCritSprinting;
    gameecs::setMoveSprinting(player, false);
    gameecs::setSprintingFlag(player, false);
  }

  const bool attacked = m_bridge.attackActor(request.actor, hitPoint);

  if (request.crit && sprintWasOn) {
    gameecs::setMoveSprinting(player, true);
    gameecs::setSprintingFlag(player, true);
    m_kaSprintRestoreUntil =
        now + static_cast<int64_t>(randomFloat(180.0f, 300.0f));
  }

  if (!attacked) {
    deferSwing(80, 200);
    return;
  }

  m_humWarmup = std::min(1.0f, m_humWarmup + 0.12f);
  m_humClickKickYaw += randomFloat(-0.42f, 0.42f);
  m_humClickKickPitch += randomFloat(-0.32f, 0.32f);

  aimbot::diagLog(
      kTag, "ka hit vy=%.3f fall=%.3f room=%.2f dist=%.2f crit=%d sprint=%d",
      static_cast<double>(m_kaCritMotionY),
      static_cast<double>(m_kaCritFallDistance),
      static_cast<double>(kaFallRoom(player)),
      static_cast<double>(hitDistance), request.crit ? 1 : 0,
      sprintWasOn ? 1 : 0);

  ++m_kaHitsSinceMiss;
  if (request.crit) {
    ++m_humConsecutiveCrits;
    m_kaLastCritAt = now;
    m_kaMissRolled = false;
    m_kaMissThisAttempt = false;
    m_kaCritWindowBaseMs =
        440 + static_cast<int64_t>(randomFloat(0.0f, 130.0f));
    m_kaCritWindowJitterMs =
        65 + static_cast<int64_t>(randomFloat(0.0f, 170.0f));
    m_kaJumpCooldownBaseMs =
        245 + static_cast<int64_t>(randomFloat(0.0f, 150.0f));
    m_kaJumpCooldownJitterMs =
        45 + static_cast<int64_t>(randomFloat(0.0f, 190.0f));
    m_kaMissChance = randomFloat(1.0f, 5.0f);
    m_kaMissForceAfter = 22 + randomInt(0, 38);
    m_kaNextCritAt =
        now + m_kaCritWindowBaseMs +
        static_cast<int64_t>(randomFloat(
            0.0f, static_cast<float>(m_kaCritWindowJitterMs)));
    m_kaArmed = false;
    m_kaOffLead = -1;
    m_kaCritDoneInAir = true;
  } else {
    m_humConsecutiveCrits = 0;
  }
}

void AimAssist::updateTrigger(void *player, const Settings &settings,
                              const ViewAngles &view, const Vec3 &eye,
                              float dt) {
  (void)dt;
  if (!player || !settings.triggerBot) {
    m_triggerActor.store(nullptr, std::memory_order_release);
    m_triggerDistance.store(0.0f, std::memory_order_relaxed);
    m_onTarget.store(false, std::memory_order_release);
    return;
  }

  const Vec3 dir = directionFromAngles(view);
  // В anti-cheat профиле не выходим за ванильный reach (3 блока от глаз).
  const float reach =
      clampf(settings.triggerRange, 2.0f,
             settings.antiCheatMode ? 3.0f : 5.0f);
  const float tolerance = clampf(settings.triggerBoxTolerance, 0.0f, 0.25f);

  void *bestActor = nullptr;
  float bestDistance = reach + tolerance;

  int tested = 0;
  int skippedBounds = 0;
  float minAngle = 1e9f;

  for (void *actor : m_actors) {
    if (!actor || actor == player) continue;
    // Whichever hitbox the crosshair is actually on gets hit.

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

    Aabb bounds{};
    if (!m_bridge.getActorBounds(actor, bounds)) {
      ++skippedBounds;
      continue;
    }

    {
      const Vec3 center{(bounds.min.x + bounds.max.x) * 0.5f,
                        (bounds.min.y + bounds.max.y) * 0.5f,
                        (bounds.min.z + bounds.max.z) * 0.5f};
      const float dx = center.x - eye.x;
      const float dy = center.y - eye.y;
      const float dz = center.z - eye.z;
      const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
      if (len > 1e-4f) {
        const float dot =
            clampf((dir.x * dx + dir.y * dy + dir.z * dz) / len, -1.0f, 1.0f);
        minAngle = std::min(minAngle, std::acos(dot) * kRadToDeg);
      }
    }
    ++tested;

    // Normal trigger bot: only the real hitbox plus a small interpolation
    // tolerance is attackable. No angular expansion, no silent aim.
    // Vertical padding is larger and grows while either side is airborne:
    // a jump moves the client box ~0.2-0.4 blocks between 20 Hz positions,
    // so a 0.10 m pad simply missed the whole fall. The attack point is
    // clamped into the real box below, so this never becomes an overreach.
    const float baseTolY = std::max(tolerance, 0.06f);
    const bool airborneTarget = !gameecs::hasOnGround(actor);
    const bool airborneSelf = player && !gameecs::hasOnGround(player);
    const float tolY = baseTolY +
                       ((airborneTarget || airborneSelf) ? 0.22f : 0.10f);
    Aabb padded = bounds;
    padded.min.x -= tolerance;
    padded.min.z -= tolerance;
    padded.max.x += tolerance;
    padded.max.z += tolerance;
    padded.min.y -= tolY;
    padded.max.y += tolY;

    float hit = 0.0f;
    if (!rayIntersectsAabb(eye, dir, padded, bestDistance, hit)) continue;
    if (hit >= bestDistance) continue;
    bestDistance = hit;
    bestActor = actor;
  }

  // Точка входа луча в (padded) хитбокс — достаточный пробник стены.
  // Проверяем до публикации m_triggerActor, иначе AimAssist получил бы
  // приоритет на цель, которую запрещено бить.
  if (bestActor) {
    const Vec3 wallProbe{eye.x + dir.x * bestDistance,
                         eye.y + dir.y * bestDistance,
                         eye.z + dir.z * bestDistance};
    if (!m_bridge.hasLineOfSight(player, eye, wallProbe)) {
      bestActor = nullptr;
      bestDistance = reach + tolerance;
    }
  }

  const int64_t now = monotonicMs();

  static uint64_t s_triggerLog = 0;
  if ((++s_triggerLog % 180) == 1) {
    const bool onGround = player && gameecs::hasOnGround(player);
    const long long fallMs = m_fallingSinceMs != 0
                                 ? static_cast<long long>(now - m_fallingSinceMs)
                                 : -1;
    const long long nextIn = m_nextAttackAtMs > now
                                 ? static_cast<long long>(m_nextAttackAtMs - now)
                                 : 0;
    const long long sinceMs = m_triggerSinceMs != 0
                                  ? static_cast<long long>(now - m_triggerSinceMs)
                                  : -1;
    aimbot::diagLog(
        kTag,
        "trigger actors=%zu tested=%d noBounds=%d minAng=%.1f "
        "best=%p bestDist=%.2f reach=%.2f vv=%.2f ground=%d "
        "fallMs=%lld since=%lld delay=%d nextIn=%lld onlyCrit=%d fast=%d",
        m_actors.size(), tested, skippedBounds,
        static_cast<double>(minAngle),
        bestActor, static_cast<double>(bestDistance),
        static_cast<double>(reach), static_cast<double>(m_vertVel),
        onGround ? 1 : 0, fallMs, sinceMs, m_triggerDelayForTargetMs,
        nextIn, settings.onlyCrit ? 1 : 0, settings.fastAim ? 1 : 0);
  }

  m_triggerActor.store(bestActor, std::memory_order_release);
  m_triggerDistance.store(bestActor ? bestDistance : 0.0f,
                          std::memory_order_relaxed);
  m_onTarget.store(bestActor != nullptr, std::memory_order_release);

  if (!bestActor) {
    // One dropped frame (target bobbing between 20 Hz positions, or the
    // crosshair clipping the box edge for a single frame) must not restart
    // the reaction delay. Keep the acquisition timer for a short grace.
    if (m_triggerSinceActor != nullptr &&
        now - m_triggerLastSeenMs > 120) {
      m_triggerSinceActor = nullptr;
      m_triggerSinceMs = 0;
    }
    return;
  }
  m_triggerLastSeenMs = now;

  // Атака выполняется прямо здесь, на игровом потоке: тот же путь, что у
  // внутренних читов (Killaura/Aura) — GameMode::attack, без инъекции
  // касаний и без участия UI-потока.
  if (settings.onlyCrit) {
    // Keep the server-side sprint state clear for the whole fall, not just
    // on the attack frame: the attack packet is processed before the next
    // auth input, so the previous ticks must already be non-sprinting.
    // This starts at the beginning of the descent, before the crit settle
    // window, so the server has a non-sprint tick by the time we attack.
    const float critGate = -std::max(0.10f, settings.critMinFallSpeed);
    const bool descending =
        player && m_vertVel <= critGate;
    if (descending) {
      if (m_fallingSinceMs == 0) m_fallingSinceMs = now;
      combatstate::suppressSprint(150);
      gameecs::setMoveSprinting(player, false);
      gameecs::setSprintingFlag(player, false);
    }
  }

  if (m_triggerSinceActor != bestActor) {
    m_triggerSinceActor = bestActor;
    m_triggerSinceMs = now;
    // Реакция на новую цель — со случайным разбросом, а не константа.
    m_triggerDelayForTargetMs = settings.triggerDelayMs;
    const int jitter = std::max(0, settings.triggerDelayJitterMs);
    if (jitter > 0) {
      m_triggerDelayForTargetMs += randomInt(0, jitter);
    }
    if (settings.killaura) {
      m_triggerDelayForTargetMs =
          std::max(m_triggerDelayForTargetMs,
                   static_cast<int>(settings.killauraReactionMs));
    }
    // Мгновенная атака на первое появление цели — сильнейший признак
    // triggerbot/ML. Даже при сохранённом конфиге delay=0 держим
    // человеческое время реакции; для крита окно падения короче.
    if (settings.antiCheatMode && !settings.killaura) {
      int floorMs =
          settings.onlyCrit
              ? 35 + randomInt(0, 20) + randomInt(0, 35)
              : 90 + randomInt(0, 35) + randomInt(0, 80);
      // Редкая «задумчивость» перед первым ударом ломает фиксированную
      // реакцию, которую ML использует как признак.
      if (!settings.onlyCrit && randomFloat(0.0f, 1.0f) < 0.18f) {
        floorMs += randomInt(80, 260);
      }
      m_triggerDelayForTargetMs =
          std::max(m_triggerDelayForTargetMs, floorMs);
    }
    m_triggerDelayForTargetMs =
        std::max(0, std::min(400, m_triggerDelayForTargetMs));
  }
  // В режиме only crit окно падения короткое: не тратим его на задержку
  // реакции вообще — только на тик-синхронизацию ниже.
  const int64_t effectiveDelay =
      settings.onlyCrit
          ? (settings.antiCheatMode ? 20
                                    : 0)
          : static_cast<int64_t>(m_triggerDelayForTargetMs);
  if (now - m_triggerSinceMs < effectiveDelay) return;
  if (m_nextAttackAtMs != 0 && now < m_nextAttackAtMs) return;

  // Не бьём в кадре быстрого довода. Polar/ML смотрят не только на угол
  // прицела, но и на угловую скорость в момент удара: удар на 20-30°/тик
  // выглядит как killaura даже при идеальном попадании.
  if (settings.antiCheatMode) {
    // A 14 deg/tick cap blocked hits during the aim-assist approach itself
    // (the camera legitimately turns 20-25 deg/tick on a fast flick).
    // Не бьём на быстром доводе: rotation-check в момент удара видит
    // нечеловеческую угловую скорость даже при попадании в хитбокс.
    const float attackSpeedLimit =
        std::max(20.0f, settings.sustainedTickDeltaDeg);
    if (m_prevTickDeltaDeg > attackSpeedLimit) {
      m_nextAttackAtMs = now + 45;
      return;
    }
  }

  // Не бьём сразу после смены цели (короткий анти-дребезг, не 120 мс) и
  // иногда «промахиваемся» (не жмём).
  if (settings.humanize && !settings.onlyCrit) {
    if (m_lastSwitchMs != 0 && now - m_lastSwitchMs < 35) return;
    // Даже при skip_chance=0 в anti-cheat профиле иногда не жмём.
    // 100% попаданий на каждом окне — статистический признак бота.
    const float missChance =
        std::max(settings.attackMissChance,
                 settings.antiCheatMode ? 0.035f : 0.0f);
    if (missChance > 0.0f && randomFloat(0.0f, 1.0f) < missChance) {
      m_nextAttackAtMs = now + randomInt(90, 260);
      return;
    }
  }

  Vec3 hitPoint{};
  hitPoint.x = eye.x + dir.x * bestDistance;
  hitPoint.y = eye.y + dir.y * bestDistance;
  hitPoint.z = eye.z + dir.z * bestDistance;
  if (settings.randomAimPoint) {
    hitPoint = randomHitPoint(bestActor, hitPoint);
  }

  // Pull the attack point a few centimetres inside the hitbox. A ray that
  // only clips the side of the client AABB otherwise lands outside the
  // server's slightly different (interpolated) box and the hit is dropped.
  {
    Aabb box{};
    if (m_bridge.getActorBounds(bestActor, box)) {
      const float mx = std::min(0.09f, (box.max.x - box.min.x) * 0.30f);
      const float my = std::min(0.09f, (box.max.y - box.min.y) * 0.20f);
      const float mz = std::min(0.09f, (box.max.z - box.min.z) * 0.30f);
      hitPoint.x = clampf(hitPoint.x, box.min.x + mx, box.max.x - mx);
      hitPoint.y = clampf(hitPoint.y, box.min.y + my, box.max.y - my);
      hitPoint.z = clampf(hitPoint.z, box.min.z + mz, box.max.z - mz);
    }
  }

  // Never send an attack through a wall: the server rejects it (and
  // anti-cheat treats it as a reach/through-wall hit). The ray test only
  // knows actor boxes, not blocks.
  // Never attack through a wall, даже если пользователь выключил
  // visibleCheck. Это и сетевой reject, и прямой reach/through-wall маркер.
  if (!m_bridge.hasLineOfSight(player, eye, hitPoint)) {
    m_nextAttackAtMs = now + randomInt(45, 110);
    return;
  }

  // Главная сетевая проверка: бьём только если ротация, которую сервер
  // уже получил на последнем тике 20 Гц, тоже смотрит на точку удара.
  // Иначе Java-античит (Polar/GhostAC) сравнивает удар со старой
  // ротацией и видит «удар смотря в сторону».
  if (settings.serverViewGuard && m_haveTickSample) {
    const int64_t netAgeMs = now - m_lastNetTickMs;
    if (netAgeMs >= 0 && netAgeMs <= 150) {
      ViewAngles netView{};
      netView.pitch = m_networkPitch.load(std::memory_order_relaxed);
      netView.yaw = m_networkYaw.load(std::memory_order_relaxed);
      const Vec3 netDir = directionFromAngles(netView);
      const float hx = hitPoint.x - eye.x;
      const float hy = hitPoint.y - eye.y;
      const float hz = hitPoint.z - eye.z;
      const float hlen = std::sqrt(hx * hx + hy * hy + hz * hz);
      float netAngle = 180.0f;
      if (hlen > 1e-4f) {
        const float dot = clampf(
            (netDir.x * hx + netDir.y * hy + netDir.z * hz) / hlen, -1.0f,
            1.0f);
        netAngle = std::acos(dot) * kRadToDeg;
      }
      float guardTolerance = settings.serverViewToleranceDeg;
      if (settings.onlyCrit) {
        // Vertical movement widens the error between the last 20 Hz auth
        // rotation and the hit point; crits are impossible without it.
        guardTolerance = std::max(guardTolerance, 18.0f);
      } else {
        // The old 4 deg cap blocked most attacks while the camera tracked a
        // strafing player: the network sample is up to 50 ms old. 8 deg is
        // still tight enough that the hit looks aligned server-side.
        guardTolerance = std::max(guardTolerance, 8.0f);
      }
      if (netAngle > guardTolerance) {
        m_serverViewSinceMs = 0;
        m_nextAttackAtMs = now + 30;
        static uint64_t s_guardLog = 0;
        if ((++s_guardLog % 200) == 1) {
          aimbot::diagLog(
              kTag,
              "trigger guard: server view off by %.2f deg (tol %.1f), "
              "age=%lldms",
              static_cast<double>(netAngle),
              static_cast<double>(guardTolerance),
              static_cast<long long>(netAgeMs));
        }
        return;
      }
    }
  }

  // Only crit: удар только в падении после прыжка. На земле/в подъёме
  // атака не отправляется, поэтому каждый удар идёт критом.
  if (settings.onlyCrit && !isFallingForCrit(settings, now)) {
    return;
  }

  // The server validates the hit against the rotation/state in the latest
  // PlayerAuthInput. Fire shortly AFTER a 20 Hz tick (0-45 ms) so that the
  // sample is fresh: this is what makes the server-view guard pass during
  // real PvP flicks instead of dropping the hit.
  if (m_haveTickSample) {
    const int64_t tickAge = now - m_lastNetTickMs;
    if (tickAge < 0 || tickAge > 45) {
      m_nextAttackAtMs = now + 5;
      return;
    }
  }

  {
    static uint64_t s_fireLog = 0;
    const uint64_t n = ++s_fireLog;
    if (n <= 5 || (n % 50) == 0) {
      aimbot::diagLog(kTag,
                      "trigger fire #%llu actor=%p dist=%.2f gm=%p "
                      "camAng=%.1f vv=%.2f ground=%d fallMs=%lld tickAge=%lld "
                      "onlyCrit=%d",
                      static_cast<unsigned long long>(n), bestActor,
                      static_cast<double>(bestDistance),
                      m_bridge.getGameMode(),
                      static_cast<double>(minAngle),
                      static_cast<double>(m_vertVel),
                      (player && gameecs::hasOnGround(player)) ? 1 : 0,
                      m_fallingSinceMs != 0
                          ? static_cast<long long>(now - m_fallingSinceMs)
                          : -1LL,
                      m_haveTickSample
                          ? static_cast<long long>(now - m_lastNetTickMs)
                          : -1LL,
                      settings.onlyCrit ? 1 : 0);
    }
  }
  // Only criticals need the server-side sprint state cleared. Doing it on
  // every attack silently cancelled the player's sprint and made running
  // fights feel like the trigger stopped working; normal sprint hits are
  // valid vanilla behavior.
  if (settings.onlyCrit) {
    combatstate::suppressSprint(120);
    if (player) {
      gameecs::setMoveSprinting(player, false);
      gameecs::setSprintingFlag(player, false);
    }
  }

  // Сервер проверяет reach по hit point, а не по центру AABB.
  if (settings.antiCheatMode) {
    const float hx = hitPoint.x - eye.x;
    const float hy = hitPoint.y - eye.y;
    const float hz = hitPoint.z - eye.z;
    if (std::sqrt(hx * hx + hy * hy + hz * hz) > 3.05f) {
      m_nextAttackAtMs = now + randomInt(70, 160);
      return;
    }
  }

  // Удар всегда нативный: GameMode::attack гарантирует попадание.
  // Touch/клик отправляется дополнительно как input-чек для сервера,
  // но не может блокировать удар.
  bool attacked = m_bridge.attackActor(bestActor, hitPoint);
  if (attacked) {
    if (m_externalAttack.load(std::memory_order_acquire) &&
        !m_externalTapInFlight.load(std::memory_order_acquire)) {
      m_externalTapAtMs.store(now, std::memory_order_relaxed);
      m_externalTapInFlight.store(true, std::memory_order_release);
      m_tapRequests.fetch_add(1, std::memory_order_release);
    }
    // Target ESP появляется только на факте удара TriggerBot.
    Esp::instance().markTargetEspHit(bestActor);
    // Анимация взмаха применяется только к удару TriggerBot.
    m_bridge.armSwing();
    // Bedrock gives the victim a 10-tick (500 ms) damage-immunity window.
    // Attacking every 220 ms (the old default) meant every second packet was
    // discarded and crit windows were wasted. Never schedule inside the
    // window; a tiny positive jitter avoids a perfectly periodic packet.
    int64_t next =
        now + std::max<int64_t>(settings.triggerIntervalMs, 500);
    // Two-tier interval jitter: mostly a tight 0-28 ms, sometimes a longer
    // 30-70 ms gap. A constant cadence is one of the easiest ML features.
    const int maxJitter =
        std::min(160, std::max(60, settings.attackIntervalJitterMs));
    const float rhythm = randomFloat(0.0f, 1.0f);
    const int jitter = rhythm < 0.62f
                           ? randomInt(0, 45)
                           : (rhythm < 0.90f ? randomInt(50, maxJitter)
                                             : randomInt(140, 320));
    next += jitter;
    // Редкий «сбитый ритм»: человек не бьёт по секундомеру.
    if (settings.antiCheatMode && randomFloat(0.0f, 1.0f) < 0.10f) {
      next += randomInt(150, 420);
    }
    m_nextAttackAtMs = std::max(now + 80, next);
  } else {
    // GameMode ещё не готов (меню/загрузка) — не долбим каждый кадр.
    m_nextAttackAtMs = now + 100;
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
  const Settings current = getSettings();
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

  if (err > 6.0f) {
    // Большой скачок точки — обычно интерполяция 20 Гц. В anti-cheat
    // профиле не телепортируем стабильную точку: даём ей догнать цель
    // ограниченным шагом, иначе получается снап-трекинг.
    if (current.antiCheatMode) {
      const float maxJump = clampf(dt, 0.0f, 0.05f) * 90.0f;
      const float step = std::min(err, maxJump);
      m_stableAimYaw = normalizeYaw(
          m_stableAimYaw + errYaw * (step / err));
      m_stableAimPitch = clampf(
          m_stableAimPitch + errPitch * (step / err), -89.9f, 89.9f);
    } else {
      m_stableAimYaw = m_target.yaw;
      m_stableAimPitch = m_target.pitch;
    }
    return;
  }

  // Малые дрожания сглаживаем, заметное движение цели пропускаем без
  // задержки: alpha растёт до 1 уже на 0.6°, поэтому скорость флика не
  // меняется. Базовый коэффициент снижен с 55 до 20 рад/с: точка цели
  // приходит из интерполированного 20 Гц хитбокса, и её шаги были видны
  // как остаточный микро-тремор.
  const float baseAlpha = 1.0f - std::exp(
      -clampf(dt, 0.0f, 0.05f) *
      (current.antiCheatMode ? 12.0f : 20.0f));
  const float motion = clampf(err / 0.6f, 0.0f, 1.0f);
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

  const int64_t now = nowMs();
  if (m_nextFastPauseMs == 0) {
    m_nextFastPauseMs = now + randomInt(900, 2200);
  }
  // Короткая (50-140 мс) потеря точности — естественная микрокоррекция
  // человека. Она не выключает доводку, а замедляет её, поэтому удар всё
  // равно остаётся возможен, но скорость трекинга непостоянна.
  if (now >= m_nextFastPauseMs && now >= m_fastPauseUntilMs) {
    // 78% — микрокоррекция со снижением скорости, 22% — короткая полная
    // потеря цели, как у живой руки при резкой смене направления.
    m_fastPauseIsDrop = randomFloat(0.0f, 1.0f) < 0.22f;
    m_fastPauseUntilMs =
        now + (m_fastPauseIsDrop ? randomInt(90, 190)
                                 : randomInt(45, 120));
    m_nextFastPauseMs = m_fastPauseUntilMs + randomInt(1400, 4200);
  }
  const float target =
      now < m_fastPauseUntilMs ? (m_fastPauseIsDrop ? 0.0f : 0.16f) : 1.0f;
  const float alpha =
      1.0f - std::exp(-clampf(dt, 0.0f, 0.05f) * 7.0f);
  m_fastStealthScale += (target - m_fastStealthScale) * alpha;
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

    const float speedCeiling = settings.antiCheatMode ? 700.0f : 4000.0f;
    const float maxSpeed =
        clampf(settings.fastAimMaxSpeed * strengthScale * m_fastSpeedScale *
                   m_motorScale * m_fastStealthScale,
               260.0f, speedCeiling);

    // Hard ceiling on how much the view may move in ONE rendered frame.
    // Exponential smoothing alone still produces a large first step when the
    // game runs at 15-30 FPS, which read as mini teleports. A degree-based
    // cap keeps motion continuous at any frame rate; the ceiling is higher
    // for large corrections so a PvP flick still snaps in ~100-200 ms.
    // PC-cheat feel: a fast flick that still interpolates every frame. The
    // cap grows with dt so the angular speed stays similar at any FPS, but it
    // never exceeds ~10-12 deg/frame - the range where a 30-60 FPS camera
    // reads as motion, not as a teleport. Large errors get a small bonus and
    // the exponential tail settles the last degrees smoothly.
    const float frameCap =
        clampf(300.0f * fastDt, 6.0f, 13.0f) +
        3.5f * clampf((errMag - 10.0f) / 50.0f, 0.0f, 1.0f);

    float stepYaw;
    float stepPitch;
    if (settings.legit) {
      // Smooth approach instead of the old rate-limited variant that moved
      // stepLen = errMag for every error below maxSpeed * dt. That consumed
      // the whole remaining error in a single frame, which read as a camera
      // teleport whenever the crosshair was outside the hitbox.
      //
      // ~50 ms time constant: the exponential tail settles quickly, while
      // the per-frame cap above keeps the initial flick continuous.
      const float tauMs =
          clampf(std::max(settings.fastAimTimeMs * 1.5f, 45.0f),
                 40.0f, 120.0f);
      const float smoothAlpha =
          1.0f - std::exp(-fastDt * 1000.0f / tauMs);
      const float distanceEase =
          0.70f + 0.30f * clampf(errMag / 6.0f, 0.0f, 1.0f);
      float stepLen = errMag * smoothAlpha * distanceEase;

      // Feed-forward of the target's own angular velocity so strafing targets
      // are not trailed. It must not use a sample from a different actor:
      // a target switch would inject a huge fake velocity and snap the view.
      if (m_haveTargetSample) {
        const float targetRate =
            (std::fabs(shortestDelta(m_lastTargetYaw, targetYaw)) +
             std::fabs(targetPitch - m_lastTargetPitch)) /
            std::max(fastDt, 1e-3f);
        m_catchupRate += (targetRate - m_catchupRate) *
                         (1.0f - std::exp(-fastDt / 0.12f));
        // В anti-cheat профиле не предсказываем движение цели: идеальная
        // компенсация страйфа — один из главных признаков aimbot для ML.
        const float feedForward = settings.antiCheatMode ? 0.06f : 0.35f;
        stepLen += clampf(m_catchupRate, 0.0f, 600.0f) * fastDt *
                   feedForward;
      } else {
        m_catchupRate = 0.0f;
      }
      stepLen = std::min(stepLen, maxSpeed * fastDt);
      stepLen = std::min(stepLen, frameCap);
      // Jerk limit: the per-frame step ramps toward its target instead of
      // starting/stopping instantly. This is what makes the flick read as a
      // continuous mouse motion rather than a series of snap frames.
      const float velAlpha =
          1.0f - std::exp(-fastDt / 0.020f);
      m_smoothStep += (stepLen - m_smoothStep) * velAlpha;
      m_smoothStep = std::min(m_smoothStep, frameCap);
      stepLen = std::min(m_smoothStep, errMag);
      // Deadzone with hysteresis: stop chasing the last tenth of a degree,
      // and do NOT resume until the error clearly exceeds it again. Without
      // the latch, head bob / 20 Hz box steps push the error in and out of a
      // fixed deadzone, which is exactly the visible crosshair tremor.
      // Слишком узкий deadzone = идеальная привязка к центру. В anti-cheat
      // профиле намеренно оставляем человеческий промах 0.3-0.9 градуса.
      const float dzEnter = settings.antiCheatMode ? 0.30f : 0.12f;
      const float dzExit = settings.antiCheatMode ? 0.90f : 0.45f;
      if (m_deadzoneHit ? errMag > dzExit : errMag < dzEnter) {
        m_deadzoneHit = !m_deadzoneHit;
      }
      if (m_deadzoneHit) {
        m_smoothStep = 0.0f;
        stepLen = 0.0f;
      }
      stepYaw = errMag > 1e-6f ? errYaw * (stepLen / errMag) : errYaw;
      stepPitch = errMag > 1e-6f ? errPitch * (stepLen / errMag) : errPitch;
    } else {
      stepYaw = errYaw * alpha;
      stepPitch = errPitch * alpha;
      const float maxStep = std::min(maxSpeed * fastDt, frameCap);
      const float stepMag =
          std::sqrt(stepYaw * stepYaw + stepPitch * stepPitch);
      if (stepMag > maxStep && stepMag > 1e-6f) {
        const float scale = maxStep / stepMag;
        stepYaw *= scale;
        stepPitch *= scale;
      }
    }
    m_lastTargetYaw = targetYaw;
    m_lastTargetPitch = targetPitch;
    m_haveTargetSample = true;
    if (errMag < 0.01f) {
      const float residual = settings.antiCheatMode ? 0.65f : 1.0f;
      stepYaw = errYaw * residual;
      stepPitch = errPitch * residual;
    }

    // Ограничение именно на серверный тик 20 Гц. Обычное сопровождение
    // сюда не упирается, а длинные снапы Polar/ML видят как rotation-check.
    if (settings.antiCheatMode) {
      const float tickCap =
          clampf(settings.maxTickDeltaDeg, 12.0f,
                 settings.antiCheatMode ? 36.0f : 60.0f);
      float ny = m_tickAccumYaw + stepYaw;
      float np = m_tickAccumPitch + stepPitch;
      const float mag = std::sqrt(ny * ny + np * np);
      if (mag > tickCap && mag > 1e-5f) {
        const float k = tickCap / mag;
        ny *= k;
        np *= k;
        stepYaw = ny - m_tickAccumYaw;
        stepPitch = np - m_tickAccumPitch;
      }
      m_tickAccumYaw += stepYaw;
      m_tickAccumPitch += stepPitch;
    }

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
  const float maxStep = std::min(
      settings.maxDegPerSecond * (0.5f + 0.5f * strengthScale) * m_motorScale * h,
      frameCap);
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
bool AimAssist::isFallingForCrit(const Settings &settings, int64_t now) {
  void *player = m_bridge.getLocalPlayer();
  if (!player) return false;
  // Vanilla crit: airborne and descending. Holding the jump button while
  // already airborne does NOT prevent a crit, so never disqualify on the
  // jump input alone — doing so made onlyCrit silently stop firing for
  // players who bunny-hop with the button held.
  const float gate = -std::max(0.10f, settings.critMinFallSpeed);
  // The on-ground component can lag one tick on some builds; do not let a
  // stale `true` suppress crits forever. Only a grounded AND non-descending
  // player is disqualified.
  if (gameecs::hasOnGround(player) && m_vertVel > gate) {
    m_fallingSinceMs = 0;
    return false;
  }
  // Clearly rising means a new jump (or jump boost): restart the timer.
  // Small wobble around the apex must NOT restart it, otherwise the settle
  // window keeps resetting and the attack lands late in the fall.
  if (m_vertVel > 0.6f) {
    m_fallingSinceMs = 0;
    return false;
  }
  if (m_vertVel <= gate && m_fallingSinceMs == 0) {
    m_fallingSinceMs = now;
  }
  if (m_fallingSinceMs == 0) return false;
  // Wait at least one 20 Hz tick after the descent starts so the server has
  // already received a PlayerAuthInput with "airborne, falling, not
  // sprinting". Then only attack while vv is still negative: at the apex
  // noise the server may see the player as rising and refuse the crit.
  const int64_t settleMs =
      static_cast<int64_t>(std::max(0, settings.critSettleMs));
  // Require a clear descent (not just "vaguely negative"): at the apex the
  // server may still treat the player as rising and refuse the crit.
  return m_vertVel <= gate && now - m_fallingSinceMs >= settleMs;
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
  float pointY = (bounds.min.y + bounds.max.y) * 0.5f;
  switch (bone) {
    case TargetBone::Head:
      pointY = bounds.max.y - std::min(0.22f, height * 0.12f);
      break;
    case TargetBone::UpperChest:
      // Just below eye level.
      pointY = bounds.min.y + height * 0.84f;
      break;
    case TargetBone::Chest:
      // Зона середины/верха груди, стабильная на цель (0.66 fallback).
      pointY = bounds.min.y + height *
               (m_zoneFrac > 0.0f ? m_zoneFrac : 0.66f);
      break;
    case TargetBone::LowerChest:
      pointY = bounds.min.y + height * 0.62f;
      break;
    case TargetBone::Legs:
      pointY = bounds.min.y + height * 0.26f;
      break;
  }
  return {(bounds.min.x + bounds.max.x) * 0.5f, pointY,
          (bounds.min.z + bounds.max.z) * 0.5f};
}

Vec3 AimAssist::jitteredAimPoint(void *actor, const Vec3 &base,
                                 TargetBone bone) {
  const int64_t now = nowMs();
  if (actor != m_aimPointActor || now >= m_nextAimPointMs) {
    m_aimPointActor = actor;
    const bool head = bone == TargetBone::Head;
    const float horizontal = head ? 0.0016f : 0.0026f;
    const float vertical = head ? 0.0012f : 0.0022f;
    m_aimPointOffset.x = randomFloat(-horizontal, horizontal);
    m_aimPointOffset.y = randomFloat(-vertical, vertical);
    m_aimPointOffset.z = randomFloat(-horizontal, horizontal);
    m_nextAimPointMs = now + randomInt(2500, 5000);
  }

  Aabb bounds{};
  if (!m_bridge.getActorBounds(actor, bounds)) return base;

  Vec3 point{base.x + m_aimPointOffset.x,
             base.y + m_aimPointOffset.y,
             base.z + m_aimPointOffset.z};
  const float marginX = std::min(0.08f, (bounds.max.x - bounds.min.x) * 0.2f);
  const float marginY = std::min(0.08f, (bounds.max.y - bounds.min.y) * 0.2f);
  const float marginZ = std::min(0.08f, (bounds.max.z - bounds.min.z) * 0.2f);
  point.x = clampf(point.x, bounds.min.x + marginX, bounds.max.x - marginX);
  point.y = clampf(point.y, bounds.min.y + marginY, bounds.max.y - marginY);
  point.z = clampf(point.z, bounds.min.z + marginZ, bounds.max.z - marginZ);
  return point;
}

Vec3 AimAssist::randomHitPoint(void *actor, const Vec3 &hitPoint) {
  Aabb bounds{};
  if (!m_bridge.getActorBounds(actor, bounds)) return hitPoint;

  const float marginX = std::min(0.05f, (bounds.max.x - bounds.min.x) * 0.15f);
  const float marginY = std::min(0.05f, (bounds.max.y - bounds.min.y) * 0.15f);
  const float marginZ = std::min(0.05f, (bounds.max.z - bounds.min.z) * 0.15f);
  Vec3 point{hitPoint.x + randomFloat(-0.05f, 0.05f),
             hitPoint.y + randomFloat(-0.06f, 0.06f),
             hitPoint.z + randomFloat(-0.05f, 0.05f)};
  point.x = clampf(point.x, bounds.min.x + marginX, bounds.max.x - marginX);
  point.y = clampf(point.y, bounds.min.y + marginY, bounds.max.y - marginY);
  point.z = clampf(point.z, bounds.min.z + marginZ, bounds.max.z - marginZ);
  return point;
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
  m_aimPointActor = nullptr;
  m_aimPointOffset = {};
  m_nextAimPointMs = 0;
  m_pointActor = nullptr;
  m_pointPrevY = 0.0f;
  m_pointVy = 0.0f;
  m_pointPrevMs = 0;
  m_currentSwitchDelayMs = 0;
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
