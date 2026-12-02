#include "world.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <iomanip>
#include <random>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace slg {
namespace {

using Json = nlohmann::json;
constexpr std::uint32_t defaultMarchTroops = 40;
constexpr unsigned int reinforcementsPerSecond = 5;
constexpr std::uint32_t grainUnit = 1000;
constexpr std::uint32_t grainCap = 500 * grainUnit;
constexpr std::uint32_t recruitCost = 30;
constexpr std::uint32_t recruitTroops = 20;
constexpr std::uint32_t farmCost = 45;
constexpr unsigned int battleRounds = 3;
constexpr auto roundDuration = std::chrono::seconds(6);
constexpr auto combatInterval = std::chrono::seconds(1);

std::int64_t projectedTime(std::chrono::steady_clock::time_point deadline,
                           std::chrono::steady_clock::time_point now, std::int64_t unixMs) {
    return unixMs + std::max<std::int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
}

// 实例变化会让客户端重新请求完整快照，并拒绝旧世界的行军重试。
std::string instanceId() {
    std::random_device random;
    std::ostringstream output;
    output << std::hex << std::setfill('0');
    for (int i = 0; i < 4; ++i) {
        output << std::setw(8) << static_cast<std::uint32_t>(random());
    }
    return output.str();
}

std::uint64_t syncRevisionOffset(const std::string& instance) {
    std::uint64_t offset = 0;
    std::from_chars(instance.data(), instance.data() + 15, offset, 16);
    return offset;
}

std::int64_t unixMilliseconds() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::uint64_t knownRevision(const Json& value) {
    // Protobuf JSON 以十进制字符串传输 uint64。
    if (const auto text = value.get_ptr<const std::string*>()) {
        std::uint64_t revision = 0;
        const char* end = text->data() + text->size();
        const auto [next, error] = std::from_chars(text->data(), end, revision);
        return error == std::errc{} && next == end ? revision : 0;
    }
    return value.is_number_unsigned() ? value.get<std::uint64_t>() : 0;
}

}  // 匿名命名空间

battle::Terrain World::Tile::terrain() const {
    // 从轴坐标推导地貌，扩图追加外环时已有据点的地貌保持一致。
    if (home != 0) return battle::Terrain::plains;
    const int east = 2 * q + r;
    if (std::abs(east) <= 1) return battle::Terrain::ford;
    if (east < 0 && r < 0) return battle::Terrain::highland;
    if (east > 0 && r > 0) return battle::Terrain::woods;
    return battle::Terrain::plains;
}

World::World(std::chrono::seconds seatIdleTimeout, int radius, std::chrono::seconds objectiveHold, std::string teamRoom, bool training)
    : instance_(instanceId()), matchId_(instance_), syncRevisionOffset_(syncRevisionOffset(instance_)), seatIdleTimeout_(seatIdleTimeout),
      radius_(radius), objectiveHold_(objectiveHold), teamRoom_(std::move(teamRoom)),
      trainingInstancePrefix_(training ? instance_ + ':' : std::string{}),
      trainingStep_(training ? TrainingStep::expand : TrainingStep::none),
      rematchReady_(teamRoom_.empty() ? 2 : maxPlayers), players_(rematchReady_.size()) {
    if (radius < 2 || radius > 7) throw std::invalid_argument("SLG_WORLD_RADIUS must be between 2 and 7");
    if (objectiveHold_ <= std::chrono::seconds::zero() || objectiveHold_ > std::chrono::hours(24)) {
        throw std::invalid_argument("SLG_WORLD_HOLD_SECONDS must be between 1 and 86400");
    }
    if (training) {
        instance_ = trainingInstancePrefix_ + std::to_string(matchNumber_);
        matchId_ = instance_;
    }
    // 保留原始 19 个地块的 ID，扩图时逐环追加，已有行军、战斗和存档仍使用原 ID。
    for (int ring = 2; ring <= radius; ++ring) {
        for (int r = -ring; r <= ring; ++r) {
            for (int q = -ring; q <= ring; ++q) {
                const auto distance = std::max({std::abs(q), std::abs(r), std::abs(q + r)});
                if (distance > ring || (ring > 2 && distance < ring)) continue;
                Tile tile{static_cast<int>(tiles_.size()) + 1, q, r};
                if (r == 0 && (q == -2 || q == 2)) tile.home = q == -2 ? 1 : 2;
                if (!teamRoom_.empty() && q == 0 && std::abs(r) == 2) tile.home = r == -2 ? 3 : 4;
                if (q == 0 && r == 0) objectiveTile_ = tile.id;
                tiles_.push_back(tile);
            }
        }
    }
}

bool World::isMutation(const Json& request) {
    return request.contains("order") || request.contains("rematch") || request.contains("leave_seat");
}

bool World::requestsEntry(const Json& request) {
    const auto instance = request.find("known_instance");
    return !isMutation(request) && (instance == request.end() || *instance == "");
}

World::Result World::update(const std::string& account, const Json& request, bool mayJoin) {
    const auto now = Clock::now();
    step(now);
    const auto order = request.find("order");
    const auto rematch = request.find("rematch");
    const auto leave = request.find("leave_seat");
    const auto known = request.find("known_instance");
    const bool sameInstance = known != request.end() && *known == instance_;
    const auto requestedAlliance = request.value("alliance", 0u);
    auto index = findPlayer(account);
    if (leave != request.end()) {
        const auto seat = knownRevision(*leave);
        if (seat == 0 || order != request.end() || rematch != request.end()) return Result::invalid_order;
        if (isTraining()) return sameInstance && players_[0].seat == seat ? Result::ok : Result::seat_lost;
        return leaveRoom(index, seat, now);
    }
    if (index < 0) {
        if (!requestsEntry(request)) return known != request.end() && *known != "" ? Result::seat_lost : Result::invalid_order;
        // 结算名单由原参战席位决定。读请求不得把旁观者加入已经判定胜负的对局。
        if (winner_ != 0) return Result::match_finished;
        if (!mayJoin) return Result::world_changed;
        index = join(account, now, isTraining() ? 1 : requestedAlliance);
        if (index < 0) return requestedAlliance != 0 && hasOpenSeat() ? Result::alliance_full : Result::full;
        if (isTraining()) join(account + "/opponent", now, 2);
    }
    players_[index].lastSeen = now;

    Result result = Result::ok;
    if (rematch != request.end()) {
        if (!sameInstance) result = Result::world_changed;
        else if (*rematch != true || order != request.end()) result = Result::invalid_order;
        else result = confirmRematch(index, now);
    } else if (order != request.end()) {
        result = known != request.end() && known->is_string() && !known->get_ref<const std::string&>().empty()
            ? placeOrder(index, *order, now, sameInstance) : Result::world_changed;
    }
    if (winner_ == 0) updateObjective(now);
    return result;
}

