#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <semaphore>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

#include <orbit/request_server.hpp>

#include "address.hpp"
#include "httplib.h"
#include "training.hpp"
#include "world_actor.hpp"

namespace {

int positiveFromEnv(const char* key, int fallback) {
    const auto configured = std::getenv(key);
    if (!configured) {
        return fallback;
    }
    const std::string_view text(configured);
    const char* end = text.data() + text.size();
    int seconds = 0;
    const auto [next, error] = std::from_chars(text.data(), end, seconds);
    if (error != std::errc{} || next != end || seconds <= 0) {
        throw std::invalid_argument(std::string(key) + " must be a positive integer");
    }
    return seconds;
}

// 内网消息 ID 与 proto/world.proto 中的 WorldMessageId 一致。
constexpr std::uint16_t worldRequestId = 3;
constexpr std::uint16_t worldReplyId = 4;
// 仅网关内部使用的探活帧，独立于玩法消息，不会占用世界名额。
constexpr std::uint16_t worldProbeId = 5;
constexpr std::uint16_t worldProbeReplyId = 6;
constexpr std::size_t maxWorldPayload = 32768;
// 网关在一条连接上复用各玩家的请求，接收上限与网关请求匹配器一致。
constexpr std::size_t maxWorldPending = 32;
using MutationSlots = std::counting_semaphore<maxWorldPending / 2>;
using Rooms = std::map<std::string, std::unique_ptr<slg::WorldActor>>;

// 首次分配席位期间，同一账号只能取得一份入房许可。已有玩家的读写仍走房间各自的队列。
class RoomEntries {
public:
    std::shared_ptr<const void> reserve(const std::string& account) {
        {
            std::lock_guard lock(mutex_);
            if (!pending_.insert(account).second) return {};
        }
        return std::shared_ptr<RoomEntries>(this, [account](RoomEntries* owner) {
            std::lock_guard lock(owner->mutex_);
            owner->pending_.erase(account);
        });
    }
private:
    std::mutex mutex_;
    std::set<std::string> pending_;
};

bool available(const std::unique_ptr<slg::WorldActor>& world) {
    return world && !world->leaseLost();
}

int teamRoomCount() {
    const auto configured = std::getenv("SLG_TEAM_ROOMS");
    if (!configured) return 2;
    const std::string_view text(configured);
    int count = 0;
    const auto [next, error] = std::from_chars(text.data(), text.data() + text.size(), count);
    if (error != std::errc{} || next != text.data() + text.size() || count < 0 || count > 4) {
        throw std::invalid_argument("SLG_TEAM_ROOMS must be between 0 and 4");
    }
    return count;
}

orbit::RequestReply reply(std::string payload) {
    return {worldReplyId, {payload.begin(), payload.end()}};
}

orbit::RequestReply handleWorld(const Rooms& rooms, RoomEntries& entries, slg::TrainingRooms& training,
                               MutationSlots& slots, const orbit::rpc::Frame& frame) {
    constexpr auto unavailable = R"({"result":7})";
    const auto body = nlohmann::json::parse(frame.payload.begin(), frame.payload.end(), nullptr, false);
    if (!body.is_object() || !body.contains("account") || !body["account"].is_string() ||
        !body.contains("request") || !body["request"].is_object()) {
        return reply(unavailable);
    }
    const auto& account = body["account"].get_ref<const std::string&>();
    if (account.empty() || account.size() > 64) {
        return reply(unavailable);
    }
    const auto& request = body["request"];
    if (request.value("list_rooms", false) && !slg::World::isMutation(request)) {
        nlohmann::json list = nlohmann::json::array();
        for (const auto& [id, world] : rooms) {
            list.push_back({{"id", id}, {"capacity", id == "frontier" ? 2 : slg::World::maxPlayers},
                            {"unavailable", !available(world)}});
        }
        list.push_back({{"id", slg::TrainingRooms::id}, {"capacity", 1}, {"unavailable", !training.available(account)}});
        return reply(nlohmann::json{{"rooms", std::move(list)}}.dump());
    }
    const auto roomName = request.value("room", std::string("frontier"));
    if (roomName == slg::TrainingRooms::id) return reply(training.update(account, request).dump());
    const auto room = rooms.find(roomName);
    const auto reject = [](slg::World::Result result) {
        return reply(nlohmann::json{{"result", static_cast<int>(result)}}.dump());
    };
    if (room == rooms.end()) return reject(slg::World::Result::room_not_found);
    if (!available(room->second)) return reject(slg::World::Result::room_unavailable);
    const bool writes = slg::World::isMutation(request);
    if (writes && !slots.try_acquire()) return reply(unavailable);
    // 等待 MySQL 的在途指令只占用一部分 RPC 槽位，余下的用于查询和探活。
    const auto release = [](MutationSlots* slot) { slot->release(); };
    const std::unique_ptr<MutationSlots, decltype(release)> slot(writes ? &slots : nullptr, release);
    std::shared_ptr<const void> joinPermit;
    if (slg::World::requestsEntry(request)) {
        const auto findActive = [&] {
            return std::ranges::find_if(rooms, [&](const auto& item) {
                return item.second && item.second->occupies(account);
            });
        };
        auto active = findActive();
        if (active == rooms.end()) {
            joinPermit = entries.reserve(account);
            if (!joinPermit) return reply(unavailable);
            // 取得许可后重查，覆盖另一次入房在许可交接期间公布席位的情况。
            active = findActive();
            if (active != rooms.end()) joinPermit.reset();
        }
        if (active != rooms.end() && active != room) {
            const auto result = available(active->second) ? slg::World::Result::room_occupied_elsewhere : slg::World::Result::room_unavailable;
            return reply(nlohmann::json{{"result", static_cast<int>(result)},
                                        {"active_room", active->first}}.dump());
        }
    }
    auto result = room->second->update(account, request, std::move(joinPermit));
    if (result && result->contains("active_room")) {
        const auto occupied = rooms.find(result->at("active_room").get_ref<const std::string&>());
        if (occupied == rooms.end() || !available(occupied->second)) (*result)["result"] = static_cast<int>(slg::World::Result::room_unavailable);
    }
    return reply(result ? result->dump() : unavailable);
}

}  // 匿名命名空间

