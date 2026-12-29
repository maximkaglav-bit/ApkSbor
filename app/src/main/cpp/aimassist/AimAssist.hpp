#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <random>
#include <unordered_set>
#include <vector>

#include "ClientBridge.hpp"
#include "ModuleBase.hpp"

namespace aimbot {

struct Angles {
  float pitch = 0.0f;
  float yaw = 0.0f;
};

enum class ActivationMode : int {
  Always = 0,
  Key = 1,
  Attack = 2,
};

enum class TargetPriority : int {
  Angle = 0,
  Distance = 1,
};

enum class TargetBone : int {
  Head = 0,
  Chest = 1,
  Legs = 2,
  // Верх груди / шея: между грудью и головой. Компромисс, когда грудь
  // слишком «центровая», а голова уводит прицел слишком высоко.
  UpperChest = 3,
  // Чуть ниже груди: между грудью и животом, ниже линии сосков.
  LowerChest = 4,
};

struct Settings {
  bool enabled = false;

  ActivationMode activationMode = ActivationMode::Always;
  int activationKey = 0;

  float fovDeg = 360.0f;
  float range = 8.0f;
  float smoothingSpeed = 60.0f;
  float maxDegPerSecond = 2200.0f;
  float maxAccelDegPerSecond2 = 12000.0f;
  float deadzoneDeg = 0.0f;
  float fullSpeedRangeDeg = 60.0f;

  TargetPriority targetPriority = TargetPriority::Angle;
  TargetBone targetBone = TargetBone::Chest;

  int stickyTicks = 0;
  // Target lock: держим одну цель, пока она жива и в радиусе. Переключение
  // только если прицел стоит точно на другой цели.
  bool targetLock = true;
  // Keep the current engagement until it dies, is no longer visible, or
  // leaves this radius. Prevents the assist from jumping to another player
  // (and from freezing when the locked target runs behind the camera).
  float targetLockRange = 7.0f;
  // Fast aim: довод по экспоненте за fastAimTimeMs, без шума/overshoot/
  // deadzone/бюджета. Всегда ближайшая цель и lock до смерти/выхода из range.
  bool fastAim = true;
  float fastAimTimeMs = 35.0f;
  float fastAimMaxSpeed = 2600.0f;
  float switchHysteresisDeg = 0.4f;
  // EMA-лаг позиции цели (в кадрах при 120 Гц). Даёт «догоняющее» наведение,
  // как у живой руки, вместо мгновенной привязки к центру хитбокса.
  int targetSmoothFrames = 0;
  int targetGraceFrames = 6;

  float randomJitterDeg = 0.0f;
  int randomJitterIntervalMs = 150;

  bool visibleCheck = true;
  bool ignoreInvisible = false;
  bool teamCheck = false;
  bool targetPlayers = true;
  bool targetMobs = true;
  // TriggerBot фильтры отдельные от aim assist: в UI это независимые
  // переключатели, и раньше они перезаписывали друг друга в общем Settings
  // (кто последний применил настройки — тот и выигрывал цель).
  bool triggerTargetPlayers = true;
  bool triggerTargetMobs = true;
  bool debugOverlay = false;
  bool freezeNetwork = false;
  // Синхронизация body yaw на сетевом тике. По умолчанию выключена:
  // applyTurnDelta уже двигает view, а лишняя запись компонента даёт дрожание.
  bool syncBodyYaw = false;

  // Совместимость с текущим UI клиента.
  bool legit = true;
  float strength = 100.0f;
  bool triggerBot = false;
  int triggerDelayMs = 25;
  // Legacy timing field; v9 schedules attacks solely from CPS 1..20.
  int triggerIntervalMs = 0;
  // v9: exact TriggerBot cadence range 1..20 CPS, no artificial floor.
  int triggerCpsMin = 10;
  int triggerCpsMax = 12;
  bool triggerRandomize = true;
  bool triggerAutoJump = false;

  // Триггер работает по пересечению луча прицела с хитбоксом, а не по
  // углу до цели aim assist. Дальность — до поверхности хитбокса.
  // Ванильный предел атаки в Bedrock — 3.0 блока от глаз.
  float triggerRange = 3.0f;
  // Допуск по хитбоксу: компенсирует интерполяцию позиции между тиками
  // и расхождение клиент/сервер. Больше 0.1 уже похоже на reach-хак.
  float triggerBoxTolerance = 0.04f;

  // ------------------------------------------------------------
  // Humanization / устойчивость к серверным анти-читам
  // (Polar ML, FairPlay, GhostAC/NovaAC, Geyser-прокси и т.п.)
  // ------------------------------------------------------------
  // Реакция перед началом доводки: живой игрок не начинает вести цель
  // в тот же кадр, в котором она появилась.
  bool humanize = true;
  float reactionDelayMs = 15.0f;
  float reactionJitterMs = 25.0f;
  // Дополнительный вклад в шум сопровождения (0 — только trackingNoiseDeg).
  float aimTremorDeg = 0.0f;
  // Верхний предел поворота за один серверный тик (50 мс). Защита от
  // «телепорт-снапов», которые ловят rotation-check'и.
  float maxTickDeltaDeg = 48.0f;

  // ------------------------------------------------------------
  // Anti-cheat профиль (включён по умолчанию)
  // ------------------------------------------------------------
  // Жёсткий конус захвата. Даже если FOV выставлен в 360, assist не
  // разворачивается на цель за спиной: снапы на 90-180° — главный маркер
  // aim-эвристик.
  bool antiCheatMode = true;
  float assistConeDeg = 90.0f;
  // Шум сопровождения (Gauss-Markov / OU): плавно «плавает» вокруг цели,
  // из-за чего траектория не является точной функцией угла до цели.
  float trackingNoiseDeg = 0.04f;
  // Постоянное смещение точки прицеливания от центра хитбокса. Игрок не
  // держит прицел математически точно в центре; это ломает проверки
  // "aim placement"/"target offset" и статистику идеальной точности.
  float restOffsetDeg = 0.30f;
  // Одноразовый перелёт при захвате новой цели (доля начальной ошибки).
  float overshootFactor = 0.07f;
  // Медленная вариация «моторной» скорости (доля единицы).
  float motorVariation = 0.22f;
  // Минимальное время удержания текущей цели перед переключением, мс.
  int switchDelayMs = 45;
  // Вероятность «промаха» (пропуска удара) для humanization.
  float attackMissChance = 0.0f;
  // Разброс интервала между ударами, мс (±).
  int attackIntervalJitterMs = 90;
  // Задержка реакции триггера на новую цель (разброс), мс.
  int triggerDelayJitterMs = 55;
  // Бить только когда луч реально пересекает хитбокс (без «добивания»
  // по минимальному углу). Это самая шумная для анти-читов ветка.
  bool legitAttackOnly = true;

  bool antiBot = true;
  bool randomAimPoint = true;
  // Neural/recorded rotation: replay a recorded human approach pattern.
  bool neuralRotation = false;
  // Killaura: 360° auto-attack (ignore the FOV cone, attack the nearest target).
  bool killaura = false;
  float killauraConeDeg = 120.0f;
  float killauraReactionMs = 0.0f;
  // Killaura CPS window (script profile: 8..12 CPS). The onlyCrit gate below
  // is what actually limits hits while airborne.
  float killauraCpsMin = 8.0f;
  float killauraCpsMax = 12.0f;

  // ------------------------------------------------------------
  // Killaura20 v45.4.0 script profile (exact defaults)
  // ------------------------------------------------------------
  float killauraDistance = 3.0f;
  float killauraTargetRange = 3.5f;
  float killauraLockBreakDistance = 10.0f;
  float killauraHitExpand = 0.2f;
  float killauraAimNoise = 0.3f;
  float killauraMissChance = 0.0f;
  float killauraCritMinGapMs = 80.0f;
  bool killauraCritPrecise = true;
  float killauraCritFallGate = -0.15f;
  float killauraCritMinFall = 0.08f;
  float killauraCritGateJitter = 0.02f;
  bool killauraAttackHumanize = true;
  bool killauraAutoJump = true;
  float killauraAttackSkipChance = 0.0f;
  float killauraAimTremor = 0.02f;
  bool killauraWallCheck = true;
  bool killauraPauseInGui = true;
  int killauraRotationMode = 2; // 0 None, 1 Normal, 2 Flick, 3 Legit
  float killauraRotationSpeed = 720.0f;
  bool killauraAttackTargetPurpose = false;

