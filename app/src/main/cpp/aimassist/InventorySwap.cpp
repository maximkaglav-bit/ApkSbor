#include "InventorySwap.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <cstring>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "pl/memory/Hook.hpp"

#include "ClientBridge.hpp"
#include "DiagLog.hpp"
#include "GameEcs.hpp"
#include "Memory.hpp"

namespace aimbot {
namespace {

constexpr uintptr_t kPlayerInventory = 0x590;
constexpr uintptr_t kPlayerInventoryContainer = 0xB8;
constexpr uintptr_t kContainerItems = 0x140;
constexpr size_t kItemStackSize = 0x98;
constexpr size_t kMaxSlots = 36;
constexpr int kOffhandSlotPreferred = 1;
constexpr size_t kSetOffhandSlotVtableIndex = 79;
constexpr size_t kSetItemVtableIndex = 13;
constexpr size_t kItemGetDescriptionIdVtableIndex = 5;

// 1.26.60.4, ARM64. Modern ItemStackRequest path: the client-side request
// builder is owned by ItemStackNetManagerClient. Its vptr is stable inside
// libminecraftpe, so we locate the live builder by pointer scan instead of
// hardcoding another object-graph offset.
constexpr uintptr_t kRequestBuilderVtable = 0x13d21C98;
constexpr uintptr_t kLoopbackPacketSenderVtable = 0x13B3AC00;
constexpr size_t kSendToServerVtableIndex = 5;
constexpr uintptr_t kPlayerActionCtor = 0xDA9CBC4;
constexpr size_t kPlayerActionSize = 0x80;
constexpr uintptr_t kInteractCtor = 0xC62C098;
constexpr size_t kInteractSize = 0x70;
constexpr uintptr_t kContainerCloseCtor = 0xC761048;
constexpr size_t kContainerCloseSize = 0x68;
constexpr uint8_t kPlayerActionOpenInventory = 6;
constexpr uintptr_t kMakeSwapAction = 0x10134D28;
constexpr uintptr_t kMakePlaceAction = 0x10134C50;
constexpr uintptr_t kInitRequest = 0x1008E788;
constexpr uintptr_t kAddRequestAction = 0x1008FA6C;
constexpr uintptr_t kTakeRequest = 0x1008E948;
constexpr uintptr_t kFlushRequests = 0x1008F834;
constexpr uintptr_t kItemStackNetId = 0x80;
constexpr uintptr_t kItemStackNetIdValue = 0x88;
constexpr uintptr_t kItemStackNetIdTag = 0x90;
constexpr uint8_t kContainerHotbar = 28;
constexpr uint8_t kContainerInventory = 29;
constexpr uint8_t kContainerOffhand = 34;
constexpr uint8_t kOffhandRequestSlot = 1;

// Legacy InventoryTransaction path. The game already knows how to build and
// stamp the two actions when it owns the ItemStacks; reusing its own setters
// avoids guessing the transaction ABI.
constexpr size_t kPlayerSetItemVtableIndex = 72;
constexpr uintptr_t kItemStackCopyCtor = 0x1076F8F8;

struct ItemStackNetIdVariant {
  uint8_t bytes[0x18];
};

struct ItemStackRequestSlotInfo {
  uint8_t container;       // +0x00 ContainerEnumName
  uint8_t pad0[3];
  uint32_t dynamicId;      // +0x04
  uint8_t hasDynamicId;    // +0x08
  uint8_t pad1[3];
  uint8_t slot;            // +0x0c
  uint8_t pad2[3];
  ItemStackNetIdVariant netId; // +0x10
};
static_assert(sizeof(ItemStackRequestSlotInfo) == 0x28,
              "ItemStackRequestSlotInfo must match 1.26.60 ABI");

using MakeSwapActionFn = void (*)(void **out, const ItemStackRequestSlotInfo *src,
                                  const ItemStackRequestSlotInfo *dst);
using MakePlaceActionFn = void (*)(void **out, uint32_t count,
                                   const ItemStackRequestSlotInfo *src,
                                   const ItemStackRequestSlotInfo *dst);
using InitRequestFn = void (*)(void *builder, uint8_t clientSide);
using RequestLifecycleFn = void (*)(void *builder);
using AddRequestActionFn = void (*)(void *builder, void **action);

const char *const kTag = "AutoSwap";

using ActorOffhandFn = void (*)(void *, const void *);
using ContainerSetItemFn = void (*)(void *, int, const void *);
using SetPlayerItemFn = void (*)(void *, int, const void *);
using ItemStackCopyFn = void (*)(void *, const void *);

enum class Pending : int { None = 0, On = 1, Off = 2 };
std::atomic<int> g_action{static_cast<int>(Pending::None)};
std::atomic<int> g_lastResult{0};
std::atomic<int> g_status{0};
std::atomic<int> g_originalSlot{-1};
std::atomic<bool> g_armed{false};

// 1.26.60.4 packet ABI. These are the PacketHandlerDispatcherInstance
// <...,0>::handle thunks and LoopbackPacketSender::send/sendTo. They are the
// same interception points the reference implementation uses; hidden
// ContainerOpen/ContainerClose and owned ItemStackResponse batches are
// swallowed before the native handler ever sees them.
constexpr uintptr_t kContainerOpenHandle = 0xcc52328;
constexpr uintptr_t kContainerCloseHandle = 0xcc523f8;
constexpr uintptr_t kItemStackResponseHandle = 0xcc54efc;
// PacketHandlerDispatcherInstance<ItemRegistryPacket,0>::handle (0xA2).
constexpr uintptr_t kItemRegistryHandle = 0xcc555e4;
constexpr uintptr_t kLoopbackSend = 0xcc8934c;
constexpr uintptr_t kLoopbackSendTo = 0xcc893d8;
constexpr uintptr_t kLoopbackSendToServer = 0xcc89550;
constexpr uintptr_t kRequestDataVtable = 0x13d21B78;
constexpr uintptr_t kItemStackRequestCtor = 0xC644DF0;
constexpr size_t kItemStackRequestSize = 0x50;
constexpr size_t kPacketSwapActionSize = 0x68;
constexpr uintptr_t kItemStackItem = 0x08;
constexpr uintptr_t kItemStackAux = 0x20;
constexpr uintptr_t kItemStackCount = 0x22;
// After the server mirrors the hidden open it resends the container snapshot
// with fresh net ids. Submission is event-driven on that snapshot arrival;
// this timeout is only the fallback for a server that sends no fresh snapshot,
// so the request does not go out with previous stack ids while one is in flight.
constexpr int64_t kOpenSettleMs = 60;
constexpr int64_t kScanRetryIntervalMs = 40;
constexpr int kMaxSwapRetries = 2;
constexpr int64_t kOpenAckTimeoutMs = 3000;
constexpr int64_t kScanWaitMs = 1500;
constexpr int64_t kServerIdTimeoutMs = 2000;
constexpr int64_t kResponseTimeoutMs = 2500;
constexpr int64_t kLateWindowMs = 800;
constexpr int64_t kCloseReplyWindowMs = 3000;
constexpr int64_t kIdleCloseMs = 50;
constexpr int64_t kManualOpenWindowMs = 2000;
constexpr int kMaxLateRecloses = 3;
// A hidden swap must not leave the user slower than before it started. The
// guard only restores a sprint that was already active before our hidden open;
// it never starts sprint for a player who was not sprinting.
constexpr int64_t kSprintGuardMs = 60;
constexpr int kMaxSprintRestores = 3;

struct SlotResult {
  bool present = false;
  int count = 0;
  int32_t netId = 0;
  bool fromResponse = false;
};

struct PendingSwap {
  bool active = false;
  Pending kind = Pending::None;
  void *player = nullptr;
  void *inventory = nullptr;
  int sourceSlot = -1; // inventory slot, also restore destination
  int destSlot = -2;   // >=0: main-hand test destination slot, -2: offhand
  uint8_t firstContainer = 0;
  uint8_t firstRequestSlot = 0;
  uint8_t secondContainer = 0;
  uint8_t secondRequestSlot = 0;
  std::array<unsigned char, kItemStackSize> firstBefore{};
  std::array<unsigned char, kItemStackSize> secondBefore{};
  int firstCount = 0;
  int secondCount = 0;
  int32_t firstNet = 0;
  int32_t secondNet = 0;
  bool secondOccupiedBefore = false;
  int32_t request = 0;
  int64_t begunAt = 0;
  int64_t started = 0;
  int64_t submittedAt = 0;
  bool submitted = false;
  bool cancelled = false;
  bool ownsScreen = false;
  bool openAcknowledged = false;
  bool openFallbackUsed = false;
  bool packetOnly = false;
  bool scanOnly = false;
  bool rescanAfterAck = false;
  bool timedOut = false;
  int retries = 0;
  int response = -1;
  std::string sourceItemId;
  int64_t settleSince = 0;
  int64_t lastScanAt = 0;
  uint64_t scanSeq = 0;
  uint64_t freshBaseSeq = 0;
  uint64_t submittedSnapshotSeq = 0;
  bool scanned = false;
  SlotResult firstResult{};
  SlotResult secondResult{};
};

struct InventorySession {
  void *player = nullptr;
  void *sender = nullptr;
  uintptr_t base = 0;
  bool open = false;
  bool visibleScreen = false;
  bool acknowledged = false;
  bool closeAckPending = false;
  uint8_t openContainer = 0;
  bool hasOpenContainer = false;
  int64_t touched = 0;
  int64_t lateUntil = 0;
  int lateRecloses = 0;
  uint64_t openSnapshotSeq = 0;
  // Separate from lateUntil: after an acknowledged hidden close, the next
  // ContainerOpen still belongs to the user and must reach the native UI.
  // Only an unmatched close reply from our hidden close is swallowed here.
  int64_t closeGuardUntil = 0;
};

struct RetiredRequest {
  int32_t id = 0;
  int64_t expires = 0;
};

// Server-authoritative inventory snapshot, filled from InventoryContent /
// InventorySlot packets. The local Inventory stacks can lag behind a server by
// a tick, and their +0x80 field is not guaranteed to be the server stack id.
// Auto Talisman always takes the slot and stack id from this snapshot.
struct ServerStack {
  bool present = false;
  int count = 0;
  int32_t netId = 0;
  uintptr_t holder = 0;
  std::array<unsigned char, 0x50> desc{};
  std::string name;
  std::string userData;
  std::string displayName;
};

std::array<ServerStack, 36> g_serverInv{};
ServerStack g_serverOffhand{};
uint64_t g_snapshotSequence = 0;
std::array<uint64_t, 36> g_invSlotSnapshotSeq{};
uint64_t g_offhandSnapshotSeq = 0;

struct RegistryDef {
  std::string name;
  std::string text;
  int runtimeId = -1;
};
std::unordered_map<std::string, RegistryDef> g_itemRegistry;
std::string g_lastSide = "B";
std::string g_pendingSide;
std::string g_itemA;
std::string g_itemB;

thread_local bool g_ownPacket = false;
std::atomic<uintptr_t> g_lastSender{0};
std::recursive_mutex g_mutex;
PendingSwap g_pending;
InventorySession g_session;
std::deque<RetiredRequest> g_retired;
std::deque<int64_t> g_closeReplies;
int64_t g_manualOpenUntil = 0;

struct SprintHold {
  bool armed = false;
  void *player = nullptr;
  int restores = 0;
  int64_t expiresAt = 0;
};

SprintHold g_sprintHold;
std::thread::id g_gameThread{};
int32_t g_nextRequest = -3;
// Every ItemStackRequest on the wire shares one descending negative-odd
// sequence. The real client starts at -3 and steps by -2; our old synthetic
// -1500000001 range was a trivial "auto swap" signature. Native requests are
// observed on outgoing 0x93 packets so our request id stays contiguous with
// them; if a native request would collide with an id we already used, its id
// is moved forward and remapped on the response.
int32_t g_lastWireRequest = -1;
struct PatchedNativeRequest {
  int32_t wire = 0;
  int32_t original = 0;
  int64_t expires = 0;
};
std::unordered_map<int32_t, PatchedNativeRequest> g_patchedNativeResponses;
struct PatchedPacketId {
  int32_t wire = 0;
  int32_t original = 0;
  int64_t at = 0;
};
std::unordered_map<uintptr_t, PatchedPacketId> g_patchedPacketIds;
bool g_hooksInstalled = false;
bool g_hooksReady = false;

using PacketHandleFn = void (*)(void *, void *, void *, void **);
using GetPacketIdFn = int (*)(void *);
using LoopbackSendFn = void (*)(void *, void *);
using LoopbackSendToFn = void (*)(void *, void *, uint8_t, void *);
PacketHandleFn g_openHandlerOriginal = nullptr;
PacketHandleFn g_closeHandlerOriginal = nullptr;
PacketHandleFn g_responseHandlerOriginal = nullptr;
PacketHandleFn g_registryHandlerOriginal = nullptr;
LoopbackSendFn g_sendOriginal = nullptr;
LoopbackSendFn g_sendToOriginal = nullptr;
LoopbackSendFn g_sendToServerOriginal = nullptr;

int64_t nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

int32_t allocateRequestId() {
  const int32_t id =
      (g_lastWireRequest == -1) ? -3 : (g_lastWireRequest - 2);
  g_lastWireRequest = id;
  g_nextRequest = id - 2;
  return id;
}

void disarmSprintHoldLocked(const char *reason) {
  if (!g_sprintHold.armed) return;
  diagLog(kTag, "sprint hold disarmed reason=%s restores=%d", reason,
          g_sprintHold.restores);
  g_sprintHold = SprintHold{};
}

void armSprintHoldLocked(void *player) {
  g_sprintHold = SprintHold{};
  if (!player) return;
  gameecs::MoveInputState input{};
  if (!gameecs::readMoveInput(player, input) || !input.sprinting) return;
  g_sprintHold.armed = true;
  g_sprintHold.player = player;
  diagLog(kTag, "sprint hold armed player=%p", player);
}

// Called only from the game thread (packet callbacks and ClientInstance
// update) while g_mutex is held. The hidden open/close is internal: if it
// clears a sprint that was already active before the open, put back the exact
// local movement bits the player had. PlayerAuthInput then keeps reporting
// sprint normally; no synthetic movement packet or speed change is sent.
void restoreSprintHoldLocked(const char *stage) {
  if (!g_sprintHold.armed) return;
  // While the native inventory screen is visible, forcing sprint would make
  // the player walk with the GUI open. The hold is restored after the screen
  // is closed, not on open/response packets.
  if (g_session.visibleScreen) return;
  const int64_t now = nowMs();
  const bool active = g_pending.active || g_session.open ||
                      g_session.closeAckPending;
  if (now < g_manualOpenUntil) {
    disarmSprintHoldLocked("manual inventory");
    return;
  }
  void *local = ClientBridge::instance().getLocalPlayer();
  if (!local || local != g_sprintHold.player) {
    disarmSprintHoldLocked("local player changed");
    return;
  }
  if (!active) {
    if (g_sprintHold.expiresAt == 0) {
      g_sprintHold.expiresAt = now + kSprintGuardMs;
    } else if (now > g_sprintHold.expiresAt) {
      disarmSprintHoldLocked("grace elapsed");
      return;
    }
  }
  gameecs::MoveInputState input{};
  if (!gameecs::readMoveInput(local, input)) {
    if (!active) disarmSprintHoldLocked("move input unreadable");
    return;
  }
  if (input.sprinting) return;
  if (g_sprintHold.restores >= kMaxSprintRestores) {
    disarmSprintHoldLocked("restore limit");
    return;
  }
  if (!gameecs::setMoveSprinting(local, true)) {
    diagLog(kTag, "sprint restore failed stage=%s player=%p", stage, local);
    return;
  }
  gameecs::setSprintingFlag(local, true);
  ++g_sprintHold.restores;
  diagLog(kTag,
          "sprint restored stage=%s restore=%d pending=%d open=%d "
          "closeAckPending=%d",
          stage, g_sprintHold.restores, g_pending.active ? 1 : 0,
          g_session.open ? 1 : 0, g_session.closeAckPending ? 1 : 0);
}

void restoreSprintHoldAfterPacket(const char *stage) {
  std::lock_guard<std::recursive_mutex> lock(g_mutex);
  restoreSprintHoldLocked(stage);
}

using ContainerRemoveItemFn = void (*)(void *, int, int);
uintptr_t virtualFunction(void *object, size_t index);
bool isTotem(void *stack);
bool setInventorySlot(void *inventory, int slot, const void *item);
const void *offhandItem(void *player);
int offhandSlotIndex(void *player);

bool clearContainerSlot(void *container, int slot) {
  const uintptr_t fn = virtualFunction(container, 15);
  if (!fn) return false;
  // Container::removeItem(slot, count); 0xFF гарантированно очищает слот.
  reinterpret_cast<ContainerRemoveItemFn>(fn)(container, slot, 0xFF);
  return true;
}

bool clearHandSlot(void *player, int) {
  return clearContainerSlot(gameecs::handItemContainer(player),
                            offhandSlotIndex(player));
}

bool readPointer(uintptr_t address, uintptr_t &value) {
  if (!aimbot::mem::read(address, value)) return false;
  return aimbot::mem::isPlausiblePointer(value);
}

uintptr_t virtualFunction(void *object, size_t index) {
  uintptr_t vtable = 0;
  if (!object ||
      !aimbot::mem::read(reinterpret_cast<uintptr_t>(object), vtable) ||
      !aimbot::mem::isGameAddress(reinterpret_cast<void *>(vtable))) {
    return 0;
  }
  uintptr_t fn = 0;
  if (!aimbot::mem::read(vtable + index * sizeof(uintptr_t), fn)) return 0;
  return aimbot::mem::isGameAddress(reinterpret_cast<void *>(fn)) ? fn : 0;
}

bool inventoryItems(void *inventory, uintptr_t &begin, uintptr_t &end);
bool fillSlotInfo(ItemStackRequestSlotInfo &out, uint8_t container, uint8_t slot,
                  const void *stack);
void *findPacketSender(void *client, uintptr_t base);
bool serverStackId(const void *stack, int32_t &id);
bool hasServerStack(const void *stack);
int stackCount(const void *stack);
bool openHiddenInventory(void *player, uintptr_t base, void *sender);
bool closeHiddenInventory(uintptr_t base, void *sender, uint8_t container);
void diagLogSceneStack(uintptr_t base);
void notifyOffhand(void *player);
bool snapshotFreshForTask(const PendingSwap &task);
void advanceHiddenSession();
bool beginPendingSwap(void *player, void *inventory, int inventorySlot,
                        Pending kind, int destSlot);
void inventoryRequestSlot(int slot, uint8_t &container, uint8_t &requestSlot) {
  // BDS/1.26 uses CombinedHotbarAndInventory for the whole 0..35 player
  // inventory, exactly like the vanilla container UI path.
  container = 12;
  requestSlot = static_cast<uint8_t>(slot);
}

// ItemStackRequest containers are split: hotbar 0..8, inventory 0..26. The
// userscript sends a combined index but ProtoHax translates it to the same
// two containers before serializing.
void combinedSlotInfo(int slot, uint8_t &container, uint8_t &requestSlot) {
  // A CombinedHotbarAndInventory slot carries the full 0..35 player index.
  // Splitting it into containers 28/29 requires subtracting 9 for the main
  // inventory, so sending the combined index with those containers selected
  // the wrong slot (and got rejected for slots >= 9).
  container = 12;
  requestSlot = static_cast<uint8_t>(slot);
}

// mem::read rejects addresses that are not 4-byte aligned, but the
// ItemStack count byte lives at +0x22. Read an aligned window instead.
bool readStackByte(const void *stack, uintptr_t offset, uint8_t &out) {
  const uintptr_t address = reinterpret_cast<uintptr_t>(stack) + offset;
  const uintptr_t base = address & ~uintptr_t{3};
  uint32_t window = 0;
  if (!aimbot::mem::read(base, window)) return false;
  out = static_cast<uint8_t>((window >> ((address - base) * 8)) & 0xff);
  return true;
}

bool isEmptyStack(const void *stack) {
  if (!stack) return true;
  uint8_t count = 0;
  if (!readStackByte(stack, 0x22, count)) {
    return true;
  }
  return count == 0;
}

void *validInventory(void *candidate) {
  if (!candidate) return nullptr;
  // Не требуем конкретный vtable-индекс getItem: он уже сдвигался между
  // ревизиями. Проверяем сам FillingContainer: валидный вектор 36–64
  // ItemStack по смещению mItems.
  uintptr_t begin = 0;
  uintptr_t end = 0;
  if (!inventoryItems(candidate, begin, end)) return nullptr;
  return candidate;
}

void *scanForInventory(void *object, uintptr_t first, uintptr_t last) {
  if (!object) return nullptr;
  const uintptr_t base = reinterpret_cast<uintptr_t>(object);
  for (uintptr_t offset = first; offset <= last; offset += sizeof(uintptr_t)) {
    uintptr_t candidate = 0;
    if (!readPointer(base + offset, candidate)) continue;
    if (void *valid = validInventory(reinterpret_cast<void *>(candidate))) {
      return valid;
    }
  }
  return nullptr;
}

void *playerInventory(void *player) {
  uintptr_t proxy = 0;
  uintptr_t container = 0;
  if (readPointer(reinterpret_cast<uintptr_t>(player) + kPlayerInventory,
                  proxy) &&
      readPointer(proxy + kPlayerInventoryContainer, container)) {
    if (void *valid = validInventory(reinterpret_cast<void *>(container))) {
      return valid;
    }
    if (void *valid = scanForInventory(reinterpret_cast<void *>(proxy), 0x20,
                                       0x300)) {
      return valid;
    }
  }
  if (void *valid = scanForInventory(player, 0x100, 0x900)) return valid;
  return validInventory(gameecs::handItemContainer(player));
}

bool inventoryItems(void *inventory, uintptr_t &begin, uintptr_t &end) {
  if (!inventory) return false;
  if (!readPointer(reinterpret_cast<uintptr_t>(inventory) + kContainerItems,
                   begin) ||
      !readPointer(reinterpret_cast<uintptr_t>(inventory) + kContainerItems +
                       sizeof(uintptr_t),
                   end)) {
    return false;
  }
  if (end < begin || (end - begin) % kItemStackSize != 0) return false;
  const size_t count = (end - begin) / kItemStackSize;
  return count >= kMaxSlots && count <= 64;
}

void *itemAt(void *inventory, int slot) {
  uintptr_t begin = 0;
  uintptr_t end = 0;
  if (slot < 0 || slot >= static_cast<int>(kMaxSlots) ||
      !inventoryItems(inventory, begin, end)) {
    return nullptr;
  }
  return reinterpret_cast<void *>(
      begin + static_cast<uintptr_t>(slot) * kItemStackSize);
}

int findEmptySlot(void *inventory, int excluded) {
  for (int slot = 0; slot < static_cast<int>(kMaxSlots); ++slot) {
    if (slot == excluded) continue;
    void *stack = itemAt(inventory, slot);
    if (stack && isEmptyStack(stack)) return slot;
  }
  return -1;
}

int findEmptyServerSlot(int excluded) {
  for (int slot = 0; slot < static_cast<int>(g_serverInv.size()); ++slot) {
    if (slot == excluded) continue;
    if (!g_serverInv[slot].present) return slot;
  }
  return -1;
}

int offhandSlotIndex(void *player) {
  // На client-сборках hand-контейнер бывает как 2-слотовым
  // (main/offhand), так и 1-слотовым (только offhand).
  if (gameecs::handItemStack(player, kOffhandSlotPreferred)) {
    return kOffhandSlotPreferred;
  }
  return 0;
}

const void *offhandItem(void *player) {
  return gameecs::handItemStack(player, offhandSlotIndex(player));
}

int selectedMainSlot(void *player, void *inventory) {
  if (!player || !inventory) return -1;
  const void *hand = gameecs::handItemStack(player, 0);
  if (!hand) return -1;
  for (int slot = 0; slot < static_cast<int>(kMaxSlots); ++slot) {
    if (itemAt(inventory, slot) == hand) return slot;
  }
  uintptr_t handItem = 0;
  uint16_t handAux = 0;
  int32_t handNet = 0;
  const bool handHasNet = serverStackId(hand, handNet);
  if (!aimbot::mem::read(reinterpret_cast<uintptr_t>(hand) + kItemStackItem,
                         handItem) ||
      !aimbot::mem::read(reinterpret_cast<uintptr_t>(hand) + kItemStackAux,
                         handAux)) {
    return -1;
  }
  for (int slot = 0; slot < static_cast<int>(kMaxSlots); ++slot) {
    void *stack = itemAt(inventory, slot);
    if (!stack) continue;
    uintptr_t item = 0;
    uint16_t aux = 0;
    int32_t net = 0;
    if (!aimbot::mem::read(reinterpret_cast<uintptr_t>(stack) + kItemStackItem,
                           item) ||
        !aimbot::mem::read(reinterpret_cast<uintptr_t>(stack) + kItemStackAux,
                           aux)) {
      continue;
    }
    if (item != handItem || aux != handAux) continue;
    if (stackCount(stack) != stackCount(hand)) continue;
    if (serverStackId(stack, net) != handHasNet) continue;
    if (handHasNet && net != handNet) continue;
    return slot;
  }
  return -1;
}

int selectedHotbarSlot(void *player, void *inventory) {
  const int slot = selectedMainSlot(player, inventory);
  if (slot >= 0 && slot <= 8) return slot;
  // Main hand is empty or its stack is not in the inventory yet: any empty
  // hotbar slot is equivalent, so fall back to the first one.
  return 0;
}

bool equipOffhand(void *player, const void *item) {
  const uintptr_t fn = virtualFunction(player, kSetOffhandSlotVtableIndex);
  if (!fn || !item) return false;
  reinterpret_cast<ActorOffhandFn>(fn)(player, item);
  // В survival Actor::setOffhandSlot иногда не обновляет hand-контейнер
  // до серверного подтверждения. Проверяем и при необходимости пишем
  // напрямую в offhand-слот контейнера (тот же ItemStack, без дубля).
  void *equipped = const_cast<void *>(offhandItem(player));
  if (isTotem(equipped) && (stackCount(equipped) > 0 || hasServerStack(equipped))) {
    return true;
  }
  void *hand = gameecs::handItemContainer(player);
  return hand && setInventorySlot(hand, offhandSlotIndex(player), item);
}

bool setInventorySlot(void *inventory, int slot, const void *item) {
  const uintptr_t fn = virtualFunction(inventory, kSetItemVtableIndex);
  if (!fn || !item) return false;
  reinterpret_cast<ContainerSetItemFn>(fn)(inventory, slot, item);
  return true;
}

std::string itemIdentifier(void *stack) {
  // Никаких прямых вызовов Item::getDescriptionId: неверный слот/ABI
  // ронял игру (SIGSEGV в libminecraftpe из AutoSwap). Читатель GameEcs
  // проверяет ItemStack/Item и читает имя только после safeRead.
  return gameecs::stackItemName(reinterpret_cast<uintptr_t>(stack));
}

bool isTotemName(std::string identifier) {
  std::replace(identifier.begin(), identifier.end(), ' ', '_');
  for (char &ch : identifier) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  }
  return identifier.find("totem_of_undying") != std::string::npos;
}

bool isTotem(void *stack) {
  if (!stack) return false;
  // Оба способа проверяются всегда: getDescriptionId может вернуть непустой,
  // но не тот identifier (descriptor/локализованное имя).
  if (isTotemName(itemIdentifier(stack))) return true;
  return isTotemName(
      gameecs::stackItemName(reinterpret_cast<uintptr_t>(stack)));
}

// Item names come from several unrelated sources: the server's item
// identifier (always English), a server-localized display name, custom NBT
// text, the registry's component strings, or what the user typed in Russian.
// Compare normalized semantic variants, not raw bytes: formatting stripped,
// case folded, ё == е, punctuation == space, Cyrillic transliterated, common
// Russian item terms translated to identifier words, and aliases for frequent
// PvP names. Exact matches always outrank prefixes, which outrank fuzzy ones.
constexpr int kMinSearchScore = 520;

bool decodeUtf8At(const std::string &text, size_t &index, uint32_t &cp) {
  if (index >= text.size()) return false;
  const unsigned char first = static_cast<unsigned char>(text[index]);
  if (first < 0x80) {
    cp = first;
    ++index;
    return true;
  }
  size_t extra = 0;
  uint32_t value = 0;
  uint32_t minimum = 0;
  if ((first & 0xE0) == 0xC0) {
    extra = 1;
    value = first & 0x1F;
    minimum = 0x80;
  } else if ((first & 0xF0) == 0xE0) {
    extra = 2;
    value = first & 0x0F;
    minimum = 0x800;
  } else if ((first & 0xF8) == 0xF0) {
    extra = 3;
    value = first & 0x07;
    minimum = 0x10000;
  } else {
    return false;
  }
  if (index + extra >= text.size()) return false;
  for (size_t i = 1; i <= extra; ++i) {
    const unsigned char next =
        static_cast<unsigned char>(text[index + i]);
    if ((next & 0xC0) != 0x80) return false;
    value = (value << 6) | (next & 0x3F);
  }
  if (value < minimum || value > 0x10FFFF ||
      (value >= 0xD800 && value <= 0xDFFF)) {
    return false;
  }
  cp = value;
  index += extra + 1;
  return true;
}

void appendUtf8(std::string &out, uint32_t cp) {
  if (cp < 0x80) {
    out.push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

uint32_t lowerCodepoint(uint32_t cp) {
  if (cp >= 'A' && cp <= 'Z') return cp + ('a' - 'A');
  if (cp >= 0x0410 && cp <= 0x042F) return cp + 0x20;
  if (cp == 0x0401 || cp == 0x0451) return 0x0435; // Ё/ё => е
  if (cp >= 0x0400 && cp < 0x0410) return cp + 0x50;
  if (cp >= 0x0460 && cp <= 0x0481) return cp + 1; // old Cyrillic pairs
  return cp;
}

std::string normalizeName(const std::string &input) {
  std::string out;
  out.reserve(input.size());
  bool pendingSpace = false;
  const auto emitSpace = [&]() {
    if (!out.empty()) pendingSpace = true;
  };
  const auto emitCodepoint = [&](uint32_t cp) {
    if (pendingSpace && !out.empty()) out.push_back(' ');
    pendingSpace = false;
    appendUtf8(out, cp);
  };
  for (size_t i = 0; i < input.size();) {
    const unsigned char first = static_cast<unsigned char>(input[i]);
    if (first < 0x80) {
      ++i;
      if (first == '&' && i < input.size()) {
        const char n = input[i];
        const char l =
            (n >= 'A' && n <= 'Z') ? static_cast<char>(n - 'A' + 'a') : n;
        if ((n >= '0' && n <= '9') || (l >= 'a' && l <= 'f') ||
            l == 'k' || l == 'o' || l == 'r' || l == 'x') {
          ++i;
          continue;
        }
      }
      if (first >= '0' && first <= '9') {
        if (pendingSpace && !out.empty()) out.push_back(' ');
        pendingSpace = false;
        out.push_back(static_cast<char>(first));
      } else if ((first >= 'A' && first <= 'Z') ||
                 (first >= 'a' && first <= 'z')) {
        if (pendingSpace && !out.empty()) out.push_back(' ');
        pendingSpace = false;
        out.push_back(static_cast<char>(
            first >= 'A' && first <= 'Z' ? first - 'A' + 'a' : first));
      } else {
        emitSpace();
      }
      continue;
    }
    const size_t start = i;
    uint32_t cp = 0;
    if (!decodeUtf8At(input, i, cp)) {
      i = start + 1;
      emitSpace();
      continue;
    }
    // Minecraft section-sign formatting plus its one code point.
    if (cp == 0x00A7) {
      if (i < input.size()) {
        size_t skip = i;
        uint32_t ignored = 0;
        if (decodeUtf8At(input, skip, ignored)) i = skip;
      }
      continue;
    }
    if (cp == 0x00A0 || (cp >= 0x2000 && cp <= 0x206F) || cp == 0x3000 ||
        cp == 0xFEFF) {
      emitSpace();
      continue;
    }
    cp = lowerCodepoint(cp);
    // Keep text (Cyrillic and other alphabets) for direct localized matching;
    // emoji/symbol blocks become separators instead of polluting the tokens.
    if (cp >= 0x80 && cp < 0x1F000) {
      emitCodepoint(cp);
    } else {
      emitSpace();
    }
  }
  return out;
}

std::vector<std::string> splitWords(const std::string &normalized) {
  std::vector<std::string> words;
  size_t at = 0;
  while (at < normalized.size()) {
    while (at < normalized.size() && normalized[at] == ' ') ++at;
    if (at >= normalized.size()) break;
    size_t end = at;
    while (end < normalized.size() && normalized[end] != ' ') ++end;
    words.emplace_back(normalized.substr(at, end - at));
    at = end;
  }
  return words;
}

std::string joinWords(const std::vector<std::string> &words) {
  std::string out;
  for (const std::string &word : words) {
    if (word.empty()) continue;
    if (!out.empty()) out.push_back(' ');
    out += word;
  }
  return out;
}

bool startsWith(const std::string &text, const std::string &prefix) {
  return prefix.size() <= text.size() &&
         text.compare(0, prefix.size(), prefix) == 0;
}

bool hasCyrillic(const std::string &normalized) {
  for (size_t i = 0; i < normalized.size();) {
    uint32_t cp = 0;
    if (!decodeUtf8At(normalized, i, cp)) return false;
    if (cp >= 0x0400 && cp <= 0x052F) return true;
  }
  return false;
}

bool asciiOnly(const std::string &text) {
  for (const unsigned char c : text) {
    if (c >= 0x80) return false;
  }
  return true;
}

// Convert a query accidentally typed on the English layout while intending
// Russian (for example "njntv" -> "тотем"). This is only an extra candidate;
// a real English query remains intact and still matches normally.
std::string keyboardLayoutToRussian(const std::string &input) {
  if (!asciiOnly(input)) return {};
  static const char *const lower[26] = {
      "ф", "и", "с", "в", "у", "а", "п", "р", "ш", "о", "л", "д", "ь",
      "т", "щ", "з", "й", "к", "ы", "е", "г", "м", "ц", "ч", "н", "я"};
  std::string out;
  out.reserve(input.size() * 2);
  bool converted = false;
  for (const unsigned char raw : input) {
    const unsigned char c =
        (raw >= 'A' && raw <= 'Z') ? raw - 'A' + 'a' : raw;
    if (c >= 'a' && c <= 'z') {
      out += lower[c - 'a'];
      converted = true;
      continue;
    }
    switch (c) {
      case ',': out += "б"; converted = true; break;
      case '.': out += "ю"; converted = true; break;
      case ';': out += "ж"; converted = true; break;
      case '\'': out += "э"; converted = true; break;
      case '[': out += "х"; converted = true; break;
      case ']': out += "ъ"; converted = true; break;
      default: out.push_back(static_cast<char>(raw)); break;
    }
  }
  return converted ? out : std::string{};
}

std::string keyboardLayoutToEnglish(const std::string &normalized) {
  std::string out;
  out.reserve(normalized.size());
  bool converted = false;
  for (size_t i = 0; i < normalized.size();) {
    uint32_t cp = 0;
    if (!decodeUtf8At(normalized, i, cp)) {
      out.push_back(' ');
      continue;
    }
    const char *latin = nullptr;
    switch (cp) {
      case 0x0439: latin = "q"; break;  case 0x0446: latin = "w"; break;
      case 0x0443: latin = "e"; break;  case 0x043A: latin = "r"; break;
      case 0x0435: latin = "t"; break;  case 0x043D: latin = "y"; break;
      case 0x0433: latin = "u"; break;  case 0x0448: latin = "i"; break;
      case 0x0449: latin = "o"; break;  case 0x0437: latin = "p"; break;
      case 0x0445: latin = "["; break;  case 0x044A: latin = "]"; break;
      case 0x0444: latin = "a"; break;  case 0x044B: latin = "s"; break;
      case 0x0432: latin = "d"; break;  case 0x0430: latin = "f"; break;
      case 0x043F: latin = "g"; break;  case 0x0440: latin = "h"; break;
      case 0x043E: latin = "j"; break;  case 0x043B: latin = "k"; break;
      case 0x0434: latin = "l"; break;  case 0x0436: latin = ";"; break;
      case 0x044D: latin = "'"; break;  case 0x044F: latin = "z"; break;
      case 0x0447: latin = "x"; break;  case 0x0441: latin = "c"; break;
      case 0x043C: latin = "v"; break;  case 0x0438: latin = "b"; break;
      case 0x0442: latin = "n"; break;  case 0x044C: latin = "m"; break;
      case 0x0431: latin = ","; break;  case 0x044E: latin = "."; break;
      default: break;
    }
    if (latin) {
      out += latin;
      converted = true;
    } else {
      appendUtf8(out, cp);
    }
  }
  return converted ? normalizeName(out) : std::string{};
}

const char *transliterateCyrillic(uint32_t cp) {
  switch (cp) {
    case 0x0430: return "a";
    case 0x0431: return "b";
    case 0x0432: return "v";
    case 0x0433: return "g";
    case 0x0434: return "d";
    case 0x0435: return "e";
    case 0x0436: return "zh";
    case 0x0437: return "z";
    case 0x0438: return "i";
    case 0x0439: return "y";
    case 0x043A: return "k";
    case 0x043B: return "l";
    case 0x043C: return "m";
    case 0x043D: return "n";
    case 0x043E: return "o";
    case 0x043F: return "p";
    case 0x0440: return "r";
    case 0x0441: return "s";
    case 0x0442: return "t";
    case 0x0443: return "u";
    case 0x0444: return "f";
    case 0x0445: return "kh";
    case 0x0446: return "ts";
    case 0x0447: return "ch";
    case 0x0448: return "sh";
    case 0x0449: return "shch";
    case 0x044A: return "";
    case 0x044B: return "y";
    case 0x044C: return "";
    case 0x044D: return "e";
    case 0x044E: return "yu";
    case 0x044F: return "ya";
    default: return nullptr;
  }
}

std::string transliterateName(const std::string &normalized) {
  std::string out;
  out.reserve(normalized.size());
  for (size_t i = 0; i < normalized.size();) {
    uint32_t cp = 0;
    if (!decodeUtf8At(normalized, i, cp)) {
      out.push_back(' ');
      continue;
    }
    if (const char *latin = transliterateCyrillic(cp)) {
      out += latin;
    } else {
      appendUtf8(out, cp);
    }
  }
  return normalizeName(out);
}

struct SearchWord {
  const char *ru;
  const char *en;
};

// Short Russian words/inflections where a prefix rule would be ambiguous.
const SearchWord kExactWords[] = {
    {"из", ""},        {"с", ""},         {"со", ""},
    {"в", ""},         {"во", ""},        {"на", ""},
    {"для", ""},       {"и", ""},         {"или", ""},
    {"к", ""},         {"ко", ""},        {"от", ""},
    {"до", ""},        {"под", ""},       {"над", ""},
    {"о", ""},         {"об", ""},        {"про", ""},
    {"меч", "sword"},  {"меча", "sword"}, {"мечу", "sword"},
    {"мечом", "sword"},{"мече", "sword"}, {"мечи", "sword"},
    {"мечей", "sword"},{"мечам", "sword"},{"мечами", "sword"},
    {"лук", "bow"},    {"лука", "bow"},   {"луку", "bow"},
    {"луком", "bow"},  {"луке", "bow"},   {"луки", "bow"},
    {"луков", "bow"},  {"щит", "shield"}, {"щита", "shield"},
    {"щиту", "shield"},{"щитом", "shield"},{"щите", "shield"},
    {"щиты", "shield"},{"щитов", "shield"},
    {"энд", "end"},    {"енд", "end"},    {"край", "end"},
    {"края", "end"},   {"краю", "end"},   {"краем", "end"},
    {"крае", "end"},   {"воды", "water"}, {"воду", "water"},
    {"водой", "water"},{"воде", "water"}, {"лавы", "lava"},
    {"лаву", "lava"},  {"лавой", "lava"}, {"лаве", "lava"},
    {"яб", "apple"},   {"голд", "golden"},{"голден", "golden"},
    {"гап", "golden apple"}, {"гаппл", "golden apple"},
    {"жп", "ender pearl"},   {"экристалл", "end crystal"},
    {"анкор", "anchor"},     {"мейс", "mace"},
    {"кросбоу", "crossbow"}, {"тридент", "trident"},
    {"обс", "obsidian"},     {"обсик", "obsidian"},
    {"незер", "netherite"},  {"нетер", "netherite"},
    {"зач", "enchanted"},    {"чар", "enchanted"},
    {"энч", "enchanted"},    {"ярл", "totem"},
    {"тотем", "totem"},      {"тотема", "totem"},
    {"тотему", "totem"},     {"тотемом", "totem"},
    {"тотеме", "totem"},     {"тотемы", "totem"},
    {"тотемов", "totem"},    {"ядро", "core"},
    {"ядра", "core"},        {"ядру", "core"},
    {"ядром", "core"},       {"ядер", "core"},
};

// Productive Russian stems. Every entry is at least four characters so short
// unrelated words are not swallowed by a broad prefix rule.
const SearchWord kStemWords[] = {
    {"алмаз", "diamond"},    {"желез", "iron"},
    {"золот", "golden"},     {"незерит", "netherite"},
    {"дерев", "wooden"},     {"камен", "stone"},
    {"медн", "copper"},      {"кожан", "leather"},
    {"цепн", "chainmail"},   {"зачар", "enchanted"},
    {"кирк", "pickaxe"},     {"лопат", "shovel"},
    {"мотыг", "hoe"},        {"топор", "axe"},
    {"булав", "mace"},       {"арбалет", "crossbow"},
    {"трезуб", "trident"},   {"нагруд", "chestplate"},
    {"кирас", "chestplate"}, {"понож", "leggings"},
    {"понеж", "leggings"},   {"леггинс", "leggings"},
    {"ботин", "boots"},      {"сапог", "boots"},
    {"шлем", "helmet"},      {"черепаш", "turtle"},
    {"черепах", "turtle"},   {"кольчуж", "chainmail"},
    {"кольчуг", "chainmail"},{"липк", "sticky"},
    {"спектральн", "spectral"},
    {"элитр", "elytra"},     {"крист", "crystal"},
    {"перл", "pearl"},       {"жемчуг", "pearl"},
    {"эндер", "ender"},      {"обсидиан", "obsidian"},
    {"плачущ", "crying"},    {"слезящ", "crying"},
    {"якор", "anchor"},      {"возрожд", "respawn"},
    {"светокам", "glowstone"},{"глоуст", "glowstone"},
    {"паутин", "cobweb"},    {"динамит", "tnt"},
    {"ведр", "bucket"},      {"ветр", "wind"},
    {"заряд", "charge"},     {"ракет", "rocket"},
    {"фейерверк", "firework"},{"зель", "potion"},
    {"стрел", "arrow"},      {"бессмерт", "undying"},
    {"яблок", "apple"},      {"морков", "carrot"},
    {"картофел", "potato"},  {"свекл", "beetroot"},
    {"пшениц", "wheat"},     {"семен", "seeds"},
    {"говядин", "beef"},     {"свинин", "porkchop"},
    {"куриц", "chicken"},    {"баранин", "mutton"},
    {"кролик", "rabbit"},    {"треск", "cod"},
    {"лосос", "salmon"},     {"гриб", "mushroom"},
    {"тыкв", "pumpkin"},     {"арбуз", "melon"},
    {"сахар", "sugar"},      {"бумаг", "paper"},
    {"книг", "book"},        {"кост", "bone"},
    {"перь", "feather"},     {"кож", "leather"},
    {"шерст", "wool"},       {"стекл", "glass"},
    {"глин", "clay"},        {"земл", "dirt"},
    {"трав", "grass"},       {"песок", "sand"},
    {"снег", "snow"},        {"уголь", "coal"},
    {"руда", "ore"},         {"слиток", "ingot"},
    {"самород", "nugget"},   {"порош", "powder"},
    {"оскол", "shard"},      {"палк", "stick"},
    {"кроват", "bed"},       {"лодк", "boat"},
    {"вагонет", "minecart"}, {"рельс", "rail"},
    {"наковал", "anvil"},    {"верстак", "crafting table"},
    {"сундук", "chest"},     {"бочк", "barrel"},
    {"воронк", "hopper"},    {"поршень", "piston"},
    {"поршн", "piston"},     {"наблюдат", "observer"},
    {"раздатчик", "dispenser"},{"выбрасыват", "dropper"},
    {"факел", "torch"},      {"фонар", "lantern"},
    {"свеч", "candle"},      {"костер", "campfire"},
    {"печ", "furnace"},      {"коптиль", "smoker"},
    {"шкаф", "cupboard"},    {"таблич", "sign"},
    {"двер", "door"},        {"люк", "trapdoor"},
    {"лестниц", "ladder"},   {"ступен", "stairs"},
    {"плит", "slab"},        {"стен", "wall"},
    {"забор", "fence"},      {"ворот", "gate"},
    {"лоз", "vine"},         {"мох", "moss"},
    {"цвет", "flower"},      {"роза", "rose"},
    {"тюльпан", "tulip"},    {"орхиде", "orchid"},
    {"подсолнух", "sunflower"},{"кувшин", "lily pad"},
    {"бамбук", "bamboo"},    {"кактус", "cactus"},
    {"тростник", "sugar cane"},{"водорос", "kelp"},
    {"мед", "honey"},        {"молок", "milk"},
    {"яйц", "egg"},          {"рыб", "fish"},
    {"торт", "cake"},        {"печен", "cookie"},
    {"хлеб", "bread"},       {"суп", "stew"},
    {"мяс", "meat"},         {"утвар", "stew"},
    {"чар", "enchanted"},    {"опыт", "experience"},
    {"бутылоч", "bottle"},   {"бутылк", "bottle"},
    {"звезд", "star"},       {"слез", "tear"},
    {"дыхани", "breath"},    {"пластинк", "music disc"},
    {"диск", "disc"},        {"карт", "map"},
    {"компас", "compass"},   {"час", "clock"},
    {"седл", "saddle"},      {"повод", "lead"},
    {"бирк", "name tag"},    {"ножниц", "shears"},
    {"огнив", "flint and steel"},{"удочк", "fishing rod"},
    {"элитр", "elytra"},     {"крыл", "elytra"},
    {"тотем", "totem"},      {"талисман", "totem"},
    {"яблок", "apple"},      {"золот", "golden"},
    {"тяжел", "heavy"},
};

const char *translateRussianToken(const std::string &token) {
  for (const SearchWord &word : kExactWords) {
    if (token == word.ru) return word.en;
  }
  const char *best = nullptr;
  size_t bestLength = 0;
  for (const SearchWord &word : kStemWords) {
    const size_t length = std::strlen(word.ru);
    if (length <= bestLength || !startsWith(token, word.ru)) continue;
    best = word.en;
    bestLength = length;
  }
  if (best) return best;
  return nullptr;
}

std::string translateQueryWords(const std::string &normalized) {
  std::string out;
  for (const std::string &token : splitWords(normalized)) {
    std::string mapped;
    if (const char *translation = translateRussianToken(token)) {
      mapped = translation;
    } else if (hasCyrillic(token)) {
      mapped = transliterateName(token);
    } else {
      mapped = token;
    }
    for (const std::string &part : splitWords(normalizeName(mapped))) {
      if (!out.empty()) out.push_back(' ');
      out += part;
    }
  }
  return out;
}

std::string canonicalItemId(const std::string &raw) {
  std::string source = raw;
  const size_t colon = source.rfind(':');
  if (colon != std::string::npos) source = source.substr(colon + 1);
  std::vector<std::string> words = splitWords(normalizeName(source));
  while (!words.empty() &&
         (words.front() == "item" || words.front() == "block")) {
    words.erase(words.begin());
  }
  if (!words.empty() && words.front() == "minecraft") {
    words.erase(words.begin());
  }
  if (!words.empty() && words.back() == "name") words.pop_back();
  return joinWords(words).empty() ? std::string{}
                                   : [&]() {
                                       std::string id = joinWords(words);
                                       std::replace(id.begin(), id.end(), ' ',
                                                    '_');
                                       return id;
                                     }();
}

struct ItemAlias {
  const char *id;
  const char *aliases; // one normalized phrase per line
};

const ItemAlias kItemAliases[] = {
    {"totem_of_undying",
     "тотем\nтотем бессмертия\nбессмертие\nтотемка\nталисман\n"
     "totem\ntotem of undying\nundying\ntalisman"},
    {"golden_apple",
     "золотое яблоко\nголд яблоко\nголден яблоко\nзол яблоко\nголд яб\n"
     "зол яб\nгаппл\nгап\ngapple\ngold apple\ngolden apple"},
    {"enchanted_golden_apple",
     "зачарованное золотое яблоко\nзачарованное яблоко\nзачар яблоко\n"
     "чар яблоко\nэнч яблоко\nэнч голд яблоко\nзач голд яб\n"
     "чародейское яблоко\nе яблоко\nе яблоко\nenchanted golden apple\n"
     "enchanted apple\ne apple\negap\negapple\nnotch apple\nяблоко нотча"},
    {"end_crystal",
     "кристалл края\nкристалл энда\nэнд кристалл\nенд кристалл\nкристалл\n"
     "экристалл\nend crystal"},
    {"respawn_anchor", "якорь возрождения\nякорь\nреспавн анкор\nанкор\n"
                       "respawn anchor"},
    {"obsidian", "обсидиан\nобс\nобсик\nobsidian"},
    {"heavy_core", "тяжелое ядро\nтяжелый сердечник\nхэви кор\n"
                   "heavy core\nheavy_core"},
    {"crying_obsidian", "плачущий обсидиан\nслезящийся обсидиан\n"
                        "crying obsidian"},
    {"glowstone", "светокамень\nсветящийся камень\nглоустоун\n"
                  "глоу камень\nglowstone"},
    {"glowstone_dust", "светопыль\nсветящаяся пыль\nсветокаменная пыль\n"
                        "glowstone dust"},
    {"wind_charge", "заряд ветра\nветряной заряд\nвинд заряд\nвинд чардж\n"
                    "wind charge"},
    {"mace", "булава\nмейс\nmace"},
    {"ender_pearl", "жемчуг края\nэндер перл\nэндер жемчуг\nперл\nжп\n"
                    "ender pearl\npearl"},
    {"crossbow", "арбалет\nкросбоу\nсамострел\ncrossbow"},
    {"bow", "лук\nбоу\nbow"},
    {"trident", "трезубец\nтрезубцы\nтридент\ntrident"},
    {"spectral_arrow", "спектральная стрела\nспектральные стрелы\n"
                        "спектральная стрелка\nspectral arrow"},
    {"elytra", "элитры\nэлитра\nкрылья\nelytra"},
    {"firework_rocket", "фейерверк\nракета\nфейерверк ракета\nrocket"},
    {"cobweb", "паутина\nвеб\ncobweb"},
    {"tnt", "динамит\nтнт\ntnt"},
    {"shield", "щит\nshield"},
    {"enchanted_book", "зачарованная книга\nзачарованная книжка\n"
                       "чар книга\nэнч книга\nenchanted book"},
    {"enchanting_table", "стол зачарования\nстол зачаровывания\n"
                         "стол чар\nчародейский стол\nenchanting table"},
    {"ender_chest", "сундук края\nэнд сундук\nэндер сундук\n"
                    "эндэр сундук\nender chest"},
    {"sticky_piston", "липкий поршень\nsticky piston"},
    {"glass_bottle", "стеклянная бутылка\nпустая бутылка\nglass bottle"},
    {"turtle_helmet", "черепаший шлем\nшлем черепахи\nпанцирь черепахи\n"
                      "turtle helmet"},
    {"experience_bottle", "бутылочка опыта\nбутылка опыта\nпузырек опыта\n"
                          "опыт\nбоп\nxp bottle\nexperience bottle"},
    {"ominous_bottle", "зловещая бутылочка\nзловещая бутылка\n"
                       "бутылочка зловещего знамения\n"
                       "бутылка зловещего знамения\n"
                       "ominous bottle\nbad omen bottle\nomnious bottle"},
    {"splash_potion", "взрывное зелье\nсплэш зелье\nсплеш зелье\n"
                      "splash potion"},
    {"lingering_potion", "туманное зелье\nлингер зелье\nlingering potion"},
    {"potion", "зелье\nбутылочка\npotion"},
    {"cooked_beef", "стейк\nжареная говядина\nбифштекс\nsteak"},
    {"golden_carrot", "золотая морковь\nзолотая морковка\nголден морковь\n"
                      "golden carrot"},
    {"netherite_sword", "незеритовый меч\nнезер меч\nнетеровый меч\n"
                        "netherite sword"},
    {"diamond_sword", "алмазный меч\nдайм меч\ndiamond sword"},
    {"netherite_axe", "незеритовый топор\nнезер топор\nnetherite axe"},
    {"diamond_axe", "алмазный топор\nдайм топор\ndiamond axe"},
    {"lava_bucket", "ведро лавы\nлавоведро\nlava bucket"},
    {"water_bucket", "ведро воды\nwater bucket"},
    {"milk_bucket", "ведро молока\nmilk bucket"},
    {"flint_and_steel", "огниво\nфлинт энд стил\nflint and steel"},
    {"totem", "тотем\nбессмертие\ntotem"},
};

const char *aliasesForItem(const std::string &canonical) {
  if (canonical.empty()) return nullptr;
  for (const ItemAlias &entry : kItemAliases) {
    if (canonical == entry.id) return entry.aliases;
  }
  return nullptr;
}

std::string compactWord(const std::string &normalized) {
  std::string out;
  out.reserve(normalized.size());
  for (const char c : normalized) {
    if (c != ' ') out.push_back(c);
  }
  return out;
}

struct SearchVariant {
  std::string text;
  std::string compact;
  std::vector<std::string> words;
};

struct SearchQuery {
  std::vector<SearchVariant> variants;
};

void addSearchVariant(SearchQuery &query, const std::string &variant) {
  if (variant.empty()) return;
  for (const SearchVariant &existing : query.variants) {
    if (existing.text == variant) return;
  }
  SearchVariant compiled;
  compiled.text = variant;
  compiled.compact = compactWord(variant);
  compiled.words = splitWords(variant);
  query.variants.push_back(std::move(compiled));
}

SearchQuery makeSearchQuery(const std::string &input) {
  SearchQuery query;
  std::vector<std::string> seeds;
  const std::string raw = normalizeName(input);
  if (!raw.empty()) seeds.push_back(raw);
  const std::string canonicalSeed = normalizeName(canonicalItemId(input));
  if (!canonicalSeed.empty() && canonicalSeed != raw) {
    seeds.push_back(canonicalSeed);
  }
  if (asciiOnly(input)) {
    const std::string laidOut = normalizeName(keyboardLayoutToRussian(input));
    if (!laidOut.empty()) {
      bool duplicate = false;
      for (const std::string &seed : seeds) {
        if (seed == laidOut) duplicate = true;
      }
      if (!duplicate) seeds.push_back(laidOut);
    }
  }
  if (hasCyrillic(raw)) {
    const std::string englishLayout = keyboardLayoutToEnglish(raw);
    if (!englishLayout.empty()) seeds.push_back(englishLayout);
  }
  for (const std::string &seed : seeds) addSearchVariant(query, seed);
  const size_t seedCount = seeds.size();
  for (size_t i = 0; i < seedCount; ++i) {
    const std::string &seed = seeds[i];
    addSearchVariant(query, transliterateName(seed));
    addSearchVariant(query, translateQueryWords(seed));
  }
  return query;
}

bool containsWholeWords(const std::string &candidate,
                        const std::string &query) {
  if (candidate.size() < query.size()) return false;
  const std::string hay = " " + candidate + " ";
  const std::string needle = " " + query + " ";
  return hay.find(needle) != std::string::npos;
}

int boundedEditDistance(const std::string &a, const std::string &b,
                        int limit) {
  if (a.empty()) return static_cast<int>(b.size());
  if (b.empty()) return static_cast<int>(a.size());
  std::vector<int> previous(b.size() + 1);
  std::vector<int> current(b.size() + 1);
  for (size_t j = 0; j <= b.size(); ++j) {
    previous[j] = static_cast<int>(j);
  }
  for (size_t i = 1; i <= a.size(); ++i) {
    current[0] = static_cast<int>(i);
    int rowMin = current[0];
    for (size_t j = 1; j <= b.size(); ++j) {
      const int replace = previous[j - 1] + (a[i - 1] == b[j - 1] ? 0 : 1);
      const int remove = previous[j] + 1;
      const int insert = current[j - 1] + 1;
      current[j] = std::min(replace, std::min(remove, insert));
      rowMin = std::min(rowMin, current[j]);
    }
    if (rowMin > limit) return limit + 1;
    previous.swap(current);
  }
  return previous[b.size()];
}

int wordScore(const std::string &query, const std::string &candidate) {
  if (query.empty() || candidate.empty()) return 0;
  if (query == candidate) return 100;
  const size_t shorter = std::min(query.size(), candidate.size());
  if (shorter >= 3 &&
      (startsWith(query, candidate) || startsWith(candidate, query))) {
    return 86;
  }
  if (query.size() >= 4 && candidate.size() >= 4) {
    const size_t longest = std::max(query.size(), candidate.size());
    const int limit = longest >= 8 ? 2 : 1;
    if (static_cast<int>(std::abs(static_cast<int>(query.size()) -
                                  static_cast<int>(candidate.size()))) <=
            limit &&
        boundedEditDistance(query, candidate, limit) <= limit) {
      return 70;
    }
  }
  return 0;
}

int scoreNormalizedText(const std::string &candidate,
                        const SearchQuery &query) {
  if (candidate.empty() || query.variants.empty()) return 0;
  const std::string compactCandidate = compactWord(candidate);
  std::vector<std::string> candidateWords;
  bool wordsReady = false;
  int best = 0;
  for (const SearchVariant &variant : query.variants) {
    const std::string &wanted = variant.text;
    if (wanted.empty()) continue;
    int score = 0;
    if (candidate == wanted) {
      score = 1000;
    } else if (wanted.size() >= 2 && startsWith(candidate, wanted)) {
      score = candidate.size() > wanted.size() &&
                      candidate[wanted.size()] == ' '
                  ? 890
                  : 780;
    } else if (wanted.size() >= 3 &&
               containsWholeWords(candidate, wanted)) {
      score = 790;
    } else {
      if (variant.compact.size() >= 4 &&
          compactCandidate == variant.compact) {
        score = 920;
      } else if (variant.compact.size() >= 4 &&
                 startsWith(compactCandidate, variant.compact)) {
        score = 810;
      }
    }
    if (score == 0 && !variant.words.empty()) {
      if (!wordsReady) {
        candidateWords = splitWords(candidate);
        wordsReady = true;
      }
      if (!candidateWords.empty()) {
        int total = 0;
        bool allMatched = true;
        for (const std::string &wantedWord : variant.words) {
          if (wantedWord.size() < 2) {
            allMatched = false;
            break;
          }
          int bestWord = 0;
          for (const std::string &candidateWord : candidateWords) {
            bestWord = std::max(bestWord,
                                wordScore(wantedWord, candidateWord));
          }
          if (bestWord == 0) {
            allMatched = false;
            break;
          }
          total += bestWord;
        }
        if (allMatched) {
          score = 560 + total / std::max<size_t>(1, variant.words.size()) / 2;
          if (variant.words.size() == candidateWords.size()) score += 12;
        }
      }
    }
    if (score > best) best = score;
    if (best == 1000) break;
  }
  return best;
}

int scoreNormalizedSearchText(const std::string &normalized,
                              const SearchQuery &query,
                              int weightPermille = 1000) {
  const int score = scoreNormalizedText(normalized, query);
  if (score <= 0) return 0;
  return score * std::clamp(weightPermille, 0, 1000) / 1000;
}

int scoreSearchText(const std::string &text, const SearchQuery &query,
                    int weightPermille = 1000) {
  return scoreNormalizedSearchText(normalizeName(text), query, weightPermille);
}

int scoreAliasText(const std::string &canonical, const SearchQuery &query) {
  const char *aliases = aliasesForItem(canonical);
  if (!aliases || !*aliases) return 0;
  int best = 0;
  const char *line = aliases;
  while (line && *line) {
    const char *end = std::strchr(line, '\n');
    const std::string value =
        end ? std::string(line, static_cast<size_t>(end - line))
            : std::string(line);
    best = std::max(best, scoreSearchText(value, query));
    if (best == 1000) break;
    line = end ? end + 1 : nullptr;
  }
  return best;
}

int scoreItemIdentifier(const std::string &raw, const SearchQuery &query) {
  int best = scoreSearchText(raw, query);
  if (best == 1000) return best;
  const std::string canonical = canonicalItemId(raw);
  if (!canonical.empty()) {
    best = std::max(best, scoreSearchText(canonical, query));
    if (best == 1000) return best;
    best = std::max(best, scoreAliasText(canonical, query));
  }
  return best;
}

// Read a libc++ std::string stored inline in a descriptor. Long strings keep
// their payload behind a heap pointer; short strings use the SSO buffer.
bool readStdStringAt(uintptr_t address, std::string &out) {
  unsigned char head[24]{};
  if (!aimbot::mem::read(address, head, sizeof(head))) return false;
  if ((head[0] & 1u) != 0) {
    uint64_t size = 0;
    uintptr_t data = 0;
    std::memcpy(&size, head + 8, sizeof(size));
    std::memcpy(&data, head + 16, sizeof(data));
    if (size == 0 || size > 8192 ||
        !aimbot::mem::isPlausiblePointer(data)) {
      return false;
    }
    std::vector<char> buffer(static_cast<size_t>(size));
    if (!aimbot::mem::read(data, buffer.data(), buffer.size())) return false;
    out.assign(buffer.data(), buffer.size());
    return true;
  }
  const size_t size = head[0] >> 1;
  if (size == 0 || size > 22) return false;
  out.assign(reinterpret_cast<const char *>(head + 1), size);
  return true;
}

bool looksLikeNbt(const std::string &text) {
  if (text.size() < 8 || text.size() > 8192) return false;
  if (text.find("display") != std::string::npos ||
      text.find("custom_name") != std::string::npos ||
      text.find("item_name") != std::string::npos) {
    return true;
  }
  return static_cast<unsigned char>(text[0]) == 0x0A;
}

// The descriptor user data is a serialized NBT compound. Try every aligned
// field inside the descriptor, but only accept strings that really look like
// NBT. This avoids the old pointer-graph scan that matched unrelated heap.
std::string descriptorUserData(uintptr_t descriptor) {
  std::string merged;
  for (uintptr_t offset = 0x18; offset < 0x50; offset += sizeof(uintptr_t)) {
    std::string field;
    if (!readStdStringAt(descriptor + offset, field)) continue;
    if (!looksLikeNbt(field)) continue;
    if (!merged.empty()) merged.push_back('\n');
    merged += field;
  }
  return merged;
}

bool keyEquals(const char *data, const char *key) {
  for (size_t i = 0; key[i]; ++i) {
    char a = data[i];
    char b = key[i];
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
    if (a != b) return false;
  }
  return true;
}

// Extract display.Name/custom_name values without a full NBT parser. Bedrock
// may serialize NBT little- or big-endian, so both length encodings are tried.
std::string nbtDisplayName(const std::string &nbt) {
  static const char *const keys[] = {"Name", "displayName", "customName",
                                     "custom_name", "item_name"};
  std::string out;
  for (size_t pos = 2; pos < nbt.size(); ++pos) {
    for (const char *key : keys) {
      const size_t keySize = std::strlen(key);
      if (pos + keySize + 2 > nbt.size()) continue;
      if (!keyEquals(nbt.data() + pos, key)) continue;
      const bool bigKey = static_cast<unsigned char>(nbt[pos - 2]) == 0 &&
                          static_cast<unsigned char>(nbt[pos - 1]) == keySize;
      const bool littleKey = static_cast<unsigned char>(nbt[pos - 2]) == keySize &&
                             static_cast<unsigned char>(nbt[pos - 1]) == 0;
      if (!bigKey && !littleKey) continue;
      const unsigned char *length =
          reinterpret_cast<const unsigned char *>(nbt.data() + pos + keySize);
      const size_t valueSize = bigKey
                                   ? (static_cast<size_t>(length[0]) << 8) |
                                         length[1]
                                   : (static_cast<size_t>(length[1]) << 8) |
                                         length[0];
      if (valueSize == 0 || valueSize > 512 ||
          pos + keySize + 2 + valueSize > nbt.size()) {
        continue;
      }
      if (!out.empty()) out.push_back('\n');
      out.append(nbt.data() + pos + keySize + 2, valueSize);
    }
  }
  return out;
}

void collectCompoundText(uintptr_t compound, std::string &out, int depth,
                         int &budget);

// Read the live ItemStack's CompoundTag and flatten its strings. The server
// snapshot carries custom display names, but right after a relog the snapshot
// is empty while the local inventory already has the stacks. Reading the local
// tag lets the first click find renamed items without opening the inventory.
std::string stackUserData(const void *stack) {
  const uintptr_t base = reinterpret_cast<uintptr_t>(stack);
  uintptr_t tag = 0;
  if (!aimbot::mem::read(base + 0x10, tag) ||
      !aimbot::mem::isPlausiblePointer(tag)) {
    return {};
  }
  std::string out;
  int budget = 2048;
  collectCompoundText(tag, out, 0, budget);
  if (out.empty()) {
    for (uintptr_t offset = 0x10; offset < 0x40; offset += 0x08) {
      std::string field;
      if (readStdStringAt(tag + offset, field) && looksLikeNbt(field)) {
        if (!out.empty()) out.push_back('\n');
        out += field;
      }
    }
  }
  return out;
}

int scoreLocalStack(const void *stack, const SearchQuery &query) {
  if (!stack || query.variants.empty()) return 0;
  const uintptr_t base = reinterpret_cast<uintptr_t>(stack);
  uintptr_t item = 0;
  if (!aimbot::mem::read(base + kItemStackItem, item) || !item) return 0;
  int best = scoreItemIdentifier(gameecs::stackItemName(base), query);
  if (best == 1000) return best;
  const std::string tag = stackUserData(stack);
  if (!tag.empty()) {
    const std::string display = nbtDisplayName(tag);
    best = std::max(best, scoreSearchText(tag, query, 760));
    best = std::max(best, scoreSearchText(display, query));
  }
  return best;
}

bool usableRegistryText(const std::string &text) {
  if (text.size() < 2 || text.size() > 4096) return false;
  bool graphic = false;
  for (const unsigned char c : text) {
    if (c == 0 || c == 0x7f) return false;
    if (c < 0x20 && c != '\n' && c != '\r' && c != '\t') return false;
    if (c >= 0x20) graphic = true;
  }
  return graphic;
}

bool looksLikeItemIdentifier(const std::string &text) {
  if (text.size() < 3 || text.size() > 160) return false;
  if (text.find(':') == std::string::npos) return false;
  for (const unsigned char c : text) {
    if (c <= 0x20 || c >= 0x7f) return false;
  }
  return true;
}

void appendRegistryText(std::string &out, const std::string &text) {
  if (!usableRegistryText(text) || out.size() >= 32768) return;
  if (out.find(text) != std::string::npos) return;
  if (!out.empty()) out.push_back('\n');
  out.append(text);
}

bool compoundRoot(uintptr_t compound, uintptr_t &root) {
  if (!aimbot::mem::isPlausiblePointer(compound)) {
    return false;
  }
  for (const uintptr_t base : {compound + 0x08, compound}) {
    uintptr_t candidate = 0;
    if (!aimbot::mem::read(base + 0x08, candidate) || !candidate ||
        !aimbot::mem::isPlausiblePointer(candidate)) {
      continue;
    }
    std::string key;
    if ((readStdStringAt(candidate + 0x20, key) ||
         readStdStringAt(candidate + 0x18, key)) &&
        usableRegistryText(key)) {
      root = candidate;
      return true;
    }
  }
  return false;
}

void collectCompoundText(uintptr_t compound, std::string &out, int depth,
                         int &budget);

void collectListText(uintptr_t list, std::string &out, int depth,
                     int &budget) {
  if (depth > 5 || budget <= 0) return;
  uintptr_t begin = 0;
  uintptr_t end = 0;
  if (!aimbot::mem::read(list + 0x08, begin) ||
      !aimbot::mem::read(list + 0x10, end) || !begin || end <= begin ||
      (end - begin) % sizeof(uintptr_t) != 0) {
    return;
  }
  const uintptr_t count = (end - begin) / sizeof(uintptr_t);
  if (count == 0 || count > 128) return;
  for (uintptr_t i = 0; i < count && budget > 0; ++i) {
    uintptr_t tag = 0;
    if (!aimbot::mem::read(begin + i * sizeof(uintptr_t), tag) || !tag ||
        !aimbot::mem::isPlausiblePointer(tag)) {
      continue;
    }
    --budget;
    std::string value;
    if (readStdStringAt(tag + 0x08, value)) appendRegistryText(out, value);
    uintptr_t root = 0;
    if (compoundRoot(tag, root)) {
      collectCompoundText(tag, out, depth + 1, budget);
    }
  }
}

void collectCompoundText(uintptr_t compound, std::string &out, int depth,
                         int &budget) {
  if (!compound || depth > 5 || budget <= 0) return;
  uintptr_t root = 0;
  if (!compoundRoot(compound, root)) return;
  std::unordered_set<uintptr_t> seen;
  std::vector<uintptr_t> stack{root};
  while (!stack.empty() && budget > 0) {
    const uintptr_t node = stack.back();
    stack.pop_back();
    if (!node || !seen.insert(node).second) continue;
    if (!aimbot::mem::isPlausiblePointer(node)) {
      continue;
    }
    --budget;
    uintptr_t left = 0;
    uintptr_t right = 0;
    aimbot::mem::read(node, left);
    aimbot::mem::read(node + 0x08, right);
    if (left) stack.push_back(left);
    if (right) stack.push_back(right);
    for (const uintptr_t valueOffset : {0x20, 0x18}) {
      std::string key;
      if (readStdStringAt(node + valueOffset, key)) {
        appendRegistryText(out, key);
      }
      const uintptr_t variant = node + valueOffset + 0x18;
      for (uintptr_t offset = 0; offset < 0x40; offset += 0x08) {
        std::string value;
        if (readStdStringAt(variant + offset, value)) {
          appendRegistryText(out, value);
        }
      }
      unsigned char type = 0xff;
      aimbot::mem::read(variant + 0x28, type);
      if (type == 9) {
        collectListText(variant, out, depth + 1, budget);
      } else if (type == 10) {
        collectCompoundText(variant, out, depth + 1, budget);
      }
    }
  }
}

void extractRegistryText(uintptr_t element, std::string &out) {
  int budget = 2048;
  for (uintptr_t offset = 0x18; offset <= 0x40; offset += 0x08) {
    uintptr_t compound = 0;
    if (aimbot::mem::read(element + offset, compound) && compound &&
        aimbot::mem::isPlausiblePointer(compound)) {
      uintptr_t vptr = 0;
      if (aimbot::mem::read(compound, vptr) &&
          aimbot::mem::isGameAddress(reinterpret_cast<void *>(vptr))) {
        collectCompoundText(compound, out, 0, budget);
      }
    }
    uintptr_t inlineVptr = 0;
    if (aimbot::mem::read(element + offset, inlineVptr) && inlineVptr &&
        aimbot::mem::isGameAddress(
            reinterpret_cast<void *>(inlineVptr))) {
      collectCompoundText(element + offset, out, 0, budget);
    }
    std::string inlineNbt;
    if (readStdStringAt(element + offset, inlineNbt) &&
        looksLikeNbt(inlineNbt)) {
      appendRegistryText(out, inlineNbt);
    }
  }
}

void parseItemRegistry(void *packet) {
  unsigned char buf[0x140]{};
  if (!aimbot::mem::read(reinterpret_cast<uintptr_t>(packet), buf,
                         sizeof(buf))) {
    return;
  }
  uintptr_t bestBegin = 0;
  size_t bestStride = 0;
  size_t bestCount = 0;
  uintptr_t bestOffset = 0;
  for (uintptr_t voff = 0x20; voff + 0x10 <= sizeof(buf); voff += 0x08) {
    uintptr_t begin = 0;
    uintptr_t end = 0;
    std::memcpy(&begin, buf + voff, sizeof(begin));
    std::memcpy(&end, buf + voff + 0x08, sizeof(end));
    if (!begin || !end || end <= begin ||
        !aimbot::mem::isPlausiblePointer(begin) ||
        !aimbot::mem::isPlausiblePointer(end)) {
      continue;
    }
    const uintptr_t bytes = end - begin;
    if (bytes < 0x20 || bytes > 8 * 1024 * 1024) continue;
    for (size_t stride = 0x20; stride <= 0x100; stride += 0x08) {
      if (bytes % stride != 0) continue;
      const size_t count = bytes / stride;
      if (count == 0 || count > 20000) continue;
      const size_t samples[5] = {0, 1, 2, count / 2, count - 1};
      int checked = 0;
      int matched = 0;
      for (const size_t index : samples) {
        if (index >= count) continue;
        if (checked > 0 && index == samples[checked - 1]) continue;
        std::string name;
        if (readStdStringAt(begin + index * stride, name) &&
            looksLikeItemIdentifier(name)) {
          ++matched;
        }
        ++checked;
      }
      if (checked < 2 || matched != checked) continue;
      if (!bestStride || stride < bestStride ||
          (stride == bestStride && count > bestCount)) {
        bestBegin = begin;
        bestStride = stride;
        bestCount = count;
        bestOffset = voff;
      }
      break;
    }
  }
  if (!bestStride) {
    diagLog(kTag, "registry: no item vector found packet=%p", packet);
    for (uintptr_t off = 0; off < 0x80; off += 0x10) {
      diagLog(kTag,
              "registry raw +%02llx: %016llx %016llx",
              static_cast<unsigned long long>(off),
              static_cast<unsigned long long>(
                  *reinterpret_cast<uint64_t *>(buf + off)),
              static_cast<unsigned long long>(
                  *reinterpret_cast<uint64_t *>(buf + off + 0x08)));
    }
    return;
  }
  std::unordered_map<std::string, RegistryDef> parsed;
  size_t withText = 0;
  for (size_t i = 0; i < bestCount; ++i) {
    const uintptr_t element = bestBegin + i * bestStride;
    RegistryDef def;
    if (!readStdStringAt(element, def.name) ||
        !looksLikeItemIdentifier(def.name)) {
      continue;
    }
    int16_t runtimeId = 0;
    if (aimbot::mem::read(element + 0x18, runtimeId)) {
      def.runtimeId = runtimeId;
    }
    extractRegistryText(element, def.text);
    if (!def.text.empty()) {
      def.text = normalizeName(def.text);
      if (!def.text.empty()) ++withText;
    }
    std::string key = canonicalItemId(def.name);
    if (key.empty()) key = normalizeName(def.name);
    if (key.empty()) continue;
    const auto existing = parsed.find(key);
    if (existing == parsed.end() || existing->second.text.empty() ||
        !def.text.empty()) {
      parsed[key] = std::move(def);
    }
  }
  std::string sample;
  size_t shown = 0;
  for (const auto &pair : parsed) {
    if (!sample.empty()) sample.push_back(',');
    sample += pair.second.name;
    if (pair.second.text.empty()) sample += "(no-nbt)";
    if (++shown >= 4) break;
  }
  const size_t parsedCount = parsed.size();
  {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    g_itemRegistry.swap(parsed);
  }
  diagLog(kTag,
          "registry: vector=+0x%llx stride=0x%zx count=%zu parsed=%zu "
          "withText=%zu sample=%s",
          static_cast<unsigned long long>(bestOffset), bestStride, bestCount,
          parsedCount, withText, sample.c_str());
}

const RegistryDef *registryDefForName(const std::string &name) {
  if (name.empty()) return nullptr;
  const std::string canonical = canonicalItemId(name);
  if (!canonical.empty()) {
    const auto byCanonical = g_itemRegistry.find(canonical);
    if (byCanonical != g_itemRegistry.end()) return &byCanonical->second;
  }
  const std::string normalized = normalizeName(name);
  if (!normalized.empty()) {
    const auto byName = g_itemRegistry.find(normalized);
    if (byName != g_itemRegistry.end()) return &byName->second;
  }
  return nullptr;
}

int scoreServerStack(const ServerStack &entry, const SearchQuery &query) {
  if (!entry.present || query.variants.empty()) return 0;
  int best = scoreItemIdentifier(entry.name, query);
  if (best == 1000) return best;
  best = std::max(best, scoreSearchText(entry.displayName, query));
  if (best == 1000) return best;
  if (!entry.userData.empty()) {
    const std::string display = nbtDisplayName(entry.userData);
    best = std::max(best, scoreSearchText(display, query));
    if (best == 1000) return best;
    best = std::max(best, scoreSearchText(entry.userData, query, 680));
  }
  if (const RegistryDef *def = registryDefForName(entry.name)) {
    best = std::max(best, scoreItemIdentifier(def->name, query));
    if (best == 1000) return best;
    best = std::max(best, scoreNormalizedSearchText(def->text, query, 950));
  }
  return best;
}

bool serverStackHasFragment(const ServerStack &entry,
                            const std::string &fragment) {
  if (!entry.present || fragment.empty()) return false;
  const SearchQuery query = makeSearchQuery(fragment);
  return scoreServerStack(entry, query) >= kMinSearchScore;
}

// The script's name filter must never match a potion/crossbow: only stacks
// whose identifier really is the Totem of Undying are eligible.
bool serverStackIsTotem(const ServerStack &entry) {
  if (!entry.present) return false;
  if (isTotemName(entry.name)) return true;
  std::string lower = entry.name;
  for (char &ch : lower) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return lower.find("totem") != std::string::npos ||
         lower.find("undying") != std::string::npos ||
         lower.find("тотем") != std::string::npos ||
         lower.find("бессмерт") != std::string::npos;
}

// True when the packet snapshot entry refers to the same ItemStack instance
// as the live one (descriptor holder == Item or its counted wrapper).
bool snapshotMatchesStack(const ServerStack &entry, void *stack) {
  if (!entry.present || !stack || !entry.holder) return false;
  uintptr_t counter = 0;
  uintptr_t item = 0;
  if (!aimbot::mem::read(reinterpret_cast<uintptr_t>(stack) + 0x08, counter) ||
      !counter) {
    return false;
  }
  if (aimbot::mem::read(counter, item) &&
      (entry.holder == item || entry.holder == counter)) {
    return true;
  }
  return entry.holder == counter;
}

void fillServerStack(ServerStack &entry, uintptr_t descPtr, int localIndex,
                     bool offhandSlot) {
  entry = ServerStack{};
  aimbot::mem::read(descPtr, entry.desc.data(), entry.desc.size());
  entry.count = *reinterpret_cast<uint16_t *>(entry.desc.data() + 0x10);
  entry.netId = *reinterpret_cast<int32_t *>(entry.desc.data() + 0x18);
  entry.holder =
      *reinterpret_cast<uintptr_t *>(entry.desc.data() + kItemStackItem);
  entry.name = gameecs::descriptorItemName(descPtr);
  entry.userData = descriptorUserData(descPtr);
  entry.displayName = nbtDisplayName(entry.userData);
  if (entry.name.empty()) {
    void *lp = ClientBridge::instance().getLocalPlayer();
    void *inv = lp ? playerInventory(lp) : nullptr;
    void *local = nullptr;
    if (offhandSlot) {
      local = lp ? const_cast<void *>(offhandItem(lp)) : nullptr;
    } else if (inv && localIndex >= 0) {
      local = itemAt(inv, localIndex);
    }
    if (local) entry.name = itemIdentifier(local);
  }
  entry.present = entry.count > 0 || entry.netId > 0;
}

bool equippedTotemIsExpected(void *player) {
  return isTotem(const_cast<void *>(offhandItem(player)));
}

void setError(int outcome) {
  g_lastResult.store(outcome, std::memory_order_relaxed);
  g_status.store(outcome, std::memory_order_relaxed);
  g_armed.store(false, std::memory_order_relaxed);
}

void setEquipped(int slot) {
  g_originalSlot.store(slot, std::memory_order_relaxed);
  g_lastResult.store(1, std::memory_order_relaxed);
  g_status.store(2, std::memory_order_relaxed);
  g_armed.store(true, std::memory_order_relaxed);
}

void dumpInventory(void *player, void *inventory) {
  uintptr_t begin = 0;
  uintptr_t end = 0;
  if (!inventory) {
    diagLog(kTag, "inventory read failed: player=%p", player);
    return;
  }
  if (!inventoryItems(inventory, begin, end)) {
    diagLog(kTag, "invalid container begin=%p end=%p (player=%p inventory=%p)",
            reinterpret_cast<void *>(begin), reinterpret_cast<void *>(end),
            player, inventory);
    return;
  }
  const int count = static_cast<int>((end - begin) / kItemStackSize);
  diagLog(kTag, "inventory slots=%d", count);
  for (int slot = 0; slot < count && slot < 64; ++slot) {
    const uintptr_t stack = begin + slot * kItemStackSize;
    const std::string name = itemIdentifier(reinterpret_cast<void *>(stack));
    unsigned char head[0xA0]{};
    aimbot::mem::read(stack, head, sizeof(head));
    const unsigned int c22 = head[0x22];
    const unsigned int c23 = head[0x23];
    const unsigned int u24 = static_cast<unsigned int>(head[0x24]) |
                             (static_cast<unsigned int>(head[0x25]) << 8);
    const int32_t net = *reinterpret_cast<const int32_t *>(head + 0x80);
    const unsigned int tag = head[0x90];
    if (!name.empty() || c22 != 0 || c23 != 0) {
      diagLog(kTag,
              "slot %d = %s c22=%u c23=%u u24=%u item=0x%llx net=%d tag=%u",
              slot, name.empty() ? "<none>" : name.c_str(), c22, c23, u24,
              static_cast<unsigned long long>(
                  *reinterpret_cast<const uint64_t *>(head + 0x08)),
              net, tag);
    }
    if (!name.empty() && c22 != 0) {
      uintptr_t holder = 0;
      if (aimbot::mem::read(stack + 0x08, holder) &&
          aimbot::mem::isPlausiblePointer(holder)) {
        unsigned char hb[0x80]{};
        if (aimbot::mem::read(holder, hb, sizeof(hb))) {
          char hex[0x80 * 3 + 1]{};
          size_t used = 0;
          for (size_t i = 0; i < sizeof(hb) && used + 3 < sizeof(hex); ++i) {
            used += static_cast<size_t>(
                std::snprintf(hex + used, sizeof(hex) - used, "%02x", hb[i]));
          }
          diagLog(kTag, "holder slot=%d ptr=0x%llx %s", slot,
                  static_cast<unsigned long long>(holder), hex);
        }
      }
    }
  }
}

void *findRequestBuilder(void *root, uintptr_t requestBuilderVtable) {
  if (!root || !requestBuilderVtable) return nullptr;
  const uintptr_t base = reinterpret_cast<uintptr_t>(root);
  // Only scan direct fields. A recursive scan used per-field process_vm_readv
  // and could block the game thread long enough for Android to kill the app.
  for (uintptr_t offset = 0; offset < 0x3000; offset += sizeof(uintptr_t)) {
    uintptr_t candidate = 0;
    if (!readPointer(base + offset, candidate)) continue;
    uintptr_t vtable = 0;
    if (!aimbot::mem::read(candidate, vtable)) continue;
    if (vtable == requestBuilderVtable) {
      return reinterpret_cast<void *>(candidate);
    }
  }
  return nullptr;
}

using SendToServerFn = void (*)(void *, void *);
using PacketCtorFn = void (*)(void *);

bool objectHasVtable(uintptr_t object, uintptr_t expectedVtable) {
  uintptr_t vtable = 0;
  return object &&
         aimbot::mem::read(object, vtable) &&
         vtable == expectedVtable;
}

void *findPacketSender(void *client, uintptr_t base) {
  if (!base) return nullptr;
  const uintptr_t expected = base + kLoopbackPacketSenderVtable;
  const uintptr_t cached = g_lastSender.load(std::memory_order_acquire);
  if (objectHasVtable(cached, expected)) {
    diagLog(kTag, "packet sender from cached traffic = %p",
            reinterpret_cast<void *>(cached));
    return reinterpret_cast<void *>(cached);
  }
  if (!client) return nullptr;
  const uintptr_t root = reinterpret_cast<uintptr_t>(client);

  // ClientInstance::mPacketSender was +0x1D0 on the Windows build. Keep the
  // neighbouring network fields as fast paths before falling back to a scan.
  constexpr uintptr_t kDirectOffsets[] = {
      0x1D0, 0x1D8, 0x1E0, 0x1E8, 0x1F0, 0x200, 0x208, 0x98, 0xA8, 0xB0};
  for (uintptr_t offset : kDirectOffsets) {
    uintptr_t candidate = 0;
    if (readPointer(root + offset, candidate) &&
        objectHasVtable(candidate, expected)) {
      diagLog(kTag, "packet sender at client+0x%zx = %p", offset,
              reinterpret_cast<void *>(candidate));
      return reinterpret_cast<void *>(candidate);
    }
    uintptr_t nested = 0;
    if (readPointer(root + offset, nested)) {
      for (uintptr_t inner : kDirectOffsets) {
        uintptr_t child = 0;
        if (readPointer(nested + inner, child) &&
            objectHasVtable(child, expected)) {
          diagLog(kTag, "packet sender at [client+0x%zx]+0x%zx = %p", offset,
                  inner, reinterpret_cast<void *>(child));
          return reinterpret_cast<void *>(child);
        }
      }
    }
  }

  // Direct fields of ClientInstance.
  for (uintptr_t offset = 0; offset < 0x2000; offset += sizeof(uintptr_t)) {
    uintptr_t candidate = 0;
    if (!readPointer(root + offset, candidate)) continue;
    if (objectHasVtable(candidate, expected)) {
      diagLog(kTag, "packet sender scan client+0x%zx = %p", offset,
              reinterpret_cast<void *>(candidate));
      return reinterpret_cast<void *>(candidate);
    }
  }

  // One nested level: ClientInstance holds Level/NetworkSystem, which owns the
  // sender. Limit the number of children so the scan stays bounded.
  int children = 0;
  for (uintptr_t offset = 0; offset < 0x2000 && children < 64;
       offset += sizeof(uintptr_t)) {
    uintptr_t candidate = 0;
    if (!readPointer(root + offset, candidate)) continue;
    if (aimbot::mem::isGameAddress(reinterpret_cast<void *>(candidate))) {
      continue;
    }
    ++children;
    for (uintptr_t inner = 0; inner < 0x300; inner += sizeof(uintptr_t)) {
      uintptr_t child = 0;
      if (readPointer(candidate + inner, child) &&
          objectHasVtable(child, expected)) {
        diagLog(kTag, "packet sender nested [client+0x%zx]+0x%zx = %p", offset,
                inner, reinterpret_cast<void *>(child));
        return reinterpret_cast<void *>(child);
      }
    }
  }
  diagLog(kTag, "packet sender not found (client=%p expectedVt=%p)", client,
          reinterpret_cast<void *>(expected));
  return nullptr;
}

bool sendToServer(void *sender, void *packet) {
  if (!sender || !packet) return false;
  uintptr_t vtable = 0;
  if (!aimbot::mem::read(reinterpret_cast<uintptr_t>(sender), vtable)) {
    return false;
  }
  uintptr_t fn = 0;
  if (!aimbot::mem::read(vtable + kSendToServerVtableIndex * sizeof(uintptr_t),
                         fn) ||
      !aimbot::mem::isGameAddress(reinterpret_cast<void *>(fn))) {
    diagLog(kTag, "sendToServer: invalid slot sender=%p vt=%p fn=%p", sender,
            reinterpret_cast<void *>(vtable), reinterpret_cast<void *>(fn));
    return false;
  }
  const bool previousOwn = g_ownPacket;
  g_ownPacket = true;
  reinterpret_cast<SendToServerFn>(fn)(sender, packet);
  g_ownPacket = previousOwn;
  return true;
}

void *createRawPacket(uintptr_t base, uintptr_t ctor, size_t size) {
  void *packet = std::malloc(size);
  if (!packet) return nullptr;
  std::memset(packet, 0, size);
  reinterpret_cast<PacketCtorFn>(base + ctor)(packet);
  return packet;
}

bool openHiddenInventory(void *player, uintptr_t base, void *sender) {
  if (!player || !base || !sender) return false;
  int64_t runtime = 0;
  if (!gameecs::runtimeId(player, runtime) || runtime <= 0) {
    diagLog(kTag, "hidden open: runtime id unavailable");
    return false;
  }
  // Opening the player inventory is an InteractPacket (ID 0x21), not a
  // PlayerAction. Sourceblix uses InteractPacket::Action::OpenInventory (6)
  // with the actor runtime id as target. Android layout confirmed by the
  // native Interact ctor at 0xc62c098 and serializer.
  void *packet = createRawPacket(base, kInteractCtor, kInteractSize);
  if (!packet) return false;
  *reinterpret_cast<uint8_t *>(static_cast<char *>(packet) + 0x30) =
      kPlayerActionOpenInventory;
  *reinterpret_cast<int64_t *>(static_cast<char *>(packet) + 0x38) = runtime;
  const bool sent = sendToServer(sender, packet);
  diagLog(kTag, "hidden open runtime=%lld sent=%d sender=%p",
          static_cast<long long>(runtime), sent ? 1 : 0, sender);
  return sent;
}

bool closeHiddenInventory(uintptr_t base, void *sender, uint8_t container) {
  if (!base || !sender) return false;
  void *packet = createRawPacket(base, kContainerCloseCtor,
                                 kContainerCloseSize);
  if (!packet) return false;
  auto *bytes = static_cast<uint8_t *>(packet);
  bytes[0x2c] = container; // container id assigned by the server open
  bytes[0x2d] = 0xff; // container type / server-initiated sentinel
  bytes[0x2e] = 0;
  const bool sent = sendToServer(sender, packet);
  diagLog(kTag, "hidden close sent=%d sender=%p", sent ? 1 : 0, sender);
  return sent;
}

bool rawSwapStacks(void *a, void *b);
void finishPendingLocked(const char *reason);

void pruneRetired(int64_t now) {
  while (!g_retired.empty() && g_retired.front().expires <= now) {
    g_retired.pop_front();
  }
}

void retireRequest(int32_t id, int64_t now) {
  if (!id) return;
  pruneRetired(now);
  for (const auto &entry : g_retired) {
    if (entry.id == id) return;
  }
  g_retired.push_back({id, now + 10000});
  while (g_retired.size() > 64) g_retired.pop_front();
}

bool isRetired(int32_t id, int64_t now) {
  pruneRetired(now);
  for (const auto &entry : g_retired) {
    if (entry.id == id) return true;
  }
  return false;
}

bool snapshotStack(const void *stack,
                   std::array<unsigned char, kItemStackSize> &out) {
  if (!stack) return false;
  return aimbot::mem::read(reinterpret_cast<uintptr_t>(stack), out.data(),
                           out.size());
}

int stackCount(const void *stack) {
  uint8_t count = 0;
  if (!stack || !readStackByte(stack, kItemStackCount, count)) {
    return 0;
  }
  return count;
}

bool sameStackContent(const void *a, const void *b) {
  if (!a || !b) return false;
  const int countA = stackCount(a);
  const int countB = stackCount(b);
  if (countA == 0 && countB == 0) return true;
  uintptr_t itemA = 0;
  uintptr_t itemB = 0;
  uint16_t auxA = 0;
  uint16_t auxB = 0;
  aimbot::mem::read(reinterpret_cast<uintptr_t>(a) + kItemStackItem, itemA);
  aimbot::mem::read(reinterpret_cast<uintptr_t>(b) + kItemStackItem, itemB);
  aimbot::mem::read(reinterpret_cast<uintptr_t>(a) + kItemStackAux, auxA);
  aimbot::mem::read(reinterpret_cast<uintptr_t>(b) + kItemStackAux, auxB);
  return itemA == itemB && countA == countB && auxA == auxB;
}

bool serverStackId(const void *stack, int32_t &id) {
  if (!stack) return false;
  uint8_t count = 0;
  uint8_t tag = 1;
  int32_t value = 0;
  if (!readStackByte(stack, kItemStackCount, count) ||
      !aimbot::mem::read(reinterpret_cast<uintptr_t>(stack) + kItemStackNetIdTag,
                         tag) ||
      !aimbot::mem::read(reinterpret_cast<uintptr_t>(stack) + kItemStackNetId,
                         value)) {
    return false;
  }
  if (tag != 0) return false;
  if (count != 0 && value <= 0) return false;
  id = value;
  return true;
}

bool hasServerStack(const void *stack) {
  int32_t id = 0;
  return serverStackId(stack, id) && id > 0;
}

// A filled slot must carry a server network id. A genuinely empty slot
// (no item pointer) is a valid destination even without one.
bool requestStackReady(const void *stack) {
  if (!stack) return false;
  int32_t id = 0;
  if (serverStackId(stack, id)) return true;
  if (stackCount(stack) != 0) return false;
  uintptr_t item = 0;
  if (!aimbot::mem::read(reinterpret_cast<uintptr_t>(stack) + kItemStackItem,
                         item)) {
    return false;
  }
  return item == 0;
}

bool fillSlotInfo(ItemStackRequestSlotInfo &out, uint8_t container, uint8_t slot,
                  const void *stack) {
  std::memset(&out, 0, sizeof(out));
  out.container = container;
  out.slot = slot;
  if (!stack) return true;
  uint8_t tag = 1;
  if (!aimbot::mem::read(reinterpret_cast<uintptr_t>(stack) + kItemStackNetIdTag,
                         tag)) {
    return false;
  }
  // Сервер может скрывать count, но network id остаётся настоящим. Поэтому
  // копируем id даже для локально пустого стака, как это делает copyNetId.
  if (tag == 0) {
    int32_t value = 0;
    if (!aimbot::mem::read(reinterpret_cast<uintptr_t>(stack) + kItemStackNetId,
                           value)) {
      return false;
    }
    std::memset(out.netId.bytes, 0, sizeof(out.netId.bytes));
    std::memcpy(out.netId.bytes, &value, sizeof(value));
    return true;
  }
  if (stackCount(stack) != 0) {
    diagLog(kTag, "fillSlotInfo: predicted network id tag=%u",
            static_cast<unsigned>(tag));
    return false;
  }
  return true;
}

void setServerStack(void *stack, const SlotResult &result) {
  if (!stack) return;
  const uint8_t count =
      static_cast<uint8_t>(std::clamp(result.count, 0, 255));
  {
    const uintptr_t address =
        reinterpret_cast<uintptr_t>(stack) + kItemStackCount;
    const uintptr_t base = address & ~uintptr_t{3};
    uint32_t window = 0;
    if (aimbot::mem::read(base, window)) {
      const unsigned shift = static_cast<unsigned>(address - base) * 8;
      window = (window & ~(0xffu << shift)) |
               (static_cast<uint32_t>(count) << shift);
      aimbot::mem::write(base, window);
    }
  }
  std::array<unsigned char, 0x18> netId{};
  const int32_t value = result.count > 0 ? result.netId : 0;
  std::memcpy(netId.data(), &value, sizeof(value));
  aimbot::mem::write(reinterpret_cast<uintptr_t>(stack) + kItemStackNetId,
                     netId.data(), netId.size());
}

bool spanValid(uintptr_t begin, uintptr_t end, size_t stride, size_t limit) {
  if (!begin && !end) return true;
  if (!begin || !end || !aimbot::mem::isPlausiblePointer(begin) ||
      !aimbot::mem::isPlausiblePointer(end) || end < begin || stride == 0) {
    return false;
  }
  const uintptr_t bytes = end - begin;
  return (bytes % stride) == 0 && (bytes / stride) <= limit;
}

void releaseSessionLocked() {
  if (!g_session.open) return;
  restoreSprintHoldLocked("hidden close");
  const bool acknowledged = g_session.acknowledged;
  const bool visible = g_session.visibleScreen;
  void *sender = g_session.sender;
  const uintptr_t base = g_session.base;
  const int64_t now = nowMs();
  g_session.open = false;
  g_session.visibleScreen = false;
  g_session.acknowledged = false;
  g_session.closeAckPending = false;
  g_session.openContainer = 0;
  g_session.hasOpenContainer = false;
  if (visible) {
    // The native ItemStackNetManager opened this screen and received its
    // response. Let the native ContainerClose reply reach it as well, so the
    // screen closes and releases its pending request normally instead of
    // leaving the offhand slot locked by a swallowed reply.
    g_session.lateUntil = 0;
    g_session.lateRecloses = 0;
    g_session.closeGuardUntil = 0;
    if (sender && base) closeHiddenInventory(base, sender, 0);
    g_session = InventorySession{};
    return;
  }
  // An acknowledged hidden open has already been consumed and cannot arrive
  // late. Installing a post-close guard in that case swallowed the user's own
  // next ContainerOpen (container 0) and made the real inventory unopenable.
  // Only an unacknowledged open needs a short late-open guard.
  g_session.lateUntil = acknowledged ? 0 : now + kLateWindowMs;
  g_session.lateRecloses = 0;
  g_session.closeGuardUntil = 0;
  if (acknowledged) {
    // The hidden open ack was consumed, so no late open belongs to this
    // session. Clear the identity (never clear the guard here: it is zero).
    g_session.player = nullptr;
    g_session.sender = nullptr;
    g_session.base = 0;
  }
  if (sender && base) {
    g_session.closeGuardUntil = now + kLateWindowMs;
    g_closeReplies.push_back(now + kCloseReplyWindowMs);
    while (g_closeReplies.size() > 64) g_closeReplies.pop_front();
    // Hidden player-inventory windows always use container id 0.
    closeHiddenInventory(base, sender, 0);
  }
}

void cancelPendingLocked() {
  if (!g_pending.active) return;
  g_pending.cancelled = true;
  if (!g_pending.submitted) g_pending.response = 255;
}

bool consumeCloseReply(int64_t now, bool serverInitiated) {
  while (!g_closeReplies.empty() && g_closeReplies.front() <= now) {
    g_closeReplies.pop_front();
  }
  if (serverInitiated || g_closeReplies.empty()) return false;
  g_closeReplies.pop_front();
  return true;
}

bool suppressIncomingOpen(void *packet) {
  if (!packet) return false;
  auto *bytes = static_cast<unsigned char *>(packet);
  uint8_t container = 0;
  uint8_t type = 0;
  aimbot::mem::read(reinterpret_cast<uintptr_t>(bytes) + 0x30, container);
  aimbot::mem::read(reinterpret_cast<uintptr_t>(bytes) + 0x31, type);
  const int64_t now = nowMs();
  const bool manual = now < g_manualOpenUntil;
  const bool owned =
      g_session.open || g_session.closeAckPending || now < g_session.lateUntil;
  if (owned || g_pending.active || manual) {
    diagLog(kTag,
            "incoming open container=%u type=%u owned=%d pending=%d manual=%d",
            static_cast<unsigned>(container), static_cast<unsigned>(type),
            owned ? 1 : 0, g_pending.active ? 1 : 0, manual ? 1 : 0);
  }
  // A real inventory/UI window requested by the user must always reach the
  // native handler. Only an unacknowledged hidden open, or a late open while
  // closing an unacknowledged hidden open, belongs to AutoSwap.
  if (manual) {
    if (g_pending.active) {
      g_pending.cancelled = true;
      if (!g_pending.submitted) g_pending.response = 255;
      g_pending.ownsScreen = false;
    }
    g_session = InventorySession{};
    return false;
  }
  // Swallow only container-0 opens while our hidden con-0 session is open.
  // A user-requested window is claimed earlier by the manual branch above;
  // another container type is always delivered to the native UI.
  const bool hiddenInventory =
      container == 0 && (type == 0xff || type == 0);
  if (hiddenInventory && g_session.open) {
    g_session.openContainer = container;
    g_session.hasOpenContainer = true;
    g_session.touched = now;
    if (!g_session.acknowledged) {
      g_session.acknowledged = true;
      if (g_pending.active && g_pending.ownsScreen &&
          !g_pending.openAcknowledged) {
        g_pending.openAcknowledged = true;
        g_pending.settleSince = now;
        diagLog(kTag,
                "hidden open acknowledged t=%lldms snapshotsSinceOpen=%llu",
                static_cast<long long>(g_pending.begunAt
                                           ? now - g_pending.begunAt
                                           : 0),
                static_cast<unsigned long long>(g_snapshotSequence -
                                                g_session.openSnapshotSeq));
        if (g_session.visibleScreen) {
          // Native path: the game's own screen must be created, otherwise the
          // ItemStackNetManager builder has no container to attach to and the
          // request lifecycle leaks into the offhand slot. The UI is opened
          // and closed by the native manager around the swap; the next update
          // tick submits through the native builder.
          diagLog(kTag, "native screen open delivered");
          diagLogSceneStack(g_session.base);
          return false;
        }
        // If the required fresh snapshot already arrived (possibly before this
        // ack) and the callback is on the game thread, try to send right now.
        if (g_gameThread != std::thread::id{} &&
            std::this_thread::get_id() == g_gameThread) {
          advanceHiddenSession();
        }
      } else {
        diagLog(kTag, "hidden open acknowledged");
      }
    } else {
      // Some servers mirror the player-inventory open more than once. Letting
      // a duplicate reach the native handler opens a screen for a moment and
      // makes the client stop sprinting. A user open was already claimed by
      // noteNativeOutgoing() and never reaches this branch.
      diagLog(kTag, "duplicate hidden open swallowed container=%u type=%u",
              static_cast<unsigned>(container), static_cast<unsigned>(type));
    }
    return true;
  }
  if (container == 0 && type == 0xff && !g_session.open && owned &&
      g_session.lateUntil > 0 && g_session.sender && g_session.base) {
    if (g_session.lateRecloses >= kMaxLateRecloses) {
      // Never let a repeated late-open/close exchange keep the user out of
      // their inventory indefinitely.
      diagLog(kTag, "late hidden open guard exhausted; releasing");
      g_session = InventorySession{};
      return false;
    }
    ++g_session.lateRecloses;
    g_session.openContainer = container;
    g_session.hasOpenContainer = true;
    g_session.closeAckPending = true;
    diagLog(kTag, "late hidden open, close ack pending");
    return true;
  }
  if (!hiddenInventory) {
    if (!owned && !g_pending.active) return false;
    // A real UI window belongs to the user. Relinquish the private holder and
    // never let a pending unsent swap fight the user's screen.
    disarmSprintHoldLocked("real container open");
    cancelPendingLocked();
    g_session = InventorySession{};
    return false;
  }
  return false;
}

bool suppressIncomingClose(void *packet) {
  if (!packet) return false;
  auto *bytes = static_cast<unsigned char *>(packet);
  uint8_t container = 0;
  uint8_t serverInitiated = 0;
  aimbot::mem::read(reinterpret_cast<uintptr_t>(bytes) + 0x2c, container);
  aimbot::mem::read(reinterpret_cast<uintptr_t>(bytes) + 0x2e, serverInitiated);
  const int64_t now = nowMs();
  const bool manual = now < g_manualOpenUntil;
  if (!manual && g_session.open && g_session.visibleScreen) {
    g_session.open = false;
    g_session.acknowledged = false;
    g_session.hasOpenContainer = false;
    if (g_pending.active && g_pending.ownsScreen) {
      g_pending.ownsScreen = false;
      if (!g_pending.submitted) g_pending.response = 255;
    }
    diagLog(kTag, "native screen close delivered server=%u",
            static_cast<unsigned>(serverInitiated));
    return false;
  }
  const uint8_t wantContainer =
      g_session.hasOpenContainer ? g_session.openContainer : 0;
  if (!manual && container == wantContainer && serverInitiated == 0 &&
      consumeCloseReply(now, serverInitiated != 0)) {
    diagLog(kTag, "private close reply swallowed");
    return true;
  }
  const bool owned =
      g_session.open || g_session.closeAckPending || now < g_session.lateUntil;
  if (owned || g_pending.active || manual) {
    diagLog(kTag,
            "incoming close container=%u server=%u owned=%d pending=%d manual=%d",
            static_cast<unsigned>(container),
            static_cast<unsigned>(serverInitiated), owned ? 1 : 0,
            g_pending.active ? 1 : 0, manual ? 1 : 0);
  }
  if (manual) return false;
  if (!g_session.open && !g_session.closeAckPending && container == 0 &&
      now < g_session.closeGuardUntil) {
    // Extra ordinary or server-initiated closes arriving immediately after
    // our hidden close are still part of its lifecycle (one token was already
    // consumed above). Native ContainerClose would clear the client's
    // movement/sprint state even though the hidden screen was never visible.
    // User-opened windows clear this guard when the native open is seen.
    diagLog(kTag, "post-close hidden reply swallowed server=%u",
            static_cast<unsigned>(serverInitiated));
    return true;
  }
  if (container != wantContainer || !owned) {
    if (!owned) disarmSprintHoldLocked("real container close");
    return false;
  }
  if (!g_session.open && serverInitiated == 0 &&
      !g_session.closeAckPending) {
    // Nothing of ours is open and no close was requested; this is a real
    // window closing. Let the native handler update the UI.
    return false;
  }
  g_session.open = false;
  g_session.acknowledged = false;
  g_session.hasOpenContainer = false;
  if (serverInitiated != 0) {
    g_session.closeAckPending = true;
    g_session.lateUntil = now + kLateWindowMs;
  }
  if (g_pending.active && g_pending.ownsScreen) {
    g_pending.ownsScreen = false;
    if (!g_pending.submitted) g_pending.response = 255;
  }
  diagLog(kTag, "hidden close swallowed server=%u",
          static_cast<unsigned>(serverInitiated));
  return true;
}

void applyResponseEntry(const unsigned char *entry, int64_t now) {
  const int32_t request =
      *reinterpret_cast<const int32_t *>(entry + 0x10);
  const bool current = g_pending.active && g_pending.submitted &&
                       request == g_pending.request;
  const bool retired = isRetired(request, now);
  diagLog(kTag, "response entry req=%d status=%u current=%d retired=%d",
          request, static_cast<unsigned>(entry[0]), current ? 1 : 0,
          retired ? 1 : 0);
  if (!current) return;

  auto &task = g_pending;
  const int status = entry[0];
  SlotResult firstResult{};
  SlotResult secondResult{};
  bool valid = true;
  uintptr_t containers = 0;
  uintptr_t containersEnd = 0;
  std::memcpy(&containers, entry + 0x18, sizeof(containers));
  std::memcpy(&containersEnd, entry + 0x20, sizeof(containersEnd));
  if (status == 0 && (containers || containersEnd) &&
      !spanValid(containers, containersEnd, 0x28, 64)) {
    diagLog(kTag, "response containers malformed begin=%llx end=%llx",
            static_cast<unsigned long long>(containers),
            static_cast<unsigned long long>(containersEnd));
    valid = false;
  }
  for (uintptr_t container = containers;
       status == 0 && valid && container && container < containersEnd;
       container += 0x28) {
    unsigned char containerHeader[0x28]{};
    if (!aimbot::mem::read(container, containerHeader,
                           sizeof(containerHeader))) {
      valid = false;
      break;
    }
    uintptr_t slots = 0;
    uintptr_t slotsEnd = 0;
    std::memcpy(&slots, containerHeader + 0x10, sizeof(slots));
    std::memcpy(&slotsEnd, containerHeader + 0x18, sizeof(slotsEnd));
    if (!spanValid(slots, slotsEnd, 0x58, 64)) {
      valid = false;
      break;
    }
    for (uintptr_t slot = slots; slot && slot < slotsEnd; slot += 0x58) {
      unsigned char item[0x58]{};
      if (!aimbot::mem::read(slot, item, sizeof(item))) {
        valid = false;
        break;
      }
      SlotResult value{true, item[2], 0, true};
      std::memcpy(&value.netId, item + 4, sizeof(value.netId));
      const int name = containerHeader[0];
      const int index = item[1];
      if (value.netId < 0 || (value.count > 0 && value.netId == 0)) {
        valid = false;
        break;
      }
      const auto family = [](int c) {
        if (c == 33 || c == 34 || c == 119) return 2;
        if (c == 12 || c == 27 || c == 28 || c == 29) return 1;
        return c;
      };
      const auto matches = [&](int wanted, int wantedSlot) {
        if (family(name) != family(wanted)) return false;
        if (index == wantedSlot) return true;
        if (family(wanted) == 2 && index <= 1) return true;
        if (wantedSlot >= 9 && index == wantedSlot - 9) return true;
        return false;
      };
      const auto assign = [&](SlotResult &destination) {
        if (destination.present &&
            (destination.count != value.count ||
             destination.netId != value.netId)) {
          valid = false;
        } else {
          destination = value;
        }
      };
      if (matches(task.firstContainer, task.firstRequestSlot)) {
        assign(firstResult);
      }
      if (matches(task.secondContainer, task.secondRequestSlot)) {
        assign(secondResult);
      }
    }
  }
  if (status == 0) {
    // A successful response may omit the slot vector entirely; the server
    // then only broadcasts InventorySlot packets. Keep parsed stack ids when
    // present (they are the server's new ids), otherwise synthesize the end
    // state so a real success is not turned into status 255.
    const bool swap = task.secondCount > 0 || task.secondNet > 0;
    if (!firstResult.present) {
      firstResult = swap
                        ? SlotResult{true, task.secondCount, task.secondNet}
                        : SlotResult{true, 0, 0};
    }
    if (!secondResult.present) {
      secondResult = SlotResult{true, task.firstCount, task.firstNet};
    }
    valid = true;
    if (task.packetOnly) {
      diagLog(kTag,
              "response parsed req=%d first=%d/%d second=%d/%d",
              task.request, firstResult.count, firstResult.netId,
              secondResult.count, secondResult.netId);
    }
  }
  if (task.response >= 0 &&
      (task.response != status || (status == 0 && valid &&
                                   (task.firstResult.count != firstResult.count ||
                                    task.firstResult.netId != firstResult.netId ||
                                    task.secondResult.count != secondResult.count ||
                                    task.secondResult.netId != secondResult.netId)))) {
    valid = false;
  }
  task.response = valid ? status : 255;
  task.firstResult = firstResult;
  task.secondResult = secondResult;
  diagLog(kTag, "response req=%d status=%d valid=%d first=%d/%d second=%d/%d",
          task.request, task.response, valid ? 1 : 0, firstResult.count,
          firstResult.netId, secondResult.count, secondResult.netId);
}

bool suppressIncomingResponse(void *packet) {
  if (!packet) return false;
  auto *bytes = static_cast<unsigned char *>(packet);
  uintptr_t begin = 0;
  uintptr_t end = 0;
  std::memcpy(&begin, bytes + 0x30, sizeof(begin));
  std::memcpy(&end, bytes + 0x38, sizeof(end));
  if (!begin || begin == end || !spanValid(begin, end, 0x30, 128)) {
    return false;
  }
  const int64_t now = nowMs();
  const bool haveCurrent = g_pending.active && g_pending.submitted &&
                           g_pending.request != 0;
  const bool nativeTask = g_pending.active && !g_pending.packetOnly;
  // Validate every entry before touching packet state or inventory caches.
  for (uintptr_t entry = begin; entry < end; entry += 0x30) {
    unsigned char data[0x30]{};
    if (!aimbot::mem::read(entry, data, sizeof(data))) return false;
  }

  // Remove our current/retired entries from a mixed response batch. The raw
  // wire request is not owned by the native ItemStackNetManager, so letting
  // even one of its responses through attaches it to a non-existent hidden
  // screen and can lock the offhand slot. Unrelated responses stay intact and
  // are forwarded to the native handler.
  uintptr_t write = begin;
  bool failed = false;
  bool responseReady = false;
  for (uintptr_t entry = begin; entry < end; entry += 0x30) {
    unsigned char data[0x30]{};
    if (!aimbot::mem::read(entry, data, sizeof(data))) {
      failed = true;
      break;
    }
    const int32_t wireRequest =
        *reinterpret_cast<const int32_t *>(data + 0x10);
    int32_t nativeOriginal = 0;
    bool nativePatched = false;
    auto patched = g_patchedNativeResponses.find(wireRequest);
    if (patched != g_patchedNativeResponses.end()) {
      nativePatched = true;
      nativeOriginal = patched->second.original;
      g_patchedNativeResponses.erase(patched);
      std::memcpy(data + 0x10, &nativeOriginal, sizeof(nativeOriginal));
    }
    const int32_t request = nativePatched ? nativeOriginal : wireRequest;
    const bool pendingMatch = haveCurrent && request == g_pending.request;
    if (nativeTask && !nativePatched && pendingMatch) {
      // Native builder path: our request is owned by ItemStackNetManager.
      // Parse the response for UI status, but always forward it untouched to
      // the native manager so it can release the screen and stack ids.
      applyResponseEntry(data, now);
    }
    const bool current = !nativeTask && !nativePatched && pendingMatch;
    const bool retired = !nativeTask && !nativePatched && request != 0 &&
                         isRetired(request, now);
    if (current) {
      applyResponseEntry(data, now);
      if (g_pending.active && g_pending.request == request &&
          g_pending.response >= 0) {
        responseReady = true;
      }
    }
    if (current || retired) continue;
    if (write != entry) {
      if (!aimbot::mem::write(write, data, sizeof(data))) {
        failed = true;
        break;
      }
    } else if (nativePatched) {
      if (!aimbot::mem::write(entry + 0x10, &nativeOriginal,
                              sizeof(nativeOriginal))) {
        failed = true;
        break;
      }
    }
    write += 0x30;
  }
  bool drop = false;
  if (!failed) {
    if (write == begin) {
      drop = true; // all entries were ours; swallow packet
    } else if (write != end) {
      const uintptr_t packetBytes =
          reinterpret_cast<uintptr_t>(static_cast<unsigned char *>(packet));
      if (!aimbot::mem::write(packetBytes + 0x38, &write, sizeof(write))) {
        failed = true;
      }
    }
  }
  const bool onGameThread = std::this_thread::get_id() == g_gameThread;
  if (!failed && responseReady && g_pending.active && g_pending.submitted &&
      g_pending.response >= 0 && onGameThread) {
    // Complete and release the hidden session in the response callback instead
    // of waiting for the next ClientInstance::update frame. If the game
    // delivers packets on another thread, the next update finishes it safely.
    const int32_t requestId = g_pending.request;
    const int64_t begunAt = g_pending.begunAt;
    finishPendingLocked("response");
    diagLog(kTag,
            "response completed immediately req=%d active=%d total=%lldms",
            requestId, g_pending.active ? 1 : 0,
            static_cast<long long>(begunAt ? nowMs() - begunAt : -1));
  }
  return !failed && drop;
}

bool submitPendingRequestLocked() {
  if (!g_pending.active || g_pending.submitted) return false;
  auto &task = g_pending;

  if (!task.packetOnly) {
    // The ContainerOpen reply refreshed the server-side stacks. Use those
    // net ids before handing the action to the native builder; the values
    // captured before opening are one server round-trip old.
    const bool validSlot =
        task.sourceSlot >= 0 &&
        task.sourceSlot < static_cast<int>(g_serverInv.size());
    if (task.kind == Pending::On) {
      if (validSlot && g_serverInv[task.sourceSlot].present &&
          g_serverInv[task.sourceSlot].netId > 0) {
        task.firstNet = g_serverInv[task.sourceSlot].netId;
        task.firstCount = g_serverInv[task.sourceSlot].count;
      }
      if (g_serverOffhand.present && g_serverOffhand.netId > 0) {
        task.secondNet = g_serverOffhand.netId;
        task.secondCount = g_serverOffhand.count;
      }
    } else {
      if (g_serverOffhand.present && g_serverOffhand.netId > 0) {
        task.firstNet = g_serverOffhand.netId;
        task.firstCount = g_serverOffhand.count;
      }
      if (validSlot && g_serverInv[task.sourceSlot].present &&
          g_serverInv[task.sourceSlot].netId > 0) {
        task.secondNet = g_serverInv[task.sourceSlot].netId;
        task.secondCount = g_serverInv[task.sourceSlot].count;
      }
    }
  }

  // The hidden inventory open makes the server resend its container snapshot
  // with fresh stack net ids. A request built from the ids captured before
  // that update is rejected (every second swap with the same slot). Refresh
  // the ids from the latest server snapshot right before serializing.
  if (task.packetOnly) {
    const bool validSlot =
        task.sourceSlot >= 0 &&
        task.sourceSlot < static_cast<int>(g_serverInv.size());
    const ServerStack *firstSnap = nullptr;
    const ServerStack *secondSnap = nullptr;
    if (task.kind == Pending::On) {
      if (validSlot) firstSnap = &g_serverInv[task.sourceSlot];
      secondSnap = &g_serverOffhand;
    } else {
      firstSnap = &g_serverOffhand;
      if (validSlot) secondSnap = &g_serverInv[task.sourceSlot];
    }
    if (firstSnap && firstSnap->present && firstSnap->netId > 0) {
      if (firstSnap->netId != task.firstNet) {
        diagLog(kTag, "submit: refresh first net %d -> %d", task.firstNet,
                firstSnap->netId);
      }
      task.firstNet = firstSnap->netId;
      if (firstSnap->count > 0) task.firstCount = firstSnap->count;
    }
    if (secondSnap && secondSnap->present && secondSnap->netId > 0) {
      if (secondSnap->netId != task.secondNet) {
        diagLog(kTag, "submit: refresh second net %d -> %d", task.secondNet,
                secondSnap->netId);
      }
      task.secondNet = secondSnap->netId;
      if (secondSnap->count > 0) task.secondCount = secondSnap->count;
    }
    if (task.kind == Pending::On && firstSnap && firstSnap->present) {
      // Custom items can report different identifiers before and after the
      // inventory snapshot (e.g. klovr_gi:f0p4 vs item.cxk:az8bn for the same
      // display name). The old exact-id comparison aborted a valid swap and
      // triggered a retry with stale stack ids. Match the configured display
      // name/fragment instead.
      if (!g_pendingSide.empty()) {
        const std::string &key = g_pendingSide == "A" ? g_itemA : g_itemB;
        if (!key.empty() && !serverStackHasFragment(*firstSnap, key)) {
          diagLog(kTag, "submit: source slot no longer matches %s",
                  key.c_str());
          return false;
        }
      }
    }
    if (task.secondOccupiedBefore && task.secondNet <= 0) {
      diagLog(kTag, "submit: destination item has no server stack id");
      return false;
    }
  }

  void *first = nullptr;
  void *second = nullptr;
  if (!task.packetOnly) {
    first = task.kind == Pending::On
                ? itemAt(task.inventory, task.sourceSlot)
                : const_cast<void *>(offhandItem(task.player));
    second = task.kind == Pending::On
                 ? (task.destSlot >= 0
                        ? itemAt(task.inventory, task.destSlot)
                        : const_cast<void *>(offhandItem(task.player)))
                 : itemAt(task.inventory, task.sourceSlot);
    if (!first || !second) {
      diagLog(kTag, "submit: missing slot first=%p second=%p", first, second);
      return false;
    }
    if (!sameStackContent(first, task.firstBefore.data()) ||
        !sameStackContent(second, task.secondBefore.data())) {
      diagLog(kTag, "submit: local stacks changed while opening");
      return false;
    }
  }
  if (!g_session.sender) {
    void *client = ClientBridge::instance().getClientInstance();
    g_session.sender = findPacketSender(client, g_session.base);
  }
  if (!g_session.sender) {
    diagLog(kTag, "submit: packet sender unavailable, builder will send");
  }
  int32_t firstId = 0;
  int32_t secondId = 0;
  if (task.packetOnly) {
    firstId = task.firstNet;
    secondId = task.secondNet;
  } else {
    serverStackId(first, firstId);
    serverStackId(second, secondId);
    // The server snapshot wins: the local +0x80 field is a client prediction
    // and can still point at the item that occupied the slot before the last
    // update.
    if (task.firstNet > 0) firstId = task.firstNet;
    if (task.secondNet > 0) secondId = task.secondNet;
    if (task.secondCount == 0 && task.secondNet == 0) secondId = 0;
    if ((!requestStackReady(first) && firstId <= 0) ||
        (!requestStackReady(second) && secondId <= 0)) {
      diagLog(kTag,
              "submit: stacks are not server-authoritative first=%d second=%d",
              firstId, secondId);
      return false;
    }
  }
  const uint8_t firstContainer = task.firstContainer;
  const uint8_t secondContainer = task.secondContainer;
  ItemStackRequestSlotInfo src{};
  ItemStackRequestSlotInfo dst{};
  bool srcFilled = true;
  bool dstFilled = true;
  if (!task.packetOnly) {
    srcFilled = fillSlotInfo(src, firstContainer, task.firstRequestSlot, first);
    dstFilled =
        fillSlotInfo(dst, secondContainer, task.secondRequestSlot, second);
    if ((!srcFilled && firstId <= 0) || (!dstFilled && secondId <= 0)) {
      diagLog(kTag, "submit: slot info read failed src=%d dst=%d", srcFilled,
              dstFilled);
      return false;
    }
  }
  src.container = firstContainer;
  src.slot = task.firstRequestSlot;
  dst.container = secondContainer;
  dst.slot = task.secondRequestSlot;
  if (firstId > 0) {
    std::memset(src.netId.bytes, 0, sizeof(src.netId.bytes));
    std::memcpy(src.netId.bytes, &firstId, sizeof(firstId));
  }
  if (secondId > 0) {
    std::memset(dst.netId.bytes, 0, sizeof(dst.netId.bytes));
    std::memcpy(dst.netId.bytes, &secondId, sizeof(secondId));
  }

  if (!task.packetOnly) {
    // Native path: ItemStackNetManagerClient builds, stamps and flushes the
    // request. Its real screen is open, so the response releases the pending
    // container normally and no hand-built ItemStackRequest goes on the wire.
    void *client = ClientBridge::instance().getClientInstance();
    const uintptr_t builderVtable = g_session.base + kRequestBuilderVtable;
    void *builder = nullptr;
    uintptr_t manager = 0;
    if (readPointer(reinterpret_cast<uintptr_t>(task.player) + 0xAB8,
                    manager) &&
        manager) {
      builder = findRequestBuilder(reinterpret_cast<void *>(manager),
                                   builderVtable);
      diagLog(kTag, "submit native: manager=%p builder=%p",
              reinterpret_cast<void *>(manager), builder);
    }
    if (!builder) builder = findRequestBuilder(client, builderVtable);
    if (!builder) builder = findRequestBuilder(task.player, builderVtable);
    if (!builder) {
      diagLog(kTag, "submit native: request builder not found player=%p",
              task.player);
      return false;
    }
    void *action = nullptr;
    reinterpret_cast<MakeSwapActionFn>(g_session.base + kMakeSwapAction)(
        &action, &src, &dst);
    if (!action) {
      diagLog(kTag, "submit native: action allocation failed");
      return false;
    }
    auto *initRequest =
        reinterpret_cast<InitRequestFn>(g_session.base + kInitRequest);
    initRequest(builder, 1);
    uintptr_t data = 0;
    int32_t requestId = 0;
    if (!aimbot::mem::read(reinterpret_cast<uintptr_t>(builder) + 0x60, data) ||
        !aimbot::mem::isPlausiblePointer(data) ||
        !aimbot::mem::read(data + 0x08, requestId) || requestId == 0) {
      diagLog(kTag, "submit native: init failed builder=%p data=%p", builder,
              reinterpret_cast<void *>(data));
      return false;
    }
    task.request = requestId;
    reinterpret_cast<AddRequestActionFn>(g_session.base + kAddRequestAction)(
        builder, &action);
    if (action) {
      diagLog(kTag, "submit native: action rejected type=%u",
              static_cast<unsigned>(
                  static_cast<unsigned char *>(action)[0x58]));
      return false;
    }
    task.submitted = true;
    task.submittedAt = nowMs();
    task.submittedSnapshotSeq = g_snapshotSequence;
    diagLog(kTag,
            "submit native: req=%d builder=%p first=%u/%u id=%d "
            "second=%u/%u id=%d",
            task.request, builder, firstContainer, task.firstRequestSlot,
            firstId, secondContainer, task.secondRequestSlot, secondId);
    reinterpret_cast<RequestLifecycleFn>(g_session.base + kTakeRequest)(
        builder);
    reinterpret_cast<RequestLifecycleFn>(g_session.base + kFlushRequests)(
        builder);
    return true;
  }

  // Fallback manual wire request (kept only for diagnostics; the active path
  // above uses the native builder).
  if (!g_session.base || !g_session.sender || task.request == 0) {
    diagLog(kTag, "submit: invalid session base=%p sender=%p req=%d",
            reinterpret_cast<void *>(g_session.base), g_session.sender,
            task.request);
    return false;
  }
  const uintptr_t dataVtable = g_session.base + kRequestDataVtable;
  if (!aimbot::mem::isGameAddress(reinterpret_cast<void *>(dataVtable)) ||
      !aimbot::mem::isGameAddress(reinterpret_cast<void *>(
          g_session.base + kItemStackRequestCtor))) {
    diagLog(kTag, "submit: request symbols outside libminecraftpe");
    return false;
  }

  auto *data = static_cast<unsigned char *>(std::malloc(0x48));
  auto *actionCore =
      static_cast<unsigned char *>(std::malloc(kPacketSwapActionSize));
  if (!data || !actionCore) {
    std::free(data);
    std::free(actionCore);
    diagLog(kTag, "submit: request buffer allocation failed");
    return false;
  }
  std::memset(data, 0, 0x48);
  std::memset(actionCore, 0, kPacketSwapActionSize);

  // The packet data element is the wire representation, not the intermediate
  // MakeSwapAction object. Native flush converts each action into a 0x68-byte
  // variant element: +0x08 source slot, +0x30 destination slot, +0x60 tag 2.
  std::memcpy(actionCore + 0x08, &src, sizeof(src));
  std::memcpy(actionCore + 0x30, &dst, sizeof(dst));
  *reinterpret_cast<int32_t *>(actionCore + 0x60) = 2;

  // Wire ItemStackRequestData (0x48 bytes): vptr +0x00, request id +0x08,
  // vector<action variant> at +0x10, vector<string> at +0x28 (empty here),
  // and -1 at +0x40. The old intermediate layout (+0x28 action vector) was
  // being read by the serializer as a malformed string vector.
  std::memcpy(data, &dataVtable, sizeof(dataVtable));
  *reinterpret_cast<int32_t *>(data + 0x08) = task.request;
  auto *actionEnd = actionCore + kPacketSwapActionSize;
  std::memcpy(data + 0x10, &actionCore, sizeof(actionCore));
  std::memcpy(data + 0x18, &actionEnd, sizeof(actionEnd));
  std::memcpy(data + 0x20, &actionEnd, sizeof(actionEnd));
  *reinterpret_cast<int32_t *>(data + 0x40) = -1;

  void *packet = createRawPacket(g_session.base, kItemStackRequestCtor,
                                 kItemStackRequestSize);
  if (!packet) {
    diagLog(kTag, "submit: request packet allocation failed");
    return false;
  }
  uintptr_t packetVtable = 0;
  if (!readPointer(reinterpret_cast<uintptr_t>(packet), packetVtable) ||
      !aimbot::mem::isGameAddress(reinterpret_cast<void *>(packetVtable))) {
    diagLog(kTag, "submit: packet ctor left invalid vtable=%p",
            reinterpret_cast<void *>(packetVtable));
    return false;
  }
  auto *bytes = static_cast<unsigned char *>(packet);
  std::memcpy(bytes + 0x30, &data, sizeof(data));
  auto *payloadEnd = data + 0x48;
  std::memcpy(bytes + 0x38, &payloadEnd, sizeof(payloadEnd));
  std::memcpy(bytes + 0x40, &payloadEnd, sizeof(payloadEnd));
  *reinterpret_cast<int32_t *>(bytes + 0x48) = 5;

  // Mark the request in flight before sending. A local/loopback server can
  // answer inside sendToServer, and an unclaimed ItemStackResponse would then
  // be forwarded to the native manager that never issued the request.
  const int32_t requestId = task.request;
  const int64_t submitAt = nowMs();
  const int64_t begunAt = task.begunAt;
  const int64_t ackToSend =
      task.openAcknowledged && task.started > 0 ? submitAt - task.started : -1;
  task.submitted = true;
  task.submittedAt = submitAt;
  task.submittedSnapshotSeq = g_snapshotSequence;
  const bool sent = sendToServer(g_session.sender, packet);
  if (!sent) {
    task.submitted = false;
    task.submittedAt = 0;
    diagLog(kTag, "submit: raw send failed req=%d sender=%p", requestId,
            g_session.sender);
    return false;
  }
  // The loopback send may retain the packet asynchronously. Hand ownership
  // over instead of freeing packet/data/actionCore here.
  if (!g_pending.active || g_pending.request != requestId) {
    // A loopback server answered synchronously; the response handler already
    // accepted/finished the task and released the hidden session.
    diagLog(kTag, "submit raw: req=%d completed synchronously t=%lldms",
            requestId,
            static_cast<long long>(begunAt ? submitAt - begunAt : -1));
    return true;
  }
  diagLog(kTag,
          "submit raw: req=%d data=%p action=%p first=%u/%u id=%d "
          "second=%u/%u id=%d sent=1 t=%lldms ackToSend=%lldms",
          requestId, static_cast<void *>(data),
          static_cast<void *>(actionCore), firstContainer, task.firstRequestSlot,
          firstId, secondContainer, task.secondRequestSlot, secondId,
          static_cast<long long>(begunAt ? submitAt - begunAt : -1),
          static_cast<long long>(ackToSend));
  return true;
}

// Choose the next configured item to move into the left hand. This is used
// both for the initial press and again after the hidden inventory snapshot
// has been refreshed, so a slot move or a fresh relog is picked up without
// asking the player to open the inventory manually.
bool findConfiguredSourceLocked(void *player, void *inventory, int &source,
                                std::string &side, bool logMiss = true,
                                bool *fromServer = nullptr) {
  source = -1;
  side.clear();
  if (fromServer) *fromServer = false;
  const SearchQuery queryA = makeSearchQuery(g_itemA);
  const SearchQuery queryB = makeSearchQuery(g_itemB);
  const bool haveA = !g_itemA.empty() && !queryA.variants.empty();
  const bool haveB = !g_itemB.empty() && !queryB.variants.empty();
  if (!haveA && !haveB) {
    diagLog(kTag, "scan: no item names configured");
    return false;
  }
  void *offhand = const_cast<void *>(offhandItem(player));
  const auto stackScore = [](const void *stack, const SearchQuery &query) {
    return scoreLocalStack(stack, query);
  };
  const int offhandScoreA =
      haveA ? std::max(stackScore(offhand, queryA),
                       scoreServerStack(g_serverOffhand, queryA))
            : 0;
  const int offhandScoreB =
      haveB ? std::max(stackScore(offhand, queryB),
                       scoreServerStack(g_serverOffhand, queryB))
            : 0;
  const bool offA = offhandScoreA >= kMinSearchScore;
  const bool offB = offhandScoreB >= kMinSearchScore;

  struct Match {
    int slot = -1;
    int score = 0;
    bool server = false;
  };
  const auto findBest = [&](const SearchQuery &query, int exclude) -> Match {
    Match best;
    if (query.variants.empty()) return best;
    for (int i = 0; i < static_cast<int>(g_serverInv.size()); ++i) {
      if (i == exclude) continue;
      const ServerStack &entry = g_serverInv[i];
      if (!entry.present) continue;
      const int score = scoreServerStack(entry, query);
      if (score < kMinSearchScore) continue;
      if (best.slot < 0 || score > best.score ||
          (score == best.score && i < best.slot)) {
        best = Match{i, score, true};
      }
      if (score >= 1000) break;
    }
    if (inventory) {
      // A later local stack can only improve the result or win a tie at a
      // lower slot. Once the server already gave an exact match at slot N,
      // only local slots below N can change the chosen slot.
      const int localLimit = best.score >= 1000 && best.server
                                 ? best.slot
                                 : static_cast<int>(kMaxSlots);
      for (int i = 0; i < localLimit; ++i) {
        if (i == exclude) continue;
        void *candidate = itemAt(inventory, i);
        if (!candidate) continue;
        const int score = scoreLocalStack(candidate, query);
        if (score < kMinSearchScore) continue;
        if (best.slot < 0 || score > best.score ||
            (score == best.score && i < best.slot)) {
          best = Match{i, score, false};
        }
        if (score >= 1000) break;
      }
    }
    return best;
  };

  const bool preferB = (offA && !offB) || (!offB && g_lastSide == "A");
  const std::string order[2] = {preferB ? "B" : "A", preferB ? "A" : "B"};
  Match chosen;
  std::string chosenKey;
  for (int k = 0; k < 2; ++k) {
    const bool isA = order[k] == "A";
    if (!(isA ? haveA : haveB)) continue;
    const bool already = isA ? offA : offB;
    if (already) continue;
    const Match found =
        findBest(isA ? queryA : queryB, -1);
    if (found.slot < 0) continue;
    if (chosen.slot < 0 || found.score > chosen.score) {
      chosen = found;
      chosenKey = isA ? "A" : "B";
    }
  }
  if (chosen.slot >= 0) {
    source = chosen.slot;
    side = chosenKey;
    if (fromServer) *fromServer = chosen.server;
    const std::string &key = chosenKey == "A" ? g_itemA : g_itemB;
    if (chosen.server) {
      const ServerStack &entry = g_serverInv[chosen.slot];
      diagLog(kTag,
              "scan server slot=%d score=%d net=%d name=%s custom=%s key=%s",
              chosen.slot, chosen.score, entry.netId, entry.name.c_str(),
              entry.displayName.c_str(), key.c_str());
    } else {
      void *candidate = itemAt(inventory, chosen.slot);
      const std::string identifier =
          candidate ? itemIdentifier(candidate) : std::string{};
      const std::string tag =
          candidate ? stackUserData(candidate) : std::string{};
      const std::string custom = tag.empty() ? std::string{} : nbtDisplayName(tag);
      diagLog(kTag,
              "scan local slot=%d score=%d name=%s custom=%s taglen=%zu key=%s",
              chosen.slot, chosen.score, identifier.c_str(), custom.c_str(),
              tag.size(), key.c_str());
    }
    return true;
  }
  if (logMiss) {
    diagLog(kTag,
            "scan: no configured item to swap (offA=%d offB=%d scoreA=%d "
            "scoreB=%d)",
            offA ? 1 : 0, offB ? 1 : 0, offhandScoreA, offhandScoreB);
    dumpInventory(player, inventory);
  }
  return false;
}

// Rebuild a pending swap from the latest server snapshot. Called after the
// hidden ContainerOpen acknowledgement and again after a rejected request,
// which is what makes relogging and moving a stack to another slot work on the
// first click without opening the inventory by hand.
bool resolveScanLocked(PendingSwap &task) {
  if (!task.scanOnly && !task.rescanAfterAck) return true;
  const int64_t now = nowMs();
  if (task.scanned && task.scanSeq == g_snapshotSequence &&
      now - task.lastScanAt < kScanRetryIntervalMs) {
    if (now - task.started >= kScanWaitMs) task.response = 254;
    return false;
  }
  task.scanned = true;
  task.scanSeq = g_snapshotSequence;
  task.lastScanAt = now;
  int source = -1;
  std::string side;
  bool sourceFromServer = false;
  if (!findConfiguredSourceLocked(task.player, task.inventory, source, side,
                                  false, &sourceFromServer)) {
    // The full InventoryContent snapshot can arrive a frame or two after the
    // ContainerOpen ack. Keep waiting briefly before declaring the item gone.
    if ((task.scanOnly || task.rescanAfterAck) &&
        now - task.started < kScanWaitMs) {
      return false;
    }
    task.response = 254;
    return false;
  }
  task.kind = Pending::On;
  task.sourceSlot = source;
  task.destSlot = -2;
  task.scanOnly = false;
  task.rescanAfterAck = false;
  uint8_t container = kContainerHotbar;
  uint8_t requestSlot = 0;
  combinedSlotInfo(source, container, requestSlot);
  task.firstContainer = container;
  task.firstRequestSlot = requestSlot;
  task.secondContainer = kContainerOffhand;
  task.secondRequestSlot = kOffhandRequestSlot;

  const ServerStack *sourceSnap =
      source < static_cast<int>(g_serverInv.size()) ? &g_serverInv[source]
                                                    : nullptr;
  const ServerStack *destSnap = &g_serverOffhand;
  void *sourceStack = task.inventory ? itemAt(task.inventory, source) : nullptr;
  void *destStack = const_cast<void *>(offhandItem(task.player));
  std::string identity;
  if (sourceFromServer && sourceSnap && sourceSnap->present) {
    identity = sourceSnap->name;
  }
  if (identity.empty() && sourceStack) {
    identity = gameecs::stackItemName(reinterpret_cast<uintptr_t>(sourceStack));
  }
  if (identity.empty() && sourceSnap && sourceSnap->present) {
    identity = sourceSnap->name;
  }
  task.sourceItemId = canonicalItemId(identity);
  if (task.sourceItemId.empty()) task.sourceItemId = normalizeName(identity);
  int32_t firstNet = sourceSnap && sourceSnap->present ? sourceSnap->netId : 0;
  int32_t secondNet = task.secondNet;
  const uint64_t offhandBaseSeq =
      std::max(g_session.openSnapshotSeq, task.freshBaseSeq);
  const bool offhandRefreshed = g_offhandSnapshotSeq > offhandBaseSeq;
  if (destSnap && destSnap->present) {
    secondNet = destSnap->netId;
  } else if (offhandRefreshed || !task.secondOccupiedBefore) {
    secondNet = 0;
  }
  int32_t localNet = 0;
  if (firstNet <= 0 && serverStackId(sourceStack, localNet)) firstNet = localNet;
  localNet = 0;
  if (secondNet <= 0 && serverStackId(destStack, localNet)) secondNet = localNet;
  task.firstNet = firstNet;
  task.secondNet = secondNet;
  task.firstCount = sourceSnap && sourceSnap->present && sourceSnap->count > 0
                        ? sourceSnap->count
                        : stackCount(sourceStack);
  if (destSnap && destSnap->present) {
    task.secondCount = destSnap->count;
  } else if (offhandRefreshed || !task.secondOccupiedBefore) {
    task.secondCount = 0;
  }
  g_pendingSide = side;
  diagLog(kTag,
          "resolve: slot=%d side=%s firstnet=%d firstc=%d secondnet=%d "
          "secondc=%d",
          source, side.c_str(), task.firstNet, task.firstCount, task.secondNet,
          task.secondCount);
  if (task.firstNet <= 0) {
    if (nowMs() - task.started < kScanWaitMs) return false;
    task.response = 254;
    return false;
  }
  return true;
}

bool beginPendingRetryLocked(const char *reason) {
  auto &task = g_pending;
  if (!task.active || task.cancelled || task.timedOut ||
      task.retries >= kMaxSwapRetries || !g_session.open) {
    return false;
  }
  const int64_t now = nowMs();
  const int32_t oldRequest = task.request;
  const uint64_t sentSnapshotSeq = task.submittedSnapshotSeq;
  if (task.submitted && task.packetOnly) retireRequest(oldRequest, now);
  ++task.retries;
  task.request = allocateRequestId();
  diagLog(kTag,
          "retry %d/%d: %s req=%d -> %d sentSnap=%llu nowSnap=%llu",
          task.retries, kMaxSwapRetries, reason, oldRequest, task.request,
          static_cast<unsigned long long>(sentSnapshotSeq),
          static_cast<unsigned long long>(g_snapshotSequence));
  task.submitted = false;
  task.submittedAt = 0;
  task.response = -1;
  task.timedOut = false;
  task.firstResult = SlotResult{};
  task.secondResult = SlotResult{};
  task.sourceItemId.clear();
  task.freshBaseSeq = std::max(task.freshBaseSeq, sentSnapshotSeq);
  task.started = now;
  task.settleSince = now;
  // On rebuilds the source from the configured item; Off keeps the selected
  // offhand and destination slot and only refreshes their stack ids.
  task.scanOnly = task.kind == Pending::On;
  task.rescanAfterAck = false;
  task.scanned = false;
  task.lastScanAt = 0;
  task.scanSeq = 0;
  return true;
}

void finishPendingLocked(const char *reason) {
  auto &task = g_pending;
  if (task.response == 254) {
    diagLog(kTag, "finish: refreshed snapshot has no configured item");
    g_lastResult.store(-1, std::memory_order_relaxed);
    g_status.store(0, std::memory_order_relaxed);
    g_armed.store(false, std::memory_order_relaxed);
    g_originalSlot.store(-1, std::memory_order_relaxed);
    g_pendingSide.clear();
    if (g_session.open) {
      releaseSessionLocked();
    } else {
      g_session.closeAckPending = false;
      g_session.hasOpenContainer = false;
      g_session.lateUntil = 0;
      g_session.lateRecloses = 0;
      g_session.player = nullptr;
      g_session.sender = nullptr;
      g_session.base = 0;
    }
    if (task.submitted && task.packetOnly) {
      retireRequest(task.request, nowMs());
    }
    g_pending = PendingSwap{};
    if (g_sprintHold.armed) {
      g_sprintHold.expiresAt = nowMs() + kSprintGuardMs;
      restoreSprintHoldLocked("finish empty");
    }
    return;
  }
  bool accepted = false;
  const int64_t now = nowMs();
  const bool timedOut =
      task.timedOut ||
      (task.submitted && task.response < 0 &&
       now - task.submittedAt >= kResponseTimeoutMs);
  if (task.packetOnly) {
    accepted = task.response == 0;
  } else if (task.response == 0 && task.firstResult.present &&
             task.secondResult.present) {
    if (task.firstCount == 0 && task.secondCount == 0) {
      accepted = true; // counts hidden by the server, trust the response
    } else {
      const int expectedFirst = task.secondCount;
      const int expectedSecond = task.firstCount;
      accepted = task.firstResult.count == expectedFirst &&
                 task.secondResult.count == expectedSecond;
    }
  }
  if (!accepted && task.response > 0 && task.response != 255 &&
      !task.cancelled && !timedOut && g_session.open) {
    // A rejection means at least one stack id was stale. Retire this request
    // id, allocate a fresh one, and rebuild from a snapshot newer than the one
    // we sent. A server that sends no snapshot falls back after a short settle
    // delay, so this can never spin on the same ids.
    if (beginPendingRetryLocked("server rejected")) return;
  }
  void *first = nullptr;
  void *second = nullptr;
  if (!task.packetOnly) {
    if (task.inventory) {
      first = task.kind == Pending::On
                  ? itemAt(task.inventory, task.sourceSlot)
                  : const_cast<void *>(offhandItem(task.player));
      second = task.kind == Pending::On
                   ? (task.destSlot >= 0
                          ? itemAt(task.inventory, task.destSlot)
                          : const_cast<void *>(offhandItem(task.player)))
                   : itemAt(task.inventory, task.sourceSlot);
    }
    if (!first && task.kind == Pending::Off) {
      first = const_cast<void *>(offhandItem(task.player));
    }
    if (!second && task.kind == Pending::On) {
      second = const_cast<void *>(offhandItem(task.player));
    }
  }
  SlotResult firstRes = task.firstResult;
  SlotResult secondRes = task.secondResult;
  if (task.packetOnly &&
      (!task.firstResult.present || !task.secondResult.present)) {
    // No local slot results were parsed; synthesize what the accepted move
    // must have done, so the next scan does not move the item twice.
    const bool swap = task.secondCount > 0 || task.secondNet > 0;
    firstRes = SlotResult{};
    firstRes.present = true;
    if (swap) {
      firstRes.count = task.secondCount;
      firstRes.netId = task.secondNet;
    }
    secondRes = SlotResult{};
    secondRes.present = true;
    secondRes.count = task.firstCount;
    secondRes.netId = task.firstNet;
  }
  if (!task.packetOnly && accepted && first && second) {
    // The native request builder may already have applied its local
    // prediction, so accept both the untouched and the predicted layout.
    const bool alreadySwapped =
        sameStackContent(first, task.secondBefore.data()) &&
        sameStackContent(second, task.firstBefore.data());
    if (alreadySwapped) {
      setServerStack(first, firstRes);
      setServerStack(second, secondRes);
    } else if (rawSwapStacks(first, second)) {
      // Covers both the untouched case and a half-applied prediction. The
      // server accepted the swap, so forcing the expected layout is the only
      // way to keep the client from showing the item twice.
      setServerStack(first, firstRes);
      setServerStack(second, secondRes);
    } else {
      accepted = false;
    }
  }
  // Packet-only mode deliberately performs no local stack prediction. The
  // native inventory update owns the resulting live stacks; editing them here
  // made a later manual removal look reverted because our old snapshot/net id
  // was written back over the user's action.
  if (!task.packetOnly && accepted && (!first || !second)) accepted = false;
  if (accepted) {
    const bool reportedSlots =
        task.firstResult.fromResponse && task.secondResult.fromResponse;
    diagLog(kTag,
            "finish local first c=%d second c=%d (expected %d/%d net %d/%d "
            "reported=%d)",
            stackCount(first), stackCount(second), task.firstResult.count,
            task.secondResult.count, task.firstResult.netId,
            task.secondResult.netId, reportedSlots ? 1 : 0);
    // Keep the packet snapshot in lockstep with the accepted move only when
    // the response actually reported both resulting slots. Synthesizing the
    // destination net id from the pre-swap snapshot can poison later scans
    // and writes. When slots are omitted, server InventoryContent/Slot
    // updates refresh g_serverInv and g_serverOffhand instead.
    if (!task.packetOnly || reportedSlots) {
      const auto applySnapshot = [](ServerStack &entry,
                                    const SlotResult &result,
                                    const ServerStack &meta) {
        entry = meta;
        entry.count = result.count;
        entry.netId = result.netId;
        entry.present =
            result.present && (result.count > 0 || result.netId > 0);
      };
      const bool validSlot =
          task.sourceSlot >= 0 &&
          task.sourceSlot < static_cast<int>(g_serverInv.size());
      if (task.kind == Pending::On) {
        const ServerStack moved = validSlot ? g_serverInv[task.sourceSlot]
                                            : ServerStack{};
        const ServerStack oldOff = g_serverOffhand;
        applySnapshot(g_serverOffhand, secondRes, moved);
        if (validSlot) {
          applySnapshot(g_serverInv[task.sourceSlot], firstRes, oldOff);
        }
      } else {
        const ServerStack moved = g_serverOffhand;
        const ServerStack oldDst = validSlot ? g_serverInv[task.sourceSlot]
                                             : ServerStack{};
        applySnapshot(g_serverOffhand, firstRes, oldDst);
        if (validSlot) {
          applySnapshot(g_serverInv[task.sourceSlot], secondRes, moved);
        }
      }
    } else {
      diagLog(kTag,
              "finish: response omitted slots; awaiting inventory content");
    }
  }

  if (task.kind == Pending::On) {
    if (accepted) {
      g_originalSlot.store(task.sourceSlot, std::memory_order_relaxed);
      g_lastResult.store(1, std::memory_order_relaxed);
      g_status.store(2, std::memory_order_relaxed);
      g_armed.store(true, std::memory_order_relaxed);
    } else {
      g_lastResult.store(0, std::memory_order_relaxed);
      g_status.store(0, std::memory_order_relaxed);
      g_armed.store(false, std::memory_order_relaxed);
      g_originalSlot.store(-1, std::memory_order_relaxed);
    }
  } else if (accepted) {
    g_originalSlot.store(-1, std::memory_order_relaxed);
    g_lastResult.store(2, std::memory_order_relaxed);
    g_status.store(0, std::memory_order_relaxed);
    g_armed.store(false, std::memory_order_relaxed);
  } else {
    g_lastResult.store(0, std::memory_order_relaxed);
  }
  if (accepted && task.kind == Pending::On && !g_pendingSide.empty()) {
    g_lastSide = g_pendingSide;
  }
  g_pendingSide.clear();

  diagLog(kTag,
          "finish kind=%d accepted=%d response=%d timeout=%d reason=%s "
          "total=%lldms",
          static_cast<int>(task.kind), accepted ? 1 : 0, task.response,
          timedOut ? 1 : 0, reason,
          static_cast<long long>(task.begunAt ? nowMs() - task.begunAt : -1));
  if (g_session.open) {
    releaseSessionLocked();
  } else {
    // The hidden window is already gone, or the task never opened one. Do not
    // retain a guard/close flag that would block the user's next inventory
    // open after a failure or cancellation.
    g_session.closeAckPending = false;
    g_session.hasOpenContainer = false;
    g_session.lateUntil = 0;
    g_session.lateRecloses = 0;
    g_session.player = nullptr;
    g_session.sender = nullptr;
    g_session.base = 0;
  }
  if (task.submitted && task.packetOnly) {
    retireRequest(task.request, nowMs());
  }
  g_pending = PendingSwap{};
  if (g_sprintHold.armed) {
    g_sprintHold.expiresAt = nowMs() + kSprintGuardMs;
    restoreSprintHoldLocked("finish end");
  }
}

// True when the server has refreshed the exact slots this request will use
// since the hidden open was sent. Per-slot sequence numbers matter because a
// hotbar-only or main-inventory-only update must not mark an unrelated slot as
// fresh and let a stale stack net id go out.
bool snapshotFreshForTask(const PendingSwap &task) {
  const uint64_t baseSeq =
      std::max(g_session.openSnapshotSeq, task.freshBaseSeq);
  const auto slotFresh = [&](int slot) {
    return slot >= 0 && slot < static_cast<int>(g_invSlotSnapshotSeq.size()) &&
           g_invSlotSnapshotSeq[slot] > baseSeq;
  };
  const bool offhandFresh = g_offhandSnapshotSeq > baseSeq;
  const bool destOccupied =
      task.secondOccupiedBefore || task.secondNet > 0 ||
      task.secondCount > 0;
  if (task.kind == Pending::On) {
    return slotFresh(task.sourceSlot) && (!destOccupied || offhandFresh);
  }
  return offhandFresh &&
         (!destOccupied || slotFresh(task.sourceSlot));
}

void diagLogSceneStack(uintptr_t base) {
  void *client = ClientBridge::instance().getClientInstance();
  if (!client || !base) return;
  const uintptr_t stackVtable = base + 0x138C6EF0;
  auto inspect = [&](uintptr_t holderOffset, const char *label) {
    uintptr_t holder = 0;
    if (!aimbot::mem::read(reinterpret_cast<uintptr_t>(client) +
                               holderOffset,
                           holder) ||
        !aimbot::mem::isPlausiblePointer(holder)) {
      diagLog(kTag, "scene %s holder@%llx invalid", label,
              static_cast<unsigned long long>(holderOffset));
      return;
    }
    uintptr_t object = 0;
    uintptr_t owner = 0;
    uintptr_t vtable = 0;
    if (!aimbot::mem::read(holder + 8, object) ||
        !aimbot::mem::read(holder + 0x10, owner) || !object ||
        !aimbot::mem::read(object, vtable)) {
      diagLog(kTag, "scene %s holder=%p unreadable", label,
              reinterpret_cast<void *>(holder));
      return;
    }
    int32_t visible = -1;
    uintptr_t begin = 0;
    uintptr_t end = 0;
    aimbot::mem::read(object + 0x88, visible);
    aimbot::mem::read(object + 0x18, begin);
    aimbot::mem::read(object + 0x20, end);
    diagLog(kTag,
            "scene %s holder=%p obj=%p vt=%p match=%d visible=%d vec=%p..%p",
            label, reinterpret_cast<void *>(holder),
            reinterpret_cast<void *>(object), reinterpret_cast<void *>(vtable),
            vtable == stackVtable ? 1 : 0, visible,
            reinterpret_cast<void *>(begin), reinterpret_cast<void *>(end));
    if (vtable != stackVtable || !aimbot::mem::isPlausiblePointer(begin) ||
        end <= begin) {
      return;
    }
    const uintptr_t bytes = end - begin;
    const int64_t slots = static_cast<int64_t>(bytes / 0x20);
    const int limit = slots < 8 ? static_cast<int>(slots) : 8;
    for (int i = 0; i < limit; ++i) {
      uintptr_t scene = 0;
      uintptr_t sceneVt = 0;
      if (!aimbot::mem::read(begin + static_cast<uintptr_t>(i) * 0x20 + 8,
                             scene) ||
          !scene || !aimbot::mem::read(scene, sceneVt)) {
        continue;
      }
      diagLog(kTag, "scene %s slot=%d ptr=%p vt=%p", label, i,
              reinterpret_cast<void *>(scene),
              reinterpret_cast<void *>(sceneVt));
    }
  };
  inspect(0x5D8, "main");
  inspect(0x1A0, "alt");
}

void advanceHiddenSession() {
  std::lock_guard<std::recursive_mutex> lock(g_mutex);
  const int64_t now = nowMs();
  restoreSprintHoldLocked("advance");
  if (g_session.closeAckPending) {
    g_session.closeAckPending = false;
    if (g_session.lateRecloses <= kMaxLateRecloses) {
      g_session.lateUntil = now + kLateWindowMs;
      if (g_session.sender && g_session.base) {
        g_closeReplies.push_back(now + kCloseReplyWindowMs);
        while (g_closeReplies.size() > 64) g_closeReplies.pop_front();
        g_session.openContainer = 0;
        g_session.hasOpenContainer = false;
        closeHiddenInventory(g_session.base, g_session.sender, 0);
      }
    } else {
      g_session = InventorySession{};
    }
  }
  if (!g_pending.active) {
    if (g_session.open &&
        (now - g_session.touched >= kIdleCloseMs ||
         g_session.player != ClientBridge::instance().getLocalPlayer())) {
      releaseSessionLocked();
    }
    return;
  }
  auto &task = g_pending;
  if (task.player != ClientBridge::instance().getLocalPlayer() ||
      (!task.inventory && !task.packetOnly)) {
    diagLog(kTag, "pending world/player changed");
    cancelPendingLocked();
    task.response = 255;
  }
  if (!task.submitted && task.response < 0) {
    if (task.packetOnly) {
      if (task.ownsScreen && !task.openAcknowledged) {
        if (snapshotFreshForTask(task)) {
          // A snapshot newer than the open proves the server processed it even
          // when the matching ContainerOpen acknowledgement never arrives.
          task.openFallbackUsed = true;
          diagLog(kTag, "fresh snapshot before open ack, proceeding");
        } else if (now - task.started < kOpenAckTimeoutMs) {
          return;
        } else {
          task.openFallbackUsed = true;
          diagLog(kTag, "direct open ack timeout, submitting without ack");
        }
      }
      if (!resolveScanLocked(task)) {
        // response 254 means the refreshed snapshot still has no configured
        // item; finishPendingLocked turns that into the "not found" result.
      } else if (task.ownsScreen &&
                 (task.openAcknowledged || task.openFallbackUsed) &&
                 !snapshotFreshForTask(task)) {
        // Resolved using old ids. Wait for the exact source/destination slots
        // to refresh; the timeout is only for servers that resend no snapshot.
        const int64_t settleAt =
            task.settleSince > 0 ? task.settleSince : task.started;
        if (now - settleAt < kOpenSettleMs) return;
        const uint64_t baseSeq =
            std::max(g_session.openSnapshotSeq, task.freshBaseSeq);
        const bool invSlotFresh =
            task.sourceSlot >= 0 &&
            task.sourceSlot <
                static_cast<int>(g_invSlotSnapshotSeq.size()) &&
            g_invSlotSnapshotSeq[task.sourceSlot] > baseSeq;
        diagLog(kTag,
                "snapshot settle fallback after %lldms slot=%d invSlotFresh=%d "
                "offhandFresh=%d retry=%d",
                static_cast<long long>(now - settleAt), task.sourceSlot,
                invSlotFresh ? 1 : 0,
                g_offhandSnapshotSeq > baseSeq ? 1 : 0, task.retries);
      } else if (!submitPendingRequestLocked()) {
        if (!beginPendingRetryLocked("submit failed")) {
          task.response = 255;
        }
      }
    } else {
    if (!task.openAcknowledged) {
      if (now - task.started < kOpenAckTimeoutMs) return;
      // Without the native ContainerOpen the builder has no screen and its
      // request would never be released; abort instead of leaking the offhand.
      diagLog(kTag, "native open ack timeout, aborting builder");
      task.response = 255;
      finishPendingLocked("native open timeout");
      return;
    }
    if (!snapshotFreshForTask(task)) {
      const int64_t settleAt =
          task.settleSince > 0 ? task.settleSince : task.started;
      if (now - settleAt < kOpenSettleMs) return;
      const uint64_t baseSeq =
          std::max(g_session.openSnapshotSeq, task.freshBaseSeq);
      diagLog(kTag,
              "native snapshot settle fallback after %lldms retry=%d "
              "invSlotFresh=%d offhandFresh=%d",
              static_cast<long long>(now - settleAt), task.retries,
              task.sourceSlot >= 0 &&
                      task.sourceSlot <
                          static_cast<int>(g_invSlotSnapshotSeq.size()) &&
                      g_invSlotSnapshotSeq[task.sourceSlot] > baseSeq
                  ? 1
                  : 0,
              g_offhandSnapshotSeq > baseSeq ? 1 : 0);
    }
    void *first = task.kind == Pending::On
                      ? itemAt(task.inventory, task.sourceSlot)
                      : const_cast<void *>(offhandItem(task.player));
    void *second = task.kind == Pending::On
                       ? (task.destSlot >= 0
                              ? itemAt(task.inventory, task.destSlot)
                              : const_cast<void *>(offhandItem(task.player)))
                       : itemAt(task.inventory, task.sourceSlot);
    if (!first || !second ||
        !sameStackContent(first, task.firstBefore.data()) ||
        !sameStackContent(second, task.secondBefore.data())) {
      diagLog(kTag,
              "advance: stacks changed first=%p c=%d same=%d second=%p c=%d "
              "same=%d",
              first, first ? stackCount(first) : -1,
              first ? (sameStackContent(first, task.firstBefore.data()) ? 1 : 0)
                    : 0,
              second, second ? stackCount(second) : -1,
              second ? (sameStackContent(second, task.secondBefore.data()) ? 1
                                                                            : 0)
                       : 0);
      task.response = 255;
    } else {
      if ((!requestStackReady(first) && task.firstNet <= 0) ||
          (!requestStackReady(second) && task.secondNet <= 0)) {
        if (now - task.started < kServerIdTimeoutMs) return;
        uint8_t firstTag = 0xff;
        uint8_t secondTag = 0xff;
        int32_t firstNet = 0;
        int32_t secondNet = 0;
        aimbot::mem::read(reinterpret_cast<uintptr_t>(first) +
                               kItemStackNetIdTag,
                           firstTag);
        aimbot::mem::read(reinterpret_cast<uintptr_t>(second) +
                               kItemStackNetIdTag,
                           secondTag);
        aimbot::mem::read(reinterpret_cast<uintptr_t>(first) +
                               kItemStackNetId,
                           firstNet);
        aimbot::mem::read(reinterpret_cast<uintptr_t>(second) +
                               kItemStackNetId,
                           secondNet);
        diagLog(kTag,
                "advance: server id missing first c=%d tag=%u net=%d second "
                "c=%d tag=%u net=%d",
                stackCount(first), static_cast<unsigned>(firstTag), firstNet,
                stackCount(second), static_cast<unsigned>(secondTag),
                secondNet);
        task.response = 255;
      } else if (!submitPendingRequestLocked()) {
        task.response = 255;
      }
    }
    }
    if (task.response < 0) return;
  }
  if (task.response < 0) {
    const int64_t started =
        task.submitted ? task.submittedAt : task.started;
    if (now - started < kResponseTimeoutMs) return;
    task.timedOut = true;
    task.response = 255;
  }
  finishPendingLocked("terminal");
}

bool beginPendingSwap(void *player, void *inventory, int inventorySlot,
                        Pending kind, int destSlot) {
  if (!player || inventorySlot < 0 ||
      inventorySlot >= static_cast<int>(kMaxSlots)) {
    return false;
  }
  if (g_pending.active || g_session.open || g_session.closeAckPending ||
      nowMs() < g_session.lateUntil) {
    return false;
  }
  // Native ItemStackNetManager path: open the real player inventory so the
  // client-owned builder and response lifecycle stay consistent, then flush a
  // normal SwapAction. The screen is visible only for this transaction.
  const bool packetOnly = false;
  diagLog(kTag, "begin: native builder path");
  void *first = nullptr;
  void *second = nullptr;
  if (inventory) {
    first = kind == Pending::On ? itemAt(inventory, inventorySlot)
                                : const_cast<void *>(offhandItem(player));
    second = kind == Pending::On
                 ? (destSlot >= 0 ? itemAt(inventory, destSlot)
                                  : const_cast<void *>(offhandItem(player)))
                 : itemAt(inventory, inventorySlot);
  }
  uint8_t firstTag = 0xFF;
  uint8_t secondTag = 0xFF;
  int32_t firstNet = 0;
  int32_t secondNet = 0;
  if (first && second) {
    aimbot::mem::read(reinterpret_cast<uintptr_t>(first) + kItemStackNetIdTag,
                      firstTag);
    aimbot::mem::read(reinterpret_cast<uintptr_t>(second) + kItemStackNetIdTag,
                      secondTag);
    aimbot::mem::read(reinterpret_cast<uintptr_t>(first) + kItemStackNetId,
                      firstNet);
    aimbot::mem::read(reinterpret_cast<uintptr_t>(second) + kItemStackNetId,
                      secondNet);
  }
  const ServerStack *sourceSnap = nullptr;
  const ServerStack *destSnap = nullptr;
  if (kind == Pending::On && inventorySlot >= 0 &&
      inventorySlot < static_cast<int>(g_serverInv.size())) {
    sourceSnap = &g_serverInv[inventorySlot];
    destSnap = &g_serverOffhand;
  } else if (kind == Pending::Off) {
    sourceSnap = &g_serverOffhand;
    if (inventorySlot >= 0 &&
        inventorySlot < static_cast<int>(g_serverInv.size())) {
      destSnap = &g_serverInv[inventorySlot];
    }
  }
  int32_t localFirstNet = 0;
  int32_t localSecondNet = 0;
  const bool localFirstHasNet =
      first && serverStackId(first, localFirstNet) && localFirstNet > 0;
  const bool localSecondHasNet =
      second && serverStackId(second, localSecondNet) && localSecondNet > 0;
  // The packet snapshot carries the server's current stack ids; local
  // ItemStack net ids go stale after every accepted swap. Always prefer the
  // snapshot, exactly like the userscript's wire.slots/offhand.
  if (sourceSnap && sourceSnap->present && sourceSnap->netId > 0) {
    firstNet = sourceSnap->netId;
  } else if (localFirstHasNet) {
    firstNet = localFirstNet;
  }
  if (destSnap && destSnap->present && destSnap->netId > 0) {
    secondNet = destSnap->netId;
  } else if (localSecondHasNet) {
    secondNet = localSecondNet;
  }
  diagLog(kTag,
          "begin net: first local=%d snapshot=%d chosen=%d second local=%d "
          "snapshot=%d chosen=%d",
          localFirstHasNet ? localFirstNet : 0,
          sourceSnap && sourceSnap->present ? sourceSnap->netId : 0, firstNet,
          localSecondHasNet ? localSecondNet : 0,
          destSnap && destSnap->present ? destSnap->netId : 0, secondNet);
  if (packetOnly && firstNet <= 0) {
    diagLog(kTag, "begin: direct source has no server stack id");
    return false;
  }
  diagLog(kTag,
          "begin: kind=%d slot=%d first=%p c=%d tag=%u net=%d second=%p c=%d "
          "tag=%u net=%d snapshot=%d/%d",
          static_cast<int>(kind), inventorySlot, first, stackCount(first),
          static_cast<unsigned>(firstTag), firstNet, second, stackCount(second),
          static_cast<unsigned>(secondTag), secondNet,
          sourceSnap && sourceSnap->present ? 1 : 0,
          destSnap && destSnap->present ? 1 : 0);
  const bool firstUsable = (sourceSnap && sourceSnap->present) ||
                           stackCount(first) > 0 || hasServerStack(first) ||
                           firstNet > 0;
  const bool secondUsable = (destSnap && destSnap->present) ||
                            stackCount(second) > 0 || hasServerStack(second);
  if (!firstUsable && !secondUsable) {
    diagLog(kTag, "begin: both stacks empty (no count, no server id)");
    return false;
  }
  if (!firstUsable) {
    diagLog(kTag, "begin: source has no server stack id");
    return false;
  }
  void *client = ClientBridge::instance().getClientInstance();
  uintptr_t playerVtable = 0;
  if (!aimbot::mem::read(reinterpret_cast<uintptr_t>(player), playerVtable)) {
    diagLog(kTag, "begin: player vtable unreadable");
    return false;
  }
  const uintptr_t base = aimbot::mem::gameBase(
      reinterpret_cast<const void *>(playerVtable));
  if (!base) {
    diagLog(kTag, "begin: base unavailable vt=%p",
            reinterpret_cast<void *>(playerVtable));
    return false;
  }
  void *sender = findPacketSender(client, base);
  if (!sender) {
    // The sender is captured from live traffic by the Loopback hooks. If it
    // has not been seen yet, defer the open and try the request later instead
    // of surfacing "container unavailable".
    diagLog(kTag, "begin: packet sender not cached yet client=%p base=%p",
            client, reinterpret_cast<void *>(base));
  }

  PendingSwap task{};
  task.active = true;
  task.kind = kind;
  task.player = player;
  task.inventory = inventory;
  task.sourceSlot = inventorySlot;
  task.destSlot = destSlot;
  task.rescanAfterAck = kind == Pending::On;
  // The userscript silently opens the player inventory before sending the
  // direct swap; servers ignore ItemStackRequest with no inventory window.
  task.ownsScreen = sender != nullptr;
  task.packetOnly = packetOnly;
  task.request = allocateRequestId();
  if (kind == Pending::On) {
    uint8_t container = kContainerHotbar;
    uint8_t requestSlot = 0;
    combinedSlotInfo(inventorySlot, container, requestSlot);
    task.firstContainer = container;
    task.firstRequestSlot = requestSlot;
    if (destSlot >= 0) {
      combinedSlotInfo(destSlot, container, requestSlot);
      task.secondContainer = container;
      task.secondRequestSlot = requestSlot;
    } else {
      task.secondContainer = kContainerOffhand;
      task.secondRequestSlot = kOffhandRequestSlot;
    }
  } else {
    task.firstContainer = kContainerOffhand;
    task.firstRequestSlot = kOffhandRequestSlot;
    uint8_t container = kContainerHotbar;
    uint8_t requestSlot = 0;
    combinedSlotInfo(inventorySlot, container, requestSlot);
    task.secondContainer = container;
    task.secondRequestSlot = requestSlot;
  }
  task.firstNet = firstNet;
  task.secondNet = secondNet;
  if (!packetOnly &&
      (!snapshotStack(first, task.firstBefore) ||
       !snapshotStack(second, task.secondBefore))) {
    diagLog(kTag, "begin: snapshot failed first=%p second=%p", first, second);
    return false;
  }
  task.firstCount = stackCount(first);
  task.secondCount = stackCount(second);
  if (sourceSnap && sourceSnap->present && sourceSnap->count > 0) {
    task.firstCount = sourceSnap->count;
  }
  if (destSnap && destSnap->present && destSnap->count > 0) {
    task.secondCount = destSnap->count;
  }
  task.secondOccupiedBefore = task.secondNet > 0 || task.secondCount > 0;
  task.started = nowMs();
  task.begunAt = task.started;
  task.settleSince = task.started;

  g_pending = task;
  g_manualOpenUntil = 0;
  g_session = InventorySession{};
  g_session.player = player;
  g_session.sender = sender;
  g_session.base = base;
  g_session.open = task.ownsScreen;
  g_session.visibleScreen = task.ownsScreen && !packetOnly;
  g_session.acknowledged = false;
  g_session.closeAckPending = false;
  g_session.lateUntil = 0;
  g_session.touched = task.started;
  g_session.openSnapshotSeq = g_snapshotSequence;
  if (task.ownsScreen) {
    armSprintHoldLocked(player);
    if (!openHiddenInventory(player, base, sender)) {
      diagLog(kTag, "begin: hidden open send failed");
      disarmSprintHoldLocked("open send failed");
      g_session = InventorySession{};
      g_pending = PendingSwap{};
      return false;
    }
  } else {
    g_session.open = false;
    diagLog(kTag, "begin: no packet sender, direct request without open");
  }
  diagLog(kTag, "pending swap kind=%d slot=%d req=%d", static_cast<int>(kind),
          inventorySlot, task.request);
  return true;
}


// Start a hidden inventory session whose only job is to refresh the server
// snapshot and then let resolveScanLocked() build the swap. Used when the
// first scan misses (fresh relog) so the feature repairs itself.
bool beginScanRefresh(void *player, void *inventory) {
  if (!player) return false;
  if (g_pending.active || g_session.open || g_session.closeAckPending ||
      nowMs() < g_session.lateUntil) {
    return false;
  }
  void *client = ClientBridge::instance().getClientInstance();
  uintptr_t playerVtable = 0;
  if (!aimbot::mem::read(reinterpret_cast<uintptr_t>(player), playerVtable)) {
    return false;
  }
  const uintptr_t base = aimbot::mem::gameBase(
      reinterpret_cast<const void *>(playerVtable));
  if (!base) return false;
  void *sender = findPacketSender(client, base);
  if (!sender) {
    diagLog(kTag, "scan refresh: packet sender not cached yet");
    return false;
  }

  PendingSwap task{};
  task.active = true;
  task.kind = Pending::On;
  task.player = player;
  task.inventory = inventory;
  task.sourceSlot = -1;
  task.destSlot = -2;
  task.packetOnly = true;
  task.scanOnly = true;
  task.ownsScreen = true;
  task.request = allocateRequestId();
  task.started = nowMs();
  task.begunAt = task.started;
  task.settleSince = task.started;

  g_pending = task;
  g_manualOpenUntil = 0;
  g_session = InventorySession{};
  g_session.player = player;
  g_session.sender = sender;
  g_session.base = base;
  g_session.open = true;
  g_session.acknowledged = false;
  g_session.closeAckPending = false;
  g_session.lateUntil = 0;
  g_session.touched = task.started;
  g_session.openSnapshotSeq = g_snapshotSequence;
  armSprintHoldLocked(player);
  if (!openHiddenInventory(player, base, sender)) {
    diagLog(kTag, "scan refresh: hidden open send failed");
    disarmSprintHoldLocked("scan open send failed");
    g_session = InventorySession{};
    g_pending = PendingSwap{};
    return false;
  }
  diagLog(kTag, "pending scan refresh req=%d", task.request);
  return true;
}

bool rawSwapStacks(void *a, void *b) {
  if (!a || !b || a == b) return false;
  unsigned char left[kItemStackSize]{};
  unsigned char right[kItemStackSize]{};
  if (!aimbot::mem::read(reinterpret_cast<uintptr_t>(a), left,
                         sizeof(left)) ||
      !aimbot::mem::read(reinterpret_cast<uintptr_t>(b), right,
                         sizeof(right))) {
    return false;
  }
  return aimbot::mem::write(reinterpret_cast<uintptr_t>(a), right,
                            sizeof(right)) &&
         aimbot::mem::write(reinterpret_cast<uintptr_t>(b), left,
                            sizeof(left));
}

void notifyOffhand(void *player) {
  const uintptr_t fn = virtualFunction(player, kSetOffhandSlotVtableIndex);
  const void *hand = offhandItem(player);
  if (!fn || !hand) return;
  // setOffhandSlot копирует текущий hand stack сам в себя и, если игра
  // поддерживает транзакцию, отправляет обновление; raw-swap уже изменил
  // клиентский контейнер, поэтому визуально операция не зависит от ответа.
  reinterpret_cast<ActorOffhandFn>(fn)(player, hand);
}

} // namespace

extern "C" void inventoryOpenHandleDetour(void *self, void *networkIdentifier,
                                           void *netEventCallback,
                                           void **packet) {
  bool drop = false;
  {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    drop = suppressIncomingOpen(packet ? *packet : nullptr);
  }
  if (!drop && g_openHandlerOriginal) {
    g_openHandlerOriginal(self, networkIdentifier, netEventCallback, packet);
  }
  restoreSprintHoldAfterPacket("open packet");
}

extern "C" void inventoryCloseHandleDetour(void *self, void *networkIdentifier,
                                            void *netEventCallback,
                                            void **packet) {
  bool drop = false;
  {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    drop = suppressIncomingClose(packet ? *packet : nullptr);
  }
  if (!drop && g_closeHandlerOriginal) {
    g_closeHandlerOriginal(self, networkIdentifier, netEventCallback, packet);
  }
  restoreSprintHoldAfterPacket("close packet");
}

extern "C" void inventoryResponseHandleDetour(void *self,
                                               void *networkIdentifier,
                                               void *netEventCallback,
                                               void **packet) {
  bool drop = false;
  {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    drop = suppressIncomingResponse(packet ? *packet : nullptr);
  }
  if (!drop && g_responseHandlerOriginal) {
    g_responseHandlerOriginal(self, networkIdentifier, netEventCallback,
                              packet);
  }
  restoreSprintHoldAfterPacket("response packet");
}

void noteNativeOutgoing(void *packet) {
  if (!packet) return;
  uintptr_t vtable = 0;
  uintptr_t getId = 0;
  if (!aimbot::mem::read(reinterpret_cast<uintptr_t>(packet), vtable) ||
      !aimbot::mem::read(vtable + 2 * sizeof(uintptr_t), getId) ||
      !aimbot::mem::isGameAddress(reinterpret_cast<void *>(getId))) {
    return;
  }
  const int id = reinterpret_cast<GetPacketIdFn>(getId)(packet);
  if (id == 0x93) {
    uintptr_t dataBegin = 0;
    aimbot::mem::read(reinterpret_cast<uintptr_t>(packet) + 0x30, dataBegin);
    if (dataBegin) {
      int32_t requestId = 0;
      if (aimbot::mem::read(dataBegin + 0x08, requestId)) {
        diagLog(kTag, "out93 id=%d", requestId);
      }
    }
    return;
  }
  uint8_t action = 0;
  if (id == 0x21) {
    aimbot::mem::read(reinterpret_cast<uintptr_t>(packet) + 0x30, action);
    if (action != kPlayerActionOpenInventory) return;
    {
      std::lock_guard<std::recursive_mutex> lock(g_mutex);
      const int64_t now = nowMs();
      const bool owned = g_session.open || g_session.closeAckPending ||
                         now < g_session.lateUntil || g_pending.active;
      if (owned) {
        // The user pressed the inventory key. Drop the hidden holder and any
        // standing close guard so their own ContainerOpen is delivered to the
        // native UI and is never mistaken for a delayed hidden open.
        diagLog(kTag, "native open releases owned hidden state");
        // The user opened their own screen; vanilla owns any sprint stop now.
        disarmSprintHoldLocked("native inventory open");
        if (g_session.open) releaseSessionLocked();
        if (g_pending.active) {
          g_pending.cancelled = true;
          g_pending.ownsScreen = false;
          if (!g_pending.submitted) g_pending.response = 255;
        }
        g_session = InventorySession{};
      }
      // Mark the next ContainerOpen as user-owned. Even if the outgoing hook
      // raced with a hidden session, suppressIncomingOpen will forward the
      // real inventory window instead of closing it.
      g_manualOpenUntil = now + kManualOpenWindowMs;
      g_closeReplies.clear();
    }
    int64_t target = 0;
    aimbot::mem::read(reinterpret_cast<uintptr_t>(packet) + 0x38, target);
    unsigned char raw[0x48]{};
    aimbot::mem::read(reinterpret_cast<uintptr_t>(packet), raw, sizeof(raw));
    diagLog(kTag,
            "native open action=%u target=%lld bytes30=%02x%02x%02x%02x%02x%02x "
            "%02x%02x %02x%02x%02x%02x%02x%02x%02x%02x",
            static_cast<unsigned>(action), static_cast<long long>(target),
            raw[0x30], raw[0x31], raw[0x32], raw[0x33], raw[0x34], raw[0x35],
            raw[0x36], raw[0x37], raw[0x38], raw[0x39], raw[0x3a], raw[0x3b],
            raw[0x3c], raw[0x3d], raw[0x3e], raw[0x3f]);
  } else if (id != 0x2f) {
    return;
  }
  std::lock_guard<std::recursive_mutex> lock(g_mutex);
  const bool owned = g_session.open || g_session.closeAckPending ||
                     nowMs() < g_session.lateUntil;
  if (!owned && id != 0x2f) return;
  if (owned) {
    diagLog(kTag, "native screen packet id=0x%x released hidden session", id);
    if (id == 0x21 && g_session.open) releaseSessionLocked();
    if (g_pending.active && !g_pending.submitted) g_pending.response = 255;
    if (g_pending.active) {
      g_pending.cancelled = true;
      g_pending.ownsScreen = false;
    }
  }
  if (id == 0x2f) {
    g_session = InventorySession{};
    g_manualOpenUntil = 0;
    g_closeReplies.clear();
  }
}

extern "C" void inventorySendDetour(void *self, void *packet) {
  if (self) g_lastSender.store(reinterpret_cast<uintptr_t>(self),
                               std::memory_order_release);
  if (!g_ownPacket) noteNativeOutgoing(packet);
  if (g_sendOriginal) g_sendOriginal(self, packet);
}

extern "C" void inventorySendToDetour(void *self, void *networkIdentifier,
                                      uint8_t broadcast, void *packet) {
  if (self) g_lastSender.store(reinterpret_cast<uintptr_t>(self),
                               std::memory_order_release);
  if (!g_ownPacket) noteNativeOutgoing(packet);
  if (g_sendToOriginal) {
    reinterpret_cast<LoopbackSendToFn>(g_sendToOriginal)(
        self, networkIdentifier, broadcast, packet);
  }
}

extern "C" void inventorySendToServerDetour(void *self, void *packet) {
  if (self) g_lastSender.store(reinterpret_cast<uintptr_t>(self),
                               std::memory_order_release);
  if (!g_ownPacket) noteNativeOutgoing(packet);
  if (g_sendToServerOriginal) g_sendToServerOriginal(self, packet);
}

extern "C" void inventoryRegistryHandleDetour(void *self,
                                              void *networkIdentifier,
                                              void *netEventCallback,
                                              void **packet) {
  if (packet && *packet) parseItemRegistry(*packet);
  if (g_registryHandlerOriginal) {
    g_registryHandlerOriginal(self, networkIdentifier, netEventCallback,
                              packet);
  }
}

extern "C" {
using InventoryHandleFn = void (*)(void *, void *, void *, void **);
InventoryHandleFn g_probeOriginals[8]{};
void probeHandle(int idx, void *self, void *networkIdentifier,
                 void *netEventCallback, void **packet) {
  void *pkt = packet ? *packet : nullptr;
  if (pkt) {
    uintptr_t vtable = 0;
    uintptr_t getId = 0;
    if (aimbot::mem::read(reinterpret_cast<uintptr_t>(pkt), vtable) &&
        aimbot::mem::read(vtable + 2 * sizeof(uintptr_t), getId) &&
        aimbot::mem::isGameAddress(reinterpret_cast<void *>(getId))) {
      const int id = reinterpret_cast<GetPacketIdFn>(getId)(pkt);
      if (id == 0x31) {
        unsigned char buf[0xB0]{};
        aimbot::mem::read(reinterpret_cast<uintptr_t>(pkt), buf, sizeof(buf));
        const unsigned container = buf[0x30];
        const uintptr_t begin = *reinterpret_cast<uintptr_t *>(buf + 0x90);
        const uintptr_t end = *reinterpret_cast<uintptr_t *>(buf + 0x98);
        if (begin && end > begin && (end - begin) % 0x50 == 0) {
          const size_t count = (end - begin) / 0x50;
          std::lock_guard<std::recursive_mutex> lock(g_mutex);
          const uint64_t sequenceBefore = g_snapshotSequence;
          const auto copyDesc = [&](ServerStack &entry, uintptr_t descPtr,
                                    int localIndex, bool offhandSlot) {
            entry = ServerStack{};
            aimbot::mem::read(descPtr, entry.desc.data(), entry.desc.size());
            entry.count =
                *reinterpret_cast<uint16_t *>(entry.desc.data() + 0x10);
            entry.netId =
                *reinterpret_cast<int32_t *>(entry.desc.data() + 0x18);
            entry.holder = *reinterpret_cast<uintptr_t *>(
                entry.desc.data() + kItemStackItem);
            entry.name = gameecs::descriptorItemName(descPtr);
            entry.userData = descriptorUserData(descPtr);
            entry.displayName = nbtDisplayName(entry.userData);
            if (entry.name.empty()) {
              void *lp = ClientBridge::instance().getLocalPlayer();
              void *inv = lp ? playerInventory(lp) : nullptr;
              void *local = nullptr;
              if (offhandSlot) {
                local = lp ? const_cast<void *>(offhandItem(lp)) : nullptr;
              } else if (inv && localIndex >= 0) {
                local = itemAt(inv, localIndex);
              }
              if (local) entry.name = itemIdentifier(local);
            }
            entry.present = entry.count > 0 || entry.netId > 0;
          };
          const auto fillRange = [&](int baseSlot, size_t n) {
            for (size_t i = 0; i < n; ++i) {
              const int slot = baseSlot + static_cast<int>(i);
              if (slot < 0 || slot >= static_cast<int>(g_serverInv.size())) {
                break;
              }
              ServerStack &entry = g_serverInv[slot];
              copyDesc(entry, begin + i * 0x50, slot, false);
              g_invSlotSnapshotSeq[slot] = g_snapshotSequence;
              if (entry.present) {
                diagLog(kTag,
                        "desc inv slot=%d count=%d net=%d name=%s custom=%s "
                        "holder=%llx",
                        slot, entry.count, entry.netId, entry.name.c_str(),
                        entry.displayName.c_str(),
                        static_cast<unsigned long long>(entry.holder));
              }
            }
          };
          if (container == 0 && count == 36) {
            ++g_snapshotSequence;
            for (auto &entry : g_serverInv) entry = ServerStack{};
            g_invSlotSnapshotSeq.fill(g_snapshotSequence);
            fillRange(0, 36);
          } else if (container == 0 && count == 9) {
            ++g_snapshotSequence;
            for (int i = 0; i < 9; ++i) {
              g_serverInv[i] = ServerStack{};
              g_invSlotSnapshotSeq[i] = g_snapshotSequence;
            }
            fillRange(0, 9);
          } else if (container == 0 && count == 27) {
            ++g_snapshotSequence;
            for (int i = 9; i < 36; ++i) {
              g_serverInv[i] = ServerStack{};
              g_invSlotSnapshotSeq[i] = g_snapshotSequence;
            }
            fillRange(9, 27);
          } else if (container == 28) {
            ++g_snapshotSequence;
            for (int i = 0; i < 9; ++i) {
              g_serverInv[i] = ServerStack{};
              g_invSlotSnapshotSeq[i] = g_snapshotSequence;
            }
            fillRange(0, count);
          } else if (container == 29) {
            ++g_snapshotSequence;
            for (int i = 9; i < 36; ++i) {
              g_serverInv[i] = ServerStack{};
              g_invSlotSnapshotSeq[i] = g_snapshotSequence;
            }
            fillRange(9, count);
          } else if (container == 34 || container == 119) {
            ++g_snapshotSequence;
            copyDesc(g_serverOffhand, begin, -1, true);
            g_offhandSnapshotSeq = g_snapshotSequence;
            if (g_serverOffhand.present) {
              diagLog(kTag,
                      "desc offhand count=%d net=%d name=%s custom=%s "
                      "holder=%llx",
                      g_serverOffhand.count, g_serverOffhand.netId,
                      g_serverOffhand.name.c_str(),
                      g_serverOffhand.displayName.c_str(),
                      static_cast<unsigned long long>(g_serverOffhand.holder));
            }
          } else {
            diagLog(kTag, "desc cont=%u count=%zu unhandled", container,
                    count);
          }
          const bool snapshotUpdated = g_snapshotSequence != sequenceBefore;
          if (snapshotUpdated && g_pending.active && !g_pending.submitted &&
              g_pending.packetOnly &&
              g_gameThread != std::thread::id{} &&
              std::this_thread::get_id() == g_gameThread) {
            // The required fresh snapshot just landed in this handler. Submit
            // now instead of waiting for the next ClientInstance::update.
            advanceHiddenSession();
          }
        }
      } else if (id == 0x32) {
        unsigned char buf[0xC0]{};
        aimbot::mem::read(reinterpret_cast<uintptr_t>(pkt), buf, sizeof(buf));
        const uint32_t slotContainer =
            *reinterpret_cast<uint32_t *>(buf + 0x30);
        const uint32_t slotIndex =
            *reinterpret_cast<uint32_t *>(buf + 0x34);
        diagLog(kTag,
                "probe idx=%d id=0x32 cont=%u slot=%u q38=%llx q40=%llx "
                "q48=%llx q50=%llx q58=%llx q60=%llx q68=%llx",
                idx, slotContainer, slotIndex,
                static_cast<unsigned long long>(
                    *reinterpret_cast<uint64_t *>(buf + 0x38)),
                static_cast<unsigned long long>(
                    *reinterpret_cast<uint64_t *>(buf + 0x40)),
                static_cast<unsigned long long>(
                    *reinterpret_cast<uint64_t *>(buf + 0x48)),
                static_cast<unsigned long long>(
                    *reinterpret_cast<uint64_t *>(buf + 0x50)),
                static_cast<unsigned long long>(
                    *reinterpret_cast<uint64_t *>(buf + 0x58)),
                static_cast<unsigned long long>(
                    *reinterpret_cast<uint64_t *>(buf + 0x60)),
                static_cast<unsigned long long>(
                    *reinterpret_cast<uint64_t *>(buf + 0x68)));
        // The 0x32 payload layout is not verified yet: parsing it as a
        // descriptor wrote garbage counts into g_serverInv and broke slot
        // restore. Keep the probe above and do not mutate the snapshot until
        // the real ItemStack offset is known.
      }
    }
  }
  if (g_probeOriginals[idx]) {
    g_probeOriginals[idx](self, networkIdentifier, netEventCallback, packet);
  }
  restoreSprintHoldAfterPacket("probe packet");
}
void inventoryProbe0(void *s, void *n, void *c, void **p) { probeHandle(0, s, n, c, p); }
void inventoryProbe1(void *s, void *n, void *c, void **p) { probeHandle(1, s, n, c, p); }
void inventoryProbe2(void *s, void *n, void *c, void **p) { probeHandle(2, s, n, c, p); }
void inventoryProbe3(void *s, void *n, void *c, void **p) { probeHandle(3, s, n, c, p); }
void inventoryProbe4(void *s, void *n, void *c, void **p) { probeHandle(4, s, n, c, p); }
void inventoryProbe5(void *s, void *n, void *c, void **p) { probeHandle(5, s, n, c, p); }
void inventoryProbe6(void *s, void *n, void *c, void **p) { probeHandle(6, s, n, c, p); }
void inventoryProbe7(void *s, void *n, void *c, void **p) { probeHandle(7, s, n, c, p); }
} // extern "C"

void InventorySwap::installPacketHooks(uintptr_t libStart) {
  std::lock_guard<std::recursive_mutex> lock(g_mutex);
  if (g_hooksInstalled) return;
  if (!libStart || !aimbot::mem::isGameAddress(
                       reinterpret_cast<void *>(libStart + kContainerOpenHandle))) {
    diagLog(kTag, "packet hooks: invalid base %p",
            reinterpret_cast<void *>(libStart));
    return;
  }
  uint32_t prologue = 0;
  aimbot::mem::read(libStart + kContainerOpenHandle, prologue);
  if (prologue != 0xf9400048u) {
    diagLog(kTag, "packet hooks: open prologue mismatch 0x%08x", prologue);
  }
  bool allOk = true;
  const auto install = [&](uintptr_t offset, void *detour, void **original,
                           const char *name) {
    const int result =
        pl::memory::hook(reinterpret_cast<void *>(libStart + offset), detour,
                         original);
    diagLog(kTag, "hook %s target=%p result=%d", name,
            reinterpret_cast<void *>(libStart + offset), result);
    if (result != 0) allOk = false;
  };
  install(kContainerOpenHandle, reinterpret_cast<void *>(&inventoryOpenHandleDetour),
          reinterpret_cast<void **>(&g_openHandlerOriginal), "open");
  install(kContainerCloseHandle, reinterpret_cast<void *>(&inventoryCloseHandleDetour),
          reinterpret_cast<void **>(&g_closeHandlerOriginal), "close");
  install(kItemStackResponseHandle,
          reinterpret_cast<void *>(&inventoryResponseHandleDetour),
          reinterpret_cast<void **>(&g_responseHandlerOriginal), "response");
  {
    uint32_t registryPrologue = 0;
    if (aimbot::mem::read(libStart + kItemRegistryHandle, registryPrologue) &&
        registryPrologue == 0xf9400048u) {
      const int result = pl::memory::hook(
          reinterpret_cast<void *>(libStart + kItemRegistryHandle),
          reinterpret_cast<void *>(&inventoryRegistryHandleDetour),
          reinterpret_cast<void **>(&g_registryHandlerOriginal));
      diagLog(kTag, "hook registry target=%p result=%d",
              reinterpret_cast<void *>(libStart + kItemRegistryHandle),
              result);
    } else {
      diagLog(kTag, "hook registry skipped prologue=0x%08x",
              registryPrologue);
    }
  }
  install(kLoopbackSend, reinterpret_cast<void *>(&inventorySendDetour),
          reinterpret_cast<void **>(&g_sendOriginal), "send");
  install(kLoopbackSendTo, reinterpret_cast<void *>(&inventorySendToDetour),
          reinterpret_cast<void **>(&g_sendToOriginal), "sendTo");
  install(kLoopbackSendToServer,
          reinterpret_cast<void *>(&inventorySendToServerDetour),
          reinterpret_cast<void **>(&g_sendToServerOriginal), "sendToServer");
  {
    constexpr uintptr_t kProbeOffsets[8] = {0xcc52390, 0xcc52460, 0xcc524c8,
                                            0xcc52530, 0xcc52598, 0xcc52600,
                                            0xcc52668, 0xcc526d0};
    void *probeDetours[8] = {
        reinterpret_cast<void *>(&inventoryProbe0),
        reinterpret_cast<void *>(&inventoryProbe1),
        reinterpret_cast<void *>(&inventoryProbe2),
        reinterpret_cast<void *>(&inventoryProbe3),
        reinterpret_cast<void *>(&inventoryProbe4),
        reinterpret_cast<void *>(&inventoryProbe5),
        reinterpret_cast<void *>(&inventoryProbe6),
        reinterpret_cast<void *>(&inventoryProbe7)};
    for (int i = 0; i < 8; ++i) {
      const int result =
          pl::memory::hook(reinterpret_cast<void *>(libStart + kProbeOffsets[i]),
                           probeDetours[i],
                           reinterpret_cast<void **>(&g_probeOriginals[i]));
      diagLog(kTag, "hook probe%d target=%p result=%d", i,
              reinterpret_cast<void *>(libStart + kProbeOffsets[i]), result);
    }
  }
  g_hooksInstalled = allOk;
  g_hooksReady = allOk;
  diagLog(kTag, "packet hooks installed=%d", allOk ? 1 : 0);
}

InventorySwap &InventorySwap::instance() {
  static InventorySwap instance;
  return instance;
}

void InventorySwap::reset() {
  std::lock_guard<std::recursive_mutex> lock(g_mutex);
  restoreSprintHoldLocked("reset");
  disarmSprintHoldLocked("module reset");
  g_action.store(static_cast<int>(Pending::None), std::memory_order_relaxed);
  if (g_pending.active && g_pending.submitted) {
    retireRequest(g_pending.request, nowMs());
  }
  if (g_pending.active) cancelPendingLocked();
  if (g_session.open) releaseSessionLocked();
  g_session = InventorySession{};
  g_pending = PendingSwap{};
  g_closeReplies.clear();
  g_manualOpenUntil = 0;
  g_lastResult.store(0, std::memory_order_relaxed);
  g_status.store(0, std::memory_order_relaxed);
  g_originalSlot.store(-1, std::memory_order_relaxed);
  g_armed.store(false, std::memory_order_relaxed);
}

void InventorySwap::setItemNames(const std::string &itemA,
                                const std::string &itemB) {
  std::lock_guard<std::recursive_mutex> lock(g_mutex);
  g_itemA = itemA;
  g_itemB = itemB;
  diagLog(kTag, "items configured: A=\"%s\" B=\"%s\"", g_itemA.c_str(),
          g_itemB.c_str());
}

void InventorySwap::request(bool enabled) {
  diagLog(kTag, "request: enabled=%d previous_status=%d original_slot=%d",
          enabled ? 1 : 0, g_status.load(std::memory_order_relaxed),
          g_originalSlot.load(std::memory_order_relaxed));
  g_status.store(enabled ? 1 : 0, std::memory_order_relaxed);
  g_action.store(static_cast<int>(enabled ? Pending::On : Pending::Off),
                 std::memory_order_release);
}

void InventorySwap::update() {
  advanceHiddenSession();
  std::lock_guard<std::recursive_mutex> lock(g_mutex);
  if (g_gameThread == std::thread::id{}) {
    g_gameThread = std::this_thread::get_id();
  }
  if (g_pending.active || g_session.open || g_session.closeAckPending ||
      nowMs() < g_session.lateUntil) {
    return;
  }
  const Pending pending = static_cast<Pending>(g_action.exchange(
      static_cast<int>(Pending::None), std::memory_order_acq_rel));
  if (pending == Pending::None) return;

  void *player = ClientBridge::instance().getLocalPlayer();
  if (!player) {
    setError(-3);
    g_originalSlot.store(-1, std::memory_order_relaxed);
    return;
  }
  void *inventory = playerInventory(player);
  if (!inventory) {
    // Server-authoritative worlds can hide the local Inventory object; the
    // userscript still moves items from the packet snapshot alone.
    diagLog(kTag, "no local inventory, packet-only mode player=%p", player);
  }
  const void *hand = offhandItem(player);

  if (pending == Pending::On) {
    if (g_itemA.empty() && g_itemB.empty()) {
      diagLog(kTag, "scan: no item names configured");
      setError(-1);
      return;
    }
    int source = -1;
    std::string targetSide;
    if (!findConfiguredSourceLocked(player, inventory, source, targetSide)) {
      // The snapshot can be empty right after a relog, or still point at the
      // old slot after the player rearranged the inventory. Open the hidden
      // window and rescan once the server mirrors the fresh content instead of
      // failing and making the user open the inventory manually.
      diagLog(kTag, "scan: refreshing hidden inventory before swap");
      if (!beginScanRefresh(player, inventory)) {
        diagLog(kTag, "scan refresh: could not start session");
        setError(-2);
      }
      return;
    }
    g_pendingSide = targetSide;
    const int32_t srcNet =
        source >= 0 && source < static_cast<int>(g_serverInv.size()) &&
                g_serverInv[source].present
            ? g_serverInv[source].netId
            : 0;
    diagLog(kTag, "scan: selected slot=%d side=%s net=%d dest=offhand", source,
            targetSide.c_str(), srcNet);
    if (!beginPendingSwap(player, inventory, source, Pending::On, -2)) {
      diagLog(kTag, "begin swap on failed slot=%d dest=offhand; refreshing",
              source);
      if (!beginScanRefresh(player, inventory)) {
        diagLog(kTag, "begin swap refresh could not start");
        setError(-2);
      }
    }
    return;
  }

  int original = g_originalSlot.load(std::memory_order_relaxed);
  void *handTotem = const_cast<void *>(hand);
  const bool offhandHasTarget =
      (handTotem && isTotem(handTotem) &&
       (stackCount(handTotem) > 0 || hasServerStack(handTotem))) ||
      serverStackIsTotem(g_serverOffhand);
  if (!offhandHasTarget) {
    g_originalSlot.store(-1, std::memory_order_relaxed);
    g_lastResult.store(2, std::memory_order_relaxed);
    g_status.store(0, std::memory_order_relaxed);
    g_armed.store(false, std::memory_order_relaxed);
    return;
  }
  if (original < 0) {
    original = inventory ? findEmptySlot(inventory, -1)
                         : findEmptyServerSlot(-1);
  }
  if (original < 0) {
    setError(-2);
    return;
  }
  if (!beginPendingSwap(player, inventory, original, Pending::Off, -2)) {
    diagLog(kTag, "begin swap off failed slot=%d", original);
    setError(-2);
  }
}

int InventorySwap::status() const {
  return g_status.load(std::memory_order_acquire);
}

int InventorySwap::lastResult() const {
  return g_lastResult.load(std::memory_order_acquire);
}

} // namespace aimbot