#pragma once

#include <cstdint>
#include <string>

namespace gameecs {

// Actor entity context layout (Bedrock 1.26.x):
//   Actor + 0x08: EntityContext
//     + 0x00: EntityRegistry* (unused)
//     + 0x08: entt::basic_registry<EntityId>*
//     + 0x10: EntityId (uint32, version in high bits)
constexpr uintptr_t kActorEntityContext = 0x08;
constexpr uintptr_t kEntityContextRegistry = 0x08;
constexpr uintptr_t kEntityContextEntity = 0x10;

bool registryForActor(void *actor, void **registry, uint32_t *entity);

bool hasOnGround(void *actor);
// ActorRuntimeID from RuntimeIDComponent. Needed by hidden inventory open.
bool runtimeId(void *actor, int64_t &out);
// Metadata presence: real players always carry movement, attributes and
// equipment components; server-side NPC/bot placeholders often do not.
bool hasMoveInputComponent(void *actor);
bool hasAttributesComponent(void *actor);
bool hasEquipmentComponent(void *actor);

struct MoveInputState {
  bool sneaking = false;
  bool sprinting = false;
  bool jumping = false;
};

bool readMoveInput(void *actor, MoveInputState &out);
bool setMoveSprinting(void *actor, bool value);
bool setMoveJumping(void *actor, bool value);

bool hasArmor(void *actor);
int armorPieceCount(void *actor);
std::uint32_t armorMaterialMask(void *actor);
float readHealth(void *actor);
std::string offhandItemName(void *actor);
// Безопасный способ чтения идентификатора из ItemStack, тот же что у ESP.
std::string stackItemName(uintptr_t stack);
// Идентификатор из сетевого ItemStack-дескриптора InventoryContent (0x50).
std::string descriptorItemName(uintptr_t descriptor);
// Основной контейнер руки/инвентаря из ActorEquipmentComponent::hand.
void *handItemContainer(void *actor);
// ItemStack* из hand-контейнера (0 — основная рука, 1 — offhand).
void *handItemStack(void *actor, int slot);
bool isInvisible(void *actor);
bool setSprintingFlag(void *actor, bool value);

} // namespace gameecs