int main() {
    try {
        const auto http = slg::addressFromEnv("SLG_GAME_ADDR", "127.0.0.1:8081");
        const auto rpc = slg::addressFromEnv("SLG_GAME_RPC_ADDR", "127.0.0.1:8083");
        const auto idle = std::chrono::seconds(positiveFromEnv("SLG_WORLD_IDLE_SECONDS", 60));
        const auto checkpoint = std::chrono::seconds(positiveFromEnv("SLG_WORLD_CHECKPOINT_SECONDS", 30));
        const auto radius = positiveFromEnv("SLG_WORLD_RADIUS", 2);
        const auto hold = std::chrono::seconds(positiveFromEnv("SLG_WORLD_HOLD_SECONDS", 30));
        RoomEntries entries;
        slg::TrainingRooms training;
        Rooms rooms;
        const auto addRoom = [&](const std::string& id, const std::string& teamRoom) {
            auto& actor = rooms[id];
            try {
                actor = std::make_unique<slg::WorldActor>(idle, checkpoint, radius, hold, teamRoom,
                                                          slg::WorldStore::fromEnvironment(teamRoom));
            } catch (const std::exception& error) {
                std::cerr << "room " << id << " initialization: " << error.what() << '\n';
            }
        };
        addRoom("frontier", "");
        const auto count = teamRoomCount();
        for (int number = 1; number <= count; ++number) {
            const auto id = "team-" + std::to_string(number);
            addRoom(id, id);
        }
        if (std::ranges::none_of(rooms, [](const auto& room) { return available(room.second); })) {
            throw std::runtime_error("no available game rooms");
        }
        MutationSlots mutationSlots(maxWorldPending / 2);
        orbit::RequestServer requests(rpc.host, rpc.port, {
            {worldRequestId, [&](std::stop_token, const orbit::rpc::Frame& frame) {
                return handleWorld(rooms, entries, training, mutationSlots, frame);
            }},
            {worldProbeId, [&](std::stop_token, const orbit::rpc::Frame&) {
                const bool ready = std::ranges::any_of(rooms, [](const auto& room) { return room.second && room.second->ready(); });
                return orbit::RequestReply{worldProbeReplyId, ready ? std::vector<std::uint8_t>{} : std::vector<std::uint8_t>{1}};
            }},
        }, {
            .max_payload = maxWorldPayload,
            .max_concurrent = maxWorldPending,
            .max_pending_per_connection = maxWorldPending,
        });
        httplib::Server health;
        health.new_task_queue = [] { return new httplib::ThreadPool(4); };
        health.set_read_timeout(5, 0);
        health.set_write_timeout(5, 0);
        health.Get("/healthz", [&](const httplib::Request&, httplib::Response& response) {
            if (requests.error()) {
                response.status = 503;
                return;
            }
            response.set_content(R"({"service":"game-server","status":"ok"})", "application/json");
        });

        int port = http.port;
        if (port == 0) {
            port = health.bind_to_any_port(http.host);
        } else if (!health.bind_to_port(http.host, port)) {
            port = -1;
        }
        if (port < 0) {
            throw std::runtime_error("game-server failed to bind HTTP listener");
        }
        std::jthread leaseMonitor([&](std::stop_token stop) {
            std::set<std::string_view> reported;
            while (!stop.stop_requested()) {
                for (const auto& [id, actor] : rooms) {
                    if (actor && actor->leaseLost() && reported.insert(id).second) std::cerr << "room " << id << " lost its lease\n";
                }
                if (std::ranges::none_of(rooms, [](const auto& room) { return available(room.second); })) {
                    std::cerr << "all game rooms are unavailable\n";
                    // 避开可能仍阻塞在数据库的线程析构，未完成的事务由数据库回滚。
                    std::_Exit(EXIT_FAILURE);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        });
        // 两个监听器绑定后才报告就绪；测试用端口 0 让内核选取可用端口。
        std::cout << "game-server rpc listening " << rpc.host << ':' << requests.port() << std::endl;
        std::cout << "game-server http listening " << http.host << ':' << port << std::endl;
        return health.listen_after_bind() ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << "game-server: " << error.what() << '\n';
        return 1;
    }
}
