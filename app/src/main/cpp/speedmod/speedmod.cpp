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
#include <cstdio>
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
constexpr uintptr_t kActorAabbComponent = 0x230;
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
constexpr float kStepLookahead = 0.55f;
constexpr float kEyeHeight = 1.62f;
constexpr float kInventoryMoveTickMs = 50.0f;
constexpr float kVanillaWalkSpeedPerTick = kVanillaGroundSpeed * 0.77f;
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

struct Aabb {
  float minX;
  float minY;
  float minZ;
  float maxX;
  float maxY;
  float maxZ;
};

using UseItemOnFn = bool (*)(void *, void *, const BlockPos *, uint8_t,
                             const Vec3 *, int, const void *, bool);

NormalTickFn g_normalTickOriginal = nullptr;
ClientInstanceUpdateFn g_clientUpdateOriginal = nullptr;
GetLocalPlayerFn g_getLocalPlayer = nullptr;
BaseTickFn g_baseTickOriginal = nullptr;
PlayerAuthInputWriteFn g_playerAuthInputWriteOriginal = nullptr;

std::atomic<uintptr_t> g_useItemOn{0};
std::atomic<uintptr_t> g_isSolidBlockingBlock{0};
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

std::atomic_bool g_inventoryMoveEnabled{false};
std::atomic_bool g_inventoryMoveMenuOpen{false};
std::atomic<int64_t> g_inventoryMoveMenuMs{0};
std::atomic<float> g_inventoryMoveRight{0.0f};
std::atomic<float> g_inventoryMoveForward{0.0f};

std::atomic_bool g_debug{false};

std::atomic<void *> g_clientInstance{nullptr};
std::atomic<void *> g_localPlayer{nullptr};
std::atomic<void *> g_gameMode{nullptr};

std::mutex g_initMutex;
bool g_installed = false;
bool g_clientHookInstalled = false;
bool g_tickHookInstalled = false;
bool g_baseTickHookInstalled = false;
bool g_baseTickHookAttempted = false;
std::atomic_bool g_packetHookInstalled{false};
std::atomic_bool g_packetBitsSeen{false};
std::atomic<int64_t> g_packetBitsMs{0};
std::atomic<int64_t> g_lastNormalTickMs{0};
std::atomic<int64_t> g_lastInventoryApplyMs{0};
std::atomic<int64_t> g_lastFallbackTickMs{0};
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
bool isMinecraftLibraryAddress(uintptr_t address);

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

