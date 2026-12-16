#include "AntiBot.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <string>
#include <unordered_map>

#include "Esp.hpp"
#include "GameEcs.hpp"

namespace aimbot {
namespace {

int64_t nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

bool isNameByte(unsigned char c) {
  return c >= 0x80 || std::isalnum(c) != 0;
}

std::string normalizedName(const std::string &name) {
  std::string out;
  out.reserve(name.size());
  bool lastSeparator = false;
  for (unsigned char c : name) {
    if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c + 32);
    if (isNameByte(c)) {
      out.push_back(static_cast<char>(c));
      lastSeparator = false;
    } else if (!out.empty() && !lastSeparator) {
      out.push_back('_');
      lastSeparator = true;
    }
  }
  while (!out.empty() && out.back() == '_') out.pop_back();
  return out;
}

bool containsToken(const std::string &name, const char *token) {
  const std::string needle(token);
  if (needle.empty() || needle.size() > name.size()) return false;
  size_t pos = 0;
  while ((pos = name.find(needle, pos)) != std::string::npos) {
    const bool leftOk =
        pos == 0 || !isNameByte(static_cast<unsigned char>(name[pos - 1]));
    const size_t end = pos + needle.size();
    const bool rightOk =
        end >= name.size() ||
        !isNameByte(static_cast<unsigned char>(name[end]));
    if (leftOk && rightOk) return true;
    ++pos;
  }
  return false;
}

bool suspiciousName(const std::string &name) {
  if (name.empty()) return false;

  static const char *const kTokens[] = {
      "bot",      "npc",      "dummy",     "guard",     "watchdog",
      "sentinel", "fakeplayer", "testbot", "antibot",   "aimbot",
      "npcbot",   "polarbot", "matrixbot", "grimbot",   "acbot",
      "citizen",
  };
  for (const char *token : kTokens) {
    if (containsToken(name, token)) return true;
  }

  const size_t bot = name.find("bot");
  if (bot != std::string::npos) {
    const size_t end = bot + 3;
    bool digitsAfter = end < name.size();
    for (size_t i = end; i < name.size() && digitsAfter; ++i) {
      if (!std::isdigit(static_cast<unsigned char>(name[i]))) digitsAfter = false;
    }
    bool digitsBefore = true;
    for (size_t i = 0; i < bot && digitsBefore; ++i) {
      if (!std::isdigit(static_cast<unsigned char>(name[i]))) digitsBefore = false;
    }
    if (digitsAfter || digitsBefore) return true;
  }

  return false;
}

} // namespace

AntiBot &AntiBot::instance() {
  static AntiBot instance;
  return instance;
}

void AntiBot::setEnabled(bool enabled) {
  mEnabled.store(enabled, std::memory_order_release);
  if (!enabled) reset();
}

bool AntiBot::isEnabled() const {
  return mEnabled.load(std::memory_order_acquire);
}

void AntiBot::reset() {
  std::lock_guard<std::mutex> lock(mMutex);
  mRecords.clear();
}

void AntiBot::update(const std::vector<void *> &actors, void *localPlayer) {
  if (!mEnabled.load(std::memory_order_acquire)) return;

  const int64_t now = nowMs();
  ClientBridge &bridge = ClientBridge::instance();

  struct Observation {
    void *actor = nullptr;
    std::string name;
    std::string profileName;
    bool hasGear = false;
    bool hasMoveInput = false;
    bool hasAttributes = false;
    bool hasEquipment = false;
  };
  std::vector<Observation> observations;
  observations.reserve(actors.size());

  std::unordered_map<std::string, int> nameCounts;
  for (void *actor : actors) {
    if (!actor || actor == localPlayer) continue;
    if (!bridge.isPlayer(actor)) continue;

    Observation observation;
    observation.actor = actor;
    observation.name = normalizedName(Esp::instance().getActorName(actor));
    observation.profileName =
        normalizedName(Esp::instance().getPlayerProfileName(actor));
    observation.hasMoveInput = gameecs::hasMoveInputComponent(actor);
    observation.hasAttributes = gameecs::hasAttributesComponent(actor);
    observation.hasEquipment = gameecs::hasEquipmentComponent(actor);
    const std::string held = gameecs::stackItemName(
        reinterpret_cast<uintptr_t>(gameecs::handItemStack(actor, 0)));
    observation.hasGear = gameecs::armorPieceCount(actor) > 0 || !held.empty();
    if (!observation.name.empty()) {
      ++nameCounts[observation.name];
    }
    observations.push_back(std::move(observation));
  }

  std::lock_guard<std::mutex> lock(mMutex);
  for (auto it = mRecords.begin(); it != mRecords.end();) {
    if (now - it->second.lastSeenMs > 10000) {
      it = mRecords.erase(it);
    } else {
      ++it;
    }
  }
  if (mRecords.size() > 2048) mRecords.clear();

  for (const Observation &observation : observations) {
    Record &record = mRecords[observation.actor];
    record.lastSeenMs = now;

    int score = 0;
    if (!observation.hasMoveInput) score += 3;
    if (!observation.hasAttributes) score += 2;
    if (!observation.hasEquipment) score += 1;
    if (observation.profileName.empty()) score += 2;

    const bool duplicate =
        !observation.name.empty() && nameCounts[observation.name] > 1;
    if (observation.name.empty() && !observation.hasGear) score += 2;
    if (duplicate && !observation.hasGear) score += 2;
    if (observation.name.empty() && !observation.hasGear &&
        !observation.hasMoveInput) {
      score += 2;
    }

    // Strong structural evidence only. Movement, idle time and player-list
    // membership are deliberately not used: NPCs can mimic them and real
    // players can stand still. A single missing component is common during
    // chunk transitions, so the structural threshold stays conservative.
    const bool explicitBot = suspiciousName(observation.name);
    record.bot = explicitBot || score >= 7;
  }
}

bool AntiBot::isBot(void *actor) const {
  if (!mEnabled.load(std::memory_order_acquire) || !actor) return false;
  std::lock_guard<std::mutex> lock(mMutex);
  const auto it = mRecords.find(actor);
  return it != mRecords.end() && it->second.bot;
}

} // namespace aimbot