  // ------------------------------------------------------------
  // Only crit
  // ------------------------------------------------------------
  // Бить только в падении (после прыжка), чтобы каждый удар был критом.
  bool onlyCrit = false;
  // Минимальная скорость падения по Y, блоков/с. Ванильный крит идёт с
  // любой отрицательной скоростью; 1.0 блок/с отсекала первые ~10 тиков
  // падения и делала криты редкими на быстрых прыжках.
  float critMinFallSpeed = 0.35f;
  // Сколько миллисекунд нужно непрерывно падать перед ударом.
  // At least one 50 ms server tick: the attack packet is processed against
  // the last PlayerAuthInput, so the server must already see airborne state.
  // Больше одного тика не нужно — окно падения короткое, а лишняя задержка
  // переносит удар на приземление.
  int critSettleMs = 60;

  // ------------------------------------------------------------
  // Сетевое формирование ротации (то, что реально видит сервер)
  // ------------------------------------------------------------
  // Бить только если ротация, уже отправленная на сервер (последний
  // тик 20 Гц), тоже смотрит на цель. Убирает «удар при взгляде в сторону»
  // из-за рассинхрона кадр/тик — прямая проверка Polar/GhostAC.
  bool serverViewGuard = true;
  float serverViewToleranceDeg = 5.0f;
  // Устойчивая скорость сопровождения: не больше N градусов за тик 50 мс
  // (12°/тик = 240°/с). Быстрее — только в коротком окне флика.
  float sustainedTickDeltaDeg = 12.0f;
  // Максимальный прирост поворота за тик между соседними тиками
  // (сглаживание ускорения, «ступенек» скорости).
  float maxTickAccelDeg = 20.0f;
  // Сколько тиков длится окно быстрого флика после захвата/большой ошибки.
  int flickTickBudget = 3;
};

struct DebugState {
  bool enabled = false;
  bool hasTarget = false;
  bool onTarget = false;
  bool deadzoneHit = false;
  bool freezeNetwork = false;

  float localPitch = 0.0f;
  float localYaw = 0.0f;
  float targetPitch = 0.0f;
  float targetYaw = 0.0f;
  float delta = 0.0f;
  float factor = 0.0f;
  float dt = 0.0f;

  void *target = nullptr;
  float targetDistance = 0.0f;
};

class AimAssist : public ModuleBase {
public:
  static AimAssist &instance();

  // ModuleBase
  void onEnable() override;
  void onDisable() override;
  void onTick() override;
  void onRender(float dt) override;
  void onConfigLoad() override;

  // Публичный API из ТЗ.
  void updateVisual(float dt);
  void updateNetwork();
  void findTarget();
  Angles calculateAngles(void *entity) const;
  void applySmoothRotation(float targetYaw, float targetPitch, float dt);
  void renderDebug();

  // JNI / UI.
  void setEnabled(bool enabled);
  bool isEnabled() const;
  void setRange(float range);
  void setStrength(float strength);
  void setFov(float fovDeg);
  void setWallCheck(bool enabled);
  void setIgnoreInvisible(bool enabled);
  void setTargetPlayers(bool enabled);
  void setTargetMobs(bool enabled);
  void setTriggerTargetPlayers(bool enabled);
  void setTriggerTargetMobs(bool enabled);
  void setBodyPart(int bodyPart);
  void setMaxSpeed(float degPerSecond);
  void setSmoothing(float speed);
  void setAcceleration(float degPerSecond2);
  void setDeadzone(float deg);
  void setFullSpeedRange(float deg);
  void setStickyTicks(int ticks);
  void setTargetLock(bool enabled);
  void setFastAim(bool enabled);
  void setFastAimTime(float timeMs);
  void setFastAimMaxSpeed(float degPerSecond);
  void setTargetGrace(int frames);
  void setPreferClosest(bool preferClosest);
  void setLegitMode(bool legit);
  void setTriggerBot(bool enabled);
  void setTriggerDelay(int delayMs);
  void setTriggerInterval(int intervalMs);
  void setTriggerCps(int minCps, int maxCps);
  void setTriggerRandomize(bool enabled);
  void setTriggerAutoJump(bool enabled);
  void setTriggerRange(float range);
  void setTriggerTolerance(float tolerance);
  void setHumanization(bool enabled);
  void setReactionDelay(int baseMs, int jitterMs);
  void setAimTremor(float degrees);
  void setAntiCheatMode(bool enabled);
  void setAssistCone(float degrees);
  void setAttackMissChance(float chance);
  void setServerViewGuard(bool enabled);
  void setSustainedTickDelta(float degrees);
  void setOnlyCrit(bool enabled);
  void setAntiBot(bool enabled);
  void setRandomAimPoint(bool enabled);
  void setRotationRecording(bool enabled);
  void setNeuralRotation(bool enabled);
  void setKillaura(bool enabled);
  void setKillauraRange(float range);
  void setKillauraTargetRange(float range);
  // values[0..]: distance, targetRange, fov, rotMode, rotSpeed, attackTarget,
  // hitExpand, cpsMin, cpsMax, aimNoise, missChance, lockBreak, wallCheck,
  // onlyCrit, critMinGap, critPrecise, critFallGate, critMinFall, humanize,
  // attackSkip, critGateJitter, aimTremor, pauseGui.
  void setKillauraProfile(const float *values, int count);
  void setKillauraConeDeg(float deg);
  void setKillauraReactionMs(float ms);
  // PlayerAuthInput packet hook. Returns true when the Killaura script path
  // owns this packet (so the generic silent-aim path must not touch it).
  bool handleKillauraPacket(void *packet);
  // Final rotation actually serialized in a successfully written
  // PlayerAuthInput. Synthetic is true when killaura/silent-aim rewrote it.
  void commitAuthRotation(float yaw, float pitch, bool synthetic);
  // Server-side rotation commit for one LocalPlayer::normalTick. This is the
  // native equivalent of ProtoHax rotationScheduler: the tick (travel, sprint,
  // packet) runs on the aim angle, then the real camera angle is restored.
  void prepareKillauraTick(void *player);
  void processTriggerTick(void *player);
  void processKillauraAttack();
  void finishKillauraTick(void *player);
  void setRotationPatternPath(const std::string &path);
  void setTouchActive(bool active);
  void notifyCameraLook(float deltaX, float deltaY);
  void setActivationHeld(bool held);
  // Touched attack path: final hit is sent as a real screen tap by Java,
  // native trigger still performs target/LOS/timing checks.
  void setExternalAttack(bool enabled);
  // Настоящий удар игрока, замеченный хуком GameMode::attack (не наш вызов).
  // Returns false when the manual attack is beyond the safe 3-block envelope;
  // the detour then cancels it before it reaches the server (no reach ban).
  bool allowManualAttack(void *actor);
  void noteManualAttack(void *actor);
  uint32_t consumeTapRequest();
  void notifyExternalTapResult(bool sent);
  bool isOnTarget() const;

  Settings getSettings() const;
  void setSettings(const Settings &settings);
  DebugState getDebugState() const;

private:
  struct Target {
    void *actor = nullptr;
    Vec3 point{};
    float distance = 0.0f;
    float angle = 0.0f;
    float yaw = 0.0f;
    float pitch = 0.0f;
    bool valid = false;
  };

  struct KaPending {
    void *actor = nullptr;
    Vec3 aimPoint{};
    Vec3 centerPoint{};
    float yaw = 0.0f;
    float pitch = 0.0f;
    bool valid = false;
  };

  struct KaPattern {
    void *actor = nullptr;
    float anchorX = 0.0f;
    float anchorZ = 0.0f;
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    int64_t madeAt = 0;
    int64_t duration = 0;
    float slack = 0.0f;
    float lastX = 0.0f;
    float lastZ = 0.0f;
    float velX = 0.0f;
    float velZ = 0.0f;
    int64_t sampleAt = 0;
    float leadSec = 0.0f;
  };

  struct TriggerHitSample {
    Vec3 point{};
    Vec3 norm{};
    float yawOffDeg = 0.0f;
    float pitchOffDeg = 0.0f;
    float clearance = 0.0f;
    int sector = -1;
  };

  AimAssist() = default;