Json World::read(const std::string& account, const Json& request, std::optional<Result> result) const {
    const auto index = findPlayer(account);
    return reply(index, result.value_or(index >= 0 ? Result::ok : !requestsEntry(request) ? Result::seat_lost :
                 winner_ != 0 ? Result::match_finished : Result::full),
                 request, Clock::now());
}

bool World::hasPlayer(const std::string& account) const { return findPlayer(account) >= 0; }
bool World::hasOpenSeat() const { return findPlayer("") >= 0; }

void World::touch(const std::string& account) {
    if (const auto index = findPlayer(account); index >= 0) {
        players_[index].lastSeen = Clock::now();
    }
}

Json World::reply(int index, Result result, const Json& request, Clock::time_point now) const {
    const auto unixMs = unixMilliseconds();
    Json reply{{"result", static_cast<int>(result)}, {"server_time_ms", unixMs}};
    if (result == Result::ok && request.contains("leave_seat")) reply["left_room"] = true;
    if (index >= 0) {
        if (hasEconomy()) reply["economy"] = economySnapshot(index + 1, now);
        const bool sameInstance = request.contains("known_instance") && request["known_instance"] == instance_;
        const auto battleCursor = request.find("known_battle_id");
        const auto reportCursor = request.find("known_report_id");
        const bool incremental = battleCursor != request.end() || reportCursor != request.end();
        const auto firstPending = engagements_.empty() ? nextBattleId_ : engagements_.begin()->first;
        const auto reserves = winner_ == 0 ? reservesAt(players_[index], now) : players_[index].reserves;
        // 旧客户端用地图版本和补兵进度共同判断快照。超过补兵上限的变化均来自地图事件。
        // 重启会重新计算绝对到点时间，因此同步版本包含本进程标记；存档实例仍用于原指令重试。
        const auto layoutOffset = static_cast<std::uint64_t>(radius_ - 2) << 52;
        const auto mapRevision = revision_ + layoutOffset;
        const auto revision = syncRevisionOffset_ + (incremental ? mapRevision
            : mapRevision * (battle::maximumTroops + 1) + std::min(reserves, battle::maximumTroops));
        const auto tileRevision = tileRevision_ + layoutOffset;
        const auto knownTiles = request.find("known_tile_revision");
        const bool tracksTiles = knownTiles != request.end();
        const bool reuseTiles = tracksTiles && sameInstance && knownRevision(*knownTiles) == tileRevision;
        if (!sameInstance || !request.contains("known_revision") || knownRevision(request["known_revision"]) != revision ||
            (tracksTiles && !reuseTiles)) {
            reply["snapshot"] = snapshot(index, revision, reserves, now, unixMs, !reuseTiles);
            if (tracksTiles) reply["snapshot"]["tile_revision"] = tileRevision;
        }
        if (incremental) {
            reply["available_troops"] = reserves;
        }
        if (reportCursor != request.end()) {
            const auto after = sameInstance ? knownRevision(*reportCursor) : 0;
            for (const auto& report : battleReports_) {
                if (report["report_id"].get<std::uint64_t>() > after) reply["battle_reports"].push_back(report);
            }
        } else if (incremental || reply.contains("snapshot")) {
            // 旧游标使用开战编号，只返回不会跳过尚未结束战斗的有序结果。
            const auto after = incremental && sameInstance ? knownRevision(*battleCursor) : 0;
            std::map<std::uint64_t, const Json*> legacy;
            for (const auto& report : battleReports_) {
                const auto id = report["battle_id"].get<std::uint64_t>();
                if (after < id && id < firstPending) legacy.emplace(id, &report);
            }
            if (incremental) {
                for (const auto& [_, report] : legacy) reply["battle_reports"].push_back(*report);
            } else if (!legacy.empty()) {
                reply["snapshot"]["last_battle"] = *legacy.rbegin()->second;
            }
        }
    }
    return reply;
}

int World::findPlayer(const std::string& account) const {
    for (int index = 0; index < static_cast<int>(players_.size()); ++index) {
        if (players_[index].account == account) {
            return index;
        }
    }
    return -1;
}

int World::alliance(int player) const {
    return player == 0 ? 0 : (player - 1) % 2 + 1;
}

bool World::allied(int first, int second) const {
    return first != 0 && second != 0 && alliance(first) == alliance(second);
}

bool World::hasOpposition() const {
    std::array<bool, 2> populated{};
    for (std::size_t index = 0; index < players_.size(); ++index) {
        if (!players_[index].account.empty()) populated[alliance(static_cast<int>(index) + 1) - 1] = true;
    }
    return populated[0] && populated[1];
}