bool packetBitsAvailable() {
  if (!g_packetHookInstalled.load(std::memory_order_acquire) ||
      !g_packetBitsSeen.load(std::memory_order_acquire)) {
    return false;
  }
  const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  return now - g_packetBitsMs.load(std::memory_order_acquire) < 500;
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

using IsSolidBlockingBlockFn = bool (*)(void *, int32_t, int32_t, int32_t);

bool solidBlockPrologue(uintptr_t candidate) {
  if (!candidate || !isMinecraftLibraryAddress(candidate)) return false;
  uint32_t prologue[13]{};
  return safeRead(candidate, prologue, sizeof(prologue)) &&
         prologue[0] == 0xD10103FFu && prologue[1] == 0xA9027BFDu &&
         prologue[2] == 0xF9001BF3u &&
         // BlockSource::isSolidBlockingBlock(int,int,int) tail-loads the
         // BlockSource pointer and calls its Block getter. This pair
         // distinguishes slot 55 from the similarly-shaped slot 13 wrapper.
         prologue[11] == 0xF9400908u && prologue[12] == 0xD63F0100u;
}

uintptr_t resolveSolidBlockFn(void *region) {
  uintptr_t fn = g_isSolidBlockingBlock.load(std::memory_order_acquire);
  if (fn && solidBlockPrologue(fn)) return fn;
  if (fn) g_isSolidBlockingBlock.store(0, std::memory_order_release);

  static double lastScanMs = -100000.0;
  const double now = steadyMs();
  if (now - lastScanMs < 1000.0) return 0;
  lastScanMs = now;

  if (region) {
    uintptr_t vtable = 0;
    if (readPointer(reinterpret_cast<uintptr_t>(region), vtable) &&
        isMinecraftLibraryAddress(vtable)) {
      for (size_t slot = 0; slot < 96; ++slot) {
        uintptr_t candidate = 0;
        if (!safeRead(vtable + slot * sizeof(uintptr_t), &candidate,
                     sizeof(candidate))) {
          break;
        }
        if (solidBlockPrologue(candidate)) {
          g_isSolidBlockingBlock.store(candidate, std::memory_order_release);
          return candidate;
        }
      }
    }
  }
  // 1.26.x: slot 54 is the BlockPos overload thunk, slot 55 is the int
  // overload. Try the known slot before doing a full RTTI scan.
  const uintptr_t known = pl::memory::resolveVtableFunction(
      "11BlockSource", 55, kMinecraftLibrary);
  if (solidBlockPrologue(known)) {
    g_isSolidBlockingBlock.store(known, std::memory_order_release);
    return known;
  }
  for (size_t slot = 0; slot < 96; ++slot) {
    const uintptr_t candidate = pl::memory::resolveVtableFunction(
        "11BlockSource", slot, kMinecraftLibrary);
    if (solidBlockPrologue(candidate)) {
      g_isSolidBlockingBlock.store(candidate, std::memory_order_release);
      return candidate;
    }
  }
  return 0;
}

bool blockSolidAt(void *actor, int32_t x, int32_t y, int32_t z) {
  if (!actor) return false;
  uintptr_t dimension = 0;
  uintptr_t region = 0;
  if (!readPointer(reinterpret_cast<uintptr_t>(actor) + kPlayerDimension,
                   dimension) ||
      !readPointer(dimension + kDimensionBlockSource, region)) {
    return false;
  }
  uintptr_t vtable = 0;
  if (!readPointer(region, vtable) || !isMinecraftLibraryAddress(vtable)) {
    return false;
  }
  const uintptr_t fn =
      resolveSolidBlockFn(reinterpret_cast<void *>(region));
  if (!fn) return false;
  return reinterpret_cast<IsSolidBlockingBlockFn>(fn)(
      reinterpret_cast<void *>(region), x, y, z);
}

bool standingOnGround(void *actor, const float pos[3], float feetY,
                      const float velocity[3], bool ecsOnGround) {
  if (ecsOnGround) return true;
  if (std::fabs(velocity[1]) > 0.12f) return false;
  // Feet can sit a hair above the surface due to interpolation/collision
  // resolution. Probe a short distance below and cover the AABB footprint so
  // standing on a block edge is still recognized.
  const float drops[] = {0.08f, 0.20f, 0.35f};
  const float offsets[][2] = {
      {0.0f, 0.0f}, {0.26f, 0.0f}, {-0.26f, 0.0f},
      {0.0f, 0.26f}, {0.0f, -0.26f}};
  for (float drop : drops) {
    const int32_t by = static_cast<int32_t>(std::floor(feetY - drop));
    for (const auto &offset : offsets) {
      const int32_t bx =
          static_cast<int32_t>(std::floor(pos[0] + offset[0]));
      const int32_t bz =
          static_cast<int32_t>(std::floor(pos[2] + offset[1]));
      if (blockSolidAt(actor, bx, by, bz)) return true;
    }
  }
  // If block probing is unavailable, a nearly stationary player whose feet
  // sit on a block boundary is still standing on the surface. The front block
  // probe in tryStepCandidate remains mandatory, so this cannot lift in air.
  const float frac = feetY - std::floor(feetY);
  if (std::fabs(velocity[1]) <= 0.08f &&
      (frac <= 0.03f || frac >= 0.97f)) {
    return true;
  }
  return false;
}

bool readActorAabb(void *actor, Aabb &out) {
  if (!actor) return false;
  uintptr_t component = 0;
  if (!readPointer(reinterpret_cast<uintptr_t>(actor) + kActorAabbComponent,
                   component)) {
    return false;
  }
  if ((component & 3u) != 0) return false;
  float values[6]{};
  if (!safeRead(component, values, sizeof(values))) return false;
  for (float value : values) {
    if (!std::isfinite(value)) return false;
  }
  if (values[3] <= values[0] || values[4] <= values[1] ||
      values[5] <= values[2]) {
    return false;
  }
  out = {values[0], values[1], values[2], values[3], values[4], values[5]};
  return true;
}

bool playerFeetY(void *actor, const float pos[3], float &feetY) {
  const float stateEyeFeet = pos[1] - kEyeHeight;
  Aabb aabb{};
  if (readActorAabb(actor, aabb)) {
    const float height = aabb.maxY - aabb.minY;
    const float width =
        std::max(aabb.maxX - aabb.minX, aabb.maxZ - aabb.minZ);
    const float cx = (aabb.minX + aabb.maxX) * 0.5f;
    const float cy = (aabb.minY + aabb.maxY) * 0.5f;
    const float cz = (aabb.minZ + aabb.maxZ) * 0.5f;
    const float dx = cx - pos[0];
    const float dy = cy - pos[1];
    const float dz = cz - pos[2];
    if (height >= 0.5f && height <= 3.0f && width >= 0.1f &&
        width <= 2.0f && dx * dx + dz * dz <= 1.0f &&
        std::fabs(dy) <= 2.0f) {
      // Reject a stale AABB that is not vertically aligned with StateVector.
      if (std::fabs(aabb.minY - stateEyeFeet) <= 0.35f ||
          std::fabs(aabb.minY - pos[1]) <= 0.35f) {
        feetY = aabb.minY;
        return true;
      }
    }
  }
  // LocalPlayer StateVector position is eye-level (1.62 blocks above feet).
  feetY = stateEyeFeet;
  return false;
}

bool writePosition(void *actor, const float position[3]) {
  uintptr_t state = 0;
  if (!stateVectorFor(actor, state)) return false;
  if (!isFiniteVec3(position)) return false;
  if (std::fabs(position[0]) > 3.0e7f || std::fabs(position[1]) > 3.0e7f ||
      std::fabs(position[2]) > 3.0e7f) {
    return false;
  }
  return safeWrite(state + kStatePosition, position, sizeof(float) * 3);
}

bool writePreviousPosition(void *actor, const float position[3]) {
  uintptr_t state = 0;
  if (!stateVectorFor(actor, state)) return false;
  if (!isFiniteVec3(position)) return false;
  return safeWrite(state + kStatePreviousPosition, position,
                   sizeof(float) * 3);
}

bool writeActorAabb(void *actor, const Aabb &box) {
  if (!actor) return false;
  const float widthX = box.maxX - box.minX;
  const float height = box.maxY - box.minY;
  const float widthZ = box.maxZ - box.minZ;
  if (!std::isfinite(box.minX) || !std::isfinite(box.minY) ||
      !std::isfinite(box.minZ) || !std::isfinite(box.maxX) ||
      !std::isfinite(box.maxY) || !std::isfinite(box.maxZ)) {
    return false;
  }
  if (widthX < 0.05f || widthX > 8.0f || height < 0.1f || height > 8.0f ||
      widthZ < 0.05f || widthZ > 8.0f) {
    return false;
  }
  uintptr_t component = 0;
  if (!readPointer(reinterpret_cast<uintptr_t>(actor) +
                       kActorAabbComponent,
                   component)) {
    return false;
  }
  if ((component & 3u) != 0) return false;
  const float values[6] = {box.minX, box.minY, box.minZ,
                           box.maxX, box.maxY, box.maxZ};
  return safeWrite(component, values, sizeof(values));
}

bool commitTransform(void *actor, const float position[3],
                     const float velocity[3], const Aabb *box,
                     bool hasBox, bool syncPrevious) {
  if (!writePosition(actor, position)) return false;
  if (syncPrevious) writePreviousPosition(actor, position);
  if (hasBox && box) writeActorAabb(actor, *box);
  writeVelocity(actor, velocity[0], velocity[1], velocity[2]);
  return true;
}

void localInputDir(void *actor, float &dirX, float &dirZ, float &magnitude) {
  dirX = 0.0f;
  dirZ = 0.0f;
  magnitude = 0.0f;
  float strafe = g_packetMoveX.load(std::memory_order_relaxed);
  float forward = g_packetMoveZ.load(std::memory_order_relaxed);
  float len = horizontalLength(strafe, forward);
  if (!packetBitsAvailable() || len < 0.01f) {
    return;
  }
  magnitude = std::min(1.0f, len);
  strafe /= len;
  forward /= len;
  float yaw = 0.0f;
  float pitch = 0.0f;
  if (!readYawPitch(actor, yaw, pitch)) return;
  const float rad = yaw * kDegToRad;
  const float fwdX = -std::sin(rad);
  const float fwdZ = std::cos(rad);
  // PlayerAuthInput Move.x is positive to the left, matching the rotation
  // used by the client: left-hand vector is (cos, sin).
  const float leftX = std::cos(rad);
  const float leftZ = std::sin(rad);
  dirX = fwdX * forward + leftX * strafe;
  dirZ = fwdZ * forward + leftZ * strafe;
  const float l = horizontalLength(dirX, dirZ);
  if (l < 0.001f) {
    dirX = dirZ = 0.0f;
    magnitude = 0.0f;
    return;
  }
  dirX /= l;
  dirZ /= l;
}

struct PlayerControl {
  bool jumping = false;
  bool sneaking = false;
  bool sprinting = false;
  bool onGround = false;
};

PlayerControl readControl(void *actor) {
  PlayerControl c{};
  gameecs::MoveInputState input{};
  const bool haveEcs = gameecs::readMoveInput(actor, input);
  if (packetBitsAvailable()) {
    // PlayerAuthInputData is the authoritative input snapshot. Do not OR the
    // ECS MoveInput bits into it: the ECS flag layout is not verified and a
    // stale/false sneak bit there made Step bail out exactly while walking.
    c.jumping = packetBit(kBitJumping) || packetBit(kBitJumpDown) ||
                packetBit(kBitAscend) || packetBit(kBitNorthJump);
    c.sneaking = packetBit(kBitSneaking) || packetBit(kBitSneakDown) ||
                 packetBit(kBitDescend);
    c.sprinting = haveEcs && input.sprinting;
  } else if (haveEcs) {
    // Fallback only when no auth-input packet has been captured yet. Sneak is
    // deliberately ignored here so a bad ECS mapping cannot disable Step.
    c.jumping = input.jumping;
    c.sneaking = false;
    c.sprinting = input.sprinting;
  }
  c.onGround = gameecs::hasOnGround(actor);
  return c;
}

float g_prevX = 0.0f;
float g_prevY = 0.0f;
float g_prevZ = 0.0f;
void *g_prevPlayer = nullptr;
uint64_t g_prevTick = 0;
bool g_prevValid = false;
bool g_inventoryMoveWasActive = false;

float g_stepNextLiftMs = 0.0f;

bool boxCollides(void *actor, const Aabb &box);
void applyPreTick(void *actor);
void applyPostTick(void *actor);

bool inventoryMenuFresh() {
  if (!g_inventoryMoveEnabled.load(std::memory_order_relaxed) ||
      !g_inventoryMoveMenuOpen.load(std::memory_order_relaxed)) {
    return false;
  }
  const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  return now - g_inventoryMoveMenuMs.load(std::memory_order_relaxed) < 500;
}

// Each module computes its target from the real game tick already applied
// (cur) and writes position/velocity back. Working after the game's own
// integration avoids the engine overwriting velocity before it is used.
bool applySpeedPost(void *actor, const float pos[3], const float prev[3],
                    const float velocity[3], const PlayerControl &control,
                    bool hasDir, float dirX, float dirZ, float dirMag,
                    float outPos[3], float outVel[3]) {
  (void)velocity;
  if (!g_speedEnabled.load(std::memory_order_relaxed)) return false;
  if (control.sneaking) return false;
  // Speed must only scale movement the user is actively producing.
  if (!hasDir || dirMag < 0.05f) return false;
  const int mode = g_speedMode.load(std::memory_order_relaxed);
  const bool allowed = (mode == 0 && control.onGround) || (mode == 1) ||
                       (mode == 2 && !control.onGround);
  if (!allowed) return false;

  float moveX = pos[0] - prev[0];
  float moveZ = pos[2] - prev[2];
  float moved = horizontalLength(moveX, moveZ);
  if (moved <= 0.004f) return false;
  if (moved > 0.60f) return false;  // teleport / server correction

  if (g_speedAutoSprint.load(std::memory_order_relaxed) &&
      control.onGround && !control.sprinting) {
    gameecs::setMoveSprinting(actor, true);
    gameecs::setSprintingFlag(actor, true);
  }

  const float useX = moveX / moved;
  const float useZ = moveZ / moved;

  // Additive speed increase: base walk speed plus an absolute bonus derived
  // from the configured percentage, never a multiplicative scaling of the
  // current velocity (so it cannot blow up over ticks).
  const float multiplier = std::clamp(
      g_speedMultiplier.load(std::memory_order_relaxed), 1.0f, 3.0f);
  const float target = std::clamp(
      kVanillaGroundSpeed * 0.77f + (multiplier - 1.0f) * 0.25f, 0.22f,
      0.68f);
  float add = target * std::max(0.25f, dirMag) - moved;
  if (add <= 0.0f) return false;
  add = std::min(add, 0.24f);

  outPos[0] += useX * add;
  outPos[2] += useZ * add;
  const float outSpeed = moved + add;
  outVel[0] = useX * outSpeed;
  outVel[2] = useZ * outSpeed;
  return true;
}

bool applyFlyPost(void *actor, const float pos[3], const float prev[3],
                  const float velocity[3], const PlayerControl &control,
                  bool hasDir, float dirX, float dirZ, float dirMag,
                  float outPos[3], float outVel[3]) {
  (void)actor;
  (void)pos;
  (void)velocity;
  if (!g_flyEnabled.load(std::memory_order_relaxed)) return false;
  const float speed = std::clamp(
      g_flySpeed.load(std::memory_order_relaxed), 0.08f, 0.80f);
  const float vertical = std::clamp(
      g_flyVerticalSpeed.load(std::memory_order_relaxed), 0.08f, 0.60f);

  float vx = 0.0f;
  float vz = 0.0f;
  if (hasDir && dirMag > 0.01f) {
    vx = dirX * speed * dirMag;
    vz = dirZ * speed * dirMag;
  }
  float vy = 0.0f;
  if (control.jumping) {
    vy = vertical;
  } else if (control.sneaking) {
    vy = -vertical;
  }
  if (control.onGround && vy < 0.0f) vy = 0.0f;

  // Creative-style flight anchored to our own previous position: gravity is
  // ignored, releasing the controls keeps the exact height/direction.
  outPos[0] = prev[0] + vx;
  outPos[1] = prev[1] + vy;
  outPos[2] = prev[2] + vz;
  outVel[0] = vx;
  outVel[1] = vy;
  outVel[2] = vz;
  return true;
}

bool tryStepCandidate(void *actor, const float pos[3], float feetY,
                      const float velocity[3], float dirX, float dirZ,
                      float height, int maxSteps, float outPos[3],
                      float outVel[3], Aabb &outBox, bool &hasBox) {
  hasBox = false;
  if (!std::isfinite(dirX) || !std::isfinite(dirZ)) return false;
  const float len = horizontalLength(dirX, dirZ);
  if (len < 0.01f) return false;
  dirX /= len;
  dirZ /= len;

  const int32_t feetBlockY =
      static_cast<int32_t>(std::floor(feetY + 0.001f));
  const int32_t frontX = static_cast<int32_t>(
      std::floor(pos[0] + dirX * kStepLookahead));
  const int32_t frontZ = static_cast<int32_t>(
      std::floor(pos[2] + dirZ * kStepLookahead));
  if (!blockSolidAt(actor, frontX, feetBlockY, frontZ)) return false;

  int32_t topBlockY = feetBlockY;
  int climbed = 0;
  while (climbed < maxSteps &&
         blockSolidAt(actor, frontX, topBlockY + 1, frontZ)) {
    ++topBlockY;
    ++climbed;
  }
  const float surfaceY = static_cast<float>(topBlockY + 1);
  const float delta = surfaceY - feetY;
  if (delta <= 0.05f || delta > height + 0.05f) return false;
  // Two blocks of clear space are required for the player's 1.8-block body.
  if (blockSolidAt(actor, frontX, topBlockY + 1, frontZ) ||
      blockSolidAt(actor, frontX, topBlockY + 2, frontZ)) {
    return false;
  }

  outPos[0] = static_cast<float>(frontX) + 0.5f;
  outPos[1] = pos[1] + delta;
  outPos[2] = static_cast<float>(frontZ) + 0.5f;
  Aabb currentBox{};
  Aabb targetBox{};
  if (readActorAabb(actor, currentBox)) {
    const float dx = outPos[0] - pos[0];
    const float dz = outPos[2] - pos[2];
    const float boxHeight = currentBox.maxY - currentBox.minY;
    targetBox = currentBox;
    targetBox.minX += dx;
    targetBox.maxX += dx;
    targetBox.minZ += dz;
    targetBox.maxZ += dz;
    targetBox.minY = surfaceY + 0.001f;
    targetBox.maxY = targetBox.minY + boxHeight;
  } else {
    constexpr float kPlayerHalfWidth = 0.3f;
    constexpr float kPlayerHeight = 1.8f;
    targetBox = {outPos[0] - kPlayerHalfWidth, surfaceY + 0.001f,
                 outPos[2] - kPlayerHalfWidth, outPos[0] + kPlayerHalfWidth,
                 surfaceY + 0.001f + kPlayerHeight,
                 outPos[2] + kPlayerHalfWidth};
  }
  if (boxCollides(actor, targetBox)) return false;
  outBox = targetBox;
  hasBox = true;
  const float hSpeed = horizontalLength(velocity[0], velocity[2]);
  const float keepSpeed = std::clamp(hSpeed, 0.18f, 0.28f);
  outVel[0] = dirX * keepSpeed;
  outVel[1] = 0.0f;
  outVel[2] = dirZ * keepSpeed;
  return true;
}

bool applyStepPost(void *actor, const float pos[3], const float prev[3],
                   const float velocity[3], const PlayerControl &control,
                   bool hasDir, float dirX, float dirZ, float dirMag,
                   float outPos[3], float outVel[3], Aabb &outBox,
                   bool &hasBox, bool &teleported) {
  (void)prev;
  teleported = false;
  hasBox = false;
  if (!g_stepEnabled.load(std::memory_order_relaxed)) return false;
  // Packet-backed sneak only. When the auth hook has not delivered a packet
  // yet, control.sneaking is forced false so an unverified ECS bit cannot
  // suppress Step forever.
  if (control.sneaking) return false;
  if (!hasDir || dirMag < 0.05f) return false;

  float feetY = 0.0f;
  playerFeetY(actor, pos, feetY);
  if (!standingOnGround(actor, pos, feetY, velocity, control.onGround)) {
    return false;
  }

  const double now = steadyMs();
  if (now < static_cast<double>(g_stepNextLiftMs)) return false;

  const float height = std::clamp(
      g_stepHeight.load(std::memory_order_relaxed), 0.6f, 10.0f);
  const int maxSteps = std::max(
      1, static_cast<int>(std::floor(height + 0.0001f)));

  float candidatesX[1]{};
  float candidatesZ[1]{};
  int candidateCount = 0;
  auto addCandidate = [&](float x, float z) {
    if (candidateCount >= 1) return;
    if (horizontalLength(x, z) < 0.01f) return;
    candidatesX[candidateCount] = x;
    candidatesZ[candidateCount] = z;
    ++candidateCount;
  };
  addCandidate(dirX, dirZ);

  for (int i = 0; i < candidateCount; ++i) {
    if (tryStepCandidate(actor, pos, feetY, velocity, candidatesX[i],
                         candidatesZ[i], height, maxSteps, outPos, outVel,
                         outBox, hasBox)) {
      g_stepNextLiftMs = static_cast<float>(now + 40.0);
      teleported = true;
      return true;
    }
  }
  return false;
}

bool boxCollides(void *actor, const Aabb &box) {
  const int32_t minX =
      static_cast<int32_t>(std::floor(box.minX + 0.0001f));
  const int32_t maxX =
      static_cast<int32_t>(std::floor(box.maxX - 0.0001f));
  const int32_t minY =
      static_cast<int32_t>(std::floor(box.minY + 0.0001f));
  const int32_t maxY =
      static_cast<int32_t>(std::floor(box.maxY - 0.0001f));
  const int32_t minZ =
      static_cast<int32_t>(std::floor(box.minZ + 0.0001f));
  const int32_t maxZ =
      static_cast<int32_t>(std::floor(box.maxZ - 0.0001f));
  for (int32_t x = minX; x <= maxX; ++x) {
    for (int32_t y = minY; y <= maxY; ++y) {
      for (int32_t z = minZ; z <= maxZ; ++z) {
        if (blockSolidAt(actor, x, y, z)) return true;
      }
    }
  }
  return false;
}

bool applyInventoryMovePost(void *actor, const float pos[3],
                            const float prev[3], const float velocity[3],
                            float outPos[3], float outVel[3], Aabb &outBox,
                            bool &hasBox) {
  hasBox = false;
  if (!inventoryMenuFresh()) return false;
  float right = g_inventoryMoveRight.load(std::memory_order_relaxed);
  float forward = g_inventoryMoveForward.load(std::memory_order_relaxed);
  if (!std::isfinite(right) || !std::isfinite(forward)) {
    right = 0.0f;
    forward = 0.0f;
  }
  right = std::clamp(right, -1.0f, 1.0f);
  forward = std::clamp(forward, -1.0f, 1.0f);
  float magnitude = horizontalLength(right, forward);
  if (magnitude > 1.0f) {
    right /= magnitude;
    forward /= magnitude;
    magnitude = 1.0f;
  }

  float dx = 0.0f;
  float dz = 0.0f;
  if (magnitude > 0.05f) {
    float yaw = 0.0f;
    float pitch = 0.0f;
    if (readYawPitch(actor, yaw, pitch)) {
      const float rad = yaw * kDegToRad;
      const float fwdX = -std::sin(rad);
      const float fwdZ = std::cos(rad);
      // Joystick right is positive to the player's right.
      const float rightX = -std::cos(rad);
      const float rightZ = -std::sin(rad);
      float dirX = fwdX * forward + rightX * right;
      float dirZ = fwdZ * forward + rightZ * right;
      const float len = horizontalLength(dirX, dirZ);
      if (len > 0.001f) {
        dirX /= len;
        dirZ /= len;
        const float step = kVanillaWalkSpeedPerTick * magnitude;
        dx = dirX * step;
        dz = dirZ * step;
      }
    }
  }

  Aabb box{};
  bool haveBox = readActorAabb(actor, box);
  if (haveBox) {
    const float cx = (box.minX + box.maxX) * 0.5f;
    const float cy = (box.minY + box.maxY) * 0.5f;
    const float cz = (box.minZ + box.maxZ) * 0.5f;
    const float ddx = cx - pos[0];
    const float ddy = cy - pos[1];
    const float ddz = cz - pos[2];
    if (ddx * ddx + ddz * ddz > 1.0f || std::fabs(ddy) > 2.0f) {
      haveBox = false;
    }
  }
  if (!haveBox) {
    const float feetY = pos[1] - kEyeHeight;
    box = {pos[0] - 0.3f, feetY, pos[2] - 0.3f,
           pos[0] + 0.3f, feetY + 1.8f, pos[2] + 0.3f};
  }

  const bool alreadyColliding = boxCollides(actor, box);
  auto canMoveTo = [&](float targetX, float targetZ) {
    if (alreadyColliding) return true;
    Aabb candidate = box;
    const float ox = targetX - pos[0];
    const float oz = targetZ - pos[2];
    candidate.minX += ox;
    candidate.maxX += ox;
    candidate.minZ += oz;
    candidate.maxZ += oz;
    return !boxCollides(actor, candidate);
  };

  float moveX = 0.0f;
  float moveZ = 0.0f;
  const float targetX = prev[0] + dx;
  const float targetZ = prev[2] + dz;
  if (canMoveTo(targetX, targetZ)) {
    moveX = dx;
    moveZ = dz;
  } else if (canMoveTo(targetX, prev[2])) {
    moveX = dx;
  } else if (canMoveTo(prev[0], targetZ)) {
    moveZ = dz;
  }

  // Anchor to our own previous position and cancel horizontal engine motion:
  // when a container is open the vanilla input path is suppressed, so the
  // module owns X/Z for the duration of the screen. The AABB is moved with the
  // same delta so collision/physics keeps the new position instead of
  // resolving against the old box.
  outPos[0] = prev[0] + moveX;
  outPos[1] = pos[1];
  outPos[2] = prev[2] + moveZ;
  outVel[0] = moveX;
  outVel[1] = velocity[1];
  outVel[2] = moveZ;

  outBox = box;
  const float shiftX = outPos[0] - pos[0];
  const float shiftZ = outPos[2] - pos[2];
  outBox.minX += shiftX;
  outBox.maxX += shiftX;
  outBox.minZ += shiftZ;
  outBox.maxZ += shiftZ;
  hasBox = true;
  return true;
}

bool applyInventoryMoveFrame(void *actor) {
  if (!actor || !inventoryMenuFresh()) return false;
  void *localPlayer = g_localPlayer.load(std::memory_order_relaxed);
  if (localPlayer && actor != localPlayer) return false;
  if (!localPlayer) g_localPlayer.store(actor, std::memory_order_release);

  const double now = steadyMs();
  if (now - static_cast<double>(
                g_lastInventoryApplyMs.load(std::memory_order_relaxed)) <
      kInventoryMoveTickMs) {
    return false;
  }

  float pos[3]{};
  float previousState[3]{};
  float velocity[3]{};
  if (!getState(actor, pos, previousState, velocity)) return false;
  float prev[3] = {g_prevX, g_prevY, g_prevZ};
  if (!g_prevValid || g_prevPlayer != actor ||
      std::fabs(pos[0] - prev[0]) > 8.0f ||
      std::fabs(pos[1] - prev[1]) > 8.0f ||
      std::fabs(pos[2] - prev[2]) > 8.0f) {
    prev[0] = pos[0];
    prev[1] = pos[1];
    prev[2] = pos[2];
  }
  float outPos[3] = {pos[0], pos[1], pos[2]};
  float outVel[3] = {velocity[0], velocity[1], velocity[2]};
  Aabb outBox{};
  bool hasBox = false;
  if (!applyInventoryMovePost(actor, pos, prev, velocity, outPos, outVel,
                              outBox, hasBox)) {
    return false;
  }
  if (!commitTransform(actor, outPos, outVel, hasBox ? &outBox : nullptr,
                       hasBox, true)) {
    return false;
  }
  g_prevX = outPos[0];
  g_prevY = outPos[1];
  g_prevZ = outPos[2];
  g_prevPlayer = actor;
  g_prevTick = g_tickCounter.load(std::memory_order_relaxed);
  g_prevValid = true;
  g_inventoryMoveWasActive = true;
  g_lastInventoryApplyMs.store(static_cast<int64_t>(now),
                               std::memory_order_relaxed);
  return true;
}

void applyFrame(void *actor) {
  if (!actor) return;
  void *localPlayer = g_localPlayer.load(std::memory_order_relaxed);
  if (localPlayer && actor != localPlayer) return;
  if (!localPlayer) {
    g_localPlayer.store(actor, std::memory_order_release);
    localPlayer = actor;
  }
  const double now = steadyMs();
  const int64_t lastNormal =
      g_lastNormalTickMs.load(std::memory_order_relaxed);
  const bool normalTickAlive =
      lastNormal != 0 && now - static_cast<double>(lastNormal) <= 150.0;
  if (inventoryMenuFresh()) {
    // normalTick owns post-tick movement when it is running. Only fall back
    // to the frame driver when the game stops ticking the local player.
    if (!normalTickAlive) applyInventoryMoveFrame(localPlayer);
    return;
  }
  if (!normalTickAlive) {
    if (now - static_cast<double>(
                  g_lastFallbackTickMs.load(std::memory_order_relaxed)) >=
        45.0) {
      applyPreTick(localPlayer);
      applyPostTick(localPlayer);
      g_lastFallbackTickMs.store(static_cast<int64_t>(now),
                                 std::memory_order_relaxed);
    }
  }
}

void applyPostTick(void *actor) {
  if (!actor) return;
  void *localPlayer = g_localPlayer.load(std::memory_order_relaxed);
  if (!localPlayer || actor != localPlayer) return;

  float pos[3]{};
  float previousState[3]{};
  float velocity[3]{};
  if (!getState(actor, pos, previousState, velocity)) return;

  const uint64_t tick = g_tickCounter.load(std::memory_order_relaxed);
  if (!g_prevValid || g_prevPlayer != actor || tick > g_prevTick + 4) {
    g_prevX = pos[0];
    g_prevY = pos[1];
    g_prevZ = pos[2];
    g_prevPlayer = actor;
    g_prevTick = tick;
    g_prevValid = true;
  }
  float prev[3] = {g_prevX, g_prevY, g_prevZ};
  if (std::fabs(pos[0] - prev[0]) > 8.0f ||
      std::fabs(pos[1] - prev[1]) > 8.0f ||
      std::fabs(pos[2] - prev[2]) > 8.0f) {
    prev[0] = pos[0];
    prev[1] = pos[1];
    prev[2] = pos[2];
  }

  const PlayerControl control = readControl(actor);
  const bool inventoryMenu = inventoryMenuFresh();
  if (!inventoryMenu && g_inventoryMoveWasActive) {
    g_inventoryMoveWasActive = false;
    velocity[0] = 0.0f;
    velocity[2] = 0.0f;
    writeVelocity(actor, 0.0f, velocity[1], 0.0f);
  }
  float dirX = 0.0f;
  float dirZ = 0.0f;
  float dirMag = 0.0f;
  localInputDir(actor, dirX, dirZ, dirMag);
  const bool hasDir = dirMag > 0.01f;

  // Step can still work when the auth-input hook is unavailable: fall back to
  // the player's actual horizontal motion, then to yaw-forward while sprinting.
  float stepDirX = dirX;
  float stepDirZ = dirZ;
  float stepDirMag = dirMag;
  if (!hasDir) {
    const float moveX = pos[0] - prev[0];
    const float moveZ = pos[2] - prev[2];
    const float moved = horizontalLength(moveX, moveZ);
    if (moved > 0.001f && moved < 0.60f) {
      stepDirX = moveX / moved;
      stepDirZ = moveZ / moved;
      stepDirMag = 1.0f;
    } else {
      const float vSpeed = horizontalLength(velocity[0], velocity[2]);
      if (vSpeed > 0.02f) {
        stepDirX = velocity[0] / vSpeed;
        stepDirZ = velocity[2] / vSpeed;
        stepDirMag = 1.0f;
      } else if (control.sprinting || control.jumping) {
        float yaw = 0.0f;
        float pitch = 0.0f;
        if (readYawPitch(actor, yaw, pitch)) {
          forwardFromYaw(yaw, stepDirX, stepDirZ);
          stepDirMag = 1.0f;
        }
      }
    }
  }

  float outPos[3] = {pos[0], pos[1], pos[2]};
  float outVel[3] = {velocity[0], velocity[1], velocity[2]};
  Aabb targetBox{};
  bool hasTargetBox = false;
  bool changed = false;
  bool stepTeleport = false;

  if (inventoryMenu) {
    const double now = steadyMs();
    if (now - static_cast<double>(
                  g_lastInventoryApplyMs.load(std::memory_order_relaxed)) >=
        kInventoryMoveTickMs) {
      changed = applyInventoryMovePost(actor, pos, prev, velocity, outPos,
                                       outVel, targetBox, hasTargetBox);
      if (changed) {
        g_inventoryMoveWasActive = true;
        g_lastInventoryApplyMs.store(static_cast<int64_t>(now),
                                     std::memory_order_relaxed);
      }
    }
  } else if (g_flyEnabled.load(std::memory_order_relaxed)) {
    changed = applyFlyPost(actor, pos, prev, velocity, control, hasDir, dirX,
                           dirZ, dirMag, outPos, outVel);
  } else {
    if (applyStepPost(actor, pos, prev, velocity, control,
                      stepDirMag > 0.01f, stepDirX, stepDirZ, stepDirMag,
                      outPos, outVel, targetBox, hasTargetBox,
                      stepTeleport)) {
      changed = true;
    }
    if (!stepTeleport && g_speedEnabled.load(std::memory_order_relaxed)) {
      changed = applySpeedPost(actor, pos, prev, velocity, control, hasDir,
                               dirX, dirZ, dirMag, outPos, outVel) ||
                changed;
    }
  }

  if (changed) {
    if (inventoryMenu || stepTeleport) {
      changed = commitTransform(
          actor, outPos, outVel,
          hasTargetBox ? &targetBox : nullptr, hasTargetBox, true);
    } else {
      changed = writePosition(actor, outPos);
      if (changed) {
        writeVelocity(actor, outVel[0], outVel[1], outVel[2]);
      }
    }
  }
  g_prevX = changed ? outPos[0] : pos[0];
  g_prevY = changed ? outPos[1] : pos[1];
  g_prevZ = changed ? outPos[2] : pos[2];
  g_prevPlayer = actor;
  g_prevTick = tick;
  g_prevValid = true;

  if (g_debug.load(std::memory_order_relaxed) &&
      (tick % 40) == 0) {
    __android_log_print(
        ANDROID_LOG_INFO, kTag,
        "tick=%llu pos=(%.2f,%.2f,%.2f) vel=(%.3f,%.3f,%.3f) "
        "speed=%d fly=%d step=%d inv=%d input=(%.2f,%.2f,%.2f)",
        static_cast<unsigned long long>(tick),
        static_cast<double>(pos[0]), static_cast<double>(pos[1]),
        static_cast<double>(pos[2]),
        static_cast<double>(velocity[0]), static_cast<double>(velocity[1]),
        static_cast<double>(velocity[2]),
        g_speedEnabled.load(std::memory_order_relaxed) ? 1 : 0,
        g_flyEnabled.load(std::memory_order_relaxed) ? 1 : 0,
        g_stepEnabled.load(std::memory_order_relaxed) ? 1 : 0,
        g_inventoryMoveEnabled.load(std::memory_order_relaxed) ? 1 : 0,
        static_cast<double>(dirX), static_cast<double>(dirZ),
        static_cast<double>(dirMag));
  }
}

void applyPreTick(void *actor) {
  if (!actor) return;
  void *localPlayer = g_localPlayer.load(std::memory_order_relaxed);
  if (!localPlayer || actor != localPlayer) return;
  g_tickCounter.fetch_add(1, std::memory_order_relaxed);
  if (g_debug.load(std::memory_order_relaxed)) {
    const uint64_t tick = g_tickCounter.load(std::memory_order_relaxed);
    if (tick - g_lastDebugTick >= 40) {
      g_lastDebugTick = tick;
      float position[3]{};
      float previous[3]{};
      float velocity[3]{};
      if (getState(actor, position, previous, velocity)) {
        __android_log_print(
            ANDROID_LOG_INFO, kTag,
            "pre tick=%llu pos=(%.2f,%.2f,%.2f) vel=(%.3f,%.3f,%.3f)",
            static_cast<unsigned long long>(tick),
            static_cast<double>(position[0]), static_cast<double>(position[1]),
            static_cast<double>(position[2]),
            static_cast<double>(velocity[0]), static_cast<double>(velocity[1]),
            static_cast<double>(velocity[2]));
      }
    }
  }
}

void baseTickDetour(void *actor) {
  applyPreTick(actor);
  if (g_baseTickOriginal) g_baseTickOriginal(actor);
  applyPostTick(actor);
}

bool isMinecraftAddress(uintptr_t address) {
  if (address < 0x1000) return false;
  Dl_info info{};
  if (dladdr(reinterpret_cast<void *>(address), &info) == 0) return true;
  return info.dli_fname == nullptr ||
         std::strstr(info.dli_fname, kMinecraftLibrary) != nullptr;
}

bool isMinecraftLibraryAddress(uintptr_t address) {
  if (address < 0x1000) return false;
  static std::once_flag once;
  static uintptr_t rangeStart = 0;
  static uintptr_t rangeEnd = 0;
  std::call_once(once, [] {
    FILE *maps = std::fopen("/proc/self/maps", "r");
    if (!maps) return;
    char line[512];
    while (std::fgets(line, sizeof(line), maps)) {
      if (!std::strstr(line, kMinecraftLibrary)) continue;
      uintptr_t a = 0;
      uintptr_t b = 0;
      if (std::sscanf(line, "%zx-%zx", &a, &b) != 2) continue;
      if (rangeStart == 0 || a < rangeStart) rangeStart = a;
      if (b > rangeEnd) rangeEnd = b;
    }
    std::fclose(maps);
  });
  if (rangeEnd > rangeStart) {
    return address >= rangeStart && address < rangeEnd;
  }
  Dl_info info{};
  if (dladdr(reinterpret_cast<void *>(address), &info) == 0) return false;
  return info.dli_fname != nullptr &&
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

void capturePacketInput(void *packet) {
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
    {
      float bestX = 0.0f;
      float bestZ = 0.0f;
      float bestLen = 0.0f;
      if (haveMove) {
        const float l = horizontalLength(move[0], move[1]);
        if (l > bestLen) { bestLen = l; bestX = move[0]; bestZ = move[1]; }
      }
      if (haveRaw) {
        const float l = horizontalLength(raw[0], raw[1]);
        if (l > bestLen) { bestLen = l; bestX = raw[0]; bestZ = raw[1]; }
      }
      if (haveAnalog) {
        const float l = horizontalLength(analog[0], analog[1]);
        if (l > bestLen) { bestLen = l; bestX = analog[0]; bestZ = analog[1]; }
      }
      g_packetMoveX.store(bestX, std::memory_order_relaxed);
      g_packetMoveZ.store(bestZ, std::memory_order_relaxed);
    }
    uint64_t bits = 0;
    if (safeRead(reinterpret_cast<uintptr_t>(packet) + kPacketInputData, &bits,
                 sizeof(bits))) {
      g_packetInputBits.store(bits, std::memory_order_relaxed);
      g_packetBitsMs.store(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now().time_since_epoch())
              .count(),
          std::memory_order_release);
      g_packetBitsSeen.store(true, std::memory_order_release);
    }
    g_packetHookInstalled.store(true, std::memory_order_release);
  }
}