  bool isActive(const Settings &settings) const;
  bool isInvisible(void *actor) const;
  bool isSameTeam(void *local, void *other) const;
  // preferCenter: used by TriggerBot, which needs the crosshair pulled to the
  // chosen body part instead of parking on the near hitbox surface.
  Vec3 getTargetPoint(void *actor, TargetBone bone,
                      bool preferCenter = false) const;
  Angles calculateAnglesToPoint(const Vec3 &point) const;
  void findTargetInternal(void *player, const Settings &settings,
                          bool actorsAlreadyFilled = false);
  void stabilizeFastAimAngles(float dt);
  void updateFastAimStealth(const Settings &settings, float dt);
  // Long-session human hand model for fast aim: multi-timescale OU wander,
  // wandering aim placement, acquisition overshoot, slips, blinks, rests,
  // slow gain/fatigue drift and mouse-count quantization.
  void initFastAimHand(const Settings &settings, int64_t now,
                       int64_t engageAtMs, float curYaw, float curPitch,
                       float targetYaw, float targetPitch);
  void updateFastAimHand(const Settings &settings, float dt, int64_t now,
                         float &offYaw, float &offPitch);
  // v9: slow within-session drift of aiming distribution shapes, and a
  // reusable ballistic (open-loop) saccade planner used for both the primary
  // acquisition and corrective saccades during tracking.
  void driftAimSession();
  // Per-session human profile: distributions (not only the seed) must differ
  // between launches, otherwise long-run statistics become a fingerprint.
  void resetSessionProfile();
  void updateTrigger(void *player, const Settings &settings,
                     const ViewAngles &view, const Vec3 &eye, float dt);
  void updateKillaura(void *player, const Settings &settings, float dt);
  // Commit bookkeeping for the real PlayerAuthInput rotation. Called from the
  // packet-write hook for every mode, not only killaura.
  void recordAuthCommit(float yaw, float pitch, bool synthetic);
  // Manual click coordination: the local player's swing state is the only
  // attack signal available without touching ClientBridge.
  bool readLocalSwing(bool &active, int32_t &ticks) const;
  void updateManualAttackState(void *player, int64_t now);
  bool manualAttackHold(int64_t now) const;
  bool kaV2TargetValid(void *actor, const Vec3 &eye,
                       const Settings &settings, Aabb *outBox) const;
  void kaUpdateCritState(void *player, const Settings &settings, int64_t now);
  bool kaCritReady(const Settings &settings) const;
  int kaCritLead(const Settings &settings) const;
  float kaFallRoom(void *player) const;
  bool kaCritWillLand(float room) const;
  float kaReach(const Vec3 &eye, const Aabb &box) const;
  float kaRayAabb(const Vec3 &eye, float yaw, float pitch,
                  const Aabb &box, float expand) const;
  bool kaWallBeforeHit(void *player, const Vec3 &eye, float yaw, float pitch,
                       const Aabb &box, float expand) const;
  Vec3 kaPatternPoint(void *actor, const Settings &settings, int64_t now);
  // Fresh hit point sampled inside the target box for the current swing.
  // Kept only for a short window so each attack uses a new location and the
  // distribution does not settle into a reusable pattern.
  Vec3 kaGenerateHitPoint(void *actor, const Aabb &box, bool perHit);
  // v13 TriggerBot: dedicated per-process RNG so standalone TriggerBot is
  // random even when the AimAssist module was never enabled. Game thread only.
  void triggerSeedRng();
  float triggerRandomFloat(float lo, float hi);
  int triggerRandomInt(int lo, int hi);
  void triggerResetTransient();
  void triggerReleaseJump(void *player);
  void triggerResetHistory();
  TriggerHitSample triggerSampleHitPoint(const Aabb &box, const Vec3 &eye,
                                         const ViewAngles &view,
                                         float baseEnter, float baseExit,
                                         bool randomize);
  void triggerCommitHitPoint(const TriggerHitSample &sample);
  bool triggerAuthViewValid(const Aabb &box, const Vec3 &eye,
                            const ViewAngles &view, int64_t now,
                            const Settings &settings, ViewAngles *sentView,
                            float *sentEnter, float *sentExit) const;
  double triggerNextIntervalMs(const Settings &settings);
  void kaReset();
  // Humanized visible (packetless) killaura rotation: steers the real view
  // toward the humanized aim point with a delayed, acceleration-limited
  // visuomotor model written straight to the view component. No packet
  // rotation rewriting, no applyTurnDelta, no silent commit/restore.
  void kaHumanReset();
  void kaHumanStep(float dt, const Settings &settings, void *player,
                   void *target, float targetYaw, float targetPitch);
  void kaHlStartSaccade(float errYaw, float errPitch, float ampScale,
                        bool corrective);
  float kaHlProfile(float u) const;
  void applySmoothRotationInternal(float targetYaw, float targetPitch,
                                   float dt, const Settings &settings);
  void clearTarget();
  void syncLocalFromView(void *player);
  Vec3 smoothedPoint(const Target &target, const Settings &settings);

  // Human motor model: OU-шум сопровождения, «дрожащая» точка покоя,
  // одноразовый перелёт и медленная вариация скорости.
  void resetHumanProfile();
  void updateHumanProfile(const Settings &settings, float dt, int64_t now);
  void updateFatigue(const Settings &settings, int64_t now);
  void updateVerticalMotion(float feetY, int64_t now);
  bool isFallingForCrit(void *player, const Settings &settings, int64_t now);
  void applyTickBudget(float &stepYaw, float &stepPitch,
                       const Settings &settings, float dt);
  float randomFloat(float lo, float hi);
  int randomInt(int lo, int hi);
  float gaussRandom();
  float drawReactionMs(float medianMs, float sigma, float minMs, float maxMs);
  int drawAuthFireDelay();

  ClientBridge &m_bridge = ClientBridge::instance();

  mutable std::mutex m_settingsMutex;
  Settings m_settings;

  std::atomic<bool> m_enabled{false};
  std::atomic<bool> m_activationHeld{false};
  std::atomic<float> m_localYaw{0.0f};
  std::atomic<float> m_localPitch{0.0f};
  std::atomic<float> m_networkYaw{0.0f};
  std::atomic<float> m_networkPitch{0.0f};
  std::atomic<bool> m_onTarget{false};
  std::atomic<bool> m_externalAttack{false};
  std::atomic<bool> m_externalTapInFlight{false};
  std::atomic<int64_t> m_externalTapAtMs{0};
  std::atomic<uint32_t> m_tapRequests{0};

  // Цель под прицелом (ray-vs-hitbox), независимая от aim assist.
  std::atomic<void *> m_triggerActor{nullptr};
  std::atomic<float> m_triggerDistance{0.0f};