int World::join(const std::string& account, Clock::time_point now, std::uint32_t side) {
    int index = 0;
    for (; index < static_cast<int>(players_.size()); ++index) {
        if (players_[index].account.empty() && (side == 0 || side == static_cast<unsigned>(alliance(index + 1)))) break;
    }
    if (index == static_cast<int>(players_.size())) return -1;
    players_[index].account = account;
    players_[index].seat = nextRevision_;
    players_[index].orders = std::make_shared<OrderHistory>();
    players_[index].lastReinforcement = now;
    players_[index].grainSince = logicalTime(now);
    for (auto& tile : tiles_) {
        if (tile.home == index + 1) {
            setTileState(tile, index + 1, tile.garrison, now);
            break;
        }
    }
    revision_ = nextRevision_++;
    return index;
}

World::Result World::placeOrder(int index, const Json& order, Clock::time_point now, bool sameInstance) {
    if (order.contains("economy_action")) return economyOrder(index, order, now, sameInstance);
    const auto rejected = sameInstance ? Result::invalid_order : Result::world_changed;
    if (!order.is_object() || !order.contains("command_id") || !order["command_id"].is_string() ||
        !order.contains("target_tile_id") || !order["target_tile_id"].is_number_unsigned()) {
        return rejected;
    }
    const auto& id = order["command_id"].get_ref<const std::string&>();
    const auto targetId = order["target_tile_id"].get<std::uint64_t>();
    const auto troops = order.find("troops");
    if (troops != order.end() && !troops->is_number_unsigned()) {
        return rejected;
    }
    const auto rounds = order.find("round_battle");
    const auto continuous = order.find("continuous_battle");
    if ((rounds != order.end() && !rounds->is_boolean()) || (continuous != order.end() && !continuous->is_boolean()))
        return rejected;
    const bool roundBattle = rounds != order.end() && rounds->get<bool>();
    const bool continuousBattle = continuous != order.end() && continuous->get<bool>();
    const auto battleId = order.find("reinforce_battle_id");
    const auto reinforcement = battleId == order.end() ? 0 : knownRevision(*battleId);
    const auto retreatId = order.find("retreat_battle_id");
    const auto withdrawing = retreatId == order.end() ? 0 : knownRevision(*retreatId);
    const auto typeField = order.find("troop_type");
    if (typeField != order.end() && !typeField->is_number_unsigned()) return rejected;
    const auto kind = typeField == order.end() ? 0 : typeField->get<std::uint64_t>();
    const auto count = withdrawing != 0 ? 0 : troops == order.end() ? defaultMarchTroops : troops->get<std::uint64_t>();
    if (id.empty() || id.size() > 64 || targetId == 0 || targetId > tiles_.size() || count > battle::maximumTroops ||
        (roundBattle && continuousBattle) || (battleId != order.end() && reinforcement == 0) ||
        (retreatId != order.end() && withdrawing == 0) || (count == 0 && withdrawing == 0) ||
        ((reinforcement || withdrawing) && (roundBattle || continuousBattle)) ||
        (withdrawing != 0 && (reinforcement != 0 || troops != order.end())) ||
        kind > static_cast<std::uint32_t>(battle::TroopType::cavalry) || (kind != 0 && !continuousBattle)) {
        return rejected;
    }
    const auto mode = continuousBattle ? OrderMode::continuous : roundBattle ? OrderMode::rounds : OrderMode::instant;
    const PlacedOrder placed{static_cast<int>(targetId), static_cast<std::uint32_t>(count), mode, reinforcement, withdrawing,
                             static_cast<battle::TroopType>(kind)};

    auto& player = players_[index];
    if (const auto result = checkOrderStatus(player, id, placed, sameInstance)) return *result;
    if (withdrawing != 0) return retreat(index, id, placed, now);
    if (player.marching) {
        return Result::already_marching;
    }
    const auto& target = tiles_[targetId - 1];
    auto marchingType = placed.troopType;
    if (reinforcement != 0) {
        const auto found = engagements_.find(reinforcement);
        if (found == engagements_.end()) return Result::reinforcement_closed;
        const auto& engagement = found->second;
        const auto& task = engagement.task;
        const bool attacker = allied(task.attacker, index + 1);
        if (task.target != target.id || (!attacker && !allied(task.defender, index + 1)) || !engagement.acceptsReinforcement())
            return Result::reinforcement_closed;
        auto occupied = attacker ? task.request.attackerTroops + engagement.attackerWaiting :
                                   task.request.defenderTroops + engagement.defenderWaiting;
        for (std::size_t other = 0; other < players_.size(); ++other) {
            const auto& march = players_[other].marching;
            if (march && march->reinforcement == reinforcement && allied(index + 1, static_cast<int>(other) + 1)) {
                occupied += march->troops;
            }
        }
        if (occupied + count > battle::maximumBattleTroops) return Result::battle_capacity;
        marchingType = attacker ? task.request.attackerType : task.request.defenderType;
    } else {
        if (allied(target.owner, index + 1) || target.home != 0) return Result::invalid_target;
        for (const auto& [_, engagement] : engagements_) {
            if (engagement.task.attacker == index + 1) return Result::already_marching;
            if (engagement.task.target == target.id) return Result::reserved;
        }
        // 中立地允许争抢，已有归属的进攻目标则保留给先受理的进攻。
        if (target.owner != 0) {
            for (const auto& other : players_) {
                if (other.marching && other.marching->target == target.id) return Result::reserved;
            }
        }
    }
    if (count > reservesAt(player, now)) return Result::insufficient_troops;
    for (const auto& source : tiles_) {
        const int q = source.q - target.q, r = source.r - target.r;
        const bool accessible = source.owner == index + 1 || (reinforcement != 0 && allied(source.owner, index + 1));
        if (accessible && std::max({std::abs(q), std::abs(r), std::abs(q + r)}) == 1) {
            rememberOrder(player, id, placed);
            settleReserves(player, now);
            const bool replenishing = player.reserves < battle::maximumTroops;
            player.reserves -= placed.troops;
            if (!replenishing && player.reserves < battle::maximumTroops) player.lastReinforcement = now;
            revision_ = nextRevision_++;
            player.marching = March{source.id, target.id, placed.troops, now + std::chrono::seconds(3), revision_, mode,
                                    reinforcement, marchingType};
            return Result::ok;
        }
    }
    return Result::invalid_target;
}