void *playerAuthInputWriteDetour(void *packet, void *a1, void *a2, void *a3) {
  capturePacketInput(packet);
  return g_playerAuthInputWriteOriginal
             ? g_playerAuthInputWriteOriginal(packet, a1, a2, a3)
             : nullptr;
}

bool installPacketHook(uintptr_t gameBase) {
  if (g_packetHookInstalled.load(std::memory_order_acquire)) return true;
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
  g_packetHookInstalled.store(true, std::memory_order_release);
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
  // Movement is driven by the shared ClientBridge hooks. Keep the module
  // usable when one signature is missing: ClientBridge can still drive the
  // frame fallback through ClientInstance::update.
  if (!normalTickAddress && !clientUpdateAddress) {
    logWarning("Unable to resolve normalTick/update signatures");
    return false;
  }
  if (!normalTickAddress) {
    logWarning("normalTick signature missing; frame fallback enabled");
  }
  if (!clientUpdateAddress) {
    logWarning("ClientInstance::update signature missing");
  }
  if (!localPlayerAddress) {
    logWarning("getLocalPlayer signature missing");
  }
  g_normalTickAddress = normalTickAddress;
  if (!g_getLocalPlayer && localPlayerAddress) {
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

  // Movement hooks are driven by libaimassist's single shared
  // ClientInstance::update / LocalPlayer::normalTick / PlayerAuthInput::write
  // hooks. Installing a second set of inline hooks here corrupted one of the
  // two detours and left post-tick running at Actor::baseTick time.
  Dl_info info{};
  uintptr_t gameBase = 0;
  if (useItemOn &&
      dladdr(reinterpret_cast<void *>(useItemOn), &info) != 0) {
    gameBase = reinterpret_cast<uintptr_t>(info.dli_fbase);
  }
  if (!gameBase && normalTickAddress &&
      dladdr(reinterpret_cast<void *>(normalTickAddress), &info) != 0) {
    gameBase = reinterpret_cast<uintptr_t>(info.dli_fbase);
  }
  if (!gameBase && clientUpdateAddress &&
      dladdr(reinterpret_cast<void *>(clientUpdateAddress), &info) != 0) {
    gameBase = reinterpret_cast<uintptr_t>(info.dli_fbase);
  }
  (void)gameBase;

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

extern "C" __attribute__((visibility("default"))) void
movementNativeSetContext(void *client, void *localPlayer, void *gameMode) {
  void *previous = g_localPlayer.exchange(localPlayer, std::memory_order_acq_rel);
  g_clientInstance.store(client, std::memory_order_release);
  g_gameMode.store(gameMode, std::memory_order_release);
  if (previous != localPlayer) {
    g_prevValid = false;
    g_inventoryMoveWasActive = false;
    g_stepNextLiftMs = 0.0f;
    g_lastNormalTickMs.store(0, std::memory_order_relaxed);
    g_lastInventoryApplyMs.store(0, std::memory_order_relaxed);
    g_lastFallbackTickMs.store(0, std::memory_order_relaxed);
    g_inventoryMoveMenuOpen.store(false, std::memory_order_relaxed);
    g_inventoryMoveRight.store(0.0f, std::memory_order_relaxed);
    g_inventoryMoveForward.store(0.0f, std::memory_order_relaxed);
  }
}

extern "C" __attribute__((visibility("default"))) void
movementNativeAuthInput(void *packet) {
  capturePacketInput(packet);
}

extern "C" __attribute__((visibility("default"))) void
movementNativePreTick(void *actor) {
  applyPreTick(actor);
}

extern "C" __attribute__((visibility("default"))) void
movementNativePostTick(void *actor) {
  if (actor && actor == g_localPlayer.load(std::memory_order_relaxed)) {
    g_lastNormalTickMs.store(static_cast<int64_t>(steadyMs()),
                             std::memory_order_relaxed);
  }
  applyPostTick(actor);
}

extern "C" __attribute__((visibility("default"))) void
movementNativeFrame(void *localPlayer) {
  applyFrame(localPlayer);
}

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
  g_prevValid = false;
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
  g_speedMultiplier.store(std::clamp(static_cast<float>(multiplier), 1.0f, 3.0f),
                          std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetSpeedMax)(JNIEnv *, jclass, jfloat maxSpeed) {
  if (!std::isfinite(maxSpeed)) return;
  g_speedMax.store(std::clamp(static_cast<float>(maxSpeed), 0.28f, 0.80f),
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
  g_prevValid = false;
  if (enabled == JNI_TRUE) {
    g_speedEnabled.store(false, std::memory_order_relaxed);
    g_stepEnabled.store(false, std::memory_order_relaxed);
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
  g_stepNextLiftMs = 0.0f;
  g_prevValid = false;
  if (enabled == JNI_TRUE) {
    g_flyEnabled.store(false, std::memory_order_relaxed);
  }
}

extern "C" JNIEXPORT jboolean JNICALL
JNI_MOVEMENT_PREFIX(nativeIsStepEnabled)(JNIEnv *, jclass) {
  return g_stepEnabled.load(std::memory_order_relaxed) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetStepHeight)(JNIEnv *, jclass, jfloat height) {
  if (!std::isfinite(height)) return;
  g_stepHeight.store(std::clamp(static_cast<float>(height), 0.6f, 10.0f),
                     std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetInventoryMoveEnabled)(JNIEnv *, jclass,
                                                   jboolean enabled) {
  g_inventoryMoveEnabled.store(enabled == JNI_TRUE, std::memory_order_relaxed);
  g_prevValid = false;
  g_lastInventoryApplyMs.store(0, std::memory_order_relaxed);
  if (enabled != JNI_TRUE) {
    g_inventoryMoveMenuOpen.store(false, std::memory_order_relaxed);
    g_inventoryMoveRight.store(0.0f, std::memory_order_relaxed);
    g_inventoryMoveForward.store(0.0f, std::memory_order_relaxed);
  }
}

extern "C" JNIEXPORT jboolean JNICALL
JNI_MOVEMENT_PREFIX(nativeIsInventoryMoveEnabled)(JNIEnv *, jclass) {
  return g_inventoryMoveEnabled.load(std::memory_order_relaxed) ? JNI_TRUE
                                                                : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetInventoryMoveInput)(JNIEnv *, jclass, jfloat right,
                                                 jfloat forward) {
  if (!std::isfinite(right) || !std::isfinite(forward)) return;
  g_inventoryMoveRight.store(std::clamp(static_cast<float>(right), -1.0f, 1.0f),
                             std::memory_order_relaxed);
  g_inventoryMoveForward.store(
      std::clamp(static_cast<float>(forward), -1.0f, 1.0f),
      std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetInventoryMoveMenuOpen)(JNIEnv *, jclass,
                                                    jboolean open) {
  const bool nowOpen = open == JNI_TRUE;
  const bool wasOpen = g_inventoryMoveMenuOpen.exchange(
      nowOpen, std::memory_order_relaxed);
  if (!nowOpen && wasOpen) {
    g_inventoryMoveRight.store(0.0f, std::memory_order_relaxed);
    g_inventoryMoveForward.store(0.0f, std::memory_order_relaxed);
  }
  g_inventoryMoveMenuMs.store(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count(),
      std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL
JNI_MOVEMENT_PREFIX(nativeSetDebug)(JNIEnv *, jclass, jboolean enabled) {
  g_debug.store(enabled == JNI_TRUE, std::memory_order_relaxed);
}

#undef JNI_MOVEMENT_PREFIX