  // Таймер атаки триггера. Живёт на игровом потоке (ClientInstance::update).
  int64_t m_triggerSinceMs = 0;
  double m_nextAttackAtMs = 0.0;
  int m_triggerDelayForTargetMs = 0;
  void *m_triggerSinceActor = nullptr;
  // Last frame the trigger ray actually hit something; used to keep the
  // reaction timer alive across a one-frame miss.
  int64_t m_triggerLastSeenMs = 0;
  int64_t m_triggerJumpUntilMs = 0;
  // v14 TriggerBot hit placement, reaction and rhythm state. Owned by the
  // game thread and reset when the local player/world changes.
  bool m_triggerRngReady = false;
  std::mt19937_64 m_triggerRng;
  void *m_triggerHistoryPlayer = nullptr;
  std::deque<Vec3> m_triggerRecentHitPoints;
  int m_triggerOffsetSector = -1;
  float m_triggerLastYawOff = 0.0f;
  float m_triggerLastPitchOff = 0.0f;
  int64_t m_triggerReactionUntilMs = 0;
  int64_t m_triggerLastAttackAtMs = 0;
  int64_t m_triggerTargetLockUntilMs = 0;
  int64_t m_triggerJumpGroundAtMs = 0;
  int64_t m_triggerJumpDelayMs = 0;
  int m_triggerLastGapTicks = 0;
  float m_triggerCpsBias = 0.0f;
  float m_triggerJitterScale = 1.0f;
  float m_triggerReactionScale = 1.0f;
  float m_triggerOffsetScale = 1.0f;
  float m_triggerDepthBias = 0.5f;
  int64_t m_lastSwitchMs = 0;
  // v7 click rhythm / miss / hit-point history.
  int m_clickBurstLeft = 0;
  int64_t m_lastMissSkipAt = 0;
  void *m_hitDepthActor = nullptr;
  // v7 target switching hesitation.
  void *m_hesitateActor = nullptr;
  int64_t m_switchHesitateUntil = 0;
  int64_t m_lockReevalAt = 0;
  // v7 per-session humanization profile: the ranges below are themselves drawn
  // once per enable so sessions differ in distribution, not just in RNG seed.
  float m_sessErrorScale = 1.0f;
  float m_sessSwayScale = 1.0f;
  float m_sessSpeedScale = 1.0f;
  float m_sessReactionScale = 1.0f;
  float m_sessMissScale = 1.0f;
  float m_sessPauseScale = 1.0f;
  float m_sessBurstiness = 0.45f;
  float m_sessCpsBias = 0.0f;
  float m_sessSwitchScale = 1.0f;
  float m_faWantFatigue = 1.0f;
  float m_faFatigue = 1.0f;
  int64_t m_faNextFatigueAt = 0;
  // v8 session profile: distribution shapes, cut points and probabilities
  // are drawn per enable, not only scales, so two sessions differ in shape.
  float m_sessReactBase = 112.0f;
  float m_sessReactSigma = 0.30f;
  float m_sessReactMixProb = 0.12f;
  float m_sessReactEccCoef = 17.0f;
  float m_sessAuthW1 = 0.60f;
  float m_sessAuthW2 = 0.87f;
  int m_sessAuthT1Lo = 1, m_sessAuthT1Hi = 10;
  int m_sessAuthT2Lo = 11, m_sessAuthT2Hi = 24;
  int m_sessAuthT3Lo = 25, m_sessAuthT3Hi = 44;
  int m_sessAuthMaxAge = 72;
  float m_sessPlacementAmp = 0.70f;
  float m_sessApproachCurve = 0.05f;
  float m_sessFrameCapRate = 470.0f;
  float m_sessFrameCapBonus = 4.0f;
  float m_sessDzEnterLo = 0.12f;
  float m_sessDzEnterHi = 0.30f;
  float m_sessNearTieProb = 0.18f;
  float m_sessJerkTauLo = 0.010f;
  float m_sessJerkTauHi = 0.024f;
  float m_sessSpeedJitter = 0.08f;
  float m_sessDzExitLo = 0.65f;
  float m_sessDzExitHi = 1.65f;
  float m_sessDzEnterClampHi = 0.75f;
  float m_sessPlaceBase = 0.55f;
  float m_sessFatigueStart = 1.04f;
  float m_sessFatigueHalfSec = 420.0f;
  float m_sessInattProb = 0.025f;
  float m_sessNearTieBand = 1.35f;
  float m_sessReactionFloor = 52.0f;
  float m_sessReactionCeil = 380.0f;
  float m_sessAuthTail = 1.0f;
  float m_sessPauseGapLo = 900.0f;
  float m_sessPauseGapHi = 3400.0f;
  float m_sessInattLoMs = 260.0f;
  float m_sessInattHiMs = 620.0f;
  float m_sessTickCapDeg = 27.0f;
  // v15 session-drawn gates and geometry. These are sampled once per enable
  // (plus mild drift at engagement boundaries) so no constant cut point or
  // body-part fraction repeats as a fixed fingerprint across sessions.
  float m_sessKaAuthMaxAgeMs = 85.0f;
  float m_sessKaAuthDriftDeg = 2.0f;
  float m_sessKaAimErrGate = 8.5f;
  float m_sessKaSpeedGate = 170.0f;
  float m_sessKaWallMargin = 0.02f;
  float m_sessKaAngleWeight = 0.85f;
  float m_sessKaDistWeight = 4.0f;
  float m_sessKaAttentionWeight = 1.8f;
  float m_sessKaHoldBase = 13.0f;
  float m_sessKaAimOffRange = 0.22f;
  float m_sessKaHeadProb = 0.28f;
  float m_sessKaChestProb = 0.84f;
  float m_sessKaCpsCeil = 8.2f;
  int m_sessMissForceLo = 26;
  int m_sessMissForceSpan = 24;
  int m_sessCandidateCap = 12;
  float m_sessDirectHitDeg = 1.5f;
  float m_sessHysteresisScale = 1.0f;
  float m_sessLockMinAngle = 4.5f;
  float m_sessNearRangeFrac = 0.82f;
  float m_sessLowHealth = 6.0f;
  float m_sessReactLapseProb = 0.08f;
  float m_sessPeriphAngle = 40.0f;
  float m_sessHeadInset = 0.22f;
  float m_sessHeadFrac = 0.12f;
  float m_sessUpperChestFrac = 0.84f;
  float m_sessLowerChestFrac = 0.62f;
  float m_sessLegsFrac = 0.26f;
  // v9: target attention / lock flexibility and aim-point placement.
  float m_sessAttnNoise = 1.2f;
  float m_sessStickiness = 0.50f;
  float m_sessLockReevalLoMs = 1200.0f;
  float m_sessLockReevalHiMs = 3600.0f;
  float m_sessLockAdvLo = 4.0f;
  float m_sessLockAdvHi = 9.0f;
  float m_sessConeScale = 1.0f;
  float m_sessConeSoftFrac = 0.76f;
  float m_sessConePenalty = 2.4f;
  float m_sessPointVelTau = 0.085f;
  float m_sessPointVelGate = 30.0f;
  float m_sessLeadClamp = 0.12f;
  float m_sessLeadScale = 1.0f;
  uint64_t m_sessTieSalt = 0;
  float m_sessAngleDistBonus = 0.22f;
  float m_sessDistWeight = 6.0f;
  float m_sessEccWeight = 0.35f;
  float m_sessPriorityMarginScale = 1.0f;
  float m_sessScoreNoiseScale = 1.0f;
  // v30 tracking lapses and genuine off-target events. These are drawn per
  // enable and drifted at engagement boundaries, so accuracy, pause cadence
  // and mistake size vary from session to session instead of sitting on fixed
  // bounds. A lapse lowers the assistance authority smoothly; the camera is
  // not frozen, it simply stops holding the target until the window ends.
  float m_sessLapseGapLoMs = 1000.0f;
  float m_sessLapseGapSpanMs = 1600.0f;
  float m_sessLapseDurLoMs = 380.0f;
  float m_sessLapseDurHiMs = 800.0f;
  float m_sessLapseKeepLo = 0.03f;
  float m_sessLapseKeepHi = 0.22f;
  float m_sessLapseLongProb = 0.08f;
  float m_sessOffTargetProb = 0.23f;
  float m_sessOffTargetScale = 1.0f;
  float m_sessFlickMissProb = 0.10f;
  float m_sessFlickMissScale = 1.0f;
  // Manual click coordination. A manual swing must not overlap a module
  // attack, and the aim controller must stop moving the camera for a short
  // window so the rotation the server already has stays the rotation of the
  // hit (no "attack while turning" and no duplicate transaction).
  bool m_swingWasActive = false;
  int32_t m_swingLastTicks = 0;
  int64_t m_lastModuleAttackMs = 0;
  std::atomic<int64_t> m_manualAttackMs{0};
  std::atomic<void *> m_manualActor{nullptr};
  std::atomic<int64_t> m_lastAutoRotateMs{0};
  int64_t m_manualHoldUntilMs = 0;
  bool m_manualHoldActive = false;
  // Last time the user or a module landed an attack. A wide attention cone
  // is only active while actually fighting; outside combat the assist uses a
  // narrow peripheral cone so it never turns the camera to an idle player.
  int64_t m_lastCombatMs = 0;
  // Per-attack micro-delay after the auth-input commit so hits do not always
  // land on the first frame following a packet.

  bool m_hasLocal = false;

  Target m_target;
  std::vector<void *> m_actors;
  std::deque<Vec3> m_targetHistory;
  void *m_historyActor = nullptr;

  int m_frameCounter = 0;
  int m_stickyLeft = 0;
  int m_targetGrace = 0;
  int m_targetGraceDraw = 0;
  int64_t m_lastJitterMs = 0;
  // Humanization state.
  int64_t m_aimEngageAtMs = 0;
  int64_t m_targetLockMs = 0;
  void *m_lastAimActor = nullptr;
  float m_jitterYaw = 0.0f;
  float m_jitterPitch = 0.0f;