World::Result World::retreat(int index, const std::string& commandId, const PlacedOrder& order, Clock::time_point now) {
    const auto found = engagements_.find(order.retreat);
    if (found == engagements_.end() || !found->second.continuous()) return Result::battle_closed;
    const auto& engagement = found->second;
    const auto& task = engagement.task;
    const int player = index + 1;
    if (task.target != order.target || (task.attacker != player && task.defender != player)) return Result::battle_closed;

    // 处理指令前已经结算到期交锋，撤退使用当时仍在场的全部兵力。
    const battle::Result result{task.request.attackerTroops + engagement.attackerWaiting,
                                task.request.defenderTroops + engagement.defenderWaiting, task.defender == player};
    rememberOrder(players_[index], commandId, order);
    finishBattle(engagement, result, now, player);
    engagements_.erase(found);
    return Result::ok;
}

SavedOrder World::savedOrder(std::uint64_t seat, const std::string& id, const PlacedOrder& order) {
    return {seat, id, order.target, order.troops, static_cast<int>(order.combatMode), order.reinforcement, order.retreat,
            static_cast<std::uint32_t>(order.troopType)};
}

std::optional<World::Result> World::checkOrderStatus(const Player& player, const std::string& id,
                                                    const PlacedOrder& order, bool sameInstance) const {
    // 实例变更或对局结束后，原席位仍可确认已提交的相同指令。
    if (const auto prior = player.orders->find(id); prior != player.orders->end()) {
        if (prior->second == order) return Result::ok;
        return sameInstance ? Result::invalid_order : Result::world_changed;
    }
    if (!sameInstance) return Result::world_changed;
    if (winner_ != 0) return Result::match_finished;
    return std::nullopt;
}

void World::rememberOrder(Player& player, const std::string& id, const PlacedOrder& order) {
    player.orders->emplace(id, order);
    newOrder_ = savedOrder(player.seat, id, order);
}

World::Result World::economyOrder(int index, const Json& order, Clock::time_point now, bool sameInstance) {
    const auto rejected = sameInstance ? Result::invalid_order : Result::world_changed;
    const auto action = order.value("economy_action", 0u);
    const auto id = order.value("command_id", std::string{});
    const auto target = order.value("target_tile_id", 0u);
    if (!hasEconomy() || id.empty() || id.size() > 64 || target == 0 || target > tiles_.size() ||
        (action != 1 && action != 2) || order.contains("troops") || order.contains("troop_type") ||
        order.contains("round_battle") || order.contains("continuous_battle") ||
        order.contains("reinforce_battle_id") || order.contains("retreat_battle_id")) return rejected;
    const bool recruit = action == 1;
    const PlacedOrder placed{static_cast<int>(target), 0, recruit ? OrderMode::recruit : OrderMode::buildFarm, 0, 0};
    auto& player = players_[index];
    if (const auto result = checkOrderStatus(player, id, placed, sameInstance)) return *result;
    if (recruit && index == 0 && trainingStep_ == TrainingStep::expand) return Result::invalid_order;
    auto& tile = tiles_[target - 1];
    if (tile.owner != index + 1 || (recruit ? tile.home != index + 1 : tile.home != 0 || tile.farm)) {
        return Result::invalid_target;
    }
    if (recruit && player.reserves >= battle::maximumTroops) return Result::barracks_full;
    if (!recruit && (std::ranges::any_of(engagements_, [target](const auto& entry) { return entry.second.task.target == target; }) ||
        std::ranges::any_of(players_, [target](const Player& side) { return side.marching && side.marching->target == target; }))) {
        return Result::reserved;
    }
    // 先按旧地块产量结算粮草，再扣费与修改资源产出。指令回执和资源变更共用同一事件。
    const auto price = (recruit ? recruitCost : farmCost) * grainUnit;
    const auto balance = grainAt(player, grainIncome(index + 1), now);
    if (balance < price) return Result::insufficient_grain;
    player.grain = balance - price;
    player.grainSince = logicalTime(now);
    if (recruit) {
        player.reserves += std::min(recruitTroops, battle::maximumTroops - player.reserves);
        if (index == 0 && trainingStep_ == TrainingStep::recruit) {
            trainingStep_ = TrainingStep::secure;
            nextTrainingAction_ = now + std::chrono::seconds(2);
        }
    }
    else {
        tile.farm = true;
        changedTiles_.insert(tile.id);
        tileRevision_ = nextRevision_;
    }
    rememberOrder(player, id, placed);
    revision_ = nextRevision_++;
    return Result::ok;
}

std::uint32_t World::grainIncome(int player) const {
    std::uint32_t income = 0;
    for (const auto& tile : tiles_) {
        if (tile.owner == player) income += tile.home != 0 ? 2 : tile.farm ? 3 : 1;
    }
    return income;
}

std::uint32_t World::grainAt(const Player& state, std::uint32_t income, Clock::time_point now) const {
    if (winner_ != 0 || state.grain >= grainCap) return state.grain;
    const auto elapsed = std::clamp<std::int64_t>((logicalTime(now) - state.grainSince) / 1'000'000, 0, grainCap);
    return std::min<std::uint32_t>(grainCap, state.grain + static_cast<std::uint32_t>(elapsed * income));
}

void World::settleGrain(int player, Clock::time_point now) {
    if (!hasEconomy() || player == 0 || players_[player - 1].account.empty()) return;
    auto& state = players_[player - 1];
    state.grain = grainAt(state, grainIncome(player), now);
    state.grainSince = logicalTime(now);
}

Json World::economySnapshot(int player, Clock::time_point now) const {
    const auto income = winner_ == 0 ? grainIncome(player) : 0;
    return {{"grain", grainAt(players_[player - 1], income, now) / grainUnit}, {"income", income},
            {"recruit_cost", recruitCost}, {"recruit_troops", recruitTroops}, {"farm_cost", farmCost}};
}

