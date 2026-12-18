#include <jni.h>

#include <android/log.h>
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>

#include "GameEcs.hpp"
#include "pl/memory/Hook.hpp"
#include "pl/memory/Signature.hpp"
#include "pl/memory/Vtable.hpp"

namespace {

constexpr const char *kTag = "MovementMod";
constexpr const char *kMinecraftLibrary = "libminecraftpe.so";

constexpr const char *kNormalTickSignature =
    "? ? ? FC ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 "
    "? ? ? D1 54 D0 3B D5 F3 03 00 AA ? ? ? F9 ? ? ? F8 ? ? ? 39";

constexpr const char *kClientInstanceUpdateSignature =
    "? ? ? FC ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 "
    "? ? ? D1 59 D0 3B D5 ? ? ? 52 F5 03 02 2A";

constexpr const char *kClientInstanceGetLocalPlayerSignature =
    "? ? ? D1 ? ? ? A9 ? ? ? F9 ? ? ? 91 53 D0 3B D5 E8 03 00 AA ? ? ? 91 ? ? ? F9 "
    "? ? ? 91 ? ? ? F8 ? ? ? ? ? ? ? 91 ? ? ? ? ? ? ? 36 ? ? ? 91 ? ? ? 52 ? ? ? ? "
    "? ? ? ? E0 03 1F AA ? ? ? F9 ? ? ? F8 1F 01 09 EB ? ? ? 54 ? ? ? A9 ? ? ? F9 "
    "? ? ? 91 C0 03 5F D6 ? ? ? ? C0 03 5F D6";

constexpr uintptr_t kActorStateVectorComponent = 0x228;
constexpr uintptr_t kStatePosition = 0;
constexpr uintptr_t kStatePreviousPosition = 12;
constexpr uintptr_t kStateVelocity = 24;
constexpr uintptr_t kPlayerDimension = 0x1E0;
constexpr uintptr_t kDimensionBlockSource = 0xD0;
constexpr uintptr_t kActorRotationComponent = 0x238;
constexpr uintptr_t kClientInstanceGameMode = 0xA08;
constexpr uintptr_t kPlayerInventory = 0x590;
constexpr uintptr_t kPlayerInventoryProxyContainer = 0xB8;
constexpr uintptr_t kContainerItems = 0x140;
constexpr uintptr_t kItemStackSize = 0x98;
constexpr uintptr_t kItemStackItem = 0x08;
constexpr uintptr_t kItemStackAux = 0x20;
constexpr uintptr_t kItemStackCount = 0x22;
constexpr size_t kMaxInventorySlots = 36;
constexpr size_t kSurvivalUseItemOnSlot = 14;
constexpr size_t kGameModeUseItemOnSlot = 14;

constexpr uintptr_t kPlayerAuthInputWriteOffset = 0xdaa4864;
constexpr uintptr_t kPacketAnalogMove = 0x5C;
constexpr uintptr_t kPacketMove = 0x64;
constexpr uintptr_t kPacketRawMove = 0x80;
constexpr uintptr_t kPacketInputData = 0x88;

// PlayerAuthInputData bits (Bedrock 1.26.x).
constexpr int kBitAscend = 0;
constexpr int kBitDescend = 1;
constexpr int kBitNorthJump = 2;
constexpr int kBitJumpDown = 3;
constexpr int kBitJumping = 6;
constexpr int kBitSneaking = 8;
constexpr int kBitSneakDown = 9;

constexpr float kVanillaGroundSpeed = 0.28f;
constexpr float kSpeedAccelPerTick = 0.012f;
constexpr float kFlyHorizontalAccel = 0.12f;
constexpr float kFlyVerticalAccel = 0.15f;
constexpr float kStepMaxDeltaPerTick = 0.25f;
constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;

using NormalTickFn = void (*)(void *);
using ClientInstanceUpdateFn = void *(*)(void *, bool);
using GetLocalPlayerFn = void *(*)(void *);
using BaseTickFn = void (*)(void *);
using PlayerAuthInputWriteFn = void *(*)(void *, void *, void *, void *);

struct BlockPos {
  int32_t x;
  int32_t y;
  int32_t z;
};

struct Vec3 {
  float x;
  float y;
  float z;
};

using UseItemOnFn = bool (*)(void *, void *, const BlockPos *, uint8_t,
                             const Vec3 *, int, const void *, bool);

NormalTickFn g_normalTickOriginal = nullptr;
ClientInstanceUpdateFn g_clientUpdateOriginal = nullptr;
GetLocalPlayerFn g_getLocalPlayer = nullptr;
BaseTickFn g_baseTickOriginal = nullptr;
PlayerAuthInputWriteFn g_playerAuthInputWriteOriginal = nullptr;

std::atomic<uintptr_t> g_useItemOn{0};
std::atomic<bool> g_packetInputActive{false};
std::atomic<float> g_packetMoveX{0.0f};
std::atomic<float> g_packetMoveZ{0.0f};
std::atomic<uint64_t> g_packetInputBits{0};

std::atomic_bool g_speedEnabled{false};
std::atomic_int g_speedMode{0};
std::atomic<float> g_speedMultiplier{1.20f};
std::atomic<float> g_speedMax{0.36f};
std::atomic_bool g_speedAutoSprint{true};

std::atomic_bool g_flyEnabled{false};
std::atomic_int g_flyMode{0};
std::atomic<float> g_flySpeed{0.35f};
std::atomic<float> g_flyVerticalSpeed{0.25f};
std::atomic<float> g_flyGlideSpeed{0.06f};

std::atomic_bool g_stepEnabled{false};
std::atomic<float> g_stepHeight{1.0f};

float g_stepCooldownUntilMs = 0.0f;
bool g_stepArmed = false;

std::atomic_bool g_blockFlyEnabled{false};
std::atomic_int g_blockFlyDelay{3};
std::atomic_bool g_blockFlyBehind{true};

std::atomic_bool g_debug{false};
float g_flyGravityComp = 0.0784f;
float g_flyLastSetVy = 0.0f;
float g_flyLastDesiredY = 0.0f;
bool g_flyCompValid = false;

std::atomic<void *> g_clientInstance{nullptr};
std::atomic<void *> g_localPlayer{nullptr};
std::atomic<void *> g_gameMode{nullptr};

std::mutex g_initMutex;
bool g_installed = false;
bool g_clientHookInstalled = false;
bool g_tickHookInstalled = false;
bool g_baseTickHookInstalled = false;
bool g_baseTickHookAttempted = false;
bool g_packetHookInstalled = false;
uintptr_t g_normalTickAddress = 0;
std::chrono::steady_clock::time_point g_lastInitAttempt{};
std::atomic<uint64_t> g_tickCounter{0};
uint64_t g_lastPlaceTick = 0;
uint64_t g_lastDebugTick = 0;

bool safeRead(uintptr_t address, void *out, size_t size) {
  if (address < 0x1000 || !out || size == 0) return false;
  iovec local{out, size};
  iovec remote{reinterpret_cast<void *>(address), size};
  return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) ==
         static_cast<ssize_t>(size);
}