  // Gauss-Markov шум сопровождения (градусы).
  float m_noiseYaw = 0.0f;
  float m_noisePitch = 0.0f;
  float m_noiseTargetYaw = 0.0f;
  float m_noiseTargetPitch = 0.0f;
  int64_t m_nextNoiseMs = 0;
  // Медленно блуждающая точка покоя относительно центра хитбокса.
  // Detects world/session changes so a stale actor pointer from the previous
  // world is never dereferenced after returning to the menu.
  void *m_lastLocalPlayer = nullptr;
  // Стабильная точка в зоне груди (0.58..0.74 высоты хитбокса). Выше
  // нельзя: при прыжке цель уходит вверх, и камера начинает качаться
  // вверх-вниз вокруг уровня глаз.
  void *m_zoneActor = nullptr;
  float m_zoneFrac = 0.0f;
  // Per-engagement off-centre body placement (half-width / height fractions),
  // gliding slowly inside the hitbox instead of pinning its geometric centre.
  void *m_bodyOffActor = nullptr;
  float m_bodyOffX = 0.0f, m_bodyOffY = 0.0f, m_bodyOffZ = 0.0f;
  int64_t m_faPointOriginMs = 0;
  float m_faPointWX[4]{};
  float m_faPointWZ[4]{};
  float m_faPointPX[4]{};
  float m_faPointPZ[4]{};
  float m_faPointAX[4]{};
  float m_faPointAZ[4]{};
  float m_faPointWY[2]{};
  float m_faPointPY[2]{};
  float m_faPointAY[2]{};
  float m_faPointWarpBetaX = 0.0f;
  float m_faPointWarpWX = 0.0f;
  float m_faPointWarpPX = 0.0f;
  float m_faPointWarpBetaZ = 0.0f;
  float m_faPointWarpWZ = 0.0f;
  float m_faPointWarpPZ = 0.0f;
  float m_faPointRadiusX = 0.0f;
  float m_faPointRadiusZ = 0.0f;
  float m_faPointRadiusY = 0.0f;
  // v25: non-periodic aim-point wander and hand layers (OU states) replace
  // fixed-frequency sines, so long tracking has no stable spectral peaks.
  float m_faPointNoiseX = 0.0f, m_faPointNoiseY = 0.0f, m_faPointNoiseZ = 0.0f;
  float m_faPointNoiseTauX = 1.0f, m_faPointNoiseTauY = 1.2f,
        m_faPointNoiseTauZ = 1.0f;
  float m_faPointNoiseSigmaX = 0.40f, m_faPointNoiseSigmaY = 0.24f,
        m_faPointNoiseSigmaZ = 0.40f;
  // v27: slow gaze/tracking error, independent from aim-point placement.
  // A human hand never holds the exact target angle; this OU offset gives
  // the crosshair a realistic, slowly wandering error of roughly 0.5-1.5 deg
  // instead of a near-perfect lock.
  float m_faGazeYaw = 0.0f, m_faGazePitch = 0.0f;
  float m_faGazeTau = 2.0f;
  float m_faGazeSigmaYaw = 0.55f, m_faGazeSigmaPitch = 0.32f;
  // v26: while one target is held continuously, the point centre, chest
  // zone, radii and OU parameters are redrawn at random intervals and glide
  // to the new target. No fixed timer and no frozen per-engagement point.
  int64_t m_faNextPointShiftAt = 0;
  float m_faPointShiftTau = 0.70f;
  float m_faPointZoneFracTarget = 0.68f;
  float m_faPointBodyXTarget = 0.0f, m_faPointBodyYTarget = 0.0f,
        m_faPointBodyZTarget = 0.0f;
  float m_faPointRadiusXTarget = 0.0f, m_faPointRadiusYTarget = 0.0f,
        m_faPointRadiusZTarget = 0.0f;

  // Вертикальная скорость точки прицеливания: короткий упреждающий сдвиг,
  // чтобы EMA не отставала от прыжка/падения цели.
  void *m_pointActor = nullptr;
  float m_pointPrevY = 0.0f;
  float m_pointVy = 0.0f;
  int64_t m_pointPrevMs = 0;

  // Per-engagement aim placement offset (degrees) and slow sine sway: keeps
  // the crosshair from sitting mathematically in the same spot every fight
  // (Polar/ML "aim placement" statistics) without adding visible tremor.
  float m_placeYaw = 0.0f;
  float m_placePitch = 0.0f;
  float m_sinePhase1 = 0.0f;
  float m_sinePhase2 = 0.0f;
  float m_sineFreq1 = 0.0f;
  float m_sineFreq2 = 0.0f;
  float m_restYaw = 0.0f;
  float m_restPitch = 0.0f;
  float m_restTargetYaw = 0.0f;
  float m_restTargetPitch = 0.0f;
  int64_t m_nextRestMs = 0;
  // Одноразовый перелёт при захвате цели (затухает экспоненциально).
  float m_overYaw = 0.0f;
  float m_overPitch = 0.0f;
  // Медленная вариация моторной скорости.
  float m_motorScale = 1.0f;
  int64_t m_nextMotorMs = 0;
  // Усталость: периодическое кратковременное снижение скорости.
  float m_fatigueScale = 1.0f;
  int64_t m_nextFatigueMs = 0;
  int64_t m_fatigueUntilMs = 0;

  // Вертикальная скорость локального игрока для режима only crit.
  bool m_haveEyeSample = false;
  bool m_localOnGround = true;
  float m_lastEyeY = 0.0f;
  int64_t m_lastEyeMs = 0;
  float m_vertVel = 0.0f;
  float m_vertVelRaw = 0.0f;
  int64_t m_fallingSinceMs = 0;
  // Killaura crit: when sprint was forced off during the current descent.
  // Wait until at least two 20 Hz auth-input packets have gone out without
  // sprint, mirroring the script's offLead >= 2 gate.
  int64_t m_killauraSprintOffSinceMs = 0;