void World::setTileState(Tile& tile, int owner, std::uint32_t garrison, std::optional<Clock::time_point> now, battle::TroopType type) {
    if (garrison == 0) type = battle::TroopType::militia;
    if (tile.owner == owner && tile.garrison == garrison && tile.garrisonType == type) return;
    if (tile.owner != owner) {
        if (now) {
            settleGrain(tile.owner, *now);
            settleGrain(owner, *now);
        }
        tile.farm = false;
    }
    tile.owner = owner;
    tile.garrison = garrison;
    tile.garrisonType = type;
    changedTiles_.insert(tile.id);
    tileRevision_ = nextRevision_;
}

std::optional<SavedOrder> World::takeOrder() { return std::exchange(newOrder_, std::nullopt); }

std::array<std::uint64_t, World::maxPlayers> World::seats() const {
    std::array<std::uint64_t, maxPlayers> result{};
    std::ranges::transform(players_, result.begin(), &Player::seat);
    return result;
}

std::vector<std::string> World::occupants() const {
    std::vector<std::string> accounts;
    for (const auto& player : players_) if (!player.account.empty()) accounts.push_back(player.account);
    return accounts;
}

std::uint32_t World::reservesAt(const Player& player, Clock::time_point now) const {
    if (hasEconomy() || player.reserves >= battle::maximumTroops || now <= player.lastReinforcement) return player.reserves;
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - player.lastReinforcement).count();
    const auto added = std::min<std::int64_t>(battle::maximumTroops - player.reserves, elapsed * reinforcementsPerSecond);
    return player.reserves + static_cast<std::uint32_t>(added);
}

void World::settleReserves(Player& player, Clock::time_point now) const {
    if (hasEconomy() || player.reserves >= battle::maximumTroops || now <= player.lastReinforcement) return;
    player.reserves = reservesAt(player, now);
    player.lastReinforcement += std::chrono::duration_cast<std::chrono::seconds>(now - player.lastReinforcement);
}

void World::returnTroops(Player& player, std::uint32_t troops, Clock::time_point now) const {
    settleReserves(player, now);
    player.reserves += troops;
}

bool World::recordReplenishmentSince(Clock::time_point saved, Clock::time_point now) {
    if (winner_ != 0) return false;
    for (int index = 0; index < static_cast<int>(players_.size()); ++index) {
        const auto& player = players_[index];
        if (player.account.empty()) continue;
        const auto income = teamRoom_.empty() ? 0 : grainIncome(index + 1);
        const bool changed = teamRoom_.empty() ? reservesAt(player, saved) != reservesAt(player, now) :
            grainAt(player, income, saved) / grainUnit != grainAt(player, income, now) / grainUnit;
        if (changed) { ++nextRevision_; return true; }
    }
    return false;
}

std::array<bool, World::maxPlayers> World::fightingSeats() const {
    // 敌对行军被受理后，双方席位保留到战斗结束，避免离线使驻军提前消失。
    std::array<bool, maxPlayers> fighting{};
    for (const auto& [_, engagement] : engagements_) {
        fighting[engagement.task.attacker - 1] = true;
        fighting[engagement.task.defender - 1] = true;
        for (const int ally : engagement.allies) fighting[ally - 1] = true;
    }
    for (int index = 0; index < static_cast<int>(players_.size()); ++index) {
        if (const auto& march = players_[index].marching) {
            const int defender = tiles_[march->target - 1].owner;
            if (defender != 0) {
                fighting[index] = true;
                fighting[defender - 1] = true;
            }
        }
    }
    return fighting;
}

void World::retireSeat(int index) {
    players_[index] = Player{};
    rematchReady_[index] = false;
    for (auto& tile : tiles_) {
        if (tile.owner == index + 1) setTileState(tile, 0, 0, std::nullopt);
    }
}

World::Result World::leaveRoom(int index, std::uint64_t seat, Clock::time_point now) {
    // 响应丢失时重复离房是幂等操作。旧席位指令不能释放后来分配的席位。
    if (index < 0) return Result::ok;
    if (players_[index].seat != seat) return Result::world_changed;
    if (players_[index].marching || fightingSeats()[index]) return Result::leave_blocked;
    retireSeat(index);
    instance_ = instanceId();
    revision_ = nextRevision_++;
    if (winner_ != 0) advanceRematch(now);
    else updateObjective(now);
    return Result::ok;
}

bool World::expireSeats(Clock::time_point now) {
    if (isTraining()) return false;
    const auto fighting = fightingSeats();
    bool recycled = false;
    for (int index = 0; index < static_cast<int>(players_.size()); ++index) {
        auto& player = players_[index];
        if (player.account.empty() || fighting[index] || now - player.lastSeen < seatIdleTimeout_) {
            continue;
        }
        // 回收该玩家的地块、行军和指令记录，其他玩家的进度继续保留。
        retireSeat(index);
        recycled = true;
    }
    if (recycled) {
        // 名额重新分配后更换世界实例，旧实例的指令无法在新归属下重新提交。
        instance_ = instanceId();
        revision_ = nextRevision_++;
    }
    return recycled;
}

