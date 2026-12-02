#include "training.hpp"

#include <algorithm>

namespace slg {
namespace {

constexpr auto idleTimeout = std::chrono::minutes(5);
constexpr auto hold = std::chrono::seconds(12);
constexpr std::size_t capacity = 256;

}  // 匿名命名空间

void TrainingRooms::expireSessions(Clock::time_point now) {
    if (now < nextExpiry_) return;
    // 已有会话续期只会把到期时间后移，到达上次记录的最早时间才扫描。
    nextExpiry_ = Clock::time_point::max();
    std::erase_if(sessions_, [this, now](const auto& entry) {
        const auto expiresAt = entry.second.expiresAt;
        if (expiresAt <= now) return true;
        nextExpiry_ = std::min(nextExpiry_, expiresAt);
        return false;
    });
}

bool TrainingRooms::available(const std::string& account) {
    const std::lock_guard lock(mutex_);
    expireSessions(Clock::now());
    return sessions_.size() < capacity || sessions_.contains(account);
}

nlohmann::json TrainingRooms::update(const std::string& account, const nlohmann::json& request) {
    const std::lock_guard lock(mutex_);
    const auto now = Clock::now();
    expireSessions(now);
    auto session = sessions_.find(account);

    const bool leaving = request.contains("leave_seat");
    if (session == sessions_.end()) {
        if (leaving) return {{"result", 0}, {"left_room", true}};
        if (!World::requestsEntry(request)) return {{"result", static_cast<int>(World::Result::seat_lost)}};
        if (sessions_.size() >= capacity) return {{"result", static_cast<int>(World::Result::full)}};
        const auto expiresAt = now + idleTimeout;
        session = sessions_.emplace(account, Session{World(idleTimeout, 2, hold, "", true), expiresAt}).first;
        nextExpiry_ = std::min(nextExpiry_, expiresAt);
    }

    auto& [world, expiresAt] = session->second;
    const auto instance = request.find("known_instance");
    if (instance != request.end() && *instance != "" && !world.hasTrainingInstance(instance->get_ref<const std::string&>())) {
        return {{"result", static_cast<int>(World::Result::seat_lost)}};
    }
    expiresAt = now + idleTimeout;
    const auto result = world.update(account, request, true);
    if (leaving && result == World::Result::ok) {
        sessions_.erase(session);
        return {{"result", 0}, {"left_room", true}};
    }
    auto reply = world.read(account, request, result);
    world.clearChanges();
    return reply;
}

void World::runTrainingOpponent(Clock::time_point now) {
    if (trainingStep_ != TrainingStep::secure || now < nextTrainingAction_) return;
    nextTrainingAction_ = now + std::chrono::seconds(3);
    if (players_[1].marching) return;
    const auto& objective = tiles_[objectiveTile_ - 1];
    if (objective.owner == 2 || (objective.owner == 1 && trainingDefenseStarted_)) return;
    const auto& flank = *std::ranges::find_if(tiles_, [](const Tile& tile) { return tile.q == 1 && tile.r == 0; });
    const auto& target = flank.owner == 2 ? objective : flank;
    const bool counterattack = target.id == objectiveTile_ && objective.owner == 1;
    const auto troops = std::min(players_[1].reserves, counterattack ? 30u : target.id == objectiveTile_ ? 40u : 20u);
    if (troops < 20) return;
    // 对手先扩张到白石渡东侧，再用普通行军争夺据点。驻守和交锋由现有规则处理。
    placeOrder(1, {{"command_id", "training-" + std::to_string(nextRevision_)},
        {"target_tile_id", static_cast<unsigned>(target.id)}, {"troops", troops},
        {"continuous_battle", true}, {"troop_type", static_cast<unsigned>(battle::TroopType::spear)}}, now, true);
}

}  // slg 命名空间