  // ---- Killaura20 v45.4.0 script state ----
  KaPending m_kaPending;
  KaPattern m_kaPattern;
  std::deque<Vec3> m_kaRecentHitPoints;
  // Fingerprints of every hit point used in the last few hours. Continuous
  // sampling almost never repeats, but rejecting the exact float pattern
  // makes a repeat impossible even across a long session.
  std::unordered_set<uint64_t> m_kaHitHashes;
  std::deque<uint64_t> m_kaHitHashOrder;
  Vec3 m_kaFreshHit{};
  void *m_kaFreshHitActor = nullptr;
  bool m_kaFreshHitValid = false;
  int64_t m_kaFreshHitAt = 0;
  bool m_kaHitOffsetValid = false;
  int m_kaDecoyPending = 0;
  int64_t m_kaNextDecoyAt = 0;
  int64_t m_kaNextWanderReinit = 0;
  // Target engagement commit: a new target is not attacked until the
  // reaction window has passed, and the lock is not swapped in mid-air.
  void *m_kaEngageActor = nullptr;
  void *m_kaEngageCandidate = nullptr;
  int64_t m_kaEngageAt = 0;
  int64_t m_kaEngageCandidateAt = 0;
  int64_t m_kaEngageCommitMs = 0;
  // Slow look drift used outside the attack window. It keeps the crosshair
  // moving around the hitbox instead of being pixel-locked, without pausing.
  float m_kaIdleYaw = 0.0f;
  float m_kaIdlePitch = 0.0f;
  float m_kaIdleTargetYaw = 0.0f;
  float m_kaIdleTargetPitch = 0.0f;
  int64_t m_kaNextIdleMs = 0;
  void *m_kaLockedTarget = nullptr;
  float m_kaLastSentYaw = 0.0f;
  float m_kaLastSentPitch = 0.0f;
  bool m_kaLastSentYawInit = false;
  int m_kaSprintResetTicks = 0;
  int64_t m_kaSprintPacketSuppressUntil = 0;
  int64_t m_kaSprintRestoreUntil = 0;
  bool m_kaTickRotationSaved = false;
  ViewAngles m_kaTickSavedRotation{};
  bool m_kaTickSprintCaptured = false;
  bool m_kaTickSprintWas = false;
  bool m_kaTickSprintRestorePending = false;
  struct KaAttackRequest {
    void *actor = nullptr;
    void *player = nullptr;
    Vec3 hit{};
    float yaw = 0.0f;
    float pitch = 0.0f;
    int64_t atMs = 0;
    int delayTicks = 0;
    bool crit = false;
    bool whiff = false;
  };
  KaAttackRequest m_kaAttackRequest;
  std::mutex m_kaAttackMutex;
  int64_t m_kaNextAtkAt = 0;
  int64_t m_kaLastCritAt = 0;
  int64_t m_kaNextCritAt = 0;
  int64_t m_kaCritFireAt = 0;
  int m_kaJumpPulseTicks = 0;
  bool m_kaJumpReleasePending = false;
  int64_t m_kaJumpCooldownUntil = 0;
  int64_t m_kaGroundHitAt = 0;
  int64_t m_kaIdleUntil = 0;
  int64_t m_kaAttackHoldUntil = 0;
  bool m_kaHoldScheduled = false;
  float m_kaBiasYaw = 0.0f;
  float m_kaBiasPitch = 0.0f;
  float m_kaAimOffsetYaw = 0.0f;
  float m_kaAimOffsetPitch = 0.0f;
  int64_t m_kaAimOffsetUntil = 0;
  float m_kaPoseYaw = 0.0f;
  float m_kaPosePitch = 0.0f;
  float m_kaPoseHeadYaw = 0.0f;
  bool m_kaPoseInit = false;
  bool m_kaHeadInit = false;
  int64_t m_kaPoseAtMs = 0;
  // ---- Humanized visible killaura rotation (oculomotor model) ----
  struct KaHlSample {
    int64_t t = 0;
    float yaw = 0.0f;
    float pitch = 0.0f;
  };
  std::deque<KaHlSample> m_kaHlTargetHist;
  bool m_kaHlInit = false;
  void *m_kaHlActor = nullptr;
  int m_kaHlState = 0; // 0 react, 1 saccade, 2 settle, 3 pursuit, 4 pause
  int64_t m_kaHlStateUntil = 0;
  int64_t m_kaHlReactUntil = 0;
  int64_t m_kaHlPauseUntil = 0;
  int64_t m_kaHlNextPauseAt = 0;
  int64_t m_kaHlLastMs = 0;
  int64_t m_kaHlEngageStart = 0;
  float m_kaHlEngageSec = 0.0f;
  float m_kaHlYaw = 0.0f;
  float m_kaHlPitch = 0.0f;
  float m_kaHlYawVel = 0.0f;
  float m_kaHlPitchVel = 0.0f;
  float m_kaHlMicroYaw = 0.0f;
  float m_kaHlMicroPitch = 0.0f;
  int64_t m_kaHlSacStart = 0;
  float m_kaHlSacDur = 0.06f;
  float m_kaHlSacPeak = 400.0f;
  float m_kaHlSacArea = 0.42f;
  float m_kaHlSacDirYaw = 1.0f;
  float m_kaHlSacDirPitch = 0.0f;
  float m_kaHlSacCurve = 0.0f;
  float m_kaHlSacAmp = 0.0f;
  float m_kaHlSacStartErrYaw = 0.0f;
  float m_kaHlSacStartErrPitch = 0.0f;
  float m_kaHlD0 = 0.022f;
  float m_kaHlKD = 0.0023f;
  float m_kaHlPeakCap = 1100.0f;
  float m_kaHlPursuitGain = 0.85f;
  float m_kaHlPredLead = 0.10f;
  float m_kaHlLatencyS = 0.06f;
  float m_kaHlCatchThresh = 3.5f;
  float m_kaHlSettleThresh = 1.2f;
  float m_kaHlOvershootProb = 0.20f;
  float m_kaHlOvershootAmp = 0.07f;
  float m_kaHlArcScale = 0.10f;
  float m_kaHlTremorScale = 1.0f;
  float m_kaHlDriftScale = 1.0f;
  float m_kaHlMicroScale = 1.0f;
  float m_kaHlAdapt = 1.0f;
  float m_kaHlTgtVelYaw = 0.0f;
  float m_kaHlTgtVelPitch = 0.0f;
  float m_kaHlDriftYaw = 0.0f;
  float m_kaHlDriftPitch = 0.0f;
  float m_kaHlTremYaw = 0.0f;
  float m_kaHlTremPitch = 0.0f;
  float m_kaHlJitYaw = 0.0f;
  float m_kaHlJitPitch = 0.0f;
  int64_t m_kaHlNextMicroAt = 0;
  int m_kaHlMicroLeft = 0;
  int64_t m_kaHlNextReinit = 0;
  // Slow personal aim error: keeps the crosshair resting slightly off the
  // exact body centre, so hits are never all dead-centre and the view always
  // carries a little living drift when the target is stationary.
  float m_kaHlAimOffYaw = 0.0f;
  float m_kaHlAimOffPitch = 0.0f;
  // Slowly modulated pursuit gain so the controller never converges at a
  // constant rate (a stable loop gain is a rotation fingerprint).
  float m_kaHlGainMod = 1.0f;
  int64_t m_kaNextGainReinit = 0;
  // Server-observed per-packet rotation budget. Randomised per window so a
  // flick never saturates at the same degree-per-tick value.
  float m_kaHlTickCapDeg = 28.0f;
  int64_t m_kaNextTickCapReinit = 0;
  int64_t m_kaHlLastPktAirMs = 0;
  // Exact rotation of the most recent outgoing PlayerAuthInput packet. The
  // attack hit vector is rebuilt on this ray at execution time so the server
  // never sees a hit that is off the rotation it received.
  std::atomic<float> m_kaSentYaw{0.0f};
  std::atomic<float> m_kaSentPitch{0.0f};
  std::atomic<int64_t> m_kaSentAt{0};
  // Rotation of the packet before the last one: valid for the whole tick even
  // if the server processes the attack before the newest auth input.
  std::atomic<float> m_kaPrevSentYaw{0.0f};
  std::atomic<float> m_kaPrevSentPitch{0.0f};
  std::atomic<int64_t> m_kaPrevSentAt{0};
  // Monotonic id of the last rotation actually written into an outgoing
  // PlayerAuthInput. Unlike m_networkYaw (a locally computed copy), this
  // proves the server has the rotation an attack is built on.
  std::atomic<uint64_t> m_authCommitSeq{0};
  std::atomic<bool> m_authCommitSynthetic{false};
  // ---- Human PvP behavior layer ----
  float m_humEnergy = 1.0f;
  float m_humWarmup = 0.0f;
  float m_humStress = 0.0f;
  int64_t m_humLastCombatMs = 0;
  float m_humClickKickYaw = 0.0f;
  float m_humClickKickPitch = 0.0f;
  float m_humSlipYaw = 0.0f;
  float m_humSlipPitch = 0.0f;
  float m_humWanderYaw = 0.0f;
  float m_humWanderPitch = 0.0f;
  float m_humPostureYaw = 0.0f;
  float m_humPosturePitch = 0.0f;
  float m_humPredErrYaw = 0.0f;
  float m_humPredErrPitch = 0.0f;
  float m_humAimBiasYaw = 0.0f;
  float m_humAimBiasPitch = 0.0f;
  int64_t m_humNextAimBiasAt = 0;
  float m_humTremHzY = 0.0f;
  float m_humTremHzP = 0.0f;
  float m_humTremPhY = 0.0f;
  float m_humTremPhP = 0.0f;
  float m_humTremAmpY = 0.0f;
  float m_humTremAmpP = 0.0f;
  float m_humMouseStep = 0.0f;
  float m_humPrevVelYaw = 0.0f;
  float m_humPrevVelPitch = 0.0f;
  int64_t m_humRevUntil = 0;
  int64_t m_humNextFixAt = 0;
  bool m_humGroundValid = false;
  bool m_humPrevOnGround = true;
  float m_humLandKickYaw = 0.0f;
  float m_humLandKickPitch = 0.0f;
  int m_humConsecutiveCrits = 0;
  int64_t m_humNextJumpTryAt = 0;
  int64_t m_humNextSlipAt = 0;
  int64_t m_humNextBlinkAt = 0;
  int64_t m_humBlinkUntil = 0;
  float m_humOwnSwayYaw = 0.0f;
  float m_humOwnSwayPitch = 0.0f;
  float m_humPrevX = 0.0f;
  float m_humPrevZ = 0.0f;
  bool m_humPrevValid = false;
  float m_humSpeed = 0.0f;
  int m_humBurstLeft = 0;
  int64_t m_humBurstUntil = 0;
  float m_humBurstIntervalMs = 0.0f;
  float m_kaTurnDegPerSec = 1500.0f;
  float m_kaWanderAmpYaw = 1.5f;
  float m_kaWanderAmpPitch = 1.0f;
  float m_kaWanderFreqYaw = 0.6f;
  float m_kaWanderFreqPitch = 0.45f;
  float m_kaWanderPhaseYaw = 0.0f;
  float m_kaWanderPhaseYaw2 = 1.7f;
  float m_kaWanderPhasePitch = 3.1f;
  float m_kaOrbitPhaseX = 0.0f;
  float m_kaOrbitPhaseY = 0.0f;
  float m_kaOrbitPhaseZ = 0.0f;
  float m_kaOrbitFreqX = 0.6f;
  float m_kaOrbitFreqY = 0.4f;
  float m_kaOrbitFreqZ = 0.5f;
  float m_kaOrbitRadius = 0.04f;
  Vec3 m_kaOrbitOffset{};
  int64_t m_kaOrbitAtMs = 0;
  float m_kaMoveRotateDeg = 2.0f;
  int64_t m_kaCritWindowBaseMs = 480;
  int64_t m_kaCritWindowJitterMs = 140;
  int64_t m_kaJumpCooldownBaseMs = 350;
  int64_t m_kaJumpCooldownJitterMs = 160;
  float m_kaMissChance = 4.0f;
  int m_kaMissForceAfter = 25;
  int m_kaHitsSinceMiss = 0;
  bool m_kaMissRolled = false;
  bool m_kaMissThisAttempt = false;
  float m_kaFieldJitterScale = 1.0f;
  float m_kaHoldChance = 0.42f;
  bool m_kaArmed = false;
  int m_kaOffLead = -1;
  bool m_kaCritDoneInAir = false;
  bool m_kaCritOnGround = true;
  float m_kaCritMotionY = 0.0f;
  bool m_kaCritInWater = false;
  bool m_kaCritOnLadder = false;
  bool m_kaCritUpdated = false;
  bool m_kaCritSprinting = false;
  bool m_kaCritHasFallDistance = false;
  float m_kaCritFallDistance = 0.0f;
  float m_kaCritFallGate = -0.15f;
  float m_kaCritMinFall = 0.08f;
  bool m_kaGroundValid = false;
  float m_kaGroundY = 0.0f;
  float m_kaLastFeetY = 0.0f;
  bool m_kaLastFeetValid = false;
  int64_t m_kaLastCritSampleMs = 0;
  int64_t m_kaLastTickMs = 0;
  int64_t m_kaLastPacketMs = 0;