void World::advance(Clock::time_point now) {
    std::array<int, maxPlayers> arrivals{};
    std::size_t arrivalCount = 0;
    for (int index = 0; index < static_cast<int>(players_.size()); ++index) {
        if (const auto& march = players_[index].marching; march && now >= march->arrives) {
            arrivals[arrivalCount++] = index;
        }
    }
    // 同时到达的部队按受理顺序推进。
    std::sort(arrivals.begin(), arrivals.begin() + arrivalCount, [this](int a, int b) {
        const auto& first = *players_[a].marching;
        const auto& second = *players_[b].marching;
        return std::tie(first.arrives, first.dispatchRevision) < std::tie(second.arrives, second.dispatchRevision);
    });
    for (std::size_t position = 0; position < arrivalCount; ++position) {
        const int index = arrivals[position];
        auto& player = players_[index];
        auto& active = player.marching;
        auto& target = tiles_[active->target - 1];
        if (active->reinforcement != 0) {
            // 持续交战中的援军到达即计入战场，普通回合制则在下一回合并入。
            const auto found = engagements_.find(active->reinforcement);
            if (found == engagements_.end() || !found->second.acceptsReinforcement()) {
                returnTroops(player, active->troops, now);
            } else {
                auto& engagement = found->second;
                changedBattles_.insert(found->first);
                const bool attacking = allied(engagement.task.attacker, index + 1);
                const int leader = attacking ? engagement.task.attacker : engagement.task.defender;
                if (leader != index + 1) engagement.allies.insert(index + 1);
                auto& waiting = attacking ? engagement.attackerWaiting : engagement.defenderWaiting;
                waiting += active->troops;
                if (engagement.continuous()) {
                    auto& joined = attacking ? engagement.attackerReinforcements : engagement.defenderReinforcements;
                    joined += active->troops;
                }
            }
        } else if (target.owner == 0) {
            // 先抵达的部队占领中立地，后到的部队读取更新后的归属和驻军。
            setTileState(target, index + 1, active->troops, now, active->troopType);
            if (index == 0 && trainingStep_ == TrainingStep::expand) trainingStep_ = TrainingStep::recruit;
        } else if (allied(target.owner, index + 1) || std::ranges::any_of(engagements_, [&target](const auto& entry) {
            return entry.second.task.target == target.id;
        })) {
            // 抢同一中立地时，后到盟友与并发开战后抵达的部队原队返回。
            returnTroops(player, active->troops, now);
        } else {
            // 在到达时冻结首回合兵力，支持旧客户端保留原有的一次结算。
            std::random_device random;
            const auto seed = (static_cast<std::uint64_t>(random()) << 32) | random();
            const bool continuous = active->combatMode == OrderMode::continuous;
            const bool rounds = active->combatMode == OrderMode::rounds;
            const bool typed = active->troopType != battle::TroopType::militia || target.garrisonType != battle::TroopType::militia;
            const auto rule = continuous ? (typed ? battle::formationRule : battle::continuousRule) : rounds ? battle::exchangeRule :
                target.garrison > battle::maximumTroops ? battle::decisiveRule : battle::currentRule;
            const auto id = nextBattleId_++;
            engagements_.emplace(id, Engagement{{id, target.id, index + 1, target.owner,
                {rule, active->troops, target.garrison, seed, active->troopType, target.garrisonType, target.terrain()}, 1},
                continuous ? 0 : rounds ? battleRounds : 1,
                active->arrives + (continuous ? combatInterval : rounds ? roundDuration : std::chrono::seconds(0)),
                seed, active->troops, target.garrison});
            // 抵达白石渡即中断占领计时。即便使用一次结算的旧客户端，也要在战斗结束后重新计时。
            if (target.id == objectiveTile_) {
                objectiveHolder_ = 0;
                // 对手行军途中可能易主，训练防守从实际开战起计算。
                if (isTraining() && index == 1 && target.owner == 1) trainingDefenseStarted_ = true;
            }
            changedBattles_.insert(id);
        }
        active.reset();
        revision_ = nextRevision_++;
    }
}

void World::tick() { step(Clock::now()); }

void World::step(Clock::time_point now) {
    if (winner_ != 0) {
        // 超时只释放离线席位，留下的玩家仍可读取赛果并确认再战。
        if (expireSeats(now)) advanceRematch(now);
        return;
    }
    // 写入等待或调度延迟可能同时留下多个到期事件，按原截止时间补推进。
    for (;;) {
        auto next = now;
        for (const auto& player : players_) {
            if (player.marching) next = std::min(next, player.marching->arrives);
        }
        for (const auto& [_, engagement] : engagements_) next = std::min(next, engagement.roundEnds);
        if (objectiveHolder_ != 0) next = std::min(next, holdEnds_);
        if (trainingStep_ == TrainingStep::secure) next = std::min(next, nextTrainingAction_);
        expireSeats(next);
        // 同一时刻先接收行军，再结算交锋，否则晚到的援军可能参与先前已经到期的战损。
        advance(next);
        settleDueBattles(next);
        updateObjective(next);
        if (winner_ != 0) return;
        // 重连时按原定时点补算对手出兵，和行军、交锋及占领倒计时使用同一个时钟。
        runTrainingOpponent(next);
        if (next == now) return;
    }
}

void World::settleDueBattles(Clock::time_point now) {
    for (auto cursor = engagements_.begin(); cursor != engagements_.end();) {
        const auto current = cursor++;
        auto& engagement = current->second;
        if (engagement.roundEnds > now) continue;
        if (engagement.continuous()) {
            engagement.task.request.attackerTroops += std::exchange(engagement.attackerWaiting, 0);
            engagement.task.request.defenderTroops += std::exchange(engagement.defenderWaiting, 0);
        }
        const auto result = battle::resolve(engagement.task.request);
        if (!result) throw std::logic_error("invalid local battle snapshot");
        applyBattleResult(current, *result, now);
    }
}