template <typename T> bool readValue(uintptr_t address, T &out) {
  return safeRead(address, &out, sizeof(T));
}

bool safeWrite(uintptr_t address, const void *data, size_t size) {
  if (address < 0x1000 || !data || size == 0) return false;
  iovec local{const_cast<void *>(data), size};
  iovec remote{reinterpret_cast<void *>(address), size};
  return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) ==
         static_cast<ssize_t>(size);
}

bool readPointer(uintptr_t address, uintptr_t &out) {
  return readValue(address, out) && out >= 0x1000;
}

bool isMinecraftAddress(uintptr_t address);

bool isFiniteVec3(const float *value) {
  return std::isfinite(value[0]) && std::isfinite(value[1]) &&
         std::isfinite(value[2]);
}

float horizontalLength(float x, float z) { return std::sqrt(x * x + z * z); }

float approach(float current, float target, float maxDelta) {
  const float delta = std::clamp(target - current, -maxDelta, maxDelta);
  return current + delta;
}

void logInfo(const char *message) {
  __android_log_print(ANDROID_LOG_INFO, kTag, "%s", message);
}

void logWarning(const char *message) {
  __android_log_print(ANDROID_LOG_WARN, kTag, "%s", message);
}

bool stateVectorFor(void *actor, uintptr_t &stateVector) {
  if (!actor) return false;
  uintptr_t component = 0;
  if (!readPointer(reinterpret_cast<uintptr_t>(actor) +
                       kActorStateVectorComponent,
                   component)) {
    return false;
  }
  if ((component & 7u) != 0) return false;
  stateVector = component;
  return true;
}

bool getState(void *actor, float *position, float *previous, float *velocity) {
  uintptr_t state = 0;
  if (!stateVectorFor(actor, state)) return false;
  if (!safeRead(state + kStatePosition, position, sizeof(float) * 3) ||
      !safeRead(state + kStatePreviousPosition, previous, sizeof(float) * 3) ||
      !safeRead(state + kStateVelocity, velocity, sizeof(float) * 3)) {
    return false;
  }
  return isFiniteVec3(position) && isFiniteVec3(previous) &&
         isFiniteVec3(velocity) && std::fabs(position[0]) < 3.0e7f &&
         std::fabs(position[1]) < 3.0e7f &&
         std::fabs(position[2]) < 3.0e7f;
}

bool writeVelocity(void *actor, float vx, float vy, float vz) {
  uintptr_t state = 0;
  if (!stateVectorFor(actor, state)) return false;
  const float velocity[3] = {vx, vy, vz};
  return safeWrite(state + kStateVelocity, velocity, sizeof(velocity));
}

bool writePositionY(void *actor, float y) {
  uintptr_t state = 0;
  if (!stateVectorFor(actor, state)) return false;
  return safeWrite(state + kStatePosition + sizeof(float), &y, sizeof(y));
}

bool readYawPitch(void *actor, float &yaw, float &pitch) {
  if (!actor) return false;
  uintptr_t component = 0;
  if (!readPointer(reinterpret_cast<uintptr_t>(actor) +
                       kActorRotationComponent,
                   component)) {
    return false;
  }
  if ((component & 3u) != 0) return false;
  float values[2]{};
  if (!safeRead(component, values, sizeof(values))) return false;
  if (!std::isfinite(values[0]) || !std::isfinite(values[1])) return false;
  pitch = values[0];
  yaw = values[1];
  return true;
}

void forwardFromYaw(float yaw, float &x, float &z) {
  const float radians = yaw * kDegToRad;
  x = -std::sin(radians);
  z = std::cos(radians);
}

bool packetInputActive() {
  return g_packetHookInstalled &&
         g_packetInputActive.load(std::memory_order_relaxed);
}

bool packetBit(int bit) {
  return ((g_packetInputBits.load(std::memory_order_relaxed) >> bit) & 1ULL) != 0;
}