  // Сетевое формирование: бюджет поворота на тик 20 Гц.
  float m_tickAccumYaw = 0.0f;
  float m_tickAccumPitch = 0.0f;
  float m_lastTickYaw = 0.0f;
  float m_lastTickPitch = 0.0f;
  float m_prevTickDeltaDeg = 0.0f;
  bool m_haveTickSample = false;
  int64_t m_lastNetTickMs = 0;
  int64_t m_serverViewSinceMs = 0;
  int m_flickTicksLeft = 0;

  float m_velYaw = 0.0f;
  float m_velPitch = 0.0f;
  float m_lastStepYaw = 0.0f;
  float m_lastStepPitch = 0.0f;
  float m_lastDelta = 0.0f;
  float m_lastFactor = 0.0f;
  float m_lastDt = 0.0f;
  // One-line-per-engagement summary: time to reach the target and the largest
  // per-frame step. Kept instead of a per-frame file log, which stalled the
  // render thread during exactly the frames that need to be fast.
  int64_t m_reachStartMs = 0;
  int m_reachFrames = 0;
  float m_reachStartErr = 0.0f;
  float m_reachMaxStep = 0.0f;
  bool m_deadzoneHit = false;
  // Fast aim сам вызывает applyTurnDelta; внешний onTick не должен
  // применять тот же шаг второй раз.
  bool m_fastAimTurnApplied = false;
  // Per-frame step magnitude, smoothed so a flick accelerates and stops
  // smoothly instead of jumping from 0 to the frame cap (jerk limit).
  float m_smoothStep = 0.0f;
  // Fast aim: micro-фильтр углов цели. Гасит дрожание от 20-Гц
  // интерполяции позиции/хитбокса, не меняя скорость доводки на больших
  // ошибках (там значения сбрасываются напрямую).
  bool m_haveStableAim = false;
  void *m_fastStealthActor = nullptr;
  int64_t m_nextFastRestMs = 0;
  void *m_stableAimActor = nullptr;
  float m_stableAimYaw = 0.0f;
  float m_stableAimPitch = 0.0f;
  // Random per-engagement profile for Fast aim (stealth mode): never reuse
  // the same time constant / speed / settle radius, otherwise ML heuristics
  // see a deterministic motor pattern across fights.
  float m_fastTimeScale = 1.0f;
  float m_catchupRate = 0.0f;
  bool m_rotRecording = false;
  bool m_havePrevLocal = false;
  float m_prevLocalYaw = 0.0f;
  float m_prevLocalPitch = 0.0f;
  std::vector<float> m_rotPattern;
  size_t m_rotPlayIndex = 0;
  std::string m_rotPatternPath;
  void saveRotationPattern();
  void loadRotationPattern();
  float m_lastTargetYaw = 0.0f;
  float m_lastTargetPitch = 0.0f;
  bool m_haveTargetSample = false;
  float m_fastSpeedScale = 1.0f;
  float m_fastStealthScale = 1.0f;
  int64_t m_nextFastPauseMs = 0;
  int64_t m_fastPauseUntilMs = 0;
  bool m_fastPauseIsDrop = false;
  // v7 fast-aim hand model state (all degrees / seconds).
  float m_faBiasYaw = 0.0f;
  float m_faBiasPitch = 0.0f;
  float m_faBiasTau = 0.60f;
  // v30 assistance authority: 1 = normal tracking, lower = tracking released
  // during a lapse. It is smoothly slewed and blended into the aim point.
  float m_faTrackAuth = 1.0f;
  // Releasing assistance is quick (a tracking lapse), re-acquiring it is a
  // slower smooth ramp like a visual catch-up, never an instant jump.
  float m_faTrackAuthDownTau = 0.030f;
  float m_faTrackAuthUpTau = 0.160f;
  int64_t m_faNextLapseAt = 0, m_faLapseUntil = 0;
  float m_faLapseKeep = 0.15f;
  // v31: intermittent submovement controller (anti-cheat fast aim). Each
  // rotation is a separate smooth ballistic correction with random duration,
  // rise/fall shape, capture fraction and peak speed; between bursts only
  // feed-forward and a weak creep run. Lapses/slips/bias stay unchanged.
  int64_t m_faBurstStartAt = 0, m_faBurstUntil = 0, m_faNextBurstAt = 0;
  float m_faBurstDirYaw = 0.0f, m_faBurstDirPitch = 0.0f;
  float m_faBurstPeak = 0.0f, m_faBurstRise = 0.22f, m_faBurstFall = 0.30f;
  float m_faBurstThreshMul = 1.2f;
  float m_faWanderYaw = 0.0f, m_faWanderPitch = 0.0f;
  float m_faPostureYaw = 0.0f, m_faPosturePitch = 0.0f;
  float m_faJitYaw = 0.0f, m_faJitPitch = 0.0f;
  float m_faWanderTau = 1.0f, m_faPostureTau = 7.0f, m_faJitTau = 0.15f;
  float m_faWanderSigma = 0.22f, m_faPostureSigma = 0.35f,
        m_faJitSigma = 0.025f;
  float m_faSlipYaw = 0.0f, m_faSlipPitch = 0.0f;
  float m_faSlipWantYaw = 0.0f, m_faSlipWantPitch = 0.0f;
  int64_t m_faSlipStartAt = 0;
  int64_t m_faSlipWantUntil = 0;
  int64_t m_faNextSlipAt = 0;
  float m_faOverYaw = 0.0f, m_faOverPitch = 0.0f;
  int64_t m_faOverUntil = 0;
  float m_faOverTau = 0.16f;
  int64_t m_faNextGainAt = 0;
  int64_t m_faNextRetuneAt = 0;
  float m_faDzEnter = 0.30f, m_faDzExit = 0.90f;
  float m_faJerkTau = 0.020f;
  float m_faMouseResidYaw = 0.0f, m_faMouseResidPitch = 0.0f;
  int64_t m_faNextRestAt = 0, m_faRestUntil = 0;
  bool m_faResting = false;
  int64_t m_faNextBlinkAt = 0, m_faBlinkUntil = 0;
  float m_faBlinkYaw = 0.0f, m_faBlinkPitch = 0.0f;
  float m_faBlinkWantYaw = 0.0f, m_faBlinkWantPitch = 0.0f;
  // v8 fast motor: per-engagement tempo, open-loop primary saccade (skewed
  // velocity profile + lateral arc), decaying approach arc, and a fast
  // correlated gain-noise term so acceleration is not a deterministic curve.
  float m_faSessionSec = 0.0f;
  // v25: stochastic band-limited tremor and speed wander (OU processes).
  // No fixed-frequency oscillator exists in the emitted rotation anymore.
  float m_faTremorVYaw = 0.0f, m_faTremorVPitch = 0.0f;
  float m_faTremorAYaw = 3.4f, m_faTremorAPitch = 2.2f;
  float m_faTremorTauYaw = 0.028f, m_faTremorTauPitch = 0.030f;
  float m_faTremorModState = 0.0f;
  float m_faTremorModTau = 0.60f, m_faTremorModSigma = 0.20f;
  float m_faSpeedModState = 0.0f;
  float m_faSpeedModTau = 0.40f, m_faSpeedModSigma = 0.03f;
  // v25: axis gains are slow OU wander instead of the last pair of fixed
  // low-frequency sines (period 18-52 s) that survived a whole session.
  float m_faAxisYawModState = 0.0f, m_faAxisPitchModState = 0.0f;
  // v25 vertical controller: slower, better-damped pitch loop and much less
  // pitch feed-forward, especially while the local player is airborne.
  float m_faPitchGainScale = 0.85f;
  float m_faPitchSpeedScale = 0.78f;
  float m_faPitchFFScale = 0.75f;
  float m_faAirBiasPitch = 0.0f, m_faAirBiasTarget = 0.0f;
  float m_faAirBiasTau = 0.16f;
  bool m_faWasAirborne = false;
  // Rare brief tracking-authority dip (tens of ms), never during acquisition.
  int64_t m_faNextDipAt = 0, m_faDipUntil = 0;
  float m_faDipKeep = 0.55f;
  float m_faEngTempo = 1.0f;
  float m_faFrameCapRate = 470.0f;
  float m_faFrameCapBonus = 4.0f;
  float m_faSaccadePeakCap = 980.0f;
  float m_faGainNoise = 1.0f;
  float m_faGainMod = 1.0f;
  float m_faArcAngle = 0.0f;
  float m_faTickCapScale = 0.92f;
  bool m_faSaccadeActive = false;
  float m_faSaccadeElapsedMs = 0.0f;
  float m_faSaccadeDurMs = 80.0f;
  float m_faSaccadeAmp = 0.0f;
  float m_faSaccadeDirYaw = 0.0f, m_faSaccadeDirPitch = 0.0f;
  float m_faSaccadeCurve = 0.0f;
  float m_faSaccadeCdf[33]{};
  // v9 fast-aim motor state: discrete corrective saccades, non-exponential
  // pursuit between them, tracking lag, tick-level variation and slow drift.
  int64_t m_faNextCorrAt = 0;
  float m_faCorrThresh = 0.55f;
  float m_faPursuitGain = 0.75f;
  float m_faPursuitArc = 0.0f;
  float m_faCurveSpan = 8.0f;
  float m_faArcShape = 1.0f;
  float m_faArcPhase = 1.5f;
  float m_faTrackLagS = 0.03f;
  float m_faCorePrevYaw = 0.0f, m_faCorePrevPitch = 0.0f;
  int64_t m_faCorePrevMs = 0;
  float m_faCoreVelYaw = 0.0f, m_faCoreVelPitch = 0.0f;
  // v11 continuous desired-velocity servo state (no discrete saccades and
  // no second-order PD): angular velocity/acceleration with jerk limiting,
  // plus per-engagement dynamics. m_faOmega is the tracking velocity gain
  // (1/s), m_faZeta the braking-acceleration fraction, m_faAccTau the
  // velocity-response time constant.
  float m_faVelYaw = 0.0f, m_faVelPitch = 0.0f;
  float m_faAccYaw = 0.0f, m_faAccPitch = 0.0f;
  float m_faOmega = 46.0f;
  float m_faZeta = 0.45f;
  float m_faAccelCap = 16000.0f;
  float m_faJerkCap = 400000.0f;
  float m_faAccTau = 0.024f;
  float m_faCoreTau = 0.055f;
  float m_faSpeedCeiling = 820.0f;
  float m_faSpeedFloor = 140.0f;
  float m_faRestErr = 0.017f;
  float m_faStabRate = 22.0f;
  float m_faStabGate = 0.65f;
  float m_faCurvMax = 0.180f;
  float m_faVelDeadLo = 0.75f;
  float m_faTickSafety = 0.9475f;
  float m_faBrakeScale = 0.78f;
  float m_faRestFF = 0.985f;
  float m_faRestBlend = 1.8f;
  float m_faEngTickScale = 0.96f;
  float m_faPacketCapMul = 0.9675f;
  float m_faPacketSpeedMul = 0.9675f;
  float m_faPacketSpeedTarget = 0.9675f;
  float m_faPacketSmoothTau = 0.24f;
  float m_faPacketPeriod = 0.05f;
  float m_faAxisYaw = 1.0f;
  float m_faAxisPitch = 1.0f;
  float m_faAxisYawModAmp = 0.0f;
  float m_faAxisYawModW = 0.0f;
  float m_faAxisYawModP = 0.0f;
  float m_faAxisPitchModAmp = 0.0f;
  float m_faAxisPitchModW = 0.0f;
  float m_faAxisPitchModP = 0.0f;
  float m_faFrameCapMin = 4.2f;
  float m_faFrameCapMax = 16.5f;
  float m_faReactScale = 1.0f;
  uint64_t m_faAuthSeqSeen = 0;
  float m_faLastEmitYaw = 0.0f, m_faLastEmitPitch = 0.0f;
  int64_t m_faLastEmitAt = 0;
  int64_t m_faNextDriftAt = 0;
  // v12 slow within-session drift: tracking gain, feed-forward bias, response
  // time, micro-adjustment cadence and target-point travel. These change on
  // tens-of-seconds timescales, never between frames, so they add long-session
  // variety without tremor.
  float m_sessAimGainScale = 1.0f;
  float m_sessFFBias = 0.88f;
  float m_sessAccTauScale = 1.0f;
  float m_sessMicroTempo = 1.0f;
  float m_sessPointTravelScale = 1.0f;