void World::applyBattleResult(Engagements::iterator current, const battle::Result& result, Clock::time_point now) {
    auto& engagement = current->second;
    auto& task = engagement.task;
    const auto& target = tiles_[task.target - 1];
    const bool finalRound = task.round == engagement.rounds;
    if (target.owner != task.defender || target.garrison != engagement.initialDefender ||
        result.attackerSurvivors > task.request.attackerTroops || result.defenderSurvivors > task.request.defenderTroops ||
        (!engagement.continuous() && !finalRound && (result.captured || result.attackerSurvivors == 0)) ||
        (result.captured ? (result.attackerSurvivors == 0 || result.defenderSurvivors != 0) : result.defenderSurvivors == 0)) {
        throw std::logic_error("battle result does not match the world snapshot");
    }
    if (finalRound || result.attackerSurvivors == 0 || result.defenderSurvivors == 0) {
        finishBattle(engagement, result, now);
        engagements_.erase(current);
        expireSeats(now);
        return;
    }
    ++task.round;
    changedBattles_.insert(task.id);
    engagement.lastAttackerLosses = task.request.attackerTroops - result.attackerSurvivors;
    engagement.lastDefenderLosses = task.request.defenderTroops - result.defenderSurvivors;
    if (!engagement.continuous()) task.request.rule = task.round == engagement.rounds ? battle::decisiveRule : battle::exchangeRule;
    task.request.attackerTroops = result.attackerSurvivors + engagement.attackerWaiting;
    task.request.defenderTroops = result.defenderSurvivors + engagement.defenderWaiting;
    task.request.seed = engagement.seed ^ (task.round - 1);
    engagement.attackerReinforcements += std::exchange(engagement.attackerWaiting, 0);
    engagement.defenderReinforcements += std::exchange(engagement.defenderWaiting, 0);
    engagement.roundEnds = now + (engagement.continuous() ? combatInterval : roundDuration);
    revision_ = nextRevision_++;
}

void World::finishBattle(const Engagement& engagement, const battle::Result& result, Clock::time_point now, int retreatedPlayer) {
    const auto& task = engagement.task;
    auto& player = players_[task.attacker - 1];
    auto& target = tiles_[task.target - 1];
    changedBattles_.insert(task.id);
    if (result.captured) {
        setTileState(target, task.attacker, result.attackerSurvivors, now, task.request.attackerType);
        if (retreatedPlayer == task.defender) returnTroops(players_[task.defender - 1], result.defenderSurvivors, now);
    } else {
        setTileState(target, target.owner, result.defenderSurvivors, now, task.request.defenderType);
        returnTroops(player, result.attackerSurvivors, now);
    }
    for (auto& participant : players_) {
        // 结算时仍在路上的援军整队退回，不能撞进地块上的下一场战斗。
        if (participant.marching && participant.marching->reinforcement == task.id) {
            returnTroops(participant, participant.marching->troops, now);
            participant.marching.reset();
        }
    }
    Json report{{"battle_id", task.id}, {"target_tile_id", task.target},
                              {"attacker", task.attacker}, {"defender", task.defender},
                              {"attacker_troops", engagement.initialAttacker + engagement.attackerReinforcements},
                              {"defender_troops", engagement.initialDefender + engagement.defenderReinforcements},
                              {"attacker_survivors", result.attackerSurvivors}, {"defender_survivors", result.defenderSurvivors},
                              {"captured", result.captured}, {"rule_version", task.request.rule}, {"seed", engagement.seed}};
    if (engagement.rounds != 1) {
        report.update({{"rounds", engagement.rounds}, {"attacker_reinforcements", engagement.attackerReinforcements},
                       {"defender_reinforcements", engagement.defenderReinforcements}});
    }
    if (retreatedPlayer != 0) report["retreated_player"] = retreatedPlayer;
    report.update({{"attacker_type", static_cast<std::uint32_t>(task.request.attackerType)},
                   {"defender_type", static_cast<std::uint32_t>(task.request.defenderType)},
                   {"terrain", static_cast<std::uint32_t>(task.request.terrain)}});
    if (engagement.continuous()) report["exchanges"] = task.round - (retreatedPlayer != 0 ? 1 : 0);
    if (!engagement.allies.empty()) report["allies"] = engagement.allies;
    // 结算顺序独立于开战顺序，正在交战的场次不会阻塞新战报。
    report["report_id"] = nextReportId_++;
    battleReports_.push_back(std::move(report));
    if (battleReports_.size() > battleReportLimit) battleReports_.pop_front();
    revision_ = nextRevision_++;
}

void World::updateObjective(Clock::time_point now) {
    if (isTraining() && trainingStep_ != TrainingStep::secure) return;
    const bool contested = std::ranges::any_of(engagements_, [this](const auto& entry) {
        return entry.second.task.target == objectiveTile_;
    });
    const int holder = contested || !hasOpposition() ? 0 : tiles_[objectiveTile_ - 1].owner;
    if (holder != objectiveHolder_) {
        objectiveHolder_ = holder;
        holdDuration_ = objectiveHold_;
        holdEnds_ = now + holdDuration_;
        revision_ = nextRevision_++;
    }
    if (holder == 0 || now < holdEnds_) return;

    // 到期时固定赛果，停止地图上的行军与交战。双方先有完整的离线宽限期查看结果。
    for (int index = 0; index < static_cast<int>(players_.size()); ++index) settleGrain(index + 1, now);
    winner_ = holder;
    for (auto& player : players_) {
        settleReserves(player, now);
        player.lastSeen = std::max(player.lastSeen, now);
        player.marching.reset();
    }
    for (const auto& [id, _] : engagements_) changedBattles_.insert(id);
    engagements_.clear();
    revision_ = nextRevision_++;
}

World::Result World::confirmRematch(int index, Clock::time_point now) {
    if (winner_ == 0) return Result::invalid_order;
    if (isTraining()) {
        startNextMatch(now);
        return Result::ok;
    }
    if (rematchReady_[index]) return Result::ok;
    rematchReady_[index] = true;
    revision_ = nextRevision_++;
    advanceRematch(now);
    return Result::ok;
}

void World::advanceRematch(Clock::time_point now) {
    if (std::ranges::count(rematchReady_, true) == std::ranges::count_if(players_, [](const Player& player) {
        return !player.account.empty();
    })) startNextMatch(now);
}