double steadyMs() {
  return static_cast<double>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

// Resolves the horizontal movement direction in world space. Prefer the
// direction the game is already moving the player (robust against local vs.
// world packet vector conventions); fall back to converting the local
// PlayerAuthInput::Move vector (strafe, forward) through the player's yaw.
bool resolveMoveDir(void *actor, const float *velocity, float &dirX,
                    float &dirZ) {
  const float hSpeed = horizontalLength(velocity[0], velocity[2]);
  if (hSpeed > 0.025f) {
    dirX = velocity[0] / hSpeed;
    dirZ = velocity[2] / hSpeed;
    return true;
  }
  if (!packetInputActive()) return false;
  const float strafe = g_packetMoveX.load(std::memory_order_relaxed);
  const float forward = g_packetMoveZ.load(std::memory_order_relaxed);
  if (horizontalLength(strafe, forward) < 0.01f) return false;
  float yaw = 0.0f;
  float pitch = 0.0f;
  if (!readYawPitch(actor, yaw, pitch)) return false;
  const float rad = yaw * kDegToRad;
  const float fwdX = -std::sin(rad);
  const float fwdZ = std::cos(rad);
  const float rightX = std::cos(rad);
  const float rightZ = std::sin(rad);
  dirX = fwdX * forward + rightX * strafe;
  dirZ = fwdZ * forward + rightZ * strafe;
  const float len = horizontalLength(dirX, dirZ);
  if (len < 0.001f) return false;
  dirX /= len;
  dirZ /= len;
  return true;
}

void applySpeed(void *actor) {
  if (!g_speedEnabled.load(std::memory_order_relaxed)) return;
  float position[3]{};
  float previous[3]{};
  float velocity[3]{};
  if (!getState(actor, position, previous, velocity)) return;

  gameecs::MoveInputState inputState{};
  const bool haveInput = gameecs::readMoveInput(actor, inputState);
  if (haveInput && inputState.sneaking) return;

  const float hSpeed = horizontalLength(velocity[0], velocity[2]);
  const bool moving = packetInputActive() || hSpeed > 0.02f;
  if (!moving) return;

  const bool onGround = gameecs::hasOnGround(actor);
  if (haveInput && g_speedAutoSprint.load(std::memory_order_relaxed) &&
      onGround && !inputState.sprinting) {
    gameecs::setMoveSprinting(actor, true);
  }

  const int mode = g_speedMode.load(std::memory_order_relaxed);
  const bool allowed = (mode == 0 && onGround) || (mode == 1) ||
                       (mode == 2 && !onGround);
  if (!allowed) return;

  const float multiplier = std::clamp(
      g_speedMultiplier.load(std::memory_order_relaxed), 1.0f, 1.6f);
  const float cap = std::clamp(
      g_speedMax.load(std::memory_order_relaxed), 0.28f, 0.45f);
  const float target = std::min(cap, kVanillaGroundSpeed * multiplier);

  if (hSpeed < 0.02f) {
    // Seed a gentle forward push from rest instead of teleporting to target
    // speed; the game accelerates from here and we ramp the rest.
    float dirX = 0.0f;
    float dirZ = 0.0f;
    if (!resolveMoveDir(actor, velocity, dirX, dirZ)) return;
    writeVelocity(actor, dirX * 0.05f, velocity[1], dirZ * 0.05f);
    return;
  }
  if (hSpeed >= target) return;

  // Human-like ramp: bounded acceleration per tick toward the configured
  // target, never overshooting it; drag/deceleration is left to the game.
  const float add = std::min(target - hSpeed, kSpeedAccelPerTick);
  const float scale = (hSpeed + add) / hSpeed;
  writeVelocity(actor, velocity[0] * scale, velocity[1], velocity[2] * scale);
}

void applyFly(void *actor) {
  if (!g_flyEnabled.load(std::memory_order_relaxed)) {
    g_flyCompValid = false;
    return;
  }
  float position[3]{};
  float previous[3]{};
  float velocity[3]{};
  if (!getState(actor, position, previous, velocity)) return;

  gameecs::MoveInputState inputState{};
  const bool haveInput = gameecs::readMoveInput(actor, inputState);

  // Creative-like vertical control: hold jump to rise, sneak to sink, release
  // to hover. Packet bits are authoritative while the packet hook is active.
  bool jumping = false;
  bool sneaking = false;
  if (g_packetHookInstalled) {
    jumping = packetBit(kBitJumping) || packetBit(kBitJumpDown) ||
              packetBit(kBitAscend);
    sneaking = packetBit(kBitSneaking) || packetBit(kBitSneakDown) ||
               packetBit(kBitDescend);
  } else if (haveInput) {
    jumping = inputState.jumping;
    sneaking = inputState.sneaking;
  }
  if (sneaking) jumping = false;

  // Self-calibrating gravity compensation: whatever the game subtracts from
  // our vertical velocity during the tick is added back, so hovering with no
  // input is truly neutral instead of drifting upward or sinking.
  // Only calibrate while hovering (no vertical input): then the observed
  // change in velocity is purely the game's gravity and drag, so the loop
  // converges to the exact per-tick gravity value of this build.
  if (g_flyCompValid && std::fabs(g_flyLastDesiredY) < 0.001f) {
    const float observedDelta = velocity[1] - g_flyLastSetVy;
    if (std::isfinite(observedDelta) && observedDelta > -0.6f &&
        observedDelta < 0.6f) {
      const float measured = std::clamp(-observedDelta, 0.0f, 0.16f);
      g_flyGravityComp = std::clamp(
          g_flyGravityComp * 0.88f + measured * 0.12f, 0.0f, 0.16f);
    }
  }

  const float hSpeed = horizontalLength(velocity[0], velocity[2]);
  const bool active = packetInputActive() ||
                      (!g_packetHookInstalled && hSpeed > 0.02f);

  float targetX = 0.0f;
  float targetZ = 0.0f;
  if (active) {
    float dirX = 0.0f;
    float dirZ = 0.0f;
    if (resolveMoveDir(actor, velocity, dirX, dirZ)) {
      const float speed = std::clamp(
          g_flySpeed.load(std::memory_order_relaxed), 0.08f, 0.65f);
      targetX = dirX * speed;
      targetZ = dirZ * speed;
    }
  }

  const float vertical = std::clamp(
      g_flyVerticalSpeed.load(std::memory_order_relaxed), 0.08f, 0.5f);
  const float glide = std::clamp(
      g_flyGlideSpeed.load(std::memory_order_relaxed), 0.01f, 0.2f);
  const int mode = g_flyMode.load(std::memory_order_relaxed);

  float desiredY = 0.0f;
  if (jumping) {
    desiredY = vertical;
  } else if (sneaking) {
    desiredY = -vertical;
  } else if (mode == 1) {
    desiredY = -glide;
  }

  float vx = 0.0f;
  float vz = 0.0f;
  if (active) {
    vx = approach(velocity[0], targetX, 0.05f);
    vz = approach(velocity[2], targetZ, 0.05f);
  } else {
    vx = velocity[0] * 0.60f;
    vz = velocity[2] * 0.60f;
  }

  const float setVy = desiredY + g_flyGravityComp;
  writeVelocity(actor, vx, setVy, vz);
  g_flyLastSetVy = setVy;
  g_flyLastDesiredY = desiredY;
  g_flyCompValid = true;
}

void applyStep(void *actor) {
  if (!g_stepEnabled.load(std::memory_order_relaxed)) return;
  if (!gameecs::hasOnGround(actor)) {
    g_stepArmed = false;
    return;
  }

  gameecs::MoveInputState inputState{};
  if (gameecs::readMoveInput(actor, inputState) && inputState.sneaking) {
    g_stepArmed = false;
    return;
  }

  float position[3]{};
  float previous[3]{};
  float velocity[3]{};
  if (!getState(actor, position, previous, velocity)) return;

  const float hSpeed = horizontalLength(velocity[0], velocity[2]);
  const float progress =
      horizontalLength(position[0] - previous[0], position[2] - previous[2]);
  const bool hasInput = packetInputActive() || hSpeed > 0.04f;

  if (!hasInput) {
    g_stepArmed = false;
    return;
  }
  // Real horizontal movement means we are not blocked; re-arm for later.
  if (progress > 0.03f) {
    g_stepArmed = false;
    return;
  }

  // Only treat as blocked once the game has repeatedly failed to advance us
  // while move input is held. This filters the initial acceleration tick and
  // standing-still jitter, so stepping only triggers at an actual obstacle.
  static int blockedTicks = 0;
  const bool blockedTick =
      (hSpeed > 0.015f || packetInputActive()) && progress < 0.006f;
  if (!blockedTick) {
    blockedTicks = 0;
    return;
  }
  if (blockedTicks < 2) {
    ++blockedTicks;
    return;
  }

  const double now = steadyMs();
  if (now < static_cast<double>(g_stepCooldownUntilMs)) return;
  if (g_stepArmed) return;  // already stepped here; wait for real progress

  const float height = std::clamp(
      g_stepHeight.load(std::memory_order_relaxed), 0.6f, 1.5f);
  const float newY = position[1] + height;
  if (!std::isfinite(newY) || newY < -1000.0f || newY > 1000.0f) return;
  if (!writePositionY(actor, newY)) return;

  // Carry horizontal momentum so the player actually lands on the step.
  float dirX = 0.0f;
  float dirZ = 0.0f;
  if (resolveMoveDir(actor, velocity, dirX, dirZ)) {
    const float carry = std::max(hSpeed, 0.16f);
    writeVelocity(actor, dirX * carry, 0.0f, dirZ * carry);
  }

  g_stepCooldownUntilMs = static_cast<float>(now + 320.0);
  g_stepArmed = true;
  blockedTicks = 0;
}

bool inventoryFor(void *player, uintptr_t &begin, size_t &count) {
  if (!player) return false;
  uintptr_t proxy = 0;
  uintptr_t container = 0;
  if (!readPointer(reinterpret_cast<uintptr_t>(player) + kPlayerInventory,
                   proxy) ||
      !readPointer(proxy + kPlayerInventoryProxyContainer, container)) {
    container = reinterpret_cast<uintptr_t>(gameecs::handItemContainer(player));
    if (container < 0x1000) return false;
  }
  uintptr_t itemsBegin = 0;
  uintptr_t itemsEnd = 0;
  if (!readPointer(container + kContainerItems, itemsBegin) ||
      !readPointer(container + kContainerItems + sizeof(uintptr_t), itemsEnd)) {
    return false;
  }
  if (itemsEnd < itemsBegin || (itemsEnd - itemsBegin) % kItemStackSize != 0) {
    return false;
  }
  const size_t slots = (itemsEnd - itemsBegin) / kItemStackSize;
  if (slots < 9 || slots > 64) return false;
  begin = itemsBegin;
  count = slots;
  return true;
}

int selectedHotbarSlot(void *player, void *handStack) {
  uintptr_t begin = 0;
  size_t count = 0;
  if (!inventoryFor(player, begin, count)) return 0;
  const uintptr_t handAddress = reinterpret_cast<uintptr_t>(handStack);
  if (handAddress >= begin && handAddress < begin + count * kItemStackSize) {
    const size_t slot = (handAddress - begin) / kItemStackSize;
    return slot <= 8 ? static_cast<int>(slot) : 0;
  }

  uintptr_t handItem = 0;
  uint16_t handAux = 0;
  uint8_t handCount = 0;
  const bool haveHand = readValue(handAddress + kItemStackItem, handItem) &&
                        readValue(handAddress + kItemStackAux, handAux) &&
                        readValue(handAddress + kItemStackCount, handCount);
  if (!haveHand) return 0;

  const size_t limit = std::min<size_t>(count, 9);
  for (size_t slot = 0; slot < limit; ++slot) {
    const uintptr_t stack = begin + slot * kItemStackSize;
    uintptr_t item = 0;
    uint16_t aux = 0;
    uint8_t itemCount = 0;
    if (!readValue(stack + kItemStackItem, item) ||
        !readValue(stack + kItemStackAux, aux) ||
        !readValue(stack + kItemStackCount, itemCount)) {
      continue;
    }
    if (item == handItem && aux == handAux && itemCount == handCount) {
      return static_cast<int>(slot);
    }
  }
  return 0;
}

bool placeAtTarget(void *player, void *gameMode, const BlockPos &target,
                   int hotbarSlot, void *handStack) {
  const auto fn = reinterpret_cast<UseItemOnFn>(
      g_useItemOn.load(std::memory_order_acquire));
  if (!fn || !gameMode || !handStack) return false;

  static const int kDx[6] = {0, 0, 0, 0, -1, 1};
  static const int kDy[6] = {-1, 1, 0, 0, 0, 0};
  static const int kDz[6] = {0, 0, -1, 1, 0, 0};
  static const uint8_t kFace[6] = {1, 0, 3, 2, 5, 4};
  static const float kNormalX[6] = {0, 0, 0, 0, 1, -1};
  static const float kNormalY[6] = {1, -1, 0, 0, 0, 0};
  static const float kNormalZ[6] = {0, 0, 1, -1, 0, 0};

  for (int i = 0; i < 6; ++i) {
    const int nx = target.x + kDx[i];
    const int ny = target.y + kDy[i];
    const int nz = target.z + kDz[i];
    // No block-state calls here: the game itself validates the face/target in
    // useItemOn and simply rejects invalid clicks, avoiding any risky vtable
    // dispatch that could crash the process.
    BlockPos clickBlock{nx, ny, nz};
    const Vec3 clickPoint{
        static_cast<float>(nx) + 0.5f + kNormalX[i] * 0.5f,
        static_cast<float>(ny) + 0.5f + kNormalY[i] * 0.5f,
        static_cast<float>(nz) + 0.5f + kNormalZ[i] * 0.5f};
    const bool placed = fn(gameMode, handStack, &clickBlock, kFace[i],
                           &clickPoint, hotbarSlot, nullptr, false);
    if (placed) return true;
  }
  return false;
}

void applyBlockFly(void *actor) {
  if (!g_blockFlyEnabled.load(std::memory_order_relaxed)) return;
  const uintptr_t gameMode = reinterpret_cast<uintptr_t>(
      g_gameMode.load(std::memory_order_acquire));
  if (!gameMode) return;

  const uint64_t tick = g_tickCounter.load(std::memory_order_relaxed);
  const int delay = std::clamp(
      g_blockFlyDelay.load(std::memory_order_relaxed), 1, 10);
  if (tick - g_lastPlaceTick < static_cast<uint64_t>(delay)) return;

  if (gameecs::hasOnGround(actor)) {
    g_lastPlaceTick = tick;
    return;
  }

  void *handStack = gameecs::handItemStack(actor, 0);
  if (!handStack) return;
  uint8_t count = 0;
  if (!readValue(reinterpret_cast<uintptr_t>(handStack) + kItemStackCount,
                 count) ||
      count == 0) {
    return;
  }

  float position[3]{};
  float previous[3]{};
  float velocity[3]{};
  if (!getState(actor, position, previous, velocity)) return;

  const int hotbarSlot = selectedHotbarSlot(actor, handStack);
  void *gameModePtr = reinterpret_cast<void *>(gameMode);

  const int underX = static_cast<int>(std::floor(position[0]));
  const int underY = static_cast<int>(std::floor(position[1])) - 1;
  const int underZ = static_cast<int>(std::floor(position[2]));
  const BlockPos under{underX, underY, underZ};
  bool placed = placeAtTarget(actor, gameModePtr, under, hotbarSlot, handStack);

  if (!placed && g_blockFlyBehind.load(std::memory_order_relaxed)) {
    const float hSpeed = horizontalLength(velocity[0], velocity[2]);
    float dirX = 0.0f;
    float dirZ = 0.0f;
    if (hSpeed > 0.015f) {
      dirX = velocity[0] / hSpeed;
      dirZ = velocity[2] / hSpeed;
    } else {
      float yaw = 0.0f;
      float pitch = 0.0f;
      if (readYawPitch(actor, yaw, pitch)) forwardFromYaw(yaw, dirX, dirZ);
    }
    if (horizontalLength(dirX, dirZ) > 0.01f) {
      const BlockPos behind{
          static_cast<int>(std::floor(position[0] - dirX * 0.95f)),
          underY,
          static_cast<int>(std::floor(position[2] - dirZ * 0.95f))};
      if (behind.x != under.x || behind.y != under.y ||
          behind.z != under.z) {
        placed = placeAtTarget(actor, gameModePtr, behind, hotbarSlot,
                               handStack);
      }
    }
  }

  if (placed) {
    g_lastPlaceTick = tick;
  }
}

void applyPreTick(void *actor) {
  if (!actor) return;
  void *localPlayer = g_localPlayer.load(std::memory_order_relaxed);
  if (!localPlayer || actor != localPlayer) return;

  const uint64_t tick =
      g_tickCounter.fetch_add(1, std::memory_order_relaxed) + 1;
  applyStep(actor);
  const bool flying = g_flyEnabled.load(std::memory_order_relaxed);
  if (flying) {
    applyFly(actor);
  } else {
    applySpeed(actor);
  }

  if (g_debug.load(std::memory_order_relaxed) &&
      tick - g_lastDebugTick >= 40) {
    g_lastDebugTick = tick;
    float position[3]{};
    float previous[3]{};
    float velocity[3]{};
    if (getState(actor, position, previous, velocity)) {
      __android_log_print(
          ANDROID_LOG_INFO, kTag,
          "tick=%llu pos=(%.2f,%.2f,%.2f) vel=(%.3f,%.3f,%.3f) "
          "speed=%d fly=%d step=%d blockfly=%d",
          static_cast<unsigned long long>(tick),
          static_cast<double>(position[0]), static_cast<double>(position[1]),
          static_cast<double>(position[2]),
          static_cast<double>(velocity[0]), static_cast<double>(velocity[1]),
          static_cast<double>(velocity[2]),
          g_speedEnabled.load(std::memory_order_relaxed) ? 1 : 0,
          g_flyEnabled.load(std::memory_order_relaxed) ? 1 : 0,
          g_stepEnabled.load(std::memory_order_relaxed) ? 1 : 0,
          g_blockFlyEnabled.load(std::memory_order_relaxed) ? 1 : 0);
    }
  }
}

void applyPostTick(void *actor) {
  if (!actor) return;
  void *localPlayer = g_localPlayer.load(std::memory_order_relaxed);
  if (localPlayer && actor == localPlayer) applyBlockFly(actor);
}

void baseTickDetour(void *actor) {
  applyPreTick(actor);
  if (g_baseTickOriginal) g_baseTickOriginal(actor);
  applyPostTick(actor);
}

bool isMinecraftAddress(uintptr_t address) {
  Dl_info info{};
  if (dladdr(reinterpret_cast<void *>(address), &info) == 0) return true;
  return info.dli_fname == nullptr ||
         std::strstr(info.dli_fname, kMinecraftLibrary) != nullptr;
}

bool installBaseTickHook(void *localPlayer) {
  if (g_baseTickHookInstalled) return true;
  if (g_baseTickHookAttempted || !localPlayer) return false;
  g_baseTickHookAttempted = true;

  auto **vtable = *reinterpret_cast<void ***>(localPlayer);
  if (!vtable) {
    logWarning("Local player vtable is null");
    return false;
  }
  const uintptr_t baseTick = reinterpret_cast<uintptr_t>(vtable[25]);
  if (!baseTick || baseTick == g_normalTickAddress) {
    logWarning("Actor::baseTick vtable entry is invalid");
    return false;
  }
  if (!isMinecraftAddress(baseTick)) {
    logWarning("Actor::baseTick vtable entry is not in libminecraftpe");
    return false;
  }
  if (pl::memory::hook(
          reinterpret_cast<pl::memory::FuncPtr>(baseTick),
          reinterpret_cast<pl::memory::FuncPtr>(baseTickDetour),
          reinterpret_cast<pl::memory::FuncPtr *>(&g_baseTickOriginal)) != 0) {
    logWarning("Unable to hook Actor::baseTick");
    return false;
  }
  g_baseTickHookInstalled = true;
  __android_log_print(ANDROID_LOG_INFO, kTag,
                      "Actor::baseTick hooked at %p (vtable[25])",
                      reinterpret_cast<void *>(baseTick));
  return true;
}

void normalTickDetour(void *actor) {
  if (actor) {
    void *previous = g_localPlayer.exchange(actor, std::memory_order_acq_rel);
    if (previous && previous != actor) {
      __android_log_print(ANDROID_LOG_WARN, kTag,
                          "local player changed %p -> %p", previous, actor);
    }
    if (!g_baseTickHookInstalled && !g_baseTickHookAttempted) {
      installBaseTickHook(actor);
    }
  }
  if (!g_baseTickHookInstalled) applyPreTick(actor);
  if (g_normalTickOriginal) g_normalTickOriginal(actor);
  if (!g_baseTickHookInstalled) applyPostTick(actor);
}

void *clientInstanceUpdateDetour(void *clientInstance, bool value) {
  void *result = g_clientUpdateOriginal
                     ? g_clientUpdateOriginal(clientInstance, value)
                     : nullptr;
  if (clientInstance) {
    g_clientInstance.store(clientInstance, std::memory_order_release);
    uintptr_t gm = 0;
    if (readPointer(reinterpret_cast<uintptr_t>(clientInstance) +
                        kClientInstanceGameMode,
                    gm)) {
      g_gameMode.store(reinterpret_cast<void *>(gm),
                       std::memory_order_release);
    }
    if (g_getLocalPlayer) {
      void *localPlayer = g_getLocalPlayer(clientInstance);
      if (localPlayer) {
        g_localPlayer.store(localPlayer, std::memory_order_release);
        installBaseTickHook(localPlayer);
      }
    }
  } else {
    g_clientInstance.store(nullptr, std::memory_order_release);
    g_gameMode.store(nullptr, std::memory_order_release);
    g_localPlayer.store(nullptr, std::memory_order_release);
  }
  return result;
}

void *playerAuthInputWriteDetour(void *packet, void *a1, void *a2, void *a3) {
  if (packet) {
    float analog[2]{};
    float move[2]{};
    float raw[2]{};
    const bool haveAnalog =
        safeRead(reinterpret_cast<uintptr_t>(packet) + kPacketAnalogMove,
                 analog, sizeof(analog));
    const bool haveMove =
        safeRead(reinterpret_cast<uintptr_t>(packet) + kPacketMove, move,
                 sizeof(move));
    const bool haveRaw =
        safeRead(reinterpret_cast<uintptr_t>(packet) + kPacketRawMove, raw,
                 sizeof(raw));
    float magnitude = 0.0f;
    if (haveAnalog) magnitude = std::max(magnitude, horizontalLength(analog[0], analog[1]));
    if (haveMove) magnitude = std::max(magnitude, horizontalLength(move[0], move[1]));
    if (haveRaw) magnitude = std::max(magnitude, horizontalLength(raw[0], raw[1]));
    if (haveMove) {
      g_packetMoveX.store(move[0], std::memory_order_relaxed);
      g_packetMoveZ.store(move[1], std::memory_order_relaxed);
    }
    uint64_t bits = 0;
    if (safeRead(reinterpret_cast<uintptr_t>(packet) + kPacketInputData, &bits,
                 sizeof(bits))) {
      g_packetInputBits.store(bits, std::memory_order_relaxed);
    }
    g_packetInputActive.store(magnitude > 0.02f, std::memory_order_relaxed);
  }
  return g_playerAuthInputWriteOriginal
             ? g_playerAuthInputWriteOriginal(packet, a1, a2, a3)
             : nullptr;
}

bool installPacketHook(uintptr_t gameBase) {
  if (g_packetHookInstalled) return true;
  if (gameBase == 0) return false;
  const uintptr_t address = gameBase + kPlayerAuthInputWriteOffset;
  static const unsigned char kPrologue[16] = {
      0xfd, 0x7b, 0xbc, 0xa9, 0xf7, 0x0b, 0x00, 0xf9,
      0xf6, 0x57, 0x02, 0xa9, 0xf4, 0x4f, 0x03, 0xa9};
  unsigned char actual[16]{};
  if (!safeRead(address, actual, sizeof(actual))) {
    logWarning("PlayerAuthInput::write is not readable");
    return false;
  }
  if (std::memcmp(actual, kPrologue, sizeof(kPrologue)) != 0) {
    logWarning("PlayerAuthInput::write prologue mismatch");
    return false;
  }
  if (pl::memory::hook(
          reinterpret_cast<pl::memory::FuncPtr>(address),
          reinterpret_cast<pl::memory::FuncPtr>(playerAuthInputWriteDetour),
          reinterpret_cast<pl::memory::FuncPtr *>(
              &g_playerAuthInputWriteOriginal)) != 0) {
    logWarning("Unable to hook PlayerAuthInput::write");
    return false;
  }
  g_packetHookInstalled = true;
  __android_log_print(ANDROID_LOG_INFO, kTag,
                      "PlayerAuthInput::write hooked at %p",
                      reinterpret_cast<void *>(address));
  return true;
}

bool initialize() {
  std::lock_guard<std::mutex> lock(g_initMutex);
  if (g_installed) return true;

  const auto now = std::chrono::steady_clock::now();
  if (g_lastInitAttempt.time_since_epoch().count() != 0 &&
      now - g_lastInitAttempt < std::chrono::seconds(2)) {
    return false;
  }
  g_lastInitAttempt = now;

  const uintptr_t normalTickAddress =
      pl::memory::resolveSignature(kNormalTickSignature, kMinecraftLibrary);
  const uintptr_t clientUpdateAddress = pl::memory::resolveSignature(
      kClientInstanceUpdateSignature, kMinecraftLibrary);
  const uintptr_t localPlayerAddress = pl::memory::resolveSignature(
      kClientInstanceGetLocalPlayerSignature, kMinecraftLibrary);
  if (!normalTickAddress || !clientUpdateAddress || !localPlayerAddress) {
    logWarning("Unable to resolve required Minecraft signatures");
    return false;
  }
  g_normalTickAddress = normalTickAddress;
  if (!g_getLocalPlayer) {
    g_getLocalPlayer = reinterpret_cast<GetLocalPlayerFn>(localPlayerAddress);
  }

  uintptr_t useItemOn = pl::memory::resolveVtableFunction(
      "12SurvivalMode", kSurvivalUseItemOnSlot, kMinecraftLibrary);
  if (!useItemOn) {
    useItemOn = pl::memory::resolveVtableFunction(
        "8GameMode", kGameModeUseItemOnSlot, kMinecraftLibrary);
  }
  if (useItemOn) {
    g_useItemOn.store(useItemOn, std::memory_order_release);
  }

  if (!g_clientHookInstalled) {
    if (pl::memory::hook(
            reinterpret_cast<pl::memory::FuncPtr>(clientUpdateAddress),
            reinterpret_cast<pl::memory::FuncPtr>(clientInstanceUpdateDetour),
            reinterpret_cast<pl::memory::FuncPtr *>(
                &g_clientUpdateOriginal)) != 0) {
      logWarning("Unable to hook ClientInstance::update");
      return false;
    }
    g_clientHookInstalled = true;
  }

  if (!g_tickHookInstalled) {
    if (pl::memory::hook(
            reinterpret_cast<pl::memory::FuncPtr>(normalTickAddress),
            reinterpret_cast<pl::memory::FuncPtr>(normalTickDetour),
            reinterpret_cast<pl::memory::FuncPtr *>(&g_normalTickOriginal)) !=
        0) {
      logWarning("Unable to hook LocalPlayer::normalTick");
      return false;
    }
    g_tickHookInstalled = true;
  }

  Dl_info info{};
  uintptr_t gameBase = 0;
  if (dladdr(reinterpret_cast<void *>(normalTickAddress), &info) != 0) {
    gameBase = reinterpret_cast<uintptr_t>(info.dli_fbase);
  }
  if (!installPacketHook(gameBase)) {
    logWarning("Packet input tracking disabled");
  }

  g_installed = true;
  __android_log_print(ANDROID_LOG_INFO, kTag,
                      "movement modules initialized: tick=%p update=%p "
                      "useItemOn=%p",
                      reinterpret_cast<void *>(normalTickAddress),
                      reinterpret_cast<void *>(clientUpdateAddress),
                      reinterpret_cast<void *>(useItemOn));
  return true;
}

}  // namespace