  // ---- Killaura v2: natural visible aim, click and crit model ----
  struct KaV2State {
    bool init = false;
    void *target = nullptr;
    int64_t reactUntil = 0;
    int64_t nextAttackAt = 0;
    int64_t dwellSince = 0;
    int64_t nextAimOffAt = 0;
    int64_t pauseUntil = 0;
    int64_t nextPauseAt = 0;
    int64_t lastFrameMs = 0;
    int64_t lastAttackAt = 0;
    int64_t nextMotorTuneAt = 0;
    float yawVel = 0.0f;
    float pitchVel = 0.0f;
    float driftYaw = 0.0f;
    float driftPitch = 0.0f;
    float aimOffX = 0.0f;
    float aimOffZ = 0.0f;
    float aimFracY = 0.72f;
    float wantOffX = 0.0f;
    float wantOffZ = 0.0f;
    float wantFracY = 0.72f;
    float tremorPhase = 0.0f;
    float tremorHz = 7.5f;
    float tremorAmpYaw = 0.10f;
    float tremorAmpPitch = 0.08f;
    // v7: broadband hand tremor (velocity OU) instead of a pure sinusoid.
    float tremorYaw = 0.0f;
    float tremorPitch = 0.0f;
    float tremorTauY = 0.75f;
    float tremorTauP = 0.95f;
    bool aimPointValid = false;
    Vec3 aimPoint{};
    Vec3 prevAimPoint{};
    int64_t prevAimAt = 0;
    float tgtYawVel = 0.0f;
    float tgtPitchVel = 0.0f;
    float errYaw = 180.0f;
    float errPitch = 0.0f;
    float errMag = 180.0f;
    float speedDeg = 0.0f;
    int hitsSinceMiss = 0;
    int missForceAfter = 30;
    float motorKp = 90.0f;
    float motorKd = 19.0f;
    float motorMaxSpeed = 320.0f;
    float motorZeta = 0.95f;
    bool hasPrevView = false;
    float prevViewYaw = 0.0f;
    float prevViewPitch = 0.0f;
    // Humanization / anti-pattern emission. The killaura emits camera deltas
    // that look like real mouse counts: a per-session sensitivity grid, a
    // slowly modulated gain (never a fixed loop gain), and a repeat breaker so
    // two consecutive emitted steps are never bit-identical. All bounded, so
    // the motion stays smooth and never trembles.
    float mouseStep = 0.0f;      // synthesized sensitivity GCD (deg per count)
    float stepModYaw = 1.0f;     // current slowly-varying gain multiplier
    float stepModPitch = 1.0f;
    float wantStepModYaw = 1.0f;
    float wantStepModPitch = 1.0f;
    int64_t nextStepModAt = 0;
    float lastEmitStepYaw = 0.0f;
    float lastEmitStepPitch = 0.0f;
    int64_t lastEmitAt = 0;
    int dwellMs = 62;            // randomized per-target attack dwell gate
    int64_t switchBlockUntil = 0;  // min lock window to avoid A<->B flapping
    // onlyCrit / auto-jump: real local sprint and jump state, never packets.
    int critPhase = 0; // 0 idle, 1 sprint released, 2 airborne, 3 restore
    int critTicks = 0;
    int64_t critPhaseAt = 0;
    bool critSprintWas = false;
    bool critDoneInAir = false;
    bool critJumpRelease = false;
    bool critJumpedThisAir = false;
    int64_t critNextJumpAt = 0;
    float critStartY = 0.0f;
  } m_kv;

  void *m_aimPointActor = nullptr;
  Vec3 m_aimPointOffset{};
  int64_t m_nextAimPointMs = 0;
  int m_currentSwitchDelayMs = 0;

  mutable Vec3 m_eye{};
  std::mt19937_64 m_rng;
  std::chrono::steady_clock::time_point m_lastDebug{};
};

} // namespace aimbot