void World::startNextMatch(Clock::time_point now) {
    ++matchNumber_;
    winner_ = objectiveHolder_ = 0;
    std::fill(rematchReady_.begin(), rematchReady_.end(), false);
    instance_ = isTraining() ? trainingInstancePrefix_ + std::to_string(matchNumber_) : instanceId();
    matchId_ = instance_;
    // 新局的席位版本与指令记录一起轮换，旧局回执不会被误用到新局。
    for (auto& player : players_) {
        auto account = std::move(player.account);
        const bool keep = !account.empty() && (isTraining() || now - player.lastSeen < seatIdleTimeout_);
        player = Player{};
        if (!keep) continue;
        player.account = std::move(account);
        player.lastSeen = now;
        player.lastReinforcement = now;
        player.grainSince = logicalTime(now);
        player.seat = nextRevision_++;
        player.orders = std::make_shared<OrderHistory>();
    }
    for (auto& tile : tiles_) {
        const int owner = tile.home != 0 && !players_[tile.home - 1].account.empty() ? tile.home : 0;
        // 新一局的粮草已初始化，清图只更新地块与同步版本。
        setTileState(tile, owner, 0, std::nullopt);
    }
    battleReports_.clear();
    if (isTraining()) {
        trainingStep_ = TrainingStep::expand;
        trainingDefenseStarted_ = false;
    }
    revision_ = nextRevision_++;
}

Json World::matchSnapshot(Clock::time_point now, std::int64_t unixMs) const {
    const auto duration = objectiveHolder_ == 0 ? objectiveHold_ : holdDuration_;
    Json match{{"number", matchNumber_}, {"id", matchId_}, {"objective_tile_id", objectiveTile_}, {"hold_seconds", duration.count()},
               {"holder", objectiveHolder_}, {"winner", winner_}, {"both_players_present", hasOpposition()}};
    if (!teamRoom_.empty() && winner_ != 0) match["winning_alliance"] = alliance(winner_);
    if (objectiveHolder_ != 0 && winner_ == 0) match["hold_ends_at_ms"] = projectedTime(holdEnds_, now, unixMs);
    for (std::size_t i = 0; i < rematchReady_.size(); ++i) {
        if (rematchReady_[i]) match["ready_players"].push_back(i + 1);
    }
    return match;
}

Json World::snapshot(int index, std::uint64_t revision, std::uint32_t reserves, Clock::time_point now, std::int64_t unixMs,
                     bool includeTiles) const {
    Json data{{"instance", instance_}, {"revision", revision}, {"your_player", index + 1}, {"your_seat", players_[index].seat},
              {"available_troops", reserves}, {"troop_capacity", battle::maximumTroops}, {"match", matchSnapshot(now, unixMs)}};
    if (isTraining()) {
        data["room"] = "training";
        data["training_step"] = static_cast<int>(trainingStep_);
    }
    if (!teamRoom_.empty()) {
        data["room"] = teamRoom_;
        data["your_alliance"] = alliance(index + 1);
        for (int i = 0; i < static_cast<int>(players_.size()); ++i) {
            if (!players_[i].account.empty()) {
                data["players"].push_back({{"id", i + 1}, {"account", players_[i].account}, {"alliance", alliance(i + 1)}});
            }
        }
    }
    if (includeTiles) {
        auto& tiles = data["tiles"] = Json::array();
        for (const auto& tile : tiles_) {
            tiles.push_back({{"id", tile.id}, {"q", tile.q}, {"r", tile.r}, {"owner", tile.owner},
                             {"home", tile.home}, {"garrison", tile.garrison},
                             {"garrison_type", static_cast<std::uint32_t>(tile.garrisonType)},
                             {"terrain", static_cast<std::uint32_t>(tile.terrain())}});
            if (tile.farm) tiles.back()["farm"] = true;
        }
    }
    auto& marches = data["marches"] = Json::array();
    auto& battles = data["battles"] = Json::array();
    for (int i = 0; i < static_cast<int>(players_.size()); ++i) {
        if (const auto& active = players_[i].marching) {
            marches.push_back({{"player", i + 1}, {"source_tile_id", active->source},
                               {"target_tile_id", active->target}, {"arrives_at_ms", projectedTime(active->arrives, now, unixMs)},
                               {"troops", active->troops}, {"troop_type", static_cast<std::uint32_t>(active->troopType)},
                               {"hostile", active->reinforcement == 0 && tiles_[active->target - 1].owner != 0 &&
                                   !allied(i + 1, tiles_[active->target - 1].owner)}});
            if (active->reinforcement != 0) marches.back()["reinforce_battle_id"] = active->reinforcement;
        }
    }
    for (const auto& [id, engagement] : engagements_) {
        if (engagement.rounds == 1) continue;
        const auto& task = engagement.task;
        battles.push_back({{"battle_id", id}, {"target_tile_id", task.target}, {"attacker", task.attacker},
                           {"defender", task.defender}, {"round", task.round}, {"rounds", engagement.rounds},
                           {"round_ends_at_ms", projectedTime(engagement.roundEnds, now, unixMs)},
                           {"attacker_troops", task.request.attackerTroops + (engagement.continuous() ? engagement.attackerWaiting : 0)},
                           {"defender_troops", task.request.defenderTroops + (engagement.continuous() ? engagement.defenderWaiting : 0)},
                           {"attacker_waiting", engagement.continuous() ? 0 : engagement.attackerWaiting},
                           {"defender_waiting", engagement.continuous() ? 0 : engagement.defenderWaiting},
                           {"continuous", engagement.continuous()}, {"rule_version", task.request.rule},
                           {"attacker_type", static_cast<std::uint32_t>(task.request.attackerType)},
                           {"defender_type", static_cast<std::uint32_t>(task.request.defenderType)},
                           {"terrain", static_cast<std::uint32_t>(task.request.terrain)},
                           {"last_attacker_losses", engagement.lastAttackerLosses},
                           {"last_defender_losses", engagement.lastDefenderLosses}});
        if (!engagement.allies.empty()) battles.back()["allies"] = engagement.allies;
    }
    return data;
}

}  // slg 命名空间