#define JNI_MOVEMENT_PREFIX(call) \
  Java_org_levimc_launcher_core_mods_inbuilt_nativemod_MovementNative_##call

extern "C" JNIEXPORT jboolean JNICALL JNI_MOVEMENT_PREFIX(nativeInit)(
    JNIEnv *, jclass) {
  return initialize() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetSpeedEnabled)(JNIEnv *, jclass,
                                           jboolean enabled) {
  g_speedEnabled.store(enabled == JNI_TRUE, std::memory_order_relaxed);
  if (enabled == JNI_TRUE) {
    g_flyEnabled.store(false, std::memory_order_relaxed);
  }
}

extern "C" JNIEXPORT jboolean JNICALL
JNI_MOVEMENT_PREFIX(nativeIsSpeedEnabled)(JNIEnv *, jclass) {
  return g_speedEnabled.load(std::memory_order_relaxed) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetSpeedMode)(JNIEnv *, jclass, jint mode) {
  g_speedMode.store(std::clamp(static_cast<int>(mode), 0, 2),
                    std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetSpeedMultiplier)(JNIEnv *, jclass,
                                              jfloat multiplier) {
  if (!std::isfinite(multiplier)) return;
  g_speedMultiplier.store(std::clamp(static_cast<float>(multiplier), 1.0f, 1.6f),
                          std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetSpeedMax)(JNIEnv *, jclass, jfloat maxSpeed) {
  if (!std::isfinite(maxSpeed)) return;
  g_speedMax.store(std::clamp(static_cast<float>(maxSpeed), 0.28f, 0.45f),
                   std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetSpeedAutoSprint)(JNIEnv *, jclass,
                                              jboolean enabled) {
  g_speedAutoSprint.store(enabled == JNI_TRUE, std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetFlyEnabled)(JNIEnv *, jclass, jboolean enabled) {
  g_flyEnabled.store(enabled == JNI_TRUE, std::memory_order_relaxed);
  if (enabled == JNI_TRUE) {
    g_speedEnabled.store(false, std::memory_order_relaxed);
  } else {
    g_flyCompValid = false;
  }
}

extern "C" JNIEXPORT jboolean JNICALL
JNI_MOVEMENT_PREFIX(nativeIsFlyEnabled)(JNIEnv *, jclass) {
  return g_flyEnabled.load(std::memory_order_relaxed) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetFlyMode)(JNIEnv *, jclass, jint mode) {
  g_flyMode.store(std::clamp(static_cast<int>(mode), 0, 1),
                  std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetFlySpeed)(JNIEnv *, jclass, jfloat speed) {
  if (!std::isfinite(speed)) return;
  g_flySpeed.store(std::clamp(static_cast<float>(speed), 0.08f, 0.65f),
                   std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetFlyVerticalSpeed)(JNIEnv *, jclass,
                                               jfloat speed) {
  if (!std::isfinite(speed)) return;
  g_flyVerticalSpeed.store(
      std::clamp(static_cast<float>(speed), 0.08f, 0.5f),
      std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetFlyGlideSpeed)(JNIEnv *, jclass, jfloat speed) {
  if (!std::isfinite(speed)) return;
  g_flyGlideSpeed.store(std::clamp(static_cast<float>(speed), 0.01f, 0.2f),
                        std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetStepEnabled)(JNIEnv *, jclass, jboolean enabled) {
  g_stepEnabled.store(enabled == JNI_TRUE, std::memory_order_relaxed);
}

extern "C" JNIEXPORT jboolean JNICALL
JNI_MOVEMENT_PREFIX(nativeIsStepEnabled)(JNIEnv *, jclass) {
  return g_stepEnabled.load(std::memory_order_relaxed) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetStepHeight)(JNIEnv *, jclass, jfloat height) {
  if (!std::isfinite(height)) return;
  g_stepHeight.store(std::clamp(static_cast<float>(height), 0.6f, 1.5f),
                     std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetBlockFlyEnabled)(JNIEnv *, jclass,
                                              jboolean enabled) {
  g_blockFlyEnabled.store(enabled == JNI_TRUE, std::memory_order_relaxed);
}

extern "C" JNIEXPORT jboolean JNICALL
JNI_MOVEMENT_PREFIX(nativeIsBlockFlyEnabled)(JNIEnv *, jclass) {
  return g_blockFlyEnabled.load(std::memory_order_relaxed) ? JNI_TRUE
                                                           : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetBlockFlyDelay)(JNIEnv *, jclass, jint ticks) {
  g_blockFlyDelay.store(std::clamp(static_cast<int>(ticks), 1, 10),
                        std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetBlockFlyBehind)(JNIEnv *, jclass,
                                             jboolean enabled) {
  g_blockFlyBehind.store(enabled == JNI_TRUE, std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetDebug)(JNIEnv *, jclass, jboolean enabled) {
  g_debug.store(enabled == JNI_TRUE, std::memory_order_relaxed);
}

#undef JNI_MOVEMENT_PREFIX
